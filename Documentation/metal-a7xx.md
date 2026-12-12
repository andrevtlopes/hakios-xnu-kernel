# The Metal driver on the Quest 3's Adreno 740 (the A7xx generation)

Phase 8, item 1 of the [roadmap](roadmap.md). The Metal driver (`components/metal/plugin`, [metal-plugin.md](metal-plugin.md))
writes the A6xx generation's registers and packets for one chip, the phone's Adreno 642L (chip id 0x06030500), and
refuses any other (`hakios_metal_chip_known`). This page lists what the Quest 3's GPU takes differently, and how to bring
the driver up on it.

## The chip

Mesa's `freedreno_devices.py` (26.2.8) has an entry for the Quest 3 of its own: chip id **0x43050b00**, "FD740v3",
A7XX gen 2, with `num_ccu = 6` (the 642L has 2), tiles aligned to 96x32 and at most 2016x2032, 32 VSC pipes, 32 KB of
compute shared memory, wave granularity 2 and `fibers_per_sp = 128 * 2 * 16` (both as on the 642L), and its own magic
registers. Every number in the `this chip` part of `a6xx.hpp` has to be read again from that entry.

## Registers, fields, events and packets

`components/metal/plugin/tools/diff-a7xx.py` reads every constant of `a6xx.hpp` and compares it with Mesa's register
database, which marks each register, field and value with the generations it applies to. Mesa renamed many registers
after 25.0.7 (the version `a6xx.hpp` follows), so it matches registers by offset and fields by their bits:

```sh
python3 -I components/metal/plugin/tools/diff-a7xx.py build/quest/turnip/src/src/freedreno/registers/adreno
```

Against Mesa 26.2.8, of the 332 registers the driver writes:

| Result | Count | What |
| --- | --- | --- |
| same | 271 | the register and every field the driver sets are at the same place on A7XX |
| moved | 34 | the compute and constant registers `HLSQ_*` became `SP_*` at new offsets (`HLSQ_CS_NDRANGE_*` 0xb990 → `SP_CS_NDRANGE_*` 0xa9d4, `HLSQ_*_CNTL` → `SP_*_CONST_CONFIG`, `HLSQ_INVALIDATE_CMD` → `SP_UPDATE_CNTL` 0xab1f); the 2D engine's source registers moved to `TPL1_A2D_SRC_TEXTURE_*` (0xb4c0 → 0xb2c0); `SP_CS_IBO` → `SP_CS_UAV_BASE`; `PC_POLYGON_MODE` → `PC_DGEN_RAST_CNTL`; `SP_WINDOW_OFFSET` 0xb4d1 → 0xab21 |
| redefined | 8 | same offset, other fields: `RB_CCU_CNTL` (A7XX splits it in two; the cache offsets and sizes are no longer in it), `RB_RENDER_CNTL`, `GRAS_LRZ_CNTL`, `SP_FS_PREFETCH_CMD`, `SP_CS_CNTL_1` (the thread size bits moved), `RB_MRT_BUF_INFO`, `RB_DEPTH_BUFFER_INFO`, `RB_STENCIL_INFO` (these three only gain fields) |
| gone | 17 | A6XX only: the `*_UNKNOWN_*` magic writes, `PC_POWER_CNTL`, `VFD_POWER_CNTL`, `HLSQ_SHARED_CONSTS`, `HLSQ_CS_CNTL_0`, `HLSQ_CS_CTRL_REG1`, `HLSQ_DBG_ECO_CNTL`, `PC_RASTER_CNTL`. A7XX has no register of that name: check each in Turnip, which skips the write or makes another |
| fields | 2 | `BUFFERS_LOCATION` of `GRAS_BIN_CONTROL` and `RB_BIN_CONTROL` is not on A7XX |

