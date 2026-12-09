#!/bin/bash
# Build the live XNU Turnip ICD, Khronos loader and two Vulkan probes.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
work=${WORK:-$repo/build/quest/turnip-darwin}
mesa_src=${MESA_SRC:-$repo/build/quest/turnip/src}
version=v1.4.335
sdk=$(xcrun --sdk xros --show-sdk-path)
llvm=${LLVM:-/opt/homebrew/opt/llvm/bin}
jobs=${JOBS:-8}
mkdir -p "$work"
work=$(cd "$work" && pwd)
mkdir -p "$work/bin" "$work/bundle/lib"

# Archive the pinned upstream tag so existing local Turnip patches are preserved.
if [ ! -d "$work/mesa" ]; then
  mkdir "$work/mesa"
  git -C "$mesa_src" archive mesa-26.2.8 | tar -xf - -C "$work/mesa"
  git -C "$work/mesa" init -q
fi
if git -C "$work/mesa" apply --check "$here/mesa.patch"; then
  git -C "$work/mesa" apply "$here/mesa.patch"
elif ! git -C "$work/mesa" apply --reverse --check "$here/mesa.patch"; then
  echo 'Mesa source does not match mesa-26.2.8 or the Darwin patch' >&2
  exit 1
fi
mkdir -p "$work/mesa/src/hakios-virtgpu"
cp "$repo/include/board/virtio_gpu_user.h" "$work/mesa/src/hakios-virtgpu/"
cp "$here/vdrm_hakios.c" "$work/mesa/src/virtio/vdrm/"
cp "$here/vk_sync_hakios.c" "$work/mesa/src/freedreno/vulkan/"
cp "$here/tu_wsi_hakios.cc" "$work/mesa/src/freedreno/vulkan/"

if [ ! -x "$work/venv/bin/meson" ]; then
  python3 -m venv "$work/venv"
  "$work/venv/bin/pip" install meson mako pyyaml packaging
fi
export PATH="$work/bin:$work/venv/bin:/opt/homebrew/opt/bison/bin:$PATH"

# Mesa needs a build-machine glslang. Reuse the Quest build image if installed.
if ! command -v glslangValidator >/dev/null || [ "$(command -v glslangValidator)" = "$work/bin/glslangValidator" ]; then
  if ! docker image inspect mesa-sid-build >/dev/null 2>&1; then
    if command -v kiri >/dev/null; then
      kiri build -t mesa-sid-build "$here/.."
    else
      docker build -t mesa-sid-build "$here/.."
    fi
  fi
  HAKIOS_GLSLANG_CONTAINER=$(docker run --rm -d -v "$work:$work" mesa-sid-build sleep infinity)
  export HAKIOS_GLSLANG_CONTAINER
  trap 'docker stop "$HAKIOS_GLSLANG_CONTAINER" >/dev/null' EXIT
  cat > "$work/bin/glslangValidator" <<'WRAPPER'
#!/bin/sh
exec docker exec -w "$PWD" "$HAKIOS_GLSLANG_CONTAINER" glslangValidator "$@"
WRAPPER
  chmod +x "$work/bin/glslangValidator"
fi

cat > "$work/cross.ini" <<INI
[binaries]
c = ['xcrun', '--sdk', 'xros', 'clang']
cpp = ['xcrun', '--sdk', 'xros', 'clang++']
objc = ['xcrun', '--sdk', 'xros', 'clang']
ar = '$llvm/llvm-ar'
ranlib = '$llvm/llvm-ranlib'
pkg-config = 'false'

[built-in options]
c_args = ['-target', 'arm64-apple-xros1.0', '-isysroot', '$sdk']
cpp_args = ['-target', 'arm64-apple-xros1.0', '-isysroot', '$sdk']
objc_args = ['-target', 'arm64-apple-xros1.0', '-isysroot', '$sdk']
c_link_args = ['-target', 'arm64-apple-xros1.0', '-isysroot', '$sdk']
cpp_link_args = ['-target', 'arm64-apple-xros1.0', '-isysroot', '$sdk']

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
if [ ! -f "$work/build-visionos/build.ninja" ]; then
  meson setup "$work/build-visionos" "$work/mesa" --cross-file "$work/cross.ini" --wrap-mode=nofallback \
    --buildtype=release -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers=freedreno \
    -Dfreedreno-kmds=virtio -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
    -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled -Dvideo-codecs= -Dtools=
