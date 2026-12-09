#!/bin/bash
# The Metal plug-in and its API test for the visionOS guest on the Quest (Documentation/metal-a7xx.md, "Inside the guest"),
# arm64e as visionOS's own processes are, built with Xcode's visionOS SDK. No Mesa yet: the plug-in refuses every
# pipeline, and blits run.
#   out/guest-plugin/HakiosMetal.bundle   HakiosMetal (signed ad hoc with ldid: dyld refuses an unsigned bundle), Info.plist
#   out/guest-plugin/metal-api            tools/guest-metal-api.m
# With OUT=DIR, the files the guest's boot mode virtio_gpu_metal_api_test=1 copies from /gpu are also put in DIR
# (tools/qemu-root.sh's HAKIOS_QEMU_GPU_BUNDLE): HakiosMetal, HakiosMetal.plist, metal-api, and
# libobjc-trampolines.dylib from ROOTFS (default build/visionos27/firmware/rootfs), which the runtime disk lacks.
set -euo pipefail
cd "$(dirname "$0")/.."
O=out/guest-plugin
TARGET=arm64e-apple-xros2.0
mkdir -p "$O/obj" "$O/HakiosMetal.bundle"
CORE="src/pm4.cpp src/gpu.cpp src/command.cpp src/compute.cpp src/texture.cpp src/render.cpp src/link.cpp src/compiler.cpp
      src/metallib.cpp src/c_api.cpp src/fake_gpu.cpp src/iokit_transport.cpp src/virtgpu_transport.cpp"
pids=()
for f in $CORE; do
	xcrun --sdk xros clang++ -target $TARGET -O2 -std=c++17 -Iinclude -c "$f" -o "$O/obj/$(basename "$f" .cpp).o" &
	pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
# Metal on Vulkan is not built here: its functions are imported weakly and may stay undefined
undefined=(-Wl,-U,_hakios_bench_mark)
for f in open first_problem status formats variant_hook; do undefined+=("-Wl,-U,_native_bridge_metal_$f"); done
xcrun --sdk xros clang -target $TARGET -O1 -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal \
	-lobjc -Iinclude -Iplugin -o "$O/HakiosMetal.bundle/HakiosMetal" plugin/HakiosMetalCA.m plugin/ca_paths.c "$O"/obj/*.o -lc++ \
	"${undefined[@]}"
ldid -S "$O/HakiosMetal.bundle/HakiosMetal"
plutil -convert binary1 -o "$O/HakiosMetal.bundle/Info.plist" plugin/HakiosMetal.plist
xcrun --sdk xros clang -target $TARGET -O1 -framework Foundation -framework Metal -framework IOKit -lobjc \
	-o "$O/metal-api" tools/guest-metal-api.m
ldid -S "$O/metal-api"
if [ -n "${OUT:-}" ]; then
	mkdir -p "$OUT"
	cp "$O/HakiosMetal.bundle/HakiosMetal" "$O/metal-api" "$OUT/"
	cp "$O/HakiosMetal.bundle/Info.plist" "$OUT/HakiosMetal.plist"
	cp "${ROOTFS:-../../../build/visionos27/firmware/rootfs}/usr/lib/libobjc-trampolines.dylib" "$OUT/"
fi
ls -l "$O/HakiosMetal.bundle/HakiosMetal" "$O/metal-api"
