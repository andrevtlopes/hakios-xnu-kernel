# The kernel in QEMU

QEMU's `virt` machine runs the kernel of this repository on any Linux computer, booted the way a phone
boots it: a real UEFI starts the loader, the loader takes the kernel from a payload, gives it the
emulator's board (`arch/arm64/boot/dts/qemu-virt`) and jumps to it. Nothing of Apple's is needed beyond the kernel's
own sources: the kernel can be linked by LLVM's tools ([building.md](building.md)), and the root it runs
is made of this repository's programs.

## Running it

```sh
sudo apt-get install qemu-system-arm qemu-efi-aarch64 clang-20 lld-20 llvm-20
make kernel-check                                   # the kernel, linked by LLVM's tools
tools/qemu-root.sh root.img                         # a root: /sbin/launchd and /dev, nothing of Apple's
tools/qemu-kernel.sh --ramdisk root.img --boot-args rd=md0 --until 'a shell on the console' \
    --type 'help\nps\n' --screen screen.png ../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837
make qemu                                           # all of that, checked (workbench/qemu_boot_test.sh)
tools/qemu-kernel.sh --interactive --cpus 2 --ramdisk root.img --boot-args rd=md0 KERNEL   # its shell, by hand
```

`--interactive` makes this terminal the machine's console, to type on (Ctrl-C ends it); `--window` shows
its screen in a window of QEMU's, whose keyboard and pointer are the machine's keyboard and tablet.

`tools/qemu-kernel.sh` keeps what the serial port says (`--log`), stops at a text (`--until`), types on
the console (`--type`, a line once the shell's prompt is back), takes the screen as a PNG (`--screen`),
attaches a disk image to the virtio block device (`--disk`), writes what the virtio sound device plays to
a WAV file (`--audio`), forwards a TCP port of the machine to this one (`--forward H:G`), opens QEMU's QMP
on a socket (`--qmp`, for `tools/qemu/touch.py` to touch the screen and press the buttons), and runs a
command here while it types (`--then`). `--identity DeviceTree.bin` gives the payload which iPhone Darwin is told it
is, as `./bench` does on a phone (`BENCH_IDENTITY`), for a loader built without one; `--image FILE` boots an image of
`tools/image.py` as it is. Its head lists every option.

## Checking the VirGL command path

Boot with `virtio_gpu=1 virtio_gpu_test=1` and a modern virtio-mmio
`virtio-gpu-gl-device`. The test creates a VirGL context, clears a 1×1 RGBA8
texture to magenta, waits for a fenced transfer back to guest memory, and
compares the pixel. Look for `VirGL readback passed` and `0xffff00ff` in
the serial log. The ordinary 2D scanout starts after the test.

On a Quest 3 the test passes with both of the host's GL drivers, run by the Debian QEMU 11.1.4 for arm64:

- **Software** (llvmpipe): `LIBGL_ALWAYS_SOFTWARE=1`, with `-global virtio-mmio.force-legacy=false
  -device virtio-gpu-gl-device -device ramfb -display egl-headless,rendernode=/dev/null`.
- **The Adreno 740**: the same QEMU, with Zink on Turnip talking to `/dev/kgsl-3d0`
  (`MESA_LOADER_DRIVER_OVERRIDE=zink`, the Turnip ICD in `VK_ICD_FILENAMES`), from an ordinary adb shell.
  `tools/qemu/quest/` builds Turnip and runs it. With `TU_KGSL_LOG=1` Turnip logs each submission to the GPU and
  the moment kgsl retires it; the test's run is about 266 of them on one kgsl context, all retired. Without Turnip
  QEMU stops at `gbm_create_device`, so a pass is not llvmpipe's.

### The native-context path, on a Quest 3

Boot with `virtio_gpu=1 virtio_gpu_test=1 virtio_gpu_native_test=1` and the device as
`-device virtio-gpu-gl-device,drm_native_context=on,blob=on,hostmem=512M`. After the VirGL test the driver
fetches the DRM capset, creates a native (msm) context, creates the protocol's shared-memory blob (blob 0,
`HOST3D`), maps it with `RESOURCE_MAP_BLOB`, and round-trips one msm `GET_PARAM` (chip ID) over `SUBMIT_3D`.
Look for `native context GET_PARAM passed (chip_id 0x43050b00, expected 0x43050b00, ret 0)` in the serial log.
It then goes one step further, to real GPU work: a submitqueue, one GEM buffer object bound in the capset's
window, and a CP command buffer (`CP_REG_WRITE` of a magic word to a scratch register, `CP_REG_TO_MEM` into
the buffer) submitted with `GEM_SUBMIT` and waited on with `WAIT_FENCE`. Look for
`native context GEM submit passed (magic 0x48414b49, expected 0x48414b49, async_error 0)`.
`tools/qemu/quest/run-native.sh` runs exactly this on a Quest 3, with the host's DRM context served by
virglrenderer's kgsl backend (`build/quest/virgl/`, not in this repository) instead of a DRM render node:
the guest's own msm commands run on the Adreno 740 directly, with no VirGL translation.

