# visionOS's first frame on the Quest: where it stands, and the plan

The milestone: a frame from backboardd and wakeboardd (visionOS's compositor) on the Quest's screen, from the HakiOS
guest in QEMU, drawn by the Metal plug-in ([metal-plugin.md](metal-plugin.md)) on the Adreno 740. This page keeps what
the boots so far have measured and the plan from here, in order. Logs are in `build/quest/full-metal/` (named below),
boots are made as in [Seeing the boot](#seeing-the-boot).

## What is known (2026-12-11)

### The path to the first swap

| Boot (log) | Change | What it showed |
| --- | --- | --- |
| v18s, v18e (`metal44`, `metal45`) | SurfBoard's launch job restored (`launchd-surfboard.plist`) | SurfBoard is started early (`exec_log=SurfBoard`) but nothing swaps |
| v18f (`metal46`) | SurfBoard's stacks | SurfBoard waits in `BKSDisplayGetMainScreenInfo` (backboardd's display services) at 510, 610 and 710 s |
| v18h (`metal47`) | backboardd's stacks | backboardd's thread waits on `CVCalibrationOpen` (cvcalibrationd), which crashes again and again |
| v18i (`metal48`) | cvcalibrationd's job left out (`omitted-jobs-surfboard-nocvc`) | SurfBoard gets past display services, then waits on LaunchServices rebuilding its database (810 to 1110 s); wakeboardd composites, but 2304 draws are refused: a 2D texture sampled as a 2D array |
| v19 (`metal49`, `metal50`) | `Texture::isShaped`: a 2D texture samples as a one-layer 2D array | no refusals of that kind; the **first swaps** (8, of two 828x1792 BGRA surfaces) |
| v19s (`metal51`) | `metal_procs=wakeboardd,SurfBoard` | SurfBoard gets a device only after the swaps and draws nothing |

The image for all of these from v18i on: `system-metal-var-surfboard-nocvc.apfs` (made by `build-metal.py --var
--launchd launchd-surfboard-nocvc.plist --omitted omitted-jobs-surfboard-nocvc`).

### The screen is black

- **The swaps reach the screen.** The window server's swaps replace the boot console with a black frame. A snapshot at
  1300 s still shows the console, frozen at 10 s; at 1700 and 2200 s the screen is all zero. The first swap is at about
  1160 s of guest uptime.
- **The surfaces are zero after the GPU is done** (v20, `metal52`, boot-arg `metal_probe=1`). All 164 passes probed into
  IOSurfaces read all zero, alpha included, with every command buffer completed (status 4). That covers 131 of
  wakeboardd's passes into its presented surfaces 1 and 2 (load action DontCare, drawn over whole) and backboardd's
  layer surfaces 5, 7, 9 and 11 (cleared to (0, 0, 0, 0)).
- **The frame is drawn black: the display path works** (v21, `metal53`, the control below).
  - A presented pass cleared magenta with its draws dropped reads back 1024 of 1024 magenta, and at 2200 s the panel is
    entirely magenta (`build/quest/full-metal/fb21-2200.png`, not in the repository). The GPU's writes reach the IOSurface,
    and the swap, the framebuffer driver's copy and the panel all work.
  - With its one draw kept, the same pass reads all zero: wakeboardd's composite writes zeros over the whole frame.
  - Its inputs are backboardd's layers, and those are zero too: a clear to (0, 0, 0, 0) and one draw, each pass.
  - So the question is what backboardd draws into its layers (step 1B).
- **backboardd draws nothing into its layers but a clear** (v22, `metal55`; the probe names each pass's first draw).
  - Each of backboardd's layer passes (surfaces 5 to 15) has one draw: `vertexShaderClearAll+fragmentShaderClearAll`,
    a quad of 4 vertices with no textures, to (0, 0, 0, 0).
  - wakeboardd's composite (`composite_1_layers`, then `composite_2_layers`) samples exactly those surfaces, for example
    texture 0 surface 11 and texture 1 surface 19.
  - The black frame is what the system draws today: backboardd has no scene content. The content of visionOS's shell
    comes from SurfBoard, which gets its Metal device only after the first swap and draws nothing in these boots.
- **The shared event that arrives nil is probably not the cause.** wakeboardd's `cp_swapchain` carries
  `didAllRenderEvent`, which opens, and `didApplicationOnlyRender`. The latter is nil when it is encoded, because no
  application renders, and Apple's path would receive the same nil.

### Boot time

- Measured on the guest's clock with `tools/qemu/quest/boot-times.py`:

  | Boot | backboardd's device | compositor linked | first swap | linking (backboardd, wakeboardd) |
  | --- | --- | --- | --- | --- |
  | v19s | 120 s | 567 s | 1468 s | 83 s, 27 s |
  | v20 | 123 s | 502 s | 1382 s | 89 s, 17 s |
  | v21 | 124 s | 629 s | 1624 s | 112 s, 18 s |

  The linking times summed from the plug-in's lines are 100 to 130 s a boot. Not every compile line carries its time,
  so that is a lower bound, but the warm seed can save minutes at most. The large gap is the 900 to 1000 s from the
  compositor's link to the first swap.
- The first swap follows only after SurfBoard gets past LaunchServices' rebuild of its database. `/var` is a RAM disk,
  so lsd rebuilds the database on every boot.
- In v21 backboardd was started a second time (pid 38, then 116), with no crash line. That happened in none of v19 to
  v20, which had the same image.
- In an older trace (v12, `metal37`), backboardd was still registering RealityKit material assets at 410, 530, 650 and
  770 s. It has not been measured in the current build.
- The stage-cache seed in the payload has 79 stages, of generation `6455b1d1`.

## The plan

Each boot changes one thing: same image, same boot-args apart from the one under test.

### 0. The control (v21: done, the first row of the table below)

v21 (`metal53`) keeps v20's probe and adds two things:

- **Per-pass draw counts:** the draws each pass asks for, and the draws handed to the core. The draw path has silent
  skips.
- **A control on passes into an IOSurface whose load action is DontCare** (wakeboardd's presented frames). By pass
  number n:
  - n % 4 = 0, 1: left alone;
  - n % 4 = 2: cleared magenta, its draws kept;
  - n % 4 = 3: cleared magenta, its draws dropped.

How to read it:

| Dropped-draws pass | Kept-draws pass | Meaning | Next |
| --- | --- | --- | --- |
| magenta | zero | The GPU's writes reach the memory at the real size and stride; the composite writes zero | 1B |
| magenta | magenta | The composite's draws do not cover the frame | 1B |
| zero | any | The GPU's writes do not reach the IOSurface's memory | 1A |

The snapshots also tell whether a magenta frame reaches the panel, which tests `show()`, the copy and scanout.

### 1A. If the GPU's writes are not seen: a small guest test

Extend the `surfaces` test in `tools/guest-metal-api.m`, today a 512x512 surface, with two variants:

- an 828x1792 BGRA surface with the compositor's row stride of 3328 bytes;
- the same at half width and half height, as a control for size and stride.

Each variant:

1. Clear the surface to a colour that is not black.
2. GPU-copy a region into a separate staging buffer.
3. Read both the staging buffer and the surface's own mapping.

This separates "the GPU wrote" from "the CPU sees it", without backboardd and without a 20-minute boot. Presenting the
surface from the test through IOMobileFramebuffer would need a boot without the window server, because backboardd owns
the display. It is worth building only if the test passes and the screen stays black.

### 1B. If they are seen: where the zeros come from

- Check from v21's draw counts whether backboardd's layer passes draw anything. If they do not, wakeboardd is correctly
  compositing nothing.
- The question then becomes what backboardd should draw in this boot. Leads:
  - its three refused pipelines: `vsSplatComposite`/`fsSplatComposite`, and `vsMeshSoftShadowReceiver` twice;
  - the application content that is missing.

v22 (done, see above) names, for each probed pass, its first draw's program and its fragment textures (size, and
the IOSurface under each). That leads from wakeboardd's composite back to backboardd's layers.

### 2. The warm seed: an A/B in one boot (v22: done)

Result (`metal55`, against v21): the plug-in's linking time went from 130 s to 39 s (backboardd 112 to 38 s,
wakeboardd 18 to 1 s). The compositor was linked at 518 s and the first swap came at 1424 s, inside the range of the
earlier boots. The seed works and is worth keeping, but it does not move the first swap: that is gated by step 3.
v22's first run stopped after 3 minutes with no error; `metal55` is a second run of the same payload.

v22 has the 144-stage seed (`metal-cache-seed-144`, `build-var.py --seed`), the probe that names draws, and SurfBoard's
stacks every 100 s from 700 s. None of the three changes what is drawn.

v21 is the A side: the 79-stage seed. v22 is the B side: the same payload with a seed of 144 stages, 65 more than v21's,
of the same generation. Those 65 were checked for structure and found the same across two boots, once the pointers the
loader replaces are set aside. 40 more stage names are left out until they are validated.

- Put the seed in the repository's build tree, beside `metal-cache-seed`.
- Give `build-var.py` a `--seed DIR` option, as `build-metal.py` has `--omitted`.
- Confirm that v22 differs from v21 only in the ramdisk and its size.

Measured on the guest's own clock, the `tl:` lines' microseconds beside each event:

- when the compositor is linked;
- when SurfBoard gets its device;
- the first swap;
- the time spent compiling stages, from the log.

### 3. From the compositor to the first swap

The suspect is LaunchServices' rebuild of its database, not wakeboardd. **Confirmed by v22:** SurfBoard's main thread
is in the same place at 710, 810, 910, 1010, 1110, 1210 and 1310 s: `FBSApplicationLibrary _load` →
`-[LSApplicationWorkspace addObserver:]` → `LaunchServices::DMFSupport::reloadAllPolicies` →
`LaunchServices::Database::Context::_get` → `_LSContextInitCommon`, waiting on a lock while lsd builds the database.
At 1410 s it has 15 threads and is past it; the first swap follows at 1424 s.

1. **Measure.** In v22, take SurfBoard's stacks from 700 to 1100 s (`ustacks=SurfBoard`) and set them against the first
   swap.
2. **Fix, if confirmed.** Put lsd's database, as a booted guest leaves it, in the `/var` payload. `build-var.py` already
   carries 11 MB of files into it. That could save up to 15 minutes per boot.
3. **RealityKit's material registration in backboardd.** Take backboardd's stacks again in the current build before
   changing anything.

Not on the plan:

- **Lower shader precision:** it does not explain the time wakeboardd sits idle.
- **Lower resolution:** it saves GPU time only once rendering runs.
- **KVM:** the Quest's shell has no `/dev/kvm`.

## Seeing the boot

- **Boot.** `run.sh` (`tools/qemu/quest/run-full.sh` on the Quest), or `run-mon.sh`, the same with the QEMU monitor on
  TCP port 45555:

  ```
  env SMP=4 ESP=esp-hmd2 PAYLOAD=payload-vN.bin SYSTEM=IMAGE.apfs HOSTMEM=2048 CAPTURE=1 RUN=2400 sh run-mon.sh
  ```

- **Payloads.** `build-var.py` makes them; a boot-arg-only variant changes only the `cmdline` item. Boot-args used for
  this work: `exec_log=NAME`, `ustacks=NAME ustacks_at=S ustacks_ms=MS ustacks_count=N`, `touch_lat=1`, `metal_probe=1`,
  `metal_cache_dump=1`.
- **Watching.** `tools/qemu/quest/watch-log.sh` follows a log live. `tools/qemu/quest/boot-until.sh` waits for the
  compositor and pulls the log. `components/metal/plugin/tools/metal-cache-from-log.py` takes a seed out of
  `metal_cache_dump=1` logs.
- **The screen.** `display.ppm` never fires: the guest shows a virtio-gpu 2D resource, and the capture patch hooks
  DMA-BUF flushes. The monitor's `screendump` answers "no surface" under egl-headless. What works is saving the guest's
  framebuffer through the monitor and converting it to a PNG:

  ```
  (sleep 1; echo 'pmemsave 0xfc7a0000 0x1d4c00 "/data/local/tmp/hakios/full-metal/fb.raw"'; sleep 2) | nc 127.0.0.1 45555
  ```

  That is 800x600 BGRX, with no header. Convert it with
  `ffmpeg -f rawvideo -pixel_format bgr0 -video_size 800x600 -i fb.raw fb.png`.
