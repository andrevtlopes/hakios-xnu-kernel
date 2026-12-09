#!/bin/bash
# Turnip (Mesa's Vulkan driver for Adreno) with its kgsl backend, for QEMU on a Quest 3: the host's GL is then Zink on
# Turnip, and the guest's VirGL work runs on the Adreno 740 (Documentation/qemu.md, "Checking the VirGL command path").
#
# Mesa 26.2.8 with turnip-kgsl.patch: the Quest's kgsl answers the legacy GPUMEM_ALLOC_ID, GPUMEM_GET_INFO and
# GPUMEM_FREE_ID with EACCES (GPUOBJ_ALLOC, _INFO and _FREE work), and TU_KGSL_LOG=1 logs each submission and its
# retirement. Built in Debian sid for arm64 (Dockerfile), the release the Quest's QEMU and its Mesa come from.
#
# usage: tools/qemu/quest/mk-turnip.sh [--push]
#   DOCKER   the container CLI (default kiri if there is one, else docker)
#   WORK     where the Mesa checkout and the output go (default build/quest/turnip)
# Out, in $WORK/out: libvulkan_freedreno.so, turnip_icd.json, and lib/ + bin/vulkaninfo to try it alone.
# --push copies them to the Quest's /data/local/tmp/hakios/turnip (vk/: what QEMU's library path needs).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
WORK=${WORK:-$TOP/build/quest/turnip}
DOCKER=${DOCKER:-$(command -v kiri >/dev/null && echo kiri || echo docker)}
TAG=mesa-26.2.8
QUEST=/data/local/tmp/hakios/turnip
mkdir -p "$WORK/out/lib" "$WORK/out/bin"
if [ ! -d "$WORK/src/.git" ]; then
	git clone --depth 1 --branch "$TAG" https://gitlab.freedesktop.org/mesa/mesa.git "$WORK/src"
fi
if ! git -C "$WORK/src" diff --quiet; then
	git -C "$WORK/src" diff | cmp -s - "$HERE/turnip-kgsl.patch" || { echo "mk-turnip.sh: $WORK/src has other changes" >&2; exit 1; }
else
	git -C "$WORK/src" apply "$HERE/turnip-kgsl.patch"
fi
"$DOCKER" build -q -t mesa-sid-build "$HERE" >/dev/null
"$DOCKER" volume create turnip-build >/dev/null
# (meson must not fetch fallbacks: the source is read-only; the build stays in a volume, so a rebuild is quick)
"$DOCKER" run --rm -v "$WORK/src:/src:ro" -v turnip-build:/build -v "$WORK/out:/out" mesa-sid-build sh -ec '
	[ -f /build/build.ninja ] || meson setup /build /src -Dbuildtype=release -Dplatforms= -Dgallium-drivers= \
		-Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
		-Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dvulkan-layers= -Dtools= --prefix=/usr \
		--wrap-mode=nofallback >/dev/null
	ninja -C /build src/freedreno/vulkan/libvulkan_freedreno.so
	cp /build/src/freedreno/vulkan/libvulkan_freedreno.so /out/
	cd /usr/lib/aarch64-linux-gnu
	cp -L libvulkan.so.1 libz.so.1 libexpat.so.1 libstdc++.so.6 libm.so.6 libgcc_s.so.1 libc.so.6 libxcb.so.1 \
		libX11.so.6 libwayland-client.so.0 libXau.so.6 libXdmcp.so.6 libffi.so.8 ld-linux-aarch64.so.1 /out/lib/
	cp /usr/bin/vulkaninfo /out/bin/'
printf '{"file_format_version":"1.0.1","ICD":{"library_path":"%s/libvulkan_freedreno.so","api_version":"1.4.335"}}\n' \
	"$QUEST" > "$WORK/out/turnip_icd.json"
echo "mk-turnip.sh: $WORK/out"
if [ "${1:-}" = --push ]; then
	adb shell mkdir -p "$QUEST/vk"
	adb push "$WORK/out/." "$QUEST/" >/dev/null
	# QEMU keeps its own glibc (ld.so and libc must be one build): it gets only these
	adb shell "cd $QUEST && chmod 755 bin/vulkaninfo lib/ld-linux-aarch64.so.1 && \
		cp lib/libvulkan.so.1 lib/libexpat.so.1 lib/libstdc++.so.6 lib/libgcc_s.so.1 vk/"
	adb shell "cd $QUEST && XDG_RUNTIME_DIR=\$PWD VK_ICD_FILENAMES=\$PWD/turnip_icd.json \
		./lib/ld-linux-aarch64.so.1 --library-path \$PWD/lib ./bin/vulkaninfo --summary 2>/dev/null | grep deviceName"
fi