The test fills a gradient source on the CPU and copies it into a separate frame buffer on the
Adreno. After the fence, it checks every word of both buffers against the expected gradient,
sets the blob on scanout 0 with `SET_SCANOUT_BLOB`, and sends `RESOURCE_FLUSH`. Mode
`virtio_gpu_native_test=1` uses 320×240. Set it to `2` in the payload cmdline for 640×480, or
`3` to submit two 640×480 frames to the same scanout buffer. Mode 3 makes a second copy with
inverted RGB values, waits for its own fence, and flushes the original scanout resource again.
The larger mode copies 1,228,800 bytes in one submission with five `CP_MEMCPY` packets. The
earlier 640×480 attempt had overlapping guest hostmem mappings for the source and destination.
With separate 2 MiB slots, the copy passes beyond the earlier 1 MiB failure point.

`tools/qemu/quest/run-shot.sh` exits successfully when the guest reports `native context scanout passed`.
Check `quest.trace` for both `set_scanout_blob` on scanout 0 and `res_flush` for resource `0x6`.
After pulling `quest.serial` with adb, verify the `FRAMEPIX` lines and reconstruct the image with:

```sh
python3 tools/qemu/quest/framepix.py quest.serial frame.ppm
```

This image comes from the GPU destination buffer mapped into the guest. QEMU's `screendump`
looks for a software console surface and returns `no surface` for this DMA-BUF scanout. The
trace and guest response establish that QEMU accepted the blob and flush requests.

To capture from QEMU itself, apply `tools/qemu/quest/qemu-egl-dmabuf-capture.patch` to the same
QEMU 11.1.4 tree. The patched `ui-egl-headless.so` reads the EGL framebuffer on the first full
DMA-BUF flush on console 0, and can capture the next flush into a second file. Build it against
the deployed QEMU configuration. For the Debian
binary used here, keep the module stamp below and enable both GTK and SDL when configuring the
build. Those options determine the numeric display type registered by the module, even though
the Quest uses the headless display. In the builder, install `libgtk-3-dev` and `libsdl2-dev`,
configure with `-Dgtk=enabled -Dsdl=enabled`, and run `ninja ui-egl-headless.so`.

Put the rebuilt module in `modules/` in a separate Quest run directory. Run `run-shot.sh` with
`CAPTURE=1` and `RUN_DIR` set to that directory, then pull `display.ppm` and `quest.serial`.
`cmp display.ppm frame.ppm` compares the QEMU readback with the independently decoded guest frame.
For mode 3, use `CAPTURE=2` and pull `display-2.ppm` as well. Extract the second guest frame with
`python3 tools/qemu/quest/framepix.py --frame 2 quest.serial frame-2.ppm` and compare it to
`display-2.ppm`. The trace should show one `set_scanout_blob` and two `res_flush` entries for
resource `0x6`.

#### Turnip triangle probe

`tools/qemu/quest/triangle/` is an offscreen Vulkan graphics probe for the Quest's Turnip vtest
ICD. Compile the two GLSL files with `glslc`, and build `triangle.c` for AArch64 Linux with the
Vulkan headers and loader (`-lvulkan`). Run `vk-triangle triangle.vert.spv triangle.frag.spv
triangle.ppm` with the existing vtest `client.sh` and `server.sh`. The probe clears to black, draws
a magenta triangle, waits for the fence, and validates the image readback. The Quest run through
the msm native vtest context produced 21,600 magenta pixels.

For a guest submission of the same draw, boot with `virtio_gpu_native_test=4` and run with
`CAPTURE=1`. XNU allocates the eight buffers from the checked-in Turnip trace, binds them at
their recorded GPU addresses, restores the command and shader data, and submits the original
Turnip command stream. The stream draws into a tiled image and copies it into a linear RGBA
buffer. After the fence, XNU verifies the triangle and places that linear buffer on scanout 0
as `R8G8B8X8_UNORM`. Pull `display.ppm` and compare it with `frame.ppm` decoded from serial and
with `triangle.ppm` from the vtest run. All three matched byte for byte on the Quest 3.

To regenerate the guest fixture from the saved full RD trace:

```sh
python3 tools/qemu/quest/triangle/mk-replay.py \
  tools/qemu/quest/triangle/triangle-740.rd.gz drivers/board/virtio_gpu_triangle.h \
  --output-iova 0x4010072000
```

To capture a fresh trace, apply `triangle/turnip-trace-va.patch` to the vtest Turnip build and
set `FD_RD_DUMP=full`, `FD_RD_DUMP_PATH` to a writable directory, `MESA_SHADER_CACHE_DISABLE=1`,
and `TU_VTEST_TRACE_VA=0x4010000000`. This places Turnip's buffers within both the vtest and
QEMU native context address windows. Confirm the new trace's readback buffer address before
regenerating the fixture. The guest accepts this fixture only for the matching Adreno chip and
when its recorded addresses fit in the capset window.