Events and packets:
- **`CP_EVENT_WRITE` (0x46) is `CP_EVENT_WRITE7` on A7XX.** There is no TIMESTAMP bit (bit 30). A write to memory is
  `WRITE_ENABLED` with a `WRITE_SRC` (a 32- or 64-bit value from the packet, or a timestamp) and `WRITE_DST`. Every
  fence and every end of a dispatch or a draw in the driver uses the old form.
- **`CP_WAIT_MEM_GTE` (0x14) is `CP_WAIT_TIMESTAMP`.** Word 0 is no longer reserved: it says what to compare
  (`WAIT_VALUE_SRC`) and where (`WAIT_DST`).
- **Event numbers mean other things.** 49, the driver's `CACHE_INVALIDATE`, is `CACHE_CLEAN` on A7XX. The `PC_CCU_*_TS`
  events lose their timestamps (`CCU_FLUSH_COLOR`, `CCU_INVALIDATE_COLOR`...). 26 is `CCU_RESOLVE_CLEAN`.
- The other packets the driver uses (`CP_LOAD_STATE6*`, `CP_EXEC_CS`, `CP_DRAW_INDX_OFFSET`, `CP_SET_DRAW_STATE`,
  `CP_MEMCPY`, `CP_MEM_WRITE`...) and the texture and sampler descriptors are the same.

## What the report cannot see

A7XX needs writes that the A6XX path never makes. Turnip's `tu_init_hw<A7XX>` (`tu_cmd_buffer.cc`) is the reference:
- `CP_THREAD_CONTROL`: the command processor has two pipes, BR (render) and BV (visibility). Init runs on both.
- Separate invalidations of the color, depth and LRZ caches before `CACHE_INVALIDATE`, then a WFI.
- `SP_UPDATE_CNTL` with eight bindless bits (0xff, not 0x1f).
- `tu6_init_static_regs<A7XX>`: about 50 register writes, among them the second half of `RB_CCU_CNTL` and the chip's
  magic registers (`a740_raw_magic_regs`).
- `VPC_UNKNOWN_CNTL` and `RB_A2D_DEST_BUFFER_ARRAY_PITCH` (`tu_init_hw_rp`); `emit_rb_ccu_cntl<A7XX>` and
  `emit_vpc_attr_buf<A7XX>`.
- The GMEM binning pass uses serialized BR execution. `CP_SET_AMBLE` installs the tile-resume preamble. Concurrent BV/BR binning would need its own synchronization.

For each driver stage, capture the stream Turnip writes for the same work on the Quest, and compare it with ours.

## State (2026-12-09)

The driver runs on the Quest 3 as a plain Android program, through `src/kgsl_transport.cpp` (the msm requests on
`/dev/kgsl-3d0`) and `tools/kgsl-probe.cpp`. Built static for arm64 in the Debian container, pushed to
`/data/local/tmp/hakios-metal`, every stage passes on the Adreno 740:

| Stage | What runs | Result |
| --- | --- | --- |
| params | kgsl's device info | chip 0x43050b00, GMEM 3 MiB at 0x1000000 |
| write, memcpy | `CP_MEM_WRITE` and a 64 KiB `CP_MEMCPY` from the driver's packet builder | every word as written |
| blit | the driver's `CommandQueue`: a fill and a copy of 100 KB | every byte; 0.67 ms on the GPU |
| compute | the driver's dispatch of `fill_id` (16 groups of 64), with the A7xx stream | all 1024 words; 0.35 ms on the GPU |
| clear | a pass with no draw (`CommandBuffer::clear`): the 2D engine fills a 64x64 RGBA8 target | every pixel the clear colour; 0.34 ms on the GPU |
| draw | one sysmem draw of `tri_color` over a green clear, with the A7xx stream | 2016 pixels drawn (the triangle's half), gradient colours; 0.34 ms on the GPU |
| copy | the 2D engine's copies: a 16x16 rectangle between two RGBA8 textures (`CommandBuffer::blit`) and 20000 unaligned bytes (`CommandBuffer::copy`) | every texel and byte, the rest untouched; 0.35 ms on the GPU |
| blend | two draws of `tri_color` with One/One blending in one pass over a 0x40 grey clear, the second joining the pass (load, not clear) | every channel 0x40 + 2 x an unblended reference, within 2; 0.44 ms on the GPU |
| tex | the whole quad with `tri_tex`'s FS sampling a 4x4 texture nearest/clamp at the varying (the FS prefetch, texture and sampler state) | every pixel a texel, exactly the ten reachable texels; 0.41 ms on the GPU |
| views | hardware multiview: `tri_color` with `Draw::views` 2 into a 2-layer `RenderPass::layers` 2D array cleared green; then 1 view | both layers hold the same 2016-pixel triangle; with 1 view layer 1 stays green; 0.33 ms on the GPU |
| amp | `tri_amp_vs` reads `[[amplification_id]]` (red for view 0, blue otherwise), 2 views into 2 layers; then 1 view | layer 0's triangle red and layer 1's blue; with 1 view red (view 0); 0.32 ms on the GPU |
| ampfs | `tri_color_vs` with `tri_amp_fs`, which reads `[[amplification_id]]` (the VS's colours for view 0, blue otherwise), 2 views into 2 layers; then 1 view | as many pixels in each layer, layer 1's all blue, layer 0's the VS's colours; with 1 view the colours (view 0); 0.36 ms on the GPU |
| zviews | a Depth32Float 2D array in the pass (Less, writing): `tri_amp_vs` then `tri_color` at the same z; 1 layer and 1 view, then 2 and 2 | the whole triangle (2016 pixels) a layer in the first draw's colour, the second refused everywhere; each depth plane 2016 at 0.0, the rest 1.0; 0.33 ms on the GPU |
| gmem | a 1920x1080 RGBA8 pass cleared green with `tri_color`'s triangle, then a pass that loads it and draws a smaller one, in GMEM and in sysmem (`gmem.bmp`) | 4 tiles (2x2 bins of 960 x 544); every pixel as sysmem's; 0.90 ms against 0.88 |

The A7xx compute stream is computerator's A7XX path (`include/hakios-metal/a7xx.hpp`, `compute::Options::gen`): the
moved registers, `SP_CS_WGE_CNTL` and `SP_CS_WIE_CNTL_0/1` in place of the HLSQ pair, `SP_CS_NDRANGE_7`, the A7XX cache
events (`CACHE_INVALIDATE7`, `CACHE_FLUSH7`), `RB_DONE_TS` written through `CP_EVENT_WRITE7`, and the chip's magic
registers. `Gpu::generation()` picks it from the chip id; the phone's stream is unchanged. The `fill_id` program
compiled by ir3 for the A6xx ran unchanged on the A7xx.

To run it again:

```sh
cd components/metal/plugin && mkdir -p out/kgsl
docker run --rm -v "$PWD":/src -w /src mesa-sid-build sh -c 'for f in src/pm4.cpp src/gpu.cpp src/command.cpp \
  src/compute.cpp src/texture.cpp src/render.cpp src/link.cpp src/compiler.cpp src/metallib.cpp src/kgsl_transport.cpp \
  tools/kgsl-probe.cpp; do g++ -std=c++17 -O2 -Iinclude -pthread -c $f -o out/kgsl/$(basename $f .cpp).o & done; wait;
  g++ -static -pthread -o out/kgsl/kgsl-probe out/kgsl/*.o'
adb push out/kgsl/kgsl-probe /data/local/tmp/hakios-metal/ && adb shell /data/local/tmp/hakios-metal/kgsl-probe
```

The A7xx render stream is `render::Options::gen` 7 (`render.cpp`'s `passStart`/`fillStream`/`passTail` and the draw's
program, FS-input and rasterizer groups), following turnip's `tu_init_hw<A7XX>`, `tu6_init_static_regs<A7XX>`,
`emit_rb_ccu_cntl<A7XX>`, `tu6_sysmem_render_begin<A7XX>` and the r2d clear path: `CP_THREAD_CONTROL` on both threads
for the batch start (back to BR for the draws), the four invalidates as `CP_EVENT_WRITE7`, `SP_UPDATE_CNTL` with eight
bindless bases, the static half of `RB_CCU_CNTL` plus `RB_CCU_CACHE_CNTL` for sysmem (depth cache 6 x 256 KiB at 0,
colour 6 x 64 KiB after it), the chip's magic registers, `RB_BUFFER_CNTL`/`RB_CLEAR_TARGET` for sysmem, the moved
`SP_*_CONST_CONFIG`/`SP_REG_PROG_ID_*`/`SP_PS_WAVE_CNTL`/`SP_PS_CNTL_1` and `PC_DGEN_RAST_CNTL`, no `RB_RENDER_CNTL`
(turnip writes none on A7XX), and the seqno-less CCU cleans with `CACHE_FLUSH7` in the tail. `CommandBuffer` sets
`gen` from the chip id, as for compute. The fake GPU learned
the A7XX spellings (`FakeGpu::setChipId`), and `make test` covers the clear's pixels and the draw's stream on it
(325 tests). The 2D copies (`encodeBlit`, `encodeBytes`) take the source at `TPL1_A2D_SRC_TEXTURE_*` (the A6XX
`SP_PS_2D_SRC_*` block 0x200 down, `a7xx::a2dSrcReg`) and the output at `SP_A2D_OUTPUT_INFO`; `make test` covers both on
the fake (327 tests). Compressed targets still need A7XX flag handling and shading-rate reads need the static lookup table.

Multiview (the two eyes in one pass) is `Draw::views` (Metal's `-setVertexAmplificationCount:`) over a layered pass
(`RenderPass::layers`, `renderTargetArrayLength`): `PC/VFD_MULTIVIEW_CNTL` and on A7XX `VPC_STEREO_RENDERING_CNTL` with
ENABLE, DISABLEMULTIPOS (the VS once per view) and VIEWS, the view masks, `GRAS_SU_CNTL`'s MULTIVIEW_ENABLE and
RENDERTARGETINDEXINCR (the view added to the layer; without it every view lands in layer 0), `GRAS_MAX_LAYER_INDEX`
layers - 1 and `RB_MRT_ARRAY_PITCH` the slice size; a Clear fills every layer. Sysmem only, colour attachment 0 alone.

The VS's view index: the AIR front end turns `air.amplification_id` into `nir_load_view_index`, which ir3 makes a
system-value register of the VS; `Stage::viewIdRegid` (the fixture writer and the runtime compiler both fill it) goes
into `VFD_CONTROL_1.REGID4VIEWID`. With multiview off the 740 leaves no 0 in that register (the probe saw it), so a VS
that reads its view turns multiview on even for one view (VIEWS 1).

The FS's view index, as turnip has it: `compiler.cpp` (and the fixture writer, `tools/mesa/ir3-dump.patch`) lowers the
FS's `load_view_index` to a flat `VARYING_SLOT_VIEW_INDEX` input; the link (`src/link.cpp`) gives it no VS register and
records its location, which goes into `VPC_CNTL_0.VIEWIDLOC` (`VPC_PS_CNTL` in newer register files); the VPC fills it.
Multiview is on for such an FS too, as for the VS, and GMEM refuses the draw.

Fixtures are made again with the host Mesa (`tools/mk-mesa-host.sh`, Linux): here inside the `mesa-sid-build` image
plus `python3-venv`/`python3-packaging`, with `XNUDEPS` the repository's `build/xnu-deps`, and one fixture at a time
(`make tests/fixtures/NAME_air.hpp MESA_BUILD=... MESA_SRC=... LLVM_AS=llvm-as-22`); this build reproduces the committed
`tri_color_vs_air.hpp` word for word.

Depth on A7XX: `RB_DEPTH_BUFFER_INFO` gained `TILEMODE` (bits 5-6) and `RB_STENCIL_INFO` its own (bits 2-3); turnip writes
`TILE6_3`. Left 0, the 740 tested and wrote depth as linear over the tiled plane the 2D engine clears: a draw over a
cleared depth kept 120 of its 2016 pixels. A layered pass takes a single-sample depth 2D array of at least its layers
(`RB_DEPTH_BUFFER_ARRAY_PITCH` its layer, the Clear filling each).

GMEM on A7XX, first step (no binning pass: every tile replays every draw): `encodeGmem` with the A7XX spellings --
`RB_CCU_CNTL2` in its GMEM layout (the colour cache an eighth, 48 KiB, at 0x2f4000 below GMEM's 3 MiB; the bins below
it), `tu7_emit_tile_render_begin_regs` (`RB_BUFFER_CNTL` 0, 8E06 0, 8007 0, 8110 2, 8E09 4, clears aimed at GMEM),
`BUFFERS_LOCATION` left out of the bin controls, `SP_WINDOW_OFFSET` at 0xab21 and the A2D window offset per tile,
`RB_BLIT_INFO.BUFFER_ID` on each event blit and `CCU_END_RESOLVE_GROUP` after the loads and clears and after the
stores, `CCU_RESOLVE_CLEAN` for the blit cache; then the sysmem CCU and registers back. The plan takes the chip's GMEM
top and bin alignment (`GmemPlan::top/alignW/alignH/maxW/maxH`; the 740's 96 x 32). This path was first measured with
single-sample uncompressed colour.

A7XX binning sets the VSC addresses through `CP_SET_PSEUDO_REG`, retains the VSC pitch and limit registers, and
cleans UCHE before the tile commands consume the visibility streams. The bin preamble restores the VSC state
after a context switch at a tile boundary. The Quest's `binning` stage compares both a clear pass and a load pass
in four binned tiles against sysmem at 1920×1080.

GMEM depth and color share the 740's interleaved memory. The allocation unit starts at 24 KiB
(96 × 32 × 8 bytes) and increases with the sample footprint. The probe checks depth clears and
tests whose depth is discarded at pass end, plus uncompressed 8-bit UNORM color resolves.
Framebuffer fetch uses the GMEM aperture reported by KGSL and A7XX's texture-cache invalidate
event. The probe rotates each pixel's color twice to check that a fetch sees the preceding draw
across tile boundaries.

A740 layered depth/stencil arrays put a tiled S8 plane after each tiled Z32 plane. Both aspect
registers advance by the combined slice stride. The `sviews` probe begins at slice one, updates
2016 stencil values in each of two views, and checks both the rejection of a second draw and the
untouched slice zero.

From the repository root, build the Mesa-linked suite and the static Quest probe with the existing
host Mesa build. The test executable compares against the checked-in shader fixtures.

```sh
docker run --rm -v "$PWD":/wt -v "$PWD/build/xnu-deps":/xnu-deps \
  -w /wt/components/metal/plugin mesa-sid-build-host \
  make test kgsl-probe MESA=1 LLVM_AS=llvm-as-22 CC=gcc CXX=g++ \
  MESA_BUILD=/xnu-deps/build/mesa-host/build \
  MESA_SRC=/xnu-deps/build/mesa-host/mesa-25.0.7
```

The linked probe is `components/metal/plugin/out/kgsl-mesa/kgsl-probe`. Its `mesa-fb` stage
compiles the AIR vertex and fragment shaders at runtime, performs two dependent 4×
framebuffer fetches across seven tiles, and checks the resolved image.

**Inside the guest.** `src/virtgpu_transport.cpp` speaks the msm native-context protocol over
`/dev/hakios-virtgpu`. `hakios_metal_open` falls back to it when there is no `HakiosGPU` service. Two details:
- The wire's pipe is `MSM_PIPE_3D0` (0x10), not the driver's `kPipe3D`. The host refuses any other pipe, and the chip
  ID then reads as 0.
- The guest holds one submission at a time, so each submit waits for its own fence.

`tools/guest-stereo.cpp` is a visionOS program that renders the `stereo` pass. It draws two views of an atlas into a
2-layer array and checks 4096 exact pixels per eye. Its shaders are FD740 fixtures compiled offline
(`make guest-stereo-fixtures`), because the guest build has no Mesa. It is booted with `virtio_gpu_metal_test=1`
(`METAL_TEST=1 tools/qemu/quest/run-shot.sh`). On 2026-12-09 it passed in HakiOS on the Quest, as the `stereo` kgsl-probe
stage does on Android.

Then the 2D engine scales each eye's layer into its half of a 1024×512 linear frame. `Gpu::present`
(`HAKIOS_VGPU_PRESENT`, RGBX) puts the frame on the scanout. `CAPTURE=1` saves it as `display.ppm`, which shows the
atlas's two halves side by side, as drawn by the Metal driver in the guest.

**The Metal API in the guest.** `tools/guest-metal-api.m` uses only Metal's public API. Inside HakiOS on the Quest,
`MTLCreateSystemDefaultDevice()` returns `HakiosMetalDevice` "Adreno (hakios-metal, chip 0x43050b00)", and a
`MTLBlitCommandEncoder` copy and fill of shared buffers checks out byte for byte (2026-12-09). Metal finds the plug-in
as it finds any driver:
1. The kernel's `IOAcceleratorES` (`sgx`) carries `MetalPluginName` = HakiosMetal, given boot-arg `metal=1`.
   `metal_all=1` shows the device to a process other than the window server.
2. Metal then loads `/System/Library/Extensions/HakiosMetal.bundle`.

The guest's setup, boot mode `virtio_gpu_metal_api_test=1` (`tools/qemu-init/vulkan.c`, mode 7):
- The runtime disk is read-only, so a ramfs over `/System/Library/Extensions` holds the bundle.
- The disk also lacks `/usr/lib/libobjc-trampolines.dylib`, which the plug-in's stand-ins need. The guest copies it
  from the visionOS rootfs into `/hakios/lib`, and the test runs with `DYLD_LIBRARY_PATH=/hakios/lib`. `vkchroot`
  passes `NAME=VALUE` words before the program into its environment.

The plug-in and the test are arm64e, as the dylib and visionOS's own processes are, and both are signed ad hoc:
dyld refuses an unsigned bundle. `OUT=DIR components/metal/plugin/tools/guest-metal.sh` builds them. Pack DIR with
`HAKIOS_QEMU_GPU_BUNDLE=DIR tools/qemu-root.sh`, and boot with
`metal=1 metal_all=1 virtio_gpu_user=1 virtio_gpu_metal_api_test=1` and `METAL_TEST=1` for `run-shot.sh`.

**Shaders in the guest.** `MESA_TARGET=xros tools/mk-mesa.sh` builds Mesa's compiler for visionOS arm64e with Xcode's
clang and SDK, into `$XNUDEPS/build/mesa/build-xros-arm64e`. `MESA_ROOT=$XNUDEPS/build/mesa` puts that compiler into
the plug-in built by `guest-metal.sh`, which is then 9.3 MB. The test's shaders are `tools/guest-metal-api.metal`,
compiled by Xcode's Metal compiler into a `.metallib`, as an app ships them. In the guest on 2026-12-09:
- `newLibraryWithURL:` read the library;
- a compute kernel ran 4096 threads, every word checked;
- a vertex and fragment pipeline (197 ms to compile and link) drew a triangle with a colour at each corner into a
  256×256 target, and its clear and its corners checked out.

The test prints the image as `metal-api row` lines on the console, from which the picture can be rebuilt.

RealityKit decides whether to draw an entity from an occlusion query of its own, not Metal's visibility results: a
box over the entity's bounds (`vsOcclusionQuery` + `fsFragmentQuery`), whose `[[early_fragment_tests]]` fragments
store byte 1 at the instance's index in a buffer, read on the next frame. The test's `queries` step draws the same
against a depth buffer cleared to 0.5: two boxes in front, one behind, one off the target, with neighbouring bytes in
one word (ir3 makes the byte store an atomic AND and OR on the word). On the Quest on 2026-12-12 exactly the two in
front stored 1. The AIR front end reads `early_fragment_tests` from the `air.fragment` entry, so ir3 does not ask for
late Z for such a shader.

**IOSurfaces in the guest.** A surface stays in guest RAM, and the GPU reads and writes it there
([roadmap](roadmap.md#iosurfaces-in-the-vm-measured-decided-2026-12-09)):
- `virtgpu_transport.cpp` serves request 0x7e by looking the surface up in the process (`IOSurfaceLookup`).
- It hands the surface's pages to the kernel with `HAKIOS_VGPU_IMPORT` (`virtio_gpu_user.inc`).
- The kernel wires the pages and sends them as a `VIRTIO_GPU_BLOB_MEM_GUEST` blob. The list of runs follows the
  request in extra descriptors, so a surface may have up to 16384 runs. The kernel then attaches the blob to the
  context and sets its GPU address.
- On the host, `kgsl_renderer_attach_resource` imports each contiguous run by address (`object_import_guest`) and binds
  the runs side by side at that address.
- Nothing is copied in either direction.

In the guest on 2026-12-09, a 512×512 'BGRA' surface was filled by the CPU, then used as a render target with load
action Load (`newTextureWithDescriptor:iosurface:plane:`). The triangle drawn over it was read back through
`IOSurfaceGetBaseAddress`:
- 178,094 of 262,144 pixels kept the CPU's fill. The other 84,050 are the triangle (83,886 by its area) plus its
  edges.
- Its three corners had the right colours.
- The guest CPU copied out of the surface at 1215 MB/s, against 329 MB/s out of a buffer in the host window.

Two-plane surfaces are served when the chroma follows the luma at the luma's pitch, the layout the phone's kernel
gives.

## Bring-up

1. **One table per chip.** Make the chip facts and the moved registers depend on the chip id, keeping the
   0x06030500 path unchanged and checked as it is now (`check-a6xx.py`, `make test`). The fake GPU learns the A7XX
   packets (`CP_EVENT_WRITE7`, `CP_WAIT_TIMESTAMP`).
2. **Run the driver on the Quest without the VM.** The driver reaches the GPU through `Transport` (`gpu.hpp`): four
   calls carrying Linux msm requests. A transport onto `/dev/kgsl-3d0` is the same mapping the virglrenderer kgsl
   backend makes (`tools/qemu/quest/virgl-kgsl.patch`). With it, the driver core and a small probe run as an ordinary
   program on the Quest. Each attempt then takes seconds, against a guest boot under TCG. Go stage by stage: fences and
   blits; a compute dispatch (the `fill_id` fixture); one sysmem draw; then the CoreAnimation passes.
3. **The compiler.** ir3 compiles for the chip it is given. Check that Mesa 25.0.7 knows 0x43050b00 (it was added for
   the Quest 3); if not, compile as the FD740 (0x43050a01) or move to a newer Mesa.
4. **Inside the VM** (done: `virtgpu_transport.cpp`, above). A transport speaking the msm native-context protocol over `/dev/hakios-virtgpu`, the way Turnip
   in the guest does. Or `HakiosGPU` given a virtio backend ([driver gaps](roadmap.md#xnu-virtio-gpu-driver-gaps)).
   An IOSurface as a GPU buffer (request 0x7e) is the guest's own pages, imported in place (done: "IOSurfaces in the
   guest", above).
