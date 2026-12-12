#!/system/bin/sh
# The native-context probe (virtio_gpu=1 virtio_gpu_native_test=1) on a Quest 3, with the host's DRM context
# served by virglrenderer's kgsl backend (build/quest/virgl): the guest's own msm commands run on the Adreno
# 740 directly, no VirGL translation. RUN=seconds (default 120). Copy it into the run directory and start it
# from adb shell. Needs the same /data/local/tmp/hakios as run-adreno.sh, plus our libvirglrenderer.so.1 in
# the run directory's lib/ (the Debian one backed up as libvirglrenderer.so.1.debian).
# ACCEL= (default tcg,tb-size=256,thread=multi) and LEAN= (default ,graphics=off,usb=off,its=off; empty
# disables): as run-shot.sh -- no HVF/KVM on the Quest, tb-size stays 256 (512 unmeasured on the headset),
# and no default VGA/USB/ITS or PCI RNG for EDK2 to enumerate under TCG.
# Out: quest.serial (the guest), quest.err (QEMU and virglrenderer), kgsl.samples.
set -eu
cd /data/local/tmp/hakios-virgl-hw
base=/data/local/tmp/hakios
export QEMU_MODULE_DIR="$PWD/modules" LIBGL_DRIVERS_PATH="$PWD/dri" GBM_BACKENDS_PATH="$PWD/gbm" __EGL_VENDOR_LIBRARY_FILENAMES="$PWD/50_mesa.json"
export XDG_RUNTIME_DIR="$PWD" MESA_SHADER_CACHE_DIR="$PWD/cache"
export MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink VK_ICD_FILENAMES=$base/turnip/turnip_icd.json TU_DEBUG=startup TU_KGSL_LOG=1 VIRGL_LOG_LEVEL=info
[ -n "${SOFT:-}" ] && export LIBGL_ALWAYS_SOFTWARE=1
mkdir -p esp/EFI/BOOT cache
cp loader.efi esp/EFI/BOOT/BOOTAA64.EFI
rm -f vars.fd quest.serial quest.err quest.trace; truncate -s 64M vars.fd
LEAN=${LEAN-,graphics=off,usb=off,its=off}
"$base/lib/ld-linux-aarch64.so.1" --library-path "$PWD/lib:$base/lib:$base/turnip/vk" "$base/qemu-system-aarch64" \
  -L "$base/share" -M "virt,gic-version=3$LEAN" -cpu cortex-a710 -smp 1 -m 3G -accel "${ACCEL:-tcg,tb-size=256,thread=multi}" \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:esp,format=raw,if=virtio -device virtio-rng-device -device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=512M -device ramfb \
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
  grep -qE "VirGL readback|native context (GET_PARAM|GEM submit)" quest.serial 2>/dev/null && sleep 3 && break
  sleep 2
done
kill $qpid 2>/dev/null || true; wait $qpid 2>/dev/null || true
