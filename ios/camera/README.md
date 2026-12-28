# ISP.mediacapture (the cameras)

iOS 27.2's capture stack (cameracaptured, CMCapture) makes its camera device with a function from a bundle in
`/System/Library/MediaCapture/`, picked by the camera driver service there is: `AppleH16CamIn` gives
`H16ISP.mediacapture` and `H16ISPCaptureDeviceCreate`, ..., `AppleCamera` gives `ISP.mediacapture` and
`ISPCaptureDeviceCreate`. Our kernel publishes `AppleCamera` (`xnu/ios27/xnu12377-camera.diff`, SweetCamera.cpp;
boot-arg `sweetcamera=0` leaves it out) and this is our `ISP.mediacapture`.

`camera_device.c`, `camera_isp.c`, `camera_isp.h`, `hakios.camera.h`: HakiOS's FigCaptureDevice (MIT,
`LICENSE.HakiOS`), from [wardevsa/ios-a5xelte](https://github.com/wardevsa/ios-a5xelte) `herolte` `gpu/camera/`
(commit d0da131), itself from danstronics/ios-s9plus-exynos. Changes marked "Note SWEET":

- 27.2's classes, as CMCapture's own CMIOExtensionFigCapture{Device,Stream} lay them out: the stream class is
  version 3 with a fourth function (EnqueueReactionEffect, refused here); the device class is used at version 1.
- The back and front cameras' formats by D73/AVCaptureSession.plist (Photo 4224x3024 and Video-30 4224x2640 at
  the back, 4032x3024 and 4032x2528 at the front).
- Frames from the kernel's `/dev/hakios-camera` when it has one (our `sweet_camhw.c`: the rear main camera, IMX586,
  4000x3000 RAW10, sensor 1), through `camera_source.c`; otherwise, and for the front camera (the kernel answers
  ENODEV to HAKIOS_CAMERA_SENSOR 2), and when `/var/tmp/sweetcam.synth` exists, from `synth_camera.c`: RAW10 at
  1600x1200, 30 a second, colour bars (back) or a chequer (front) with a bright square moving across, through the
  same ISP code (exposure, white balance, scaling) as a real sensor's.
- Its log goes to the unified log ("hakios: camera: ..."; `oslog -t 30 > /var/root/all.log`, unfiltered: the process filter
  catches nothing, and cameracaptured's sandbox refuses a log file).
- `capture_hooks.c`: HakiOS's inject.c replacements, made by this bundle's constructor inside cameracaptured (no injection
  needed): the portrait filter's prewarm skipped (CoreImage asks our Metal for function reflection it does not give, and
  cameracaptured died of SIGTRAP), video stabilization off, the audio source's 'nope' swallowed, its sample generation
  skipped, empty sample buffers not passed on, GNR passed through, filter thumbnails unprepared, photo quality at most speed.

Build (macOS, Xcode):

    sh userland/camera/build.sh     # -> userland/out/ISP.mediacapture

Install on a phone, all of it (this bundle, PAC-lowered; the lens program; the camera profile; cameracaptured's launchd job, which
our roots leave out; its idle memory limit): `ProjectRelish/scripts/ios/camera-install.sh PHONE_IP`, then a reboot.

2026-12-24: the preview's pictures come from tables (quick_line) and NEON (nv12_pair), the same bits as before in about a third of
the time; the turn to the portrait screen runs in bands over the processors.

2026-12-25: `camera_gpu.m`, `camera_gpu.metal`, `camera_gpu_shared.h`: the moving picture and the preview's turn on the GPU, the same
picture as the processors' (bit for bit at a cell a pixel; blended ones within a few steps); they still draw it where the GPU cannot
(lens shading, a colour matrix, no kernel). Photographs stay on the processors. Building needs Xcode's Metal compiler.
A frame's pictures and the preview's are one command buffer; the worker reads and measures the next frame meanwhile, and a second
thread (`giver`) waits for each and gives it to the graph, two on their way at most. The kernels read the frame as a texture (the
a6xx's texture cache), 4 of its lines to a row; for that its lines begin on a page. The Preview Scaler's hook takes the finished
preview (`sweet_camera_take_preview`). The first version waited for three command buffers a frame, each behind the window server's.

2026-12-26 (kernel relish77, to test): four streams: the ultra-wide ("Back Ultra Wide Camera") and the telephoto ("Back Telephoto Camera") as cameras of
their own, with the back camera's stream formats and what the plist says differs. The kernel still gives one sensor's frames at a time. The
back camera's stream takes the telephoto by itself from 2.5x zoom (`lens_wanted`): iOS sees one camera all along. With an older kernel, or the file
`/var/tmp/sweetcam.two`, there are the two streams as before. `camlens.c` is a test without iOS's camera (`ProjectRelish/scripts/ios/camera-lens-test.sh`).

The Camera app's 0.5x (2026-12-26, to test): apps are offered "Back Triple Camera" as well. Inside the camera service it is a second "Back Camera"
source over the same stream (`combined_sources` in `capture_hooks.c`); apps are given a triple camera's attributes (`combined_attributes`). While a session
of it runs, the zoom counts from the ultra-wide: 1 is all of it, 2 the main camera's picture, 6 the app's 3x (`lens_wanted`, `lens_zoom`). iOS's kept list of
sources is taken away after each start, because with it this file would be loaded too late.

Focus (`af_frame`): by contrast, on the back cameras. It answers iOS 27.2's own focus control (FigImageControl_Focus): AFStatus, AFStable,
FocusPeakSumArray and FocusNowCommandID in every frame's metadata, without which it never took a focus for done and asked for no second
one; all the windows of AFWindowParams, not the first of its 4x4; FocusNow with LockAfterFocus for a tap; ManualFocusNow for a
lens position an app gives (Camera itself has no such control).
The motor is a chip of its own (LC898217XC or AK7374, by module; the kernel asks which at power-up and says "focus motor: ..."), not
the stabilizer LC898124EP3 the kernel sent the positions to before relish69: the lens never moved on the 7T Pro 5G.
2026-12-25: the search goes coarse to fine (the travel by coarse contrast, then two climbs by finer ones), and a place counts only in a
frame exposed after the lens came to rest. A tap takes about 2 s. The first
time, the stabilizer is compared on and off there (`ois_look`; relish70's kernel, HAKIOS_CAMERA_OIS) and the sharper way kept while
cameracaptured lives. `isp_sharpness` takes
the pixels' noise off (from the two greens of a cell); of a place's two frames the sharper counts; after the last climb a lens less
than 0.6 as sharp as it was there climbs again, twice at most. The log's line
"focus: the lens at" lists the places looked at with their sharpness, a stage after each `|`.

iOS's own photo processors (2026-12-26): CMCapture sets them all up at each start to have their GPU programs built early. Our photographs do not go through
them, so on that queue their bundles are said not to exist (`file_exists` in `capture_hooks.c`), which is how CMCapture leaves one out.

The main camera's focus pixels (2026-12-26, to test; `camera_pd.c`): the kernel (relish80) gives the IMX586's 992x1488 picture of them after the frame to a read
that has room for it (`cam_read_both`; `pd_stride` and `pd_lines` in the frame's header). `pd_measure` finds how far the two halves' pictures lie apart, `pd_learn`
takes from an ordinary search what a step of the lens is worth, and `AF_PHASE` in `af_look` goes there in one move. Without them everything is as before.
