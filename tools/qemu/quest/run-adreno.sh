#!/system/bin/sh
# The VirGL probe (virtio_gpu=1 virtio_gpu_test=1) on a Quest 3, with the host's GL from Zink on Turnip (kgsl):
# the Adreno, not llvmpipe. RUN=seconds (default 120). Copy it into the run directory and start it from adb shell.
#
# Needs /data/local/tmp/hakios: QEMU 11.1 for Debian arm64 with lib/ and share/, edk2-aarch64-code.fd, and turnip/
# (mk-turnip.sh --push). The run directory has payload.bin and loader.efi, and Debian's Mesa 26.2.8 that QEMU's
# egl-headless display loads: lib/ (libEGL, libEGL_mesa, libgallium, libgbm), dri/ (the libdril stub as
# swrast_dri.so and zink_dri.so), gbm/dri_gbm.so, 50_mesa.json and QEMU's modules/.
# Out: quest.serial (the guest), quest.err (Turnip's TU_KGSL_LOG), kgsl.samples (kgsl's memory for QEMU's pid).
set -eu
cd /data/local/tmp/hakios-virgl-hw
base=/data/local/tmp/hakios
export QEMU_MODULE_DIR="$PWD/modules" LIBGL_DRIVERS_PATH="$PWD/dri" GBM_BACKENDS_PATH="$PWD/gbm" __EGL_VENDOR_LIBRARY_FILENAMES="$PWD/50_mesa.json"
export XDG_RUNTIME_DIR="$PWD" MESA_SHADER_CACHE_DIR="$PWD/cache"
export MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink VK_ICD_FILENAMES=$base/turnip/turnip_icd.json TU_DEBUG=startup TU_KGSL_LOG=1
[ -n "${SOFT:-}" ] && export LIBGL_ALWAYS_SOFTWARE=1
mkdir -p esp/EFI/BOOT cache
cp loader.efi esp/EFI/BOOT/BOOTAA64.EFI
rm -f vars.fd quest.serial quest.err quest.trace; truncate -s 64M vars.fd
"$base/lib/ld-linux-aarch64.so.1" --library-path "$PWD/lib:$base/lib:$base/turnip/vk" "$base/qemu-system-aarch64" \
  -L "$base/share" -M virt,gic-version=3 -cpu cortex-a710 -smp 1 -m 3G -accel tcg,tb-size=256 \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:esp,format=raw,if=virtio -device virtio-rng-pci -device virtio-gpu-gl-device -device ramfb \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on -display egl-headless,rendernode=/dev/null \
  -monitor none -serial file:quest.serial -no-reboot -nic none -global virtio-mmio.force-legacy=false \
  -trace 'enable=virtio_gpu_cmd_*,file=quest.trace' 2>quest.err &
qpid=$!
echo "qemu pid $qpid"
end=$(( $(date +%s) + ${RUN:-120} ))
: > kgsl.samples
while kill -0 $qpid 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do
  { date +%s; for f in "/sys/class/kgsl/kgsl/proc/$qpid"/*; do [ -f "$f" ] && echo "$(basename "$f")=$(cat "$f" 2>/dev/null)"; done
    echo "gpu_busy=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null)"; } >> kgsl.samples
  grep -q "VirGL readback" quest.serial 2>/dev/null && sleep 3 && break
  sleep 2
done
kill $qpid 2>/dev/null || true; wait $qpid 2>/dev/null || true