Mode 4 is a boot diagnostic that replays one Turnip submission. The live Turnip test below
builds new submissions inside the guest.

#### XNU user space native context

Boot with `virtio_gpu=1 virtio_gpu_user=1` to expose `/dev/hakios-virtgpu` to root. The driver
reserves an msm context before the console starts rendering, so closing and reopening the device
does not require a new KGSL address window. This mode takes precedence over the boot replay
when both are requested. The ioctl ABI is in `include/board/virtio_gpu_user.h`.

The device reports the msm capset and allocates host blobs at client-selected GPU addresses.
`MAP` returns a shared mapping in the caller's task. The device releases the mapping when the
buffer or file closes. `COMMAND` submits individual native commands and returns their response
and error count. There is one open client, one submit queue, and one outstanding GPU fence.
Wait for the fence before replacing or releasing its buffers. `PRESENT` puts a completed linear
buffer on scanout 0 and flushes it. `UNPRESENT` restores the console scanout before the active
buffer is freed. It returns `EBUSY` if a fence is pending or another buffer owns scanout.
Closing the device also restores the console scanout.

Build the small QEMU root with `tools/qemu-root.sh` and also pass `virtio_gpu_user_test=1` to
run `gpufill` and `gputriangle` as separate processes during boot. On the Quest, run `run-shot.sh`
with `USER_TEST=1 CAPTURE=2`. `gpufill` writes new GPU fill and copy commands from user space,
checks four different patterns, and presents a solid frame. The second process opens the same
device and submits the saved Turnip triangle through the user space ABI. The Quest outputs
matched the expected fill and the earlier Turnip reference image.

#### Live Turnip in the XNU guest

The [Quest Vulkan roadmap](quest-vulkan-plan.md) tracks the verified hardware baseline and the remaining work toward standard application presentation.

The visionOS build of Turnip uses a Mesa `vdrm` backend for `/dev/hakios-virtgpu`. The
backend waits for the native GPU fence before completing a Vulkan queue submission and
signaling its in-process synchronization objects. The guest maps the virtio GPU blob slots
as normal non-cacheable memory so Turnip can use ordinary loads and stores for shader uploads
and readback. The presentation probe calls a private ICD hook with its linear readback BO.
The transport supports one client and one submit queue. `VK_KHR_display` exposes scanout 0
as a fixed-size surface. The `VK_KHR_swapchain` backend copies images to linear buffers on
the GPU before presenting them. It paces FIFO presentations in software because QEMU's
headless scanout does not expose vblank events.

Build with the visionOS SDK, a Mesa 26.2.8 checkout (the checkout from `mk-turnip.sh` works),
Homebrew LLVM, CMake, Ninja, `glslc`, and Docker. The bundle builder reuses `mesa-sid-build`
for build-machine shader generation and uses `kiri build` if it needs to build that image and
Kiri is installed. Set `MESA_SRC` to use a different Mesa checkout.
The root builder needs GNU `realpath` and `XNU_CLANG_DIR` pointing at a directory containing
both `clang` and `ld64.lld`.

```sh
tools/qemu/quest/turnip-darwin/build.sh
HAKIOS_QEMU_GPU_BUNDLE="$PWD/build/quest/turnip-darwin/bundle" \
  tools/qemu-root.sh build/quest/turnip-darwin/root.img
```

Build the payload with the updated kernel and this root image. Use `rd=md0 virtio_blk=1
virtio_gpu=1 virtio_gpu_user=1 virtio_gpu_vulkan_test=1` in its command line. Stage it in a Quest
run directory with the native-context and EGL capture modules. Run `run-shot.sh` with
`VULKAN_TEST=1 CAPTURE=2` and `RUNTIME_DISK` pointing at a compatible visionOS APFS disk on the
Quest. The disk needs `/dev` and `/hakios` directories for the devfs and ramfs mounts. QEMU
attaches the disk read-only. The guest copies the bundle to ramfs for execution.

The acceptance run requires two `vkfill: OK` messages from separate guest processes and then
`Vulkan guest: passed`. The triangle process submits three draws with black, green, and blue
backgrounds. It checks each readback before presenting, alternates between two buffers, and
returns to the console before freeing the buffers. It then allocates a replacement to exercise
resource reuse while the same device is open.

```sh
python3 tools/qemu/quest/triangle/check-captures.py triangle.ppm display.ppm display-2.ppm \
  --alternating-trace quest.trace
```

On the Quest 3, both fill processes passed all four rounds and exited cleanly. The first two
320×240 QEMU captures matched the reference comparison byte for byte. The third frame passed
the guest readback check. QEMU recorded three full flushes following the buffer assignments
`0x25`, `0x26`, `0x25`, then a console restore. Both resources were released and the next
allocation reused the first resource ID. Pass `--present` as the last argument to
`vk-triangle` to exercise repeated flushes of a single scanout buffer.

