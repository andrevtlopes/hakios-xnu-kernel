# Roadmap: spatial visionOS on the Quest 3

The goal is Apple's visionOS 27 userland, running on the HakiOS XNU kernel, in a QEMU guest on a Meta Quest 3, drawn by
the headset's Adreno 740 and shown as spatial content (a pair of eye images with head tracking), not as a flat window.

The physical-device path is closed: a Meta OTA patched the root exploit, the bootloader is locked and the anti-rollback
fuse blocks a downgrade. The Quest is therefore a host for a VM. There is no `/dev/kvm`, so the guest runs under QEMU's
TCG (about 1.6 times slower than the same boot on a Mac), and its GPU reaches the Adreno through the host's `/dev/kgsl-3d0`.

Status words: **done** (verified on a Quest), **in progress**, **open** (nothing started), **unknown** (needs a look first).

## The path of a frame

```
visionOS app → RealityKit / CoreAnimation → Metal → HakiosGPU (IOKit, msm interface)
  → XNU virtio-gpu driver → QEMU virtio-gpu (native context) → virglrenderer kgsl backend → /dev/kgsl-3d0 → Adreno 740
  → scanout → OpenXR layer → the headset's eyes
```

Vulkan (Turnip) enters at the Metal-free side: it uses the same driver and host path. It is the first thing to run on it
because it needs no Apple graphics stack.

## Phases

