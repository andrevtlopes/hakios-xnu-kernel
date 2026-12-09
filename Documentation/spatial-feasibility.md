# Spatial visionOS: where the eye images and the head pose come from

Phase 7 of the [roadmap](roadmap.md). The question is whether visionOS can draw its spatial interface without the Vision
Pro's tracking and display hardware, and if not, which single process has to be fed instead. This page holds what the
visionOS 27.2.1 system libraries show (`build/visionos27/firmware/rootfs` and its dyld shared cache, read with `ipsw`
and `strings`). Nothing here has been observed running yet.

## The compositor is one daemon: wakeboardd

`/usr/libexec/wakeboardd` ("WakeBoard") composites every eye image the headset shows. It starts at load and is kept
alive. Its Mach services:

| Service | Role (from its name and the framework's symbols) |
| --- | --- |
| `com.apple.wakeboard.hmdpresentable.owner`, `.postprocess`, `hmdpresentableserver` | apps and the system hand it their layers |
| `hmdproperties`, `hmdsystemsetter` | display properties, system settings |
| `watchdog`, `com.apple.wakeboardd.system` | health and system control |

It links `wakeboard`, `CoreComposite`, `CompositorNonUI`, `ARKitCore`, `AppleCCPUSupport`, `AppleDCPDisplayService-DISPFW`,
`IOMobileFramebuffer`, `VirtualDisplay`, `RealityCamera`, the `Polaris*` frameworks, `SituationalAwareness`,
`CVCalibration`, `CorePrescription`, `AppleMSG`, `libDisplayWarpSupport`, `IOGPU` and `Metal`.

## Where its head pose comes from

From the R1 coprocessor ("Bora"), through `AppleCCPU`: wakeboardd's strings include "Vio Pose", "Cannot open AppleCCPU:
%#x", "Bora fault" and "Bora Warper". The lens distortion and the warp meshes also run on Bora. The kernel side is
`AppleConvergedIPCBoraControl`, which `realitycoprocessorloaderd` waits for (an IOKit match). The tracking daemons
`arkitd` and `realitycamerad` are limited to N301/N301a hardware (`LimitLoadToHardware`). `fusiond` is present.

Things that make a substitute possible:
- **Pose modes.** wakeboard knows 6DOF, 3DOF, Headlock and Invalid, with "BadPose" and "StalePose". Headlock and 3DOF
  are fallbacks it already handles.
- **One shared-memory channel to clients.** Apps get the pose, the calibration and the gaze from wakeboardd in
  `RTHMDClientSharedData` (`RTPose`). Eye tracking is optional: the size is
  `WBHMDToClientSharedMemorySize(supports_eye_tracking, is_remote_client)`.
- **A test mode.** The entitlement `com.apple.private.wakeboard.test.command`, `isInTestMode`, `WBHMDSetTestMode`,
  `disabled_compositor_rendering` and `disabled_frame_repeat_panic`.
- **A per-eye output tap.** `WBDisplayTap` gives the composited image of one eye as an IOSurface
  (`SetCompositedEye`, field of view, resolution, stereo rectification).
- **External and remote points of view.** `StartExternalPointOfView`, `InvalidateExternalPointOfViewConnection`, a
  "simulator" mode in wakeboard; SurfBoard has the launch event `RemoteCompositorServer.RenderSession`, and
  `CloudXRKit` and `RemoteCompositorServices` exist.

`backboardd` imports `RealitySimulation`. That is the spatial system-scene manager (passthrough breakthrough, the
headlock assertion, `DisplayRevealValidHeadPoseTimeout`), not a source of fake poses.

## Options

| Option | Verdict |
| --- | --- |
| Emulate Bora, AppleCCPU, AppleMSG and the DCP display in the kernel | Impractical: undocumented protocols and firmware |
| **Inject a library into wakeboardd** (the injection tooling already exists) | **Recommended.** Replace the AppleCCPU pose source with the host's OpenXR pose; stub the Bora warp and the DCP display; send each eye's composited image (or `WBDisplayTap`'s) to the host as an OpenXR projection layer. OpenXR does its own distortion and reprojection, so the Bora warp is not needed |
| Replace wakeboardd with our own `hmdpresentable` server | Possible, but its client protocol is large and private |
| Read the visionOS Simulator runtime | Worth doing: it shows how Apple runs the compositor without Bora. Not installed on this Mac (about 8 GB) |

## Open

1. Does wakeboardd start in the headless boot with the Vision Pro identity, and where does it stop without AppleCCPU?
   The serial log shows only processes that print; the boot-args `exec_log=`, `cputop=`, `errtrace=` and `ustacks=`
   ([boot-args.md](boot-args.md)) can show it. Not yet run.
2. What the visionOS Simulator substitutes for Bora and the DCP.
3. The display size and refresh rate wakeboardd expects for each eye.