Use `virtio_gpu_vulkan_test=2` in the payload command line to run the standard Vulkan
swapchain probe twice in fresh processes. Keep `VULKAN_TEST=1 CAPTURE=2` in the runner.
`vkdisplay` creates a replacement swapchain while the old image is visible, presents
the replacement, and reports the time from queue submit through present in the serial
log. On the Quest's 800×600 mode, the QEMU captures for the first two frames are solid
red and green.

For a browser preview, build the updated EGL capture module, stage it in the run
directory, and set `PREVIEW=1` in `run-shot.sh`. Use
`virtio_gpu_vulkan_test=3` to run the longer animation. From the computer connected
to the Quest over USB, run the loopback server with the path used by `RUN_DIR`.

```sh
python3 tools/qemu/quest/preview.py \
  --frame /data/local/tmp/hakios-virgl-preview/preview.ppm
```

Open `http://127.0.0.1:8795/` in the Quest browser while the animation runs. The
server uses ADB reverse and removes its port mapping on Ctrl-C. This preview shows
the most recent frame from QEMU and samples the display at roughly four frames per second.

For the independent application test, build the bundle with `BUILD_VKCUBE=1` and use
`virtio_gpu_vulkan_test=4`. This builds Khronos Vulkan-Tools at tag `v1.4.335` with its
command-line entry point enabled for the guest. The launcher runs
`vkcube --wsi display --c 90 --suppress_popups`. The Quest run completed all 90
800×600 presents and restored the console.

### On-device browser preview

The Quest can serve QEMU's preview from Android loopback without an ADB reverse
mapping or a server on the computer. Build the ARM64 server in the existing
Docker image and copy it with the shared browser page into the preview run
directory. Use a payload built with `virtio_gpu_vulkan_test=5` and the optional
`vkcube` bundle for a 900-frame demonstration.

```sh
mkdir -p build/quest/preview-local
kiri run --rm -v "$PWD/tools/qemu/quest:/src:ro" \
  -v "$PWD/build/quest/preview-local:/out" mesa-sid-build \
  cc -std=c11 -O2 -Wall -Wextra -Werror -static -o /out/preview-local /src/preview-local.c
adb push build/quest/preview-local/preview-local tools/qemu/quest/preview.html \
  /data/local/tmp/hakios-virgl-preview/
adb shell 'cd /data/local/tmp/hakios-virgl-preview &&
  chmod 755 preview-local &&
  (nohup ./preview-local preview.html preview.ppm >preview-server.log 2>&1 </dev/null &
    echo $! >preview-server.pid)'
```

Stage the mode 5 payload and `run-shot.sh` in the same directory. Open
`http://127.0.0.1:8796/` in Quest Browser, then start the demonstration:

```sh
adb shell 'cd /data/local/tmp/hakios-virgl-preview &&
  (PREVIEW=1 VULKAN_TEST=1 RUN=180 RUN_DIR=$PWD \
    RUNTIME_DISK=/data/local/tmp/hakios/visionos-disk.apfs \
    nohup sh ./run-shot.sh >preview-run.log 2>&1 </dev/null &)'
```

The on-device page requests the latest complete capture every 34 ms during
playback. It skips drawing when the server returns HTTP 304 and slows to 250 ms
after four responses without a fresh frame. The USB fallback keeps its 250 ms
interval. The browser holds the last frame after the demo stops.
To stop the server, go to the preview run directory and run
`kill "$(cat preview-server.pid)"` in the Quest shell.

### QEMU virtio-mmio support