| # | Phase | Status |
| --- | --- | --- |
| 0 | Feasibility: kgsl reachable from an unrooted app; QEMU runs on the Quest | done |
| 1 | The full visionOS boot (Apple launchd, root on a virtio disk) fits and runs on the Quest | done |
| 2 | XNU virtio-gpu driver: native-context transport, buffers, submit, fence, scanout | done as a one-client probe; see [Driver gaps](#xnu-virtio-gpu-driver-gaps) |
| 3 | Vulkan through Turnip in the guest, standard WSI | done (`vkcube` on the Adreno 740; seeing it inside the headset is still pending), see [quest-vulkan-plan.md](quest-vulkan-plan.md) |
| 4 | Host side: QEMU with our virglrenderer and its kgsl backend | working; built by `mk-virgl.sh`, see [Host backend](#host-backend) |
| 5 | Device identity: report a Vision Pro, not an iPhone | in progress, see [Identity](#device-identity) |
| 6 | Make the boot a usable system (crashes, disk, ABI drift, RAM) | open, see [System health](#system-health) |
| 7 | Spatial feasibility: what visionOS needs to render stereo and to know the head's pose | read from the libraries, not yet run; see [spatial-feasibility.md](spatial-feasibility.md) |
| 8 | Metal: the Adreno driver on the Quest's GPU generation | in progress: blits, compute, a clear and one sysmem draw run on the Quest's Adreno 740 ([metal-a7xx.md](metal-a7xx.md)); see [Metal](#metal) |
| 9 | OpenXR presentation and input | open, see [OpenXR](#openxr-and-spatial-output) |
| 10 | Performance | open, measured by Vulkan milestone 4 |

Order: 5, 7 and the 7xx port of the Metal driver (phase 8, item 1) now, independent of each other; then 6 and the
many-client driver work; then the rest of 8; then 9, with 10 decided by measurement. The Metal driver is needed whatever
phase 7 finds: a flat visionOS window draws through Metal too.

## XNU virtio-gpu driver gaps

`drivers/board/virtio_gpu.c` and `virtio_gpu_user.inc` give `/dev/hakios-virtgpu`. It is built for one test program at a
time. What a whole userland needs:

| Today | Needed |
| --- | --- |
| One client; another opener gets `EBUSY` | A GPU context for each process |
| One submit queue; one fence outstanding; every request waits for its answer | Several jobs in flight, completion by interrupt |
| Done (2026-12-09): 128 buffers of any size, placed first fit over the 448 MB of the host window past the shared page; a 16 MB buffer verified by the guest Metal test | — |
| Not connected to `HakiosGPU` (`drivers/iokit/BoardGPU.cpp`), which the Metal driver speaks to | `HakiosGPU` with a virtio backend, so the msm interface works in the VM |
| No sharing of buffers between processes | Sharing, so an IOSurface drawn by one process can be composited by another |
| Scanout 0 only, the console by a timed copy | Two eyes' outputs, mode setting, a signal when a frame is shown |
| No hang recovery or cleanup when a process dies | Both |

### IOSurfaces in the VM: measured, decided (2026-12-09)

Under the window server, CoreAnimation draws into IOSurfaces, and apps draw into them with the CPU. On the phone, the
kernel's `HakiosGPU` makes a surface's own memory a GPU buffer on request (0x7e). In the VM there were two candidate
designs:
1. Surfaces allocated from GPU buffers in the host window.
2. Surfaces left in guest RAM, which the host imports for the GPU.

Measured on the Quest (`tools/qemu/quest/kgsl-import-bench.c` on the host; `guest-metal-api`'s `metal-api cpu` lines in
the guest):

| | Option 1: GPU buffer in the host window | Option 2: guest RAM imported |
| --- | --- | --- |
| Host, 8 MiB: make + free | 0.55 ms (dma-heap alloc, map, import, clear) | 0.19 ms (kgsl import by address) |
| Host: flags kgsl kept | IO-coherent, write-back | IO-coherent, write-back |
| GPU sees CPU writes, and the reverse, with no cache maintenance | yes / yes | yes / yes |
| Guest CPU, 16 MB: write / read | 1837–1880 / 919–937 MB/s | 2299–2362 / 885–927 MB/s |
| Guest CPU, 16 MB: `memcpy` out of it | **345–354 MB/s** | 1600–2029 MB/s |
| Capacity | the host window (448 MB, shared with every GPU buffer) | guest RAM |

Copying out of the host window is 4.5–6× slower in the guest. Mapping the window cacheable in the guest changed
nothing (354 MB/s), so the cost is not the guest's cache attributes, and QEMU maps the window as RAM. Its cause is
not found yet.

**Decision: option 2.**
- GPU access is the same either way.
- The guest CPU keeps full speed on surfaces.
- Surfaces need no new allocator and no cap.
- It is the phone's design: a surface's own memory becomes a GPU buffer when the GPU needs it.

It needs no new protocol message:
- The guest makes a `VIRTIO_GPU_BLOB_MEM_GUEST` blob over the surface's pages and attaches it to its GPU context.
  QEMU already passes such a blob to virglrenderer as host iovecs.
- `kgsl_renderer_attach_resource` (`tools/qemu/quest/virgl-kgsl.patch`), which today imports only dma-bufs, imports
  the iovecs by address, IO-coherent.
- `MSM_CCMD_GEM_SET_IOVA`, which the guest kernel already allows, gives the buffer its GPU address.
- The surface's pages are scattered in guest memory, so either it is imported a run at a time and stitched
  together in a VBO window (shown to work in Phase 0), or a surface the GPU uses is allocated contiguous.

**Done (2026-12-09):**
- The guest kernel has a new request, `HAKIOS_VGPU_IMPORT`.
- The kgsl backend imports each contiguous run of the surface's pages by address and binds the runs side by side in
  the VBO window.
- In the guest on the Quest, Metal rendered into a 512×512 IOSurface in place. The guest CPU copied out of it at
  1215 MB/s ([metal-a7xx.md](metal-a7xx.md), "IOSurfaces in the guest").

## Host backend

QEMU asks virglrenderer for a DRM native context. Debian's build has no DRM renderers, so the Quest runs our virglrenderer
1.3.0 with a new `src/drm/kgsl` backend (about 950 lines) that speaks the msm protocol on kgsl. It is the only thing
serving the guest's GPU commands, and every Turnip result so far ran on it.

It is `tools/qemu/quest/virgl-kgsl.patch`, on upstream tag 1.3.0, built by `tools/qemu/quest/mk-virgl.sh [--push]`
(Debian sid in a container, as Turnip is). The patch is the work tree of `build/quest/virgl/virglrenderer-1.3.0` at its
commit `3f8e1f0`, with Debian 1.3.0-1's two readpixels fixes, so the library matches the Quest's Debian QEMU. Checked
from a fresh clone: it builds, and the library has the kgsl backend in it. The library on the Quest was built from that
tree before its last commit (the kgsl probe for a file descriptor that is not a DRM device); a `--push` brings it up to
date.

Unverified in the backend: `WAITTIMESTAMP_CTXTID` with timeout 0 as a poll; coherency of imported IOCOHERENT dma-bufs;
whether Turnip accepts `gpu_id` 0 and `max_freq` 0; submits with no command buffer.

## Device identity

The loader tells Darwin which device it runs on, from a real device tree (`arch/arm64/boot/mkidentity.py`, default
`../ios27/DeviceTree.bin`: the iPhone 11). The visionOS firmware's tree is at `build/visionos27/firmware/DeviceTree.bin`
(root `RealityDevice14,1` / `N301AP`, SoC `t8110`, `/product` "Apple Vision Pro").

Done in this branch: `mkidentity.py` accepts a tree whose `artwork-device-subtype` is not an iPhone's screen height, and
one with no `/product/haptics` or `/product/camera`; the loader leaves out the `haptics` node when there is none; `--screen
WxHxS` sets the screen size.

Open:
- **Which screen size to report.** The Vision Pro has two panels, not one screen. The tool falls back on `/product`'s
  `screen-capture-width/height` (1920x1080), which is a guess. Read what visionOS's device-info code (MobileGestalt,
  the display server) asks for, and set it.
- Other iPhone assumptions: `darwin/tools/select-system.py` and `fips26.py` name iPhone12,1; `run.c` writes
  iPhone-specific nodes (buttons, camera). Check each against a Vision Pro boot.
- Make the Vision Pro tree the default in the Quest and headless scripts.
- Compare which daemons start or crash with the Vision Pro identity. Crashes that name sensors or tracking are the first
  evidence for the pose question below.

## System health

Found in the headless boot (`build/visionos27/original-path/headless`): ReportCrash cannot produce reports (osanalyticshelper
is denied, MiniAppleKeyStore selector 0x8e is missing, the sandbox refuses privilege 1002), so crashes show only as
"Failed to send exception EXC_CORPSE_NOTIFY"; `host_statistics64` returns 62 words where userland expects 104 (the kernel
and userland ABI differ); the data ramdisk filled after about 4 minutes on the Mac (not seen in a 15-minute Quest run); the
loader hands the kernel only the largest contiguous RAM block (1.375 GB of 3 GB); FCMA, SHA3 and FHM instructions in the
visionOS shared cache need QEMU's `cortex-a710` (the default of `build.config.qemu` is still the older core).

## Metal

The Metal driver (`components/metal/plugin`, [metal-plugin.md](metal-plugin.md)) draws iOS 27 on an Adreno 642L at 60 to 80
frames a second. For the Quest it needs:

1. **The 7xx generation.** The driver programs the 6xx registers directly (about 690 references to them) and refuses any
   other chip (`hakios_metal_chip_known`). The 740 needs its register and command-stream differences ported; Mesa's Turnip,
   which already runs on the 740 in the guest, is the reference. What differs, register by register, and the bring-up plan:
   [metal-a7xx.md](metal-a7xx.md). The alternative is Metal over Vulkan (as UniXNU's
   AdrenoMetal does), faster to start and with a translation layer to pay for. The first choice keeps the CoreAnimation
   work already done.
2. **A virtio transport.** The driver talks to the GPU through `iokit_transport.cpp` and `HakiosGPU`; the virtio backend
   (see driver gaps) is what makes it work in the VM.
3. **What visionOS adds to iOS.** Every one of visionOS's 301 shader libraries can be compiled from AIR, the driver's
   input. 41 of them are precompiled M2 (`applegpu_g14g`) binaries, and each has an AIR library beside it with the same
   functions. So no M2 machine code has to be read: Asahi Linux's and applegpu's documentation of the M2's GPU (which
   is mostly of the M1's G13) is not on this path. The compositor's own shaders (`wakeboardd.bundle`) use
   `air.amplification_id` (vertex amplification: both eyes in one pass) and per-eye `texture2d_array` layers. The
   Adreno has hardware multiview for the first, as Turnip's `VK_KHR_multiview` uses it. Foveation (rasterization rate
   maps) is still to be looked for.
4. **The graphics daemons.** IOSurface, CoreAnimation, backboardd and SurfBoard are left out of the headless boot; the first
   graphical daemon to start is expected to hit the first hard blocker. Where the first frame from backboardd and
   wakeboardd stands (they swap, the frame is black), and the plan: [visionos-first-frame.md](visionos-first-frame.md).
5. **Shaders compiled before the boot (planned, 2026-12-10).** In the guest the compiler (AIR -> NIR -> ir3) runs on
   QEMU's emulated processor: a pipeline's first compile takes 1.6 to 16 s (2 to 5 typically), one found in the stage
   cache 0.1 to 0.3 s, and backboardd compiles some 50 before its compositor, most of the 10 minutes it takes to get
   there. The cache (`/private/var/db/hakios-metal-cache`) is lost at every boot (`/var` is a RAM disk, `var_md1=1`);
   the plug-in also reads a read-only one in the image (`HM_CACHE_SEED`, `/hakios/share/hakios-metal-cache`), which the
   visionOS volume does not have yet. In order:
   1. *Recipes.* A boot-arg makes the plug-in print, for each stage it compiles, what the cache names it from: the
      library and function, the bitcode's FNV-1a (as sweep's `-f fnv:HEX`), the function constants, IBO_BASE, the
      known constant buffer and the samples. A few lines a pipeline, on the console, where `run-full.sh` keeps them.
   2. *The compiler on the Mac.* A native macOS build of the compiler core (clang and libc++: the same layout of
      `Stage` and `Kernel` as visionOS's, which the cache's file names and contents depend on; the Linux test build,
      libstdc++, can never match) with the guest build's `HAKIOS_METAL_CACHE_BUILD`, so the files it writes have the
      names the guest looks for. It replays the recipes against the system image's metallibs, as `tools/sweep.cpp`
      does against a library, and writes the stages. Checked by comparing a few of its files with the guest's own,
      byte for byte (a stage sent out over the console).
   3. *The seed in the image.* `build-metal.py` puts those stages at `HM_CACHE_SEED` on `system-metal.apfs`. Measured
      by the time from launchd to backboardd's compositor, before and after.
   A recipe whose bitcode no metallib holds (a library compiled from source at run time) is reported, not compiled;
   until the Mac build exists, the stages themselves can come out over the console the same way, as the seed.

## OpenXR and spatial output

OpenXR takes an image for each eye and the head pose each was drawn with, and reprojects, which covers the guest's latency.
QEMU must run as a VR application (an activity), not from `adb shell`; kgsl access from inside an app was already checked.

The risk is on the visionOS side, not OpenXR's:
- **Stereo output.** The compositor expects the Vision Pro's two panels. A display configuration it accepts has to be found.
- **Head pose.** visionOS gets it from its own tracking hardware. Which service consumes it, and how to feed it the Quest's
  pose, has not been worked out. Without it the spatial interface may not render at all.
- **Input.** visionOS is driven by eye gaze and pinch; the Quest 3 has no eye tracking. Head gaze or a controller ray stands
  in, delivered as HID events.

Phase 7 answers these by reading the visionOS system libraries, before any GPU work for them ([spatial-feasibility.md](spatial-feasibility.md): the pose comes from the R1 coprocessor through wakeboardd, the compositor, which is where to feed the Quest's pose). If pose or display
cannot be provided, the target falls back to a flat visionOS window in the headset (see the last milestone of the Vulkan
roadmap).

## Decisions

- 2026-12-09: the end goal is real spatial visionOS, not a flat 2D panel.
- 2026-12-09: the virglrenderer kgsl backend stays; it is the host side of the guest's GPU.