fi
ninja -C "$work/build-visionos" -j "$jobs" src/freedreno/vulkan/libvulkan_freedreno.dylib
cp "$work/build-visionos/src/freedreno/vulkan/libvulkan_freedreno.dylib" "$work/bundle/lib/"

for project in Vulkan-Headers Vulkan-Loader; do
  if [ ! -d "$work/$project/.git" ]; then
    git clone --depth 1 --branch "$version" "https://github.com/KhronosGroup/$project.git" "$work/$project"
  fi
done
cmake -S "$work/Vulkan-Headers" -B "$work/headers-build" \
  -DCMAKE_INSTALL_PREFIX="$work/headers" -DVULKAN_HEADERS_ENABLE_TESTS=OFF
cmake --install "$work/headers-build"
cmake -G Ninja -S "$work/Vulkan-Loader" -B "$work/loader-visionos" \
  -DCMAKE_SYSTEM_NAME=visionOS -DCMAKE_OSX_SYSROOT="$sdk" -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=1.0 -DCMAKE_PREFIX_PATH="$work/headers" \
  -DBUILD_TESTS=OFF -DUSE_GAS=OFF -DPython3_EXECUTABLE="$work/venv/bin/python"
cmake --build "$work/loader-visionos" -j "$jobs"
cp -L "$work/loader-visionos/loader/libvulkan.1.dylib" "$work/bundle/lib/libvulkan.1.dylib"

for name in vkfill vkdisplay vk-triangle; do
  source="$here/$name.c"
  if [ "$name" = vk-triangle ]; then source="$here/../triangle/triangle.c"; fi
  xcrun --sdk xros clang -target arm64-apple-xros1.0 -O2 -Wall -Wextra -Werror \
    -I"$work/headers/include" "$source" "$work/bundle/lib/libvulkan.1.dylib" \
    -Wl,-rpath,/hakios/lib -o "$work/bundle/$name"
done
for shader in triangle.vert triangle.frag; do
  glslc "$here/../triangle/$shader" -o "$work/bundle/$shader.spv"
done
printf '%s\n' '{"file_format_version":"1.0.0","ICD":{"library_path":"/hakios/lib/libvulkan_freedreno.dylib","api_version":"1.4.335"}}' \
  > "$work/bundle/icd.json"
codesign -f -s - "$work/bundle/lib/libvulkan.1.dylib" "$work/bundle/lib/libvulkan_freedreno.dylib" \
  "$work/bundle/vkfill" "$work/bundle/vkdisplay" "$work/bundle/vk-triangle"
if [ "${BUILD_VKCUBE:-0}" = 1 ]; then
  if [ ! -d "$work/Vulkan-Tools/.git" ]; then
    git clone --depth 1 --branch "$version" https://github.com/KhronosGroup/Vulkan-Tools.git "$work/Vulkan-Tools"
  fi
  # Enable the upstream command-line entry point on the guest's Mach-O target.
  sed '/^#elif defined(__linux__) || defined(__FreeBSD__)/s/$/ || defined(__APPLE__)/' \
    "$work/Vulkan-Tools/cube/cube.c" > "$work/vkcube-display.c"
  xcrun --sdk xros clang -target arm64-apple-xros1.0 -O2 -DVK_USE_PLATFORM_DISPLAY_KHR \
    -I"$work/headers/include" -I"$work/Vulkan-Tools/cube" "$work/vkcube-display.c" \
    -Wl,-needed_library,"$work/bundle/lib/libvulkan.1.dylib" -Wl,-rpath,/hakios/lib \
    -o "$work/bundle/vkcube"
  codesign -f -s - "$work/bundle/vkcube"
fi
printf 'Guest Vulkan bundle: %s\n' "$work/bundle"