Stock QEMU 11.1.4 cannot do this over mmio, for two reasons, both patched in
`tools/qemu/quest/qemu-virtio-gpu-gl-hostmem.patch` (apply it to a v11.1.4 tree, build only the one module,
and replace Debian's `hw-display-virtio-gpu-gl.so` with it, keeping the Debian file as `.so.debian`):

- `VirtIOGPUBase.hostmem` is never `memory_region_init`ed in the mmio variant, so any `hostmem=` segfaults in
  `memory_region_add_subregion` (with any virglrenderer). The patch initializes it, and maps it into guest
  space at the fixed GPA `0x200000000` — upstream maps hostmem only for the PCI device, as a BAR. The guest
  driver hardcodes the same base (`HOSTMEM_BASE` in `drivers/board/virtio_gpu.c`).
- A locally built module fails Debian's module stamp check (`qemu_stamp_*`, looked up by symbol hash, so
  renaming the string in the binary does not work). The patch forces `CONFIG_STAMP` to Debian's value
  (`_bebe840ec12f26ff79e0b96b79237b4a01a65072`, from the Debian module's exported symbol) in `meson.build`.

The module builds in the `mesa-sid-build` container image, which has the toolchain but not QEMU's libraries.
Use Kiri to speed up Docker builds when available. To run the build in the existing image:

```sh
docker run --rm -v "$PWD/build/quest/qemu-build:/work" -w /work/qemu114/build mesa-sid-build sh -c \
  'apt-get update -qq && apt-get install -y -qq libvirglrenderer-dev libepoxy-dev libpixman-1-dev \
   libglib2.0-dev libgbm-dev libdrm-dev git && ninja hw-display-virtio-gpu-gl.so'
```

## The machine

| What | How the kernel has it |
| --- | --- |
| Processors | `--cpus N`, started through PSCI: all of them join. |
| Console | The PL011 serial port, and the screen (ramfb) when a picture is asked for (`console_screen=1`). |
| Network | A virtio network card (`en0`) behind QEMU's own network: 10.0.2.15, the gateway 10.0.2.2. |
| Keyboard, tablet | virtio input devices, which the kernel's input path takes. |
| Sound | A virtio sound device (`--audio`): `/dev/hakios-audio`, 48 kHz, two channels of 16 bits. |
| Disks | The root from the payload's RAM disk (`/dev/md0`); a second image on the virtio block device (`/dev/rvblk0`). |

## The root and its shell

`tools/qemu-root.sh` makes an APFS image (`tools/apfs/mkapfs.py`) with `/dev`, `/etc/motd`,
`/mnt` and `/sbin/launchd`, which is `tools/qemu-init/`: a static program that makes its system calls
itself. As the kernel's first process it says what the kernel says of itself, then reads the console a
line at a time:

The commands, by what of the kernel they try (one file of `tools/qemu-init/` each):

| Command | What it does, and with what of the kernel |
| --- | --- |
| **The shell** (`main.c`) | |
| `help`, `echo WORDS...`, `clear` | The commands, by group; words said back; the screen emptied (VT100's, which the kernel's video console takes). |
| `time COMMAND...` | How long a command took on the clock, and of the processors' time in user space and in the kernel (getrusage). |
| `as UID:GID COMMAND...` | The command in a child that has become that user and group (setgroups, setgid, setuid): what the kernel lets a user who is not root do, and what it does not (EACCES, EPERM). |
| `nice N COMMAND...` | The command in a child of that priority (setpriority, getpriority): -20 runs first, 20 last; only root may put a process sooner. |
| `cd [DIR]`, `pwd` | The directory relative paths start from (chdir), and the kernel's path of it (F_GETPATH, as getcwd() asks it). |
| **The kernel** (`kernel.c`) | |
| `about`, `sysctl NAME[=VALUE]...` | The kernel's values, typed as the kernel types them (sysctl 0.3 and 0.4); with `=VALUE`, set first (`kern.hostname` only a platform binary may set). |
| `sysctl -a [PREFIX]` | Every name the kernel has, from one to the next (sysctl 0.2 and 0.1), and the value of each under PREFIX. |
| `vm` | The virtual memory's pages (free, active, wired, in the compressor) and its faults, as `vm_stat` asks them: host_statistics64 in a MIG message to the host's port. |
| `random [KB]` | The kernel's random bytes: two from getentropy differ, and it gives no more than 256 at once; KB of /dev/random (64 without) has every byte value in it, none under half or over twice its share. |
| `dmesg [LINES]` | The kernel's latest messages (proc_info's message buffer call). |
| `uptime`, `date` | The time since boot; the time of day, UTC, as the kernel has it from QEMU's clock. |
| **Files** (`files.c`; their pages, and memory: `memory.c`) | |
| `ls [PATH]`, `cat FILE` | Directories (this one, without a PATH) and files: getdirentries64, lstat64, read. |
| `hash FILE...` | Each file or device read to its end, timed, and its FNV-1a hash, for this machine to compare. |
| `mount apfs DEVICE DIR`, `mount ramfs ramfs DIR` | A disk's APFS volume, read only; or the kernel's file system in memory, to be written. |
| `df` | The file systems mounted (getfsstat, each asked now): where, of what kind, from what, their size and room, and which are read only. |
| `mkdir DIR...`, `write [-a] FILE WORDS...`, `rm PATH...` | Directories and files made (or, with `-a`, added to: O_APPEND) and removed (where a file system takes writing: ramfs). |
| `xattr FILE [NAME VALUE]`, `xattr -d FILE NAME` | A file's extended attributes listed with their values, one set, one taken away (ramfs keeps them). |
| `umask [MODE]`, `chown UID:GID PATH...` | What a new file is made without, and whose a file is. |
| `chflags FLAGS PATH...` | A file's flags (chflags, in hexadecimal; `stat` says them): UF_IMMUTABLE (2) keeps it from being written, renamed or removed, UF_APPEND (4) lets it only be added to. |
| `access PATH...` | Whether this process may read, write and run each (access(), by the real user and group: `as` shows another's). |
| `cp SOURCE TARGET` | The file's bytes into a new file of its permissions (a program too: set-user-ID, it runs as its owner). |
| `truncate FILE BYTES` | A file cut short, or grown: what it grew by must read as zeros, not as what the file held before it was cut. |
| `touch FILE [SECONDS]` | A file made if it is not there and its times set (utimes), to now or to a second given; the times lstat then says. |
| `stat PATH...`, `ln [-s] TARGET NAME`, `mv OLD NEW`, `chmod MODE PATH...` | What lstat says of a file (its kind and mode, links, inode, size, owner, and where a symbolic link points); another name for it, a symbolic link to it, a new name, other permissions. |
| `files [LIMIT]` | The limit on a process's descriptors lowered (setrlimit), files opened until the kernel says no (EMFILE), and all put back. |
| `appends FILE COUNT` | This process and a forked child each add COUNT records of 1000 bytes to the file at the same time (O_APPEND): the file must end up 2000 * COUNT bytes long, every record whole and none written over another. |
| `fsize FILE BYTES` | In a child whose files may be no larger than BYTES (RLIMIT_FSIZE, SIGXFSZ ignored): a write of twice that is cut at it, one past it refused (EFBIG), and so is a truncate to more. |
| `opens FILE` | A file made anew and a symbolic link to it, and what open says as BSD has it: O_EXCL of one that is there (EEXIST), O_NOFOLLOW of the link (ELOOP), O_DIRECTORY of the file (ENOTDIR), a directory opened to write (EISDIR), and the file through the link. |
| `dir-walk DIR COUNT` | COUNT files made in a new directory, its entries read 512 bytes at a time (each once), then read again and each batch removed as it comes, as a program that empties a directory does: none passed over, the directory empty at the end. |
| `descriptors FILE` | A file made anew and what descriptors do with it, as BSD has them: lseek, pread and pwrite (which move no offset), a dup's offset shared, dup2, O_APPEND, a file read and written after its unlink until it is closed, and an empty non-blocking pipe's EAGAIN. |
| `vectors FILE` | A file made from three pieces in one writev, read back in one readv into three pieces of other sizes: the bytes in order. |
| `fill FILE BYTES` | A file of made-up bytes (byte i is i * 7 mod 251), written in pieces of 16 KB, for `hash` to check against this computer's. |
| `mmap FILE` | The file mapped, its pages brought in by its file system, and checked against what reading it gives. |
| `mmap-write FILE` | The file mapped shared and every byte of it turned over through the mapping, then msync'd: reading the file must give the turned bytes (its file system's page-out). |
| `mmap-private FILE` | The file mapped private and every byte turned over through the mapping: the mapping has the turned bytes (its own copies of the pages), and the file, through a shared mapping and through read(), what it had. |
| `mmap-coherent FILE` | The file mapped shared and every page of it read through the mapping, then written with pwrite in a page and across two: the mapping has the bytes at once (ramfs brings the cached pages up to date in place); and what is written through the mapping, read() has at once, no msync between. |
| `memory MB` | That much memory of its own (anonymous mmap), a word on every page written and read back; the kernel's free memory before, with it and after. |
| **The network** (`net.c`) | |
| `ifconfig [NAME ADDRESS]` | The interfaces and their addresses; brings one up with an address. |
| `ping ADDRESS` | ICMP echo on a datagram socket, through the virtio network driver. |
| `serve [COUNT]` | A page over HTTP on port 80: the kernel's TCP from listen to close. `GET /bytes/N` gets N bytes made up as they go (byte i is i * 7 mod 251), for TCP to send a lot. |
| `echo-udp PORT [COUNT]` | Datagrams on a UDP port sent back to whoever sent them (a process in the background, for `udp 127.0.0.1 PORT` over the loopback). |
| `get ADDRESS PORT [PATH]`, `udp ADDRESS PORT WORDS...` | A page asked for over HTTP (TCP's connect, as a client): its size, the time it took and its FNV-1a hash, and the page itself if it is short; a datagram sent and its answer read. 10.0.2.2 is this computer. |
| **Processes** (`processes.c`; between them: `ipc.c`; threads: `threads.c`) | |
| `ps` | The processes (proc_info). |
| `id` | This process's user and group, real and effective (a set-user-ID program's effective user is its file's owner). |
| `run PROGRAM [ARGUMENTS]` | A process of its own (posix_spawn), waited for (wait4): `run /sbin/launchd ps` is this program again, which, not being pid 1, does the one command and ends. |
| `spawn PROGRAM [ARGUMENTS]`, `kill PID [SIGNAL]`, `wait`, `sleep SECONDS` | A process in the background, a signal to it (`kill !`: the one spawned last), and how it ended; a pause. |
| `fork [PROGRAM [ARGUMENTS]]` | A copy of this process: the child writes a value of its memory, which the parent's copy must not see; or, given a program, becomes it (execve). |
| `crash null`, `illegal`, `breakpoint`, `readonly` | In a child (`run /sbin/launchd crash null`): a bad address, an undefined instruction, a breakpoint, a write to a page made read only (mprotect); the shell sees the signal the kernel made of it. |
| `mask` | In a child (`run /sbin/launchd mask`: nobody may signal the first process): SIGUSR1 blocked (sigprocmask) and sent by a child of its own; it waits, pending (sigpending), and its handler runs once it is let through. |
| `alarm [COUNT]` | A timer of a tenth of a second (setitimer) whose SIGALRM a handler of its own catches, and sigreturn puts the thread back. |
| `unix-name PATH` | A socket bound to a name in a file system (AF_UNIX; ramfs keeps a node for it): a forked child connects to it by the name and writes, the shell reads it. |
| `shm [NAME]` | Memory shared by a name (shm_open, ftruncate, mmap MAP_SHARED) with a forked child, which writes into it; the parent sees the writes, and the name is taken away (shm_unlink). |
| `fds N...` | Whether each descriptor is open in this process (fcntl F_GETFD). |
| `cloexec FILE` | Descriptors of the file marked FD_CLOEXEC (by O_CLOEXEC and F_DUPFD_CLOEXEC) and not (by dup2, which leaves the mark behind): a program started with posix_spawn has the unmarked ones, and not the marked, which closed as it started. |
| `pipe WORDS...` | The words through a pipe: a child writes them into it (`/sbin/launchd >N echo ...`, its descriptor N), the shell reads them. |
| `unix FILE` | FILE opened, its descriptor sent over a socket pair with a word (sendmsg, SCM_RIGHTS), and the file read through the descriptor that comes out. |
| `threads [COUNT]` | Threads of its own (bsdthread_create) sharing some counting, timed against one thread doing it all: on two processors two take about half the time. |
| `locks [COUNT]` | Threads adding to one count under one lock, as `os_unfair_lock` makes one: a word, and the kernel's `ulock_wait` and `ulock_wake` for those that must wait. None of the count is lost. |
| `mach [COUNT]` | Messages sent to a Mach port of its own and received back (`mach_msg2`), and the time each took. |
| `fifo PATH` | A named pipe made in ramfs (mkfifo): a forked child opens it to write, the shell to read, each open waiting for the other's. |
| `flock FILE` | The file locked: a child's try, without waiting, is refused (EAGAIN); once it is let go, a child's is taken. |
| `byte-locks FILE` | Bytes 0 to 9 of the file locked to write (fcntl F_SETLK): a child's lock on 5 to 14 is refused, to read too, and one on 10 to 19 taken; F_GETLK names the shell as what is in the way; let go, the child has them. |
| `watch FILE` | A file made anew and watched through kqueue (EVFILT_VNODE) while it is written, its mode changed, linked, renamed and removed: what each gives (NOTE_WRITE and NOTE_EXTEND, NOTE_ATTRIB, NOTE_LINK, NOTE_RENAME, NOTE_DELETE). |
| `dgram [signal]` | Datagrams through a socket pair (AF_UNIX, SOCK_DGRAM): three of 5, 300 and 1 bytes read as three of those sizes, one looked at first (MSG_PEEK) still there, one longer than its room cut to it, and a send after shutdown refused (EPIPE); with `signal` (in a child: `run`), SIGPIPE ends the process. |
| `pipe-size` | A pipe filled a byte at a time without waiting, until the kernel says EAGAIN: how much it holds; full, poll does not find it writable, and with 512 bytes (PIPE_BUF) read out of it, it does. |
| `poll` | poll and select on a pipe: empty, each waits out its 100 ms and finds nothing; with a byte in it, each finds it readable at once. |
| `kevent [COUNT]` | A timer of 50 ms through kqueue, COUNT times; then a pipe seen readable. |
| **IOKit** (`iokit.c`) | |
| `ioreg [DEPTH]` | IOKit's registry, the IOService plane from its root: asked in MIG messages (host_get_io_main, io_registry_get_root_entry, the children's iterators), as IOKit.framework asks it. |
| `ioprop PATH KEY` | A property of a registry entry (io_registry_entry_from_path, get_property_bytes): `ioprop IOService:/ IOPlatformSerialNumber` is the serial number the loader made. |
| `draw` | A picture on the screen as the window server puts one there: IOCoreSurfaceRoot's and the framebuffer's user clients opened (io_service_open_extended), a surface made and its memory mapped (io_connect_method), drawn in, and swapped onto the screen (SwapBegin, SwapEnd). |
| **Devices** (`devices.c`) | |
| `input [COUNT]` | What the touch screen and the buttons say (`/dev/hakios-touch`), as the kernel's input path hands it on. |
| `tone HZ [SECONDS]` | A sine wave written to the sound device, through the virtio sound driver. |

