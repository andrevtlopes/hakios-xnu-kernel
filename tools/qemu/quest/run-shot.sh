#!/system/bin/sh
# run-native.sh, run until the guest's native test has put its GPU-filled frame on scanout 0
# ("native context scanout passed"). The frame's pixels are in quest.serial as FRAMEPIX hex lines
# (QEMU screendump has no surface on the egl-headless console here); reassembling them gives the
# picture the GPU produced.
# Out: quest.serial, quest.err, kgsl.samples.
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
"$base/lib/ld-linux-aarch64.so.1" --library-path "$PWD/lib:$base/lib:$base/turnip/vk" "$base/qemu-system-aarch64" \
  -L "$base/share" -M virt,gic-version=3 -cpu cortex-a710 -smp 1 -m 3G -accel tcg,tb-size=256 \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:esp,format=raw,if=virtio -device virtio-rng-pci -device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=512M -device ramfb \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on -display egl-headless,rendernode=/dev/null \
  -serial file:quest.serial -no-reboot -nic none -global virtio-mmio.force-legacy=false \
  -trace 'enable=virtio_gpu_cmd_*,file=quest.trace' 2>quest.err &
qpid=$!
echo "qemu pid $qpid"
end=$(( $(date +%s) + ${RUN:-120} ))
: > kgsl.samples
while kill -0 $qpid 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do
  { date +%s; for f in "/sys/class/kgsl/kgsl/proc/$qpid"/*; do [ -f "$f" ] && echo "$(basename "$f")=$(cat "$f" 2>/dev/null)"; done
    echo "gpu_busy=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null)"; } >> kgsl.samples
  if grep -q "native context scanout" quest.serial 2>/dev/null; then
    sleep 2
    break
  fi
  sleep 2
done
kill $qpid 2>/dev/null || true; wait $qpid 2>/dev/null || true
