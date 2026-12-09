#!/bin/bash
# virglrenderer with a kgsl backend for the msm native context, for QEMU on a Quest 3: the guest's own msm commands
# (Turnip's virtio backend, the XNU virtio-gpu driver) run on the Adreno 740 through /dev/kgsl-3d0, with no msm DRM
# render node on the host (Documentation/roadmap.md, "Host backend"; run-native.sh runs it).
#
# virglrenderer 1.3.0 (upstream tag) with virgl-kgsl.patch:
#   - src/drm/kgsl: the msm protocol on kgsl. The guest chooses each buffer's GPU address; the backend reserves a
#     KGSL_MEMFLAGS_VBO window and binds each buffer at its address with GPUMEM_BIND_RANGES.
#   - src/drm/drm_renderer.c: probes kgsl when the file descriptor QEMU passes is not a DRM device.
#   - vtest: syncobjs emulated for contexts without DRM syncobjs; "--socket-path @name" for an abstract socket
#     (Android's shell cannot bind a socket file in /data/local/tmp).
#   - Debian 1.3.0-1's two readpixels fixes (src/vrend), so the library is the one the Quest's Debian QEMU expects.
#
# usage: tools/qemu/quest/mk-virgl.sh [--push]
#   DOCKER   the container CLI (default kiri if there is one, else docker)
#   WORK     where the checkout and the output go (default build/quest/virgl-kgsl)
# Out, in $WORK/out: libvirglrenderer.so.1 and virgl_test_server.
# --push copies the library into the Quest's run directory (/data/local/tmp/hakios-virgl-hw/lib, keeping Debian's
# as libvirglrenderer.so.1.debian the first time), and the library and the server to /data/local/tmp/hakios/virgl,
# where build/quest/virgl/server.sh runs vtest from.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
WORK=${WORK:-$TOP/build/quest/virgl-kgsl}
DOCKER=${DOCKER:-$(command -v kiri >/dev/null && echo kiri || echo docker)}
TAG=1.3.0
RUN_DIR=/data/local/tmp/hakios-virgl-hw
VTEST_DIR=/data/local/tmp/hakios/virgl
mkdir -p "$WORK/out"
if [ ! -d "$WORK/src/.git" ]; then
	git clone --depth 1 --branch "$TAG" https://gitlab.freedesktop.org/virgl/virglrenderer.git "$WORK/src"
fi
# (the patch adds files: compare with them included, as `git apply` leaves them untracked)
if [ -n "$(git -C "$WORK/src" status --porcelain)" ]; then
	git -C "$WORK/src" add -A -N
	git -C "$WORK/src" diff | cmp -s - "$HERE/virgl-kgsl.patch" || { echo "mk-virgl.sh: $WORK/src has other changes" >&2; exit 1; }
else
	git -C "$WORK/src" apply "$HERE/virgl-kgsl.patch"
fi
"$DOCKER" build -q -t mesa-sid-build "$HERE" >/dev/null
"$DOCKER" build -q -t virgl-sid-build -f "$HERE/virgl.Dockerfile" "$HERE" >/dev/null
"$DOCKER" volume create virgl-kgsl-build >/dev/null
# (meson must not fetch fallbacks: the source is read-only; the build stays in a volume, so a rebuild is quick)
"$DOCKER" run --rm -v "$WORK/src:/src:ro" -v virgl-kgsl-build:/build -v "$WORK/out:/out" virgl-sid-build sh -ec '
	[ -f /build/build.ninja ] || meson setup /build /src -Dbuildtype=debugoptimized -Ddrm-renderers=kgsl,msm \
		-Dvenus=false -Dvideo=false -Dtests=false --prefix=/usr --wrap-mode=nofallback >/dev/null
	ninja -C /build
	cp -L /build/src/libvirglrenderer.so.1 /build/vtest/virgl_test_server /out/'
echo "mk-virgl.sh: $WORK/out"
if [ "${1:-}" = --push ]; then
	adb shell "mkdir -p $RUN_DIR/lib $VTEST_DIR && cd $RUN_DIR/lib && \
		{ [ -e libvirglrenderer.so.1.debian ] || [ ! -e libvirglrenderer.so.1 ] || cp libvirglrenderer.so.1 libvirglrenderer.so.1.debian; }"
	adb push "$WORK/out/libvirglrenderer.so.1" "$RUN_DIR/lib/" >/dev/null
	adb push "$WORK/out/libvirglrenderer.so.1" "$WORK/out/virgl_test_server" "$VTEST_DIR/" >/dev/null
	adb shell chmod 755 "$VTEST_DIR/virgl_test_server"
	echo "mk-virgl.sh: pushed to $RUN_DIR/lib and $VTEST_DIR"
fi