## What `make qemu` holds

`workbench/qemu_boot_test.sh` boots the kernel on two processors with all of the machine's devices, types
on its shell and checks what comes back:

- **The start.** The loader jumps to the kernel; the kernel finds the emulator's board, both processors
  run, and the first process starts within 20 seconds of the kernel's own start (in QEMU's emulation,
  about 7). The kernel's log has no timestamp with more than a second of microseconds.
- **The network.** `en0` attaches with its link up and takes an address; QEMU's gateway answers its
  pings; its TCP serves this computer a page and 4 MB, and asks it for a page and 4 MB, every byte checked
  (`workbench/qemu_host.py` is this computer's side); a datagram is answered; over the loopback, one of
  its processes serves another a million bytes, every one checked, and sends a datagram back.
- **The devices.** A second disk on the virtio block device is read whole and through its APFS volume,
  by hashes; a tone comes out of the virtio sound device at the frequency asked for
  (`workbench/tone_in_wav.py`); a button pressed on QEMU's keyboard and a touch on its tablet reach the
  input device, the touch where it was made.
- **Processes.** A process started by the shell runs as its child and is waited for; a forked child's
  memory is its own, and it can become another program; a signal ends a process in the background, and a
  process's mistakes end it with SIGSEGV, SIGILL and SIGBUS; a timer's signals reach a handler on time, and a signal blocked waits until it is let through; a pipe
  carries what a child writes into it, and so does memory shared by name; a descriptor sent over a socket
  pair reads the file it was, and a socket in ramfs is reached by its name; two threads run on the two processors at once, and four take turns under
  one lock without losing a count; Mach messages go through a port and come back unchanged; kqueue's
  timer keeps time and it sees a pipe become readable, and so do poll and select; a named pipe in ramfs
  carries what a child writes into it, and a lock on a file, or on some of its bytes, keeps another process out until it is let go; a
  script runs through the program its `#!` line names; a user who is not root reads what is theirs and not
  what is another's, and may lower a process's priority, not raise it; a set-user-ID program runs as its file's
  owner until a user who is not root writes it; in a sticky directory a file is removed by its owner alone;
  a user who is not root sends no signal to root's process, and a process whose parent ends is the first
  process's; descriptors marked close-on-exec are closed in a program started, and only they; datagrams keep
  their sizes, and a send after shutdown is EPIPE, or SIGPIPE; a pipe holds 64 KB; a file that is not a program
  is not run.
- **Files and memory.** The root mounts from the RAM disk; a file is written in ramfs, read back and
  removed; a second name for a file (a hard link) is the same inode and survives a rename, and a symbolic
  link to it is read through; a file moves from one directory to another, and ramfs refuses what BSD
  refuses (a directory that is there, one not empty, a hard link to one), and renames as POSIX has it (two
  names of one file onto each other, a directory onto a file or onto one not empty); paths fail as BSD's do
  (symbolic links that lead to each other, a file taken for a directory, a mount point removed); a file's
  flags keep it from being changed, or let it only be added to; extended attributes are set,
  replaced, listed and taken away; relative paths start from the shell's own directory; a file made under
  a mask is made without what it masks, and is given to another owner; descriptors do what BSD's do; a
  process gets no more descriptors than its limit; a file cut short and grown again reads as zeros past
  where it was cut, and its times are set to a second given; a process's files are held to its limit
  (RLIMIT_FSIZE); ramfs filled refuses more, and has its room back once a file goes; a directory of hundreds
  of files is read a little at a time, and emptied as it is read; a file changed is seen through kqueue;
  a file moves to no other file system, and the .. of one mounted on a directory leads to that directory's
  parent; three megabytes written into ramfs read back as
  written, and so do bytes written through a shared mapping of it, while a private mapping's writes stay its
  own; a file written while mapped is seen through the mapping at once, and what is written through the
  mapping is read at once; a mapped file is what reading it gives;
  memory of its own holds what is written and is all given back, each of its pages a fault Mach's counts
  see; the kernel keeps a process's time, none of it while asleep, and filling new pages as the kernel's;
  values are set through sysctl; the kernel's random bytes are as even as random bytes are; the kernel's messages are read; the date is this year's.
- **IOKit.** Its registry answers in MIG messages, and the serial number the loader made is the one it
  gives user space; a picture drawn on a surface and swapped onto the screen is what QEMU's screen shows
  (`workbench/screen_shows_draw.py`).
- Nothing panics.

## The kernel's own tests

`workbench/qemu_post_test.sh` (also part of `make qemu`) boots with `kernPOST=1`: before its first
process the kernel runs XNU's own tests (`osfmk/tests`: the zone allocator, `os_log`, the console, thread
calls, turnstiles and gates, the VM, the arm64 platform's PAN, speculation guards and system call
mungers ...), some thirty of them and over a thousand checks, each said as PASS or FAIL on the serial
port. None may fail.

## Four processors, and one

`workbench/qemu_smp_test.sh` (part of `make qemu` too) boots on four: all of them start and run, programs
are told four, four threads of a program run side by side and eight take turns under one lock without
losing a count; and what goes between processes and through ramfs is tried with the processes on any of
the four: a lock on a file's bytes, a named pipe, a signal held while blocked, a directory emptied as it is
read, a file watched through kqueue, files mapped private and shared, datagrams, a file size limit. Then on
one, where nothing is sent to another processor: threads and the lock all the same.

## What it is not

A Darwin user space: launchd, dyld and the rest are Apple's and are not here. With an IPSW and the
team's tools the Darwin 16.5 generation ran in QEMU; the current Darwin 26
and 27 images are made for phones ([darwin27-ubuntu.ru.md](darwin27-ubuntu.ru.md)).
