# GLES window test

This program checks the window platform of Mesa on Vali on a Raspberry Pi
board, and with Mesa's software renderer on QEMU. It opens a window on display output 0 with EGL, draws moving frames
with GLES 2 and shows them with `eglSwapBuffers`. It is W8 of
[the window design](../../../docs/mesa-egl-window-design.md). It prints its
results on the serial console.

The program never goes into a normal system image. Test scripts put it into
an image of their own.

## The picture

The window has the mode that the monitor prefers, for example 1920x1080 at 60 Hz. Each
frame has a background in one colour, a square
of 128 pixels in each corner, and a white triangle in the middle row. The
triangle points up and moves 8 pixels to the right with each frame. At the
right end it starts again at the left.

| Corner | Colour |
| --- | --- |
| Top left | red |
| Top right | green |
| Bottom left | blue |
| Bottom right | yellow |

So a wrong picture shows at a glance:

- Blue and yellow at the top, and a triangle that points down: the picture is
  upside down.
- Green at the top left: it is mirrored.
- Blue at the top left and red at the bottom left, with cyan at the bottom
  right: red and blue are exchanged.

A run has two rounds. Each one starts EGL, makes the window, draws, and ends
the window and EGL again. The second round shows that everything can start
again. What a person sees:

1. A short black picture.
2. The triangle on dark blue (`0x203050`). It moves slowly for about 1.5 seconds,
   because the pixels of the first 8 frames are read back, and then smoothly
   for 10 seconds.
3. A short black picture, and then the triangle on dark blue from the left
   again, slowly for 1.5 seconds and smoothly for 1 second. This is the new
   window of round 1.
4. The screen goes off for a moment. A monitor may show that it has no signal.
5. The triangle on dark red (`0x502030`), slowly for 1.5 seconds and smoothly
   for 5 seconds.
6. The screen goes off, may show a short black picture, and stays off.

## Files

| File | What it holds |
| --- | --- |
| `gleswindow.c` | The steps of a round: EGL, the window, the scene, the frames with their checks, the release and the summary line. |
| `window_scene.c`, `window_scene.h` | The places and colours of the picture, and the pixels that are checked. Nothing in them calls EGL or GLES. |
| `display_mode.c` | Asks the display service for the mode of the window. Only the Vali program has it. |
| `gleswindow.h` | What the steps share with the two entry files. |
| `main_vali.c` | The Vali entry: a service, its lines go to the system log. |
| `main_host.c` | The Linux entry for the host tests: lines go to stdout. |
| `testing/target/displayclient` | The search for the display driver and the calls of a display session, shared with `displaytest`. |
| `gleswindow.yaml` | The service manifest, with the path `/service/gleswindow` and the capability `display-control`, which `displaytest.yaml` has as well. |

## Output

Every line starts with `gles-window:` and is at most 255 bytes long. The last
line is the summary:

```
gles-window: PASS
gles-window: FAIL at round <n> <step>: <reason>
```

The steps, in order: `display`, `initialize`, `sync-values`, `choose-config`,
`create-context`, `create-window`, `make-current`, `refresh-rate`, `renderer`,
`build-scene`, `check-frames`, `timed-frames`, then `new-window` in round 1, or
`terminate-current` and `start-again` in round 2, and `release`. The summary
names the first step that failed. The release runs after a failed step too.

- `initialize` tries `eglInitialize` again for up to 10 seconds, because the
  drivers may still start during boot. Each failed try logs one warning.
- `refresh-rate` reads the refresh rate of the window. EGL does not tell it, so the program
  asks the display service itself. It opens a read-only session, which needs no capability,
  reads the list of modes with `get_output` and `get_mode`, and closes the session. The EGL
  platform gives a window the mode that is marked as preferred, and mode 0 when none is. So
  the program takes the mode of the window's size with the mark, and otherwise the first of
  that size. The line is `gles-window:
  round <n>: refresh-rate: ok, mode <n> is <width>x<height> at <rate> mHz`. When the service
  does not tell the rate, the program writes the warning `gles-window: round <n>:
  refresh-rate: not known, <step> failed: <status>, going on with 60000 mHz` and goes on.
  This step cannot fail the test. The rate is read once in each round, as a window keeps its
  mode.
- `check-frames` draws 8 frames. After each one it reads 16 pixels back with
  `glReadPixels`, before the swap: the four outermost pixels of the picture, the
  corner squares, the first and the last row, and pixels in and next to the
  triangle. This also shows that a CPU read of a window buffer returns what the
  GPU drew. Each of the 16 reads takes about 12 ms on a Compute Module 5 and 37
  ms on a Raspberry Pi 4, so these frames are slow: the V3D cannot sample a
  picture in raster order, and the driver first copies the whole picture into a
  tiled image with the CPU, for every read. A wrong pixel is named, for example
  `frame 0: the top left square at (64,64) is 0x0000ff, expected 0xff0000`.
