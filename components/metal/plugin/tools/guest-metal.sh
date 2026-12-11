#!/bin/bash
# The Metal plug-in and its API test for the visionOS guest on the Quest (Documentation/metal-a7xx.md, "Inside the guest"),
# arm64e as visionOS's own processes are, built with Xcode's visionOS SDK.
#   out/guest-plugin/HakiosMetal.bundle   HakiosMetal (signed ad hoc with ldid: dyld refuses an unsigned bundle), Info.plist
#   out/guest-plugin/metal-api            tools/guest-metal-api.m
#   out/guest-plugin/metal-api.metallib   tools/guest-metal-api.metal, by Xcode's Metal compiler
# MESA_ROOT=DIR puts the shader compiler in the plug-in: Mesa as `MESA_TARGET=xros tools/mk-mesa.sh` builds it in
# DIR (\$XNUDEPS/build/mesa). Without it the plug-in refuses every pipeline, and only blits run.
# With OUT=DIR, the files the guest's boot mode virtio_gpu_metal_api_test=1 copies from /gpu are also put in DIR
# (tools/qemu-root.sh's HAKIOS_QEMU_GPU_BUNDLE): HakiosMetal, HakiosMetal.plist, metal-api, and
# libobjc-trampolines.dylib from ROOTFS (default build/visionos27/firmware/rootfs), which the runtime disk lacks.
set -euo pipefail
cd "$(dirname "$0")/.."
O=out/guest-plugin
TARGET=arm64e-apple-xros2.0
mkdir -p "$O/obj" "$O/HakiosMetal.bundle"
MESA_FLAGS=() MESA_LIBS=()
if [ -n "${MESA_ROOT:-}" ]; then
	print() {
		make -s -f /dev/stdin IOS_MESA_SRC="$MESA_ROOT/mesa-25.0.7" IOS_MESA_BUILD="$MESA_ROOT/build-xros-arm64e" print <<MK
include tools/compiler.mk
print:
	@echo \$($1)
MK
	}
	read -ra MESA_FLAGS <<< "-DHAKIOS_METAL_MESA $(print HAKIOS_METAL_IOS_MESA_CXXFLAGS)"
	read -ra MESA_LIBS <<< "$(print HAKIOS_METAL_IOS_MESA_LIBS)"
	# the compiled-stage cache's key (src/compiler.cpp: kCacheBuild), as the Makefile's iOS build makes it: what the
	# compiler is made of -- its source, the driver's headers, the Mesa archives linked in -- and not when it was built.
	# Without it the key was __DATE__ __TIME__, so every rebuild of the plug-in started a new generation and a seed of
	# compiled stages in the image (build-metal.py) was dead on the next build, whatever had changed
	archives=()
	for a in "${MESA_LIBS[@]}"; do case $a in *.a) [ -f "$a" ] && archives+=("$a") ;; esac; done
	cache_build=$(cat src/compiler.cpp include/hakios-metal/*.hpp ${archives[@]+"${archives[@]}"} | shasum -a 256 | cut -c1-24)
	MESA_FLAGS+=("-DHAKIOS_METAL_CACHE_BUILD=\"$cache_build\"")
	echo "guest-metal.sh: the stage cache's key is $cache_build (${#archives[@]} Mesa archives in it)" >&2
fi
CORE="src/pm4.cpp src/gpu.cpp src/command.cpp src/compute.cpp src/texture.cpp src/render.cpp src/link.cpp src/compiler.cpp
      src/metallib.cpp src/c_api.cpp src/fake_gpu.cpp src/iokit_transport.cpp src/virtgpu_transport.cpp src/null_transport.cpp"
pids=()
for f in $CORE; do
	xcrun --sdk xros clang++ -target $TARGET -O2 -std=c++17 -Iinclude ${MESA_FLAGS[@]+"${MESA_FLAGS[@]}"} -c "$f" -o "$O/obj/$(basename "$f" .cpp).o" &
	pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
# Metal on Vulkan is not built here: its functions are imported weakly and may stay undefined
undefined=(-Wl,-U,_hakios_bench_mark)
for f in open first_problem status formats variant_hook; do undefined+=("-Wl,-U,_native_bridge_metal_$f"); done
xcrun --sdk xros clang -target $TARGET -O1 -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal \
	-lobjc -Iinclude -Iplugin -o "$O/HakiosMetal.bundle/HakiosMetal" plugin/HakiosMetalCA.m plugin/ca_paths.c "$O"/obj/*.o \
	${MESA_LIBS[@]+"${MESA_LIBS[@]}"} -lc++ "${undefined[@]}"
ldid -S "$O/HakiosMetal.bundle/HakiosMetal"
plutil -convert binary1 -o "$O/HakiosMetal.bundle/Info.plist" plugin/HakiosMetal.plist
xcrun --sdk xros clang -target $TARGET -O1 -framework Foundation -framework Metal -framework IOKit -framework IOSurface -lobjc \
	-o "$O/metal-api" tools/guest-metal-api.m
ldid -S "$O/metal-api"
xcrun -sdk xros metal -c tools/guest-metal-api.metal -o "$O/metal-api.air"
xcrun -sdk xros metallib "$O/metal-api.air" -o "$O/metal-api.metallib"
if [ -n "${OUT:-}" ]; then
	mkdir -p "$OUT"
	cp "$O/HakiosMetal.bundle/HakiosMetal" "$O/metal-api" "$O/metal-api.metallib" "$OUT/"
	cp "$O/HakiosMetal.bundle/Info.plist" "$OUT/HakiosMetal.plist"
	cp "${ROOTFS:-../../../build/visionos27/firmware/rootfs}/usr/lib/libobjc-trampolines.dylib" "$OUT/"
fi
ls -l "$O/HakiosMetal.bundle/HakiosMetal" "$O/metal-api"
