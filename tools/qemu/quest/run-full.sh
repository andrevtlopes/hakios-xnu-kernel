#!/system/bin/sh
# The full visionOS boot (Apple's launchd, the system volume on virtio-blk) on the Quest, with the GPU: QEMU's
# virtio-gpu over the msm native context (virgl-kgsl.patch), so the window server gets the Metal plug-in when the
# system volume has it (build/visionos27/original-path/headless/build-metal.py) and the payload says metal=1.
#
# In RUN_DIR (default /data/local/tmp/hakios/full-metal): payload.bin (mkpayload with rd=rvblk0 ... virtio_gpu=1
# virtio_gpu_user=1 metal=1), SYSTEM (default system-metal.apfs) and esp/ with the loader. lib, modules, dri, gbm and
# 50_mesa.json as run-shot.sh has them (links to /data/local/tmp/hakios-virgl-vulkan).
#   RUN=seconds (default 900)   CAPTURE=1: display.ppm, the scanout the guest flushes first
#   CPU=model[,props] (default cortex-a710)   SMP=vCPUs (default 1; the payload's cpus= too)   PAYLOAD (default payload.bin)
#   ESP (default esp): the folder with the loader   HOSTMEM=MB (default 2048: the payload's virtio_gpu_hostmem= too)
#   ACCEL= (default tcg,tb-size=256,thread=multi)   LEAN= (default ,graphics=off,usb=off,its=off; empty disables)
# tb-size stays 256 on the headset (512 is unmeasured against its 8 GB alongside the 3 GB guest and the GPU
# hostmem; run-mon.sh's MemAvailable low-water mark is how to measure it). thread=multi is QEMU's arm-on-arm
# default, written out; SMP=4 (with cpus=4 in the payload) is the lever that uses several Kryo cores.
# There is no HVF/KVM on the Quest: the guest CPU is TCG on the host cores, the GPU work is the Adreno's own
# through the native context, so the guest's CPU is the bottleneck that is left. Keep virtio_gpu_hz= at its
# 30 default in Quest payloads: the scanout worker runs there too (v29 log: 800x600 at 30 Hz) and each tick
# is a whole-framebuffer transfer by QEMU on the headset; raising it buys visible rate with Kryo cores.
# Out: boot-TIME.log (the serial console), qemu.err, and the peak memory of QEMU and Android.
set -eu
cd "${RUN_DIR:-/data/local/tmp/hakios/full-metal}"
base=/data/local/tmp/hakios
export QEMU_MODULE_DIR="$PWD/modules" LIBGL_DRIVERS_PATH="$PWD/dri" GBM_BACKENDS_PATH="$PWD/gbm" __EGL_VENDOR_LIBRARY_FILENAMES="$PWD/50_mesa.json"
export XDG_RUNTIME_DIR="$PWD" MESA_SHADER_CACHE_DIR="$PWD/cache"
export MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink VK_ICD_FILENAMES=$base/turnip/turnip_icd.json VIRGL_LOG_LEVEL=info
mkdir -p cache
rm -f vars.fd display.ppm; truncate -s 64M vars.fd
[ "${CAPTURE:-0}" = 1 ] && export HAKIOS_EGL_CAPTURE="$PWD/display.ppm"
log=boot-$(date +%s).log
LEAN=${LEAN-,graphics=off,usb=off,its=off}
"$base/lib/ld-linux-aarch64.so.1" --library-path "$PWD/lib:$base/lib:$base/turnip/vk" "$base/qemu-system-aarch64" \
  -L "$base/share" -M "virt,gic-version=3$LEAN" -cpu "${CPU:-cortex-a710}" -smp "${SMP:-1}" -m "${MEM:-3G}" -accel "${ACCEL:-tcg,tb-size=256,thread=multi}" \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:${ESP:-esp},format=raw,if=virtio -device virtio-rng-device \
  -device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=${HOSTMEM:-2048}M -device ramfb \
  -device loader,file=${PAYLOAD:-payload.bin},addr=0xF0000000,force-raw=on -display egl-headless,rendernode=/dev/null \
  -monitor none -serial "file:$log" -no-reboot -nic none -global virtio-mmio.force-legacy=false \
  -drive "file=${SYSTEM:-system-metal.apfs},format=raw,if=none,id=sys,readonly=on" -device virtio-blk-device,drive=sys \
  2>qemu.err &
q=$!
echo "log $log pid $q"
end=$(( $(date +%s) + ${RUN:-900} ))
hwm=0; low=999999999
while kill -0 $q 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do
  sleep 5
  h=$(grep VmHWM /proc/$q/status 2>/dev/null | tr -s ' ' | cut -d' ' -f2); [ -n "$h" ] && hwm=$h
  a=$(grep MemAvailable /proc/meminfo | tr -s ' ' | cut -d' ' -f2); [ "$a" -lt "$low" ] && low=$a
  grep -q 'panic(' "$log" && break
done
kill $q 2>/dev/null || true; wait $q 2>/dev/null || true
echo "QEMU peak resident: $((hwm/1024)) MB; lowest Android MemAvailable: $((low/1024)) MB"
head -3 qemu.err