- `timed-frames` draws for 10 seconds in the first round and for 5 seconds in the second.
  At 60 Hz these are 600 and 300 frames, at 30 Hz 300 and 150.
  Each line holds ten frames: their numbers, the sequence numbers of the
  display, and the time of each one in milliseconds, from the display's own
  clock. With the software renderer the step draws 60 frames in each round, see below.

- `new-window` destroys the window and makes it again, with the same context. The
  first 8 frames of the new window are checked as in `check-frames`, and one
  second of frames follows. The line gives the time from the old window to the new one.
- `terminate-current` calls `eglTerminate` while the window is current. The next
  `eglSwapBuffers` must fail with `EGL_NOT_INITIALIZED`. `eglReleaseThread` then
  ends the window and closes the display.
- `start-again` opens the display once more and makes a window. So the step
  before did close it.

The lines of a pass that belong to these steps:

```
gles-window: round 1: new-window: ok, made again after <n> ms, <n> frames shown
gles-window: round 2: terminate-current: ok, the display closed after <n> ms
gles-window: round 2: start-again: ok, a new window after <n> ms
```

After each swap the program asks EGL for the newest picture that the display
took (`eglGetSyncValuesCHROMIUM`). When a swap returns, the display must have
taken every frame before it. It may have taken the frame of this swap as well,
when the system was busy and held the program up inside the swap. So a swap can
see no new frame, one, or two. The test fails when

- the display took fewer frames than that, or more than were drawn,
- the sequence did not grow by one for each new frame,
- the time of the pictures did not go forward, or
- the mean time of a frame is below 96 percent of a refresh or above one and a half
  refreshes. At 60 Hz these are 16 ms and 25 ms, at 30 Hz 32 ms and 50 ms.

When a swap saw two frames, their line gives each of them half of the time.

With Mesa's software renderer the mean time has no upper limit, see the next section.

A frame that took more than one and a half refreshes is counted as late. Late frames alone do not
fail the test, because other programs also use the processor during boot.

## With the software renderer

The `renderer` step looks for `llvmpipe` in `GL_RENDERER`. A CPU then draws the frames, and how
long that takes says nothing about the window. So two things differ:

- `timed-frames` draws 60 frames in each round, at every refresh rate.
- The mean time of a frame has no upper limit. The lower one stays, as it shows that the
  display sets the pace. A failure reads `a frame took <n> us on average, expected at least <n>
  us at <rate> mHz`.

Every other step, line and limit is the same. With the V3D nothing changes.

## What to look for from other programs

- `graphics-v3d-hardware: MMU fault`: must not come. A picture of 1920x1080 has 1080
  lines, which is no whole number of the GPU's 64 line tiles, and its memory
  ends with its last row. The GPU addresses behind it are not mapped: the V3D
  module gives each buffer whole units of 128 KiB, which leaves 92 KiB unused
  behind the picture, and the 8 lines that are missing to a whole tile take
  60 KiB. So a write past the picture is a fault, and the V3D module logs it.
- `display: image <n> of session <n> is shown on output 0 before job <n>
  ended`: must not come. The display module would have shown an unfinished
  frame.

## Building it and putting it on a board

The program needs Mesa DLLs that were built with `-Dplatforms=vali`
(`docs/graphics-mesa-build.md`):

```sh
python3 testing/gleswindow_build.py --mesa-build build/mesa-aarch64-dll \
    --output <new directory>
python3 testing/sdtransfer_image.py --program gleswindow \
    --build build/<rpi build> --prebuilt <new directory>/gleswindow.run \
    --runtime-dir build/mesa-aarch64-dll/src/egl \
    --runtime-dir build/mesa-aarch64-dll/src/mesa/glapi/es2api \
    --runtime-dir build/mesa-aarch64-dll/src/gallium/targets/dri \
    --runtime-dir build/valisdk/aarch64/bin --output <image>.img
```

A run on QEMU's generic AArch64 machine with llvmpipe, which must end with `gles-window: PASS`
and is described in BUILDING.md:

```sh
python3 testing/gleswindow_software_boot.py --build build/<generic arm64 build> \
    --mesa-build build/mesa-aarch64-llvmpipe-s3 --output <new directory> \
    --firmware <UEFI code image> --firmware-vars <UEFI variables>
```

A run on QEMU's `raspi4b` machine, which has no V3D and no display:

```sh
python3 testing/gleswindow_boot.py --build build/<rpi4 build> \
    --program <new directory>/gleswindow.run --output <another new directory>
```

The last line there is `gles-window: FAIL at round 1 initialize:
eglInitialize failed after <n> ms and <n> tries, EGL error 0x3001
(EGL_NOT_INITIALIZED)`.

## Host tests

- `testing/egl-window/egl_window_test.py` runs the program on the real EGL
  platform, the real display client and the real display-common, with a
  stand-in for GLES 2, and checks a pass and runs with something wrong. The program's
  read-only session runs against display-common too, at 60, 50 and 30 Hz. The rules for the
  software renderer are tested there as well.
- `testing/gleswindow_test.py` runs the program's GLES code on the host's own
  OpenGL ES library.
