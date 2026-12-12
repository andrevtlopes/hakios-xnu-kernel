#!/bin/bash
# The emulator's processor must carry the instructions the Apple user space uses that an ARMv8.2 core lacks:
# FCMA (fcmla/fcadd), FHM and SHA3. The visionOS dyld shared cache has ~25k such sites, and the kernel's
# a64emu does not emulate them, so on an ARMv8.2 core they trap as undefined and the program dies with SIGILL.
# build.config.qemu therefore defaults to a core that has them and keeps 48-bit VA so XNU's vm_sanitize
# VARANGE assertion holds -- unlike -cpu max under TCG, which advertises 52-bit VA (FEAT_LVA) and panics:
# cortex-a710 under TCG, the host core under HVF/KVM (HVF takes no other model with these instructions).
#
# This boots a tiny freestanding init that runs `fcmla` then `eor3` and exits, as pid 1, twice:
#   - the repo default (whatever build.config.qemu gives): the init must reach exit(0);
#   - a cortex-a76 control, forced onto TCG (HVF will not take the model): the init must die with SIGILL
#     (signal 4), proving the instructions really are gated and the kernel does not emulate them --
#     otherwise this test would prove nothing.
#
#   workbench/qemu_fcma_test.sh KERNEL
#
# Left out (exit 0, saying so) where there is no kernel, no QEMU, or no ld64.lld to build the init with.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
KERNEL=${1:-}
L=${XNU_CLANG_DIR:-$(dirname "$(command -v clang 2> /dev/null || echo /nonexistent/clang)")}
if [ -z "$KERNEL" ] || [ ! -f "$KERNEL" ] || ! command -v qemu-system-aarch64 > /dev/null || [ ! -x "$L/ld64.lld" ]; then
	echo "qemu_fcma_test: no kernel, QEMU or ld64.lld here: left out"
	exit 0
fi

# macOS carries BSD realpath and keeps QEMU's firmware under Homebrew; qemu-kernel.sh wants GNU realpath and
# Linux firmware paths. Supply both when present, so the test runs unchanged on macOS and on Linux CI.
if ! realpath -e / > /dev/null 2>&1 && [ -x /opt/homebrew/opt/coreutils/libexec/gnubin/realpath ]; then
	PATH=/opt/homebrew/opt/coreutils/libexec/gnubin:$PATH
fi
if [ -z "${QEMU_FIRMWARE:-}" ] && [ -f /opt/homebrew/share/qemu/edk2-aarch64-code.fd ]; then
	export QEMU_FIRMWARE=/opt/homebrew/share/qemu/edk2-aarch64-code.fd
fi

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT

# The init: freestanding arm64 Mach-O, no libSystem, syscalls via svc #0x80 (write=4, exit=1). It runs one FCMA
# and one SHA3 instruction (emitted via .arch, so the bytes are present whatever -march the assembler defaults to;
# the runtime core decides whether they are legal), then exits 0.
cat > "$W/fcma_init.c" <<'EOF'
static long sys(long n, long a, long b, long c) {
	register long x16 __asm__("x16") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
	__asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x16), "r"(x1), "r"(x2) : "memory", "cc");
	return x0;
}
__attribute__((noinline)) static void do_vec(void) {
	__asm__ volatile(
		".arch armv8.5-a+sha3\n"
		"fcmla v0.4s, v1.4s, v2.4s, #0\n"
		"eor3 v0.16b, v1.16b, v2.16b, v3.16b\n"
		".arch armv8-a\n"
		::: "v0", "v1", "v2", "v3", "memory");
}
void start_with_stack(long *stack) {
	(void)stack;
	do_vec();
	sys(1, 0, 0, 0);   /* exit(0) -- reached only if the two instructions executed */
	for (;;) {}
}
__asm__(".globl _start\n_start:\n mov x0, sp\n bl _start_with_stack\n");
EOF

IPHONEOS_DEPLOYMENT_TARGET=16.5 "$L/clang" -target arm64-apple-darwin -O2 -ffreestanding -fno-builtin \
	-fno-stack-protector -Wall -Wextra -c "$W/fcma_init.c" -o "$W/fcma_init.o" || { echo "FAIL the init does not compile"; exit 1; }
"$L/ld64.lld" -arch arm64 -platform_version 2 16.5 16.5 -e _start -no_adhoc_codesign -no_fixup_chains \
	-o "$W/init.lld" "$W/fcma_init.o" || { echo "FAIL the init does not link"; exit 1; }
mkdir -p "$W/root/sbin" "$W/root/dev"
python3 "$REPO/kernel/host/llvm/place-kernel.py" --program "$W/init.lld" "$W/root/sbin/launchd" > /dev/null || { echo "FAIL place-kernel"; exit 1; }
chmod 755 "$W/root/sbin/launchd"
python3 "$REPO/tools/apfs/mkapfs.py" -o "$W/root.img" Root="$W/root" > /dev/null || { echo "FAIL the root does not build"; exit 1; }

boot() { # CPU  LOG  [ACCEL]
	# Run qemu-kernel.sh with PATH's bash, not its /bin/bash shebang: macOS ships bash 3.2, which errors on the
	# script's empty "${extra[@]}" under set -u. Linux /bin/bash is 4+, so this is a no-op there.
	# An empty CPU leaves build.config.qemu's own choice (host under HVF/KVM, cortex-a710 under TCG).
	QEMU_CPU=$1 QEMU_ACCEL=${3:-} bash "$REPO/tools/qemu-kernel.sh" --ramdisk "$W/root.img" --boot-args 'rd=md0' \
		--until 'initproc failed to start' --seconds 120 --log "$2" "$KERNEL" > "$2.out" 2>&1
	tr -d '\r' < "$2" > "$2.clean" && mv "$2.clean" "$2"
}

# The default core (whatever build.config.qemu gives): the instructions must run, so the init reaches exit(0).
boot "${QEMU_CPU:-}" "$W/default.log"
# The ARMv8.2 control, on TCG (the only accelerator that takes a cortex-a76): it must trap as SIGILL.
boot cortex-a76 "$W/a76.log" 'tcg,tb-size=384'

default_ok=0; a76_sigill=0
grep -aq 'exit status 0' "$W/default.log" && ! grep -aq 'signal 4' "$W/default.log" && default_ok=1
grep -aqE 'signal 4|subcode 0x4' "$W/a76.log" && a76_sigill=1

echo "qemu_fcma_test: default core reached exit(0): $default_ok; cortex-a76 control trapped SIGILL: $a76_sigill"
if [ "$default_ok" != 1 ] || [ "$a76_sigill" != 1 ]; then
	echo "FAIL FCMA/SHA3 do not execute on the default core, or the a76 control did not trap"
	echo "--- default core ---"; grep -aE 'crash launchd|signal|exit status|initproc' "$W/default.log" | tail -6 | sed 's/^/    /'
	echo "--- cortex-a76 ---";   grep -aE 'crash launchd|signal|exit status|initproc' "$W/a76.log"     | tail -6 | sed 's/^/    /'
	exit 1
fi
echo "ok   the default core runs fcmla + eor3 (exit 0); cortex-a76 traps them as SIGILL"
