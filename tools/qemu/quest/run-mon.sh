#!/system/bin/sh
# The full visionOS boot (Apple's launchd, the system volume on virtio-blk) on the Quest, with the GPU: QEMU's
# virtio-gpu over the msm native context (virgl-kgsl.patch), so the window server gets the Metal plug-in when the
# system volume has it (build/visionos27/original-path/headless/build-metal.py) and the payload says metal=1.
#
# This is the launcher the visionOS boots actually run (v23 through v30 and counting, as
# /data/local/tmp/hakios/full-metal/run-mon.sh on the headset; copied into the repository 2026-12-12 so that
# changes reach it). It differs from run-full.sh only in the QMP monitor socket (tcp:127.0.0.1:45555, for
# tools/qemu/touch.py) and in the LEAN/ACCEL/RNG lines below.
#
# In RUN_DIR (default /data/local/tmp/hakios/full-metal): payload.bin (mkpayload with rd=rvblk0 ... virtio_gpu=1
# virtio_gpu_user=1 metal=1), SYSTEM (default system-metal.apfs) and esp/ with the loader. lib, modules, dri, gbm and
# 50_mesa.json as run-shot.sh has them (links to /data/local/tmp/hakios-virgl-vulkan).
#   RUN=seconds (default 900)   CAPTURE=1: display.ppm, the scanout the guest flushes first
#   CPU=model[,props] (default cortex-a710,pauth-impdef=on)   SMP=vCPUs (default 1; the payload's cpus= too)   PAYLOAD (default payload.bin)
#   ESP (default esp): the folder with the loader   HOSTMEM=MB (default 2048: the payload's virtio_gpu_hostmem= too)
#   ACCEL= (default tcg,tb-size=256,thread=multi)   LEAN= (default ,graphics=off,usb=off,its=off; empty disables)
#   MEM=guest RAM (default 3G): the loader's window and the kernel's sane_size/scale follow it (at 3G the
#   window above the payload at 0xF0000000 is the smaller block: sane_size ~1.1 GB, scale 0; a window of
#   >= 3 GB gives scale 2). Raising it spends the headset's MemAvailable (run-mon prints the low-water mark);
#   measure before adopting. See Documentation/qemu.md, "Booting faster".
# tb-size stays 256 on the headset (512 is unmeasured against its 8 GB alongside the guest and the GPU
# hostmem). thread=multi is QEMU's arm-on-arm default, written out; SMP is the lever that uses several
# Kryo cores. Keep virtio_gpu_hz= at its 30 default in the payload: the scanout worker runs in these boots
# too (v29 log: 800x600 at 30 Hz) and each tick is a whole-framebuffer transfer by QEMU on the headset.
# pauth-impdef=on: the guest's PAC (arm64e: every return, every signed pointer) is computed with QEMU's
# cheap implementation-defined hash instead of QARMA5, emulated in software since the Quest's A78C has no
# FEAT_PAuth. 2026-12-14, v41: the same boot point (log line 1500) at 386 s against 559 s with QARMA5. The
# guest only needs signing and authentication to agree with each other, which any algorithm does.
# Before a boot, `am kill-all` on the headset: with Android's apps resident QEMU had 2.4 GB in swap, none
# after. A tb-size of 768 stopped the 256 MB code cache's flushes (8 in ~11 min) but showed no clear gain.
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
  -L "$base/share" -M "virt,gic-version=3$LEAN" -cpu "${CPU:-cortex-a710,pauth-impdef=on}" -smp "${SMP:-1}" -m "${MEM:-3G}" -accel "${ACCEL:-tcg,tb-size=256,thread=multi}" \
  -drive "if=pflash,format=raw,readonly=on,file=$base/edk2-aarch64-code.fd" -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:${ESP:-esp},format=raw,if=virtio -device virtio-rng-device \
  -device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=${HOSTMEM:-2048}M -device ramfb \
  -device loader,file=${PAYLOAD:-payload.bin},addr=0xF0000000,force-raw=on -display egl-headless,rendernode=/dev/null \
  -monitor tcp:127.0.0.1:45555,server,nowait -serial "file:$log" -no-reboot -nic none -global virtio-mmio.force-legacy=false \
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
