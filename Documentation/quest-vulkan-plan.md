# Quest 3 guest Vulkan roadmap

The goal is for a Vulkan application running under XNU in QEMU on the Quest 3 to render on the Adreno 740 and present successive frames through standard Vulkan calls. Success means the app can discover a display, create a surface and swapchain, acquire images, draw, present, and exit cleanly. The first target is QEMU scanout 0. Showing that output inside the headset is a separate milestone with its own acceptance test.

## Verified baseline

| Capability | Evidence on Quest 3 |
| --- | --- |
| Guest buffer allocation, mapping, submission, and fence completion | Two independent guest processes each completed four 1 MiB fill-and-copy rounds and verified every word. |
| Live shader compilation and drawing through Turnip | The guest submitted fresh draws and checked the rendered triangles. The first two QEMU captures matched the reference pixel for pixel. |
| Double buffering and cleanup | Scanout followed A → B → A, then returned to the console. Both buffers were released and a subsequent allocation reused a retired slot. The third frame was checked by guest readback and QEMU trace. |

The original checkpoint is `e23c27e` on `quest3-chainload`. That probe uses private presentation hooks. The standard Vulkan backend also uses one client, one submit queue, and synchronous GPU completion. Build instructions, capture comparisons, and test modes are in the [QEMU guide](qemu.md#live-turnip-in-the-xnu-guest).

## Milestones

| Milestone | Result |
| --- | --- |
| 1 · Display surface | **Verified.** The standard Vulkan loader enumerated scanout 0, its plane, and its configured 800×600 mode. Surface capabilities reported the same extent. |
| 2 · Swapchain | **Verified.** `vkdisplay` used `vkAcquireNextImageKHR` and `vkQueuePresentKHR` to alternate GPU-cleared frames. The first two QEMU captures matched red and green pixel for pixel. The backend uses Mesa’s common WSI buffer copy and keeps the current image unavailable until the next successful presentation. |
| 3 · Lifecycle | **Verified.** Two fresh processes each recovered from an injected partial allocation failure, presented eight frames, and replaced a live swapchain. Acquisition from the retired swapchain returned `VK_ERROR_OUT_OF_DATE_KHR`. QEMU recorded restoration of the console when each process finished. |
| 4 · Independent application | **Verified.** A clean Mesa extraction built with the pinned dependencies. Khronos `vkcube` from Vulkan-Tools 1.4.335 rendered 90 frames on the Adreno 740 using only standard Vulkan APIs. The solid-color run measured 39.7 ms median from queue submit through present across 16 frames, including software FIFO pacing. |
| 5 · Headset preview | **Implemented and checked through the USB endpoint.** The Quest browser launch succeeded. The preview run presented 48 frames and the HTTP endpoint delivered the expected color changes across swapchain recreation. It also delivered three distinct cube frames during the independent run. The device returned no usable headset screenshot, so visual confirmation inside the headset is still pending. |
| 6 · On-device browser preview | **Verified on Quest loopback.** The local server delivered six distinct, complete 800×600 cube frames with no ADB reverse mapping on the preview port. The 900-frame run used the Adreno 740 and restored the guest console. Quest Browser accepted the URL. Visual confirmation inside the headset is still pending. |
| 7 · Preview playback rate | **Verified at the HTTP and canvas stages.** During a Quest cube run, a test client read 100 complete frames at 19.3 frames/s and instrumented desktop Chrome drew 100 frames at 18.9 updates/s. Both measurements used the Quest server through temporary USB port forwarding. After the demo stopped, Chrome drew the final capture once and received ten bodyless responses during the idle check. |

## Test modes

The payload argument `virtio_gpu_vulkan_test=2` runs the standard swapchain and recovery checks. Mode 3 runs the longer solid-color preview. Modes 4 and 5 run the optional `vkcube` bundle for 90 and 900 frames respectively. These modes use the same fixed-size RGBA scanout surface. The browser samples the latest capture on Quest loopback or through the USB fallback. These checks measure frame delivery to HTTP, with headset display latency still unmeasured.
