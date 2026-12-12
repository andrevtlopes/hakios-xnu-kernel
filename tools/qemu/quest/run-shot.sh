#!/system/bin/sh
# Run the native test on the Quest. The guest emits FRAMEPIX lines in quest.serial
# after verifying the GPU copy and submitting the scanout and flush requests.
# RUN_DIR overrides the directory containing the loader, payload and QEMU modules.
# CAPTURE=1 writes display.ppm. CAPTURE=2 also writes display-2.ppm on the next flush.
# USER_TEST=1 waits for both user space GPU probes.
# VULKAN_TEST=1 attaches RUNTIME_DISK and waits for the live Vulkan probes.
# ACCEL= (default tcg,tb-size=256,thread=multi: tb-size stays 256 on the headset -- 512 is unmeasured
# against its 8 GB alongside the 3 GB guest and the GPU hostmem; thread=multi is QEMU's arm-on-arm
# default, written out for SMP>1. There is no HVF/KVM on the Quest: the guest runs translated on the
# XR2's Kryo cores.)
# LEAN= (default ,graphics=off,usb=off,its=off: no default VGA/USB/ITS for EDK2 to enumerate under TCG;
# LEAN= empty disables). The RNG is on the MMIO transport for the same reason (was virtio-rng-pci).
# Out: quest.serial, quest.err, quest.trace, kgsl.samples.
set -eu
cd "${RUN_DIR:-/data/local/tmp/hakios-virgl-hw}"
base=/data/local/tmp/hakios
export QEMU_MODULE_DIR="$PWD/modules" LIBGL_DRIVERS_PATH="$PWD/dri" GBM_BACKENDS_PATH="$PWD/gbm" __EGL_VENDOR_LIBRARY_FILENAMES="$PWD/50_mesa.json"
export XDG_RUNTIME_DIR="$PWD" MESA_SHADER_CACHE_DIR="$PWD/cache"
if [ "${PREVIEW:-0}" = 1 ]; then
  rm -f preview.ppm
  export HAKIOS_EGL_PREVIEW="$PWD/preview.ppm"
fi
export MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink VK_ICD_FILENAMES=$base/turnip/turnip_icd.json TU_DEBUG=startup TU_KGSL_LOG=1 VIRGL_LOG_LEVEL=info
[ -n "${SOFT:-}" ] && export LIBGL_ALWAYS_SOFTWARE=1
mkdir -p esp/EFI/BOOT cache
cp loader.efi esp/EFI/BOOT/BOOTAA64.EFI
rm -f vars.fd quest.serial quest.err quest.trace; truncate -s 64M vars.fd
case "${CAPTURE:-0}" in
  0) ;;
  1|2)
    rm -f display.ppm display-2.ppm
    export HAKIOS_EGL_CAPTURE="$PWD/display.ppm"
    if [ "$CAPTURE" = 2 ]; then
      export HAKIOS_EGL_CAPTURE_NEXT="$PWD/display-2.ppm"
    fi
    ;;
  *) echo 'CAPTURE must be 0, 1 or 2.' >&2; exit 1 ;;
esac
set --
if [ "${VULKAN_TEST:-0}" = 1 ] || [ "${METAL_TEST:-0}" = 1 ]; then
  set -- -drive "file=${RUNTIME_DISK:?set RUNTIME_DISK},format=raw,if=none,id=runtime,readonly=on" \
    -device virtio-blk-device,drive=runtime
fi
LEAN=${LEAN-,graphics=off,usb=off,its=off}
"$base/lib/ld-linux-aarch64.so.1" --library-path "$PWD/lib:$base/lib:$base/turnip/vk" "$base/qemu-system-aarch64" \
  -L "$base/share" -M "virt,gic-version=3$LEAN" -cpu cortex-a710 -smp 1 -m 3G -accel "${ACCEL:-tcg,tb-size=256,thread=multi}" \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:esp,format=raw,if=virtio -device virtio-rng-device -device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=512M -device ramfb \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on -display egl-headless,rendernode=/dev/null \
  "$@" -monitor none -serial file:quest.serial -no-reboot -nic none -global virtio-mmio.force-legacy=false \
  -trace 'enable=virtio_gpu_cmd_*,file=quest.trace' 2>quest.err &
qpid=$!
if [ "${METAL_TEST:-0}" = 1 ]; then
  result='Metal guest: '
  success='Metal guest: passed'
elif [ "${VULKAN_TEST:-0}" = 1 ]; then
  result='Vulkan guest: '
  success='Vulkan guest: passed'
elif [ "${USER_TEST:-0}" = 1 ]; then
  result='GPU user transport: '
  success='GPU user transport: passed'
else
  result='native context scanout '
  success='native context scanout passed ('
fi
cleanup() {
  kill "$qpid" 2>/dev/null || true
  wait "$qpid" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
echo "qemu pid $qpid"
end=$(( $(date +%s) + ${RUN:-120} ))
: > kgsl.samples
while kill -0 $qpid 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do
  { date +%s; for f in "/sys/class/kgsl/kgsl/proc/$qpid"/*; do [ -f "$f" ] && echo "$(basename "$f")=$(cat "$f" 2>/dev/null)"; done
    echo "gpu_busy=$(cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null)"; } >> kgsl.samples
  if grep -Eq "${result}.*(passed|failed)" quest.serial 2>/dev/null; then
    break
  fi
  sleep 2
done
if ! grep -Fq "$success" quest.serial 2>/dev/null; then
  echo 'GPU test did not pass. Check quest.serial and quest.err.' >&2
  exit 1
fi
if [ "${CAPTURE:-0}" != 0 ] && [ ! -s display.ppm ]; then
  echo 'QEMU did not capture the DMA-BUF scanout. Check quest.err.' >&2
  exit 1
fi
if [ "${CAPTURE:-0}" = 2 ] && [ ! -s display-2.ppm ]; then
  echo 'QEMU did not capture the second scanout flush. Check quest.err.' >&2
  exit 1
fi
