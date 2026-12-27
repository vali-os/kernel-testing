# GLES compose test

This program measures what the drawing of a compositor costs on a Raspberry Pi
board. It opens a window on display output 0 with EGL, draws desktop scenes with
OpenGL ES 3.0 and prints one line of numbers for each scene on the serial
console. It is part of stage 9.0 of [the Vioarr design](../../../docs/vioarr-design.md).

All drawing goes through the canvas of the Vioarr server
(`core/engine/vioarr_canvas.c` in the Vioarr checkout). The build takes that file
as it is. So a run also shows whether the V3D takes the server's two shader
programs.

The program never goes into a normal system image. Test scripts put it into an
image of their own.

## The scenes

The screen has the mode that the monitor prefers, 720x480 at least. The pixels
of every surface lie in shared memory of its own, as those of a client would, and
reach the GPU through `vioarr_texture_update`. Every window is 600x400 and has a
shadow.

| Scene | What it shows | Upload in every frame |
| --- | --- | --- |
| `idle` | the background alone, in the size of the screen | none |
| `desktop` | the background, 6 windows that overlap, one of them translucent, and a cursor of 32x32 | none |
| `terminal` | as `desktop` | the whole window on top, 600x400 |
| `part` | as `desktop` | one line of the window on top, 600x20 |
| `full` | as `desktop` | the whole background |
| `moving` | as `desktop`, and the window on top and the cursor move in every frame | none |
| `many` | the background and 24 windows in a grid, each one half over the next | none |

A person sees squares in two dark blues, windows with a title bar and blocks in
place of text, and a small white triangle as the cursor. In `terminal` the window
on top flickers between two colours, in `part` its lines change colour one by one
from the top, and in `full` the background flickers. That is intended: every
upload brings pixels that differ from the ones on the screen.

On a screen of 1920x1080 the grid of `many` is 180 pixels wider than the screen.
Its left and right windows are cut off a little.

The program holds both pictures of an upload from the start, so painting them is
not in the numbers.

## Output

Every line starts with `glescompose:` and is at most 255 bytes long. The program
waits for 15 seconds first, because the boot uses the processor too. A pass looks
like this, with other numbers:

```
glescompose: waiting for 15 seconds until the system is quiet
glescompose: started, 7 scenes in the window of output 0
glescompose: window: 1920x1080 at 60000 mHz
glescompose: gl: vendor: <text>
glescompose: gl: renderer: <text>
glescompose: gl: version: <text>
glescompose: gl: shading language: <text>
glescompose: canvas: ok, the texture and the shadow program compiled
glescompose: idle: 300 frames, average <n> us, longest <n> us, <n> late, job gap <n> us
glescompose: desktop: 300 frames, ...
glescompose: terminal: 300 frames, ..., job gap <n> us, upload average <n> us, longest <n> us, finished <n> us, longest <n> us
glescompose: part: ...
glescompose: full: ...
glescompose: moving: ...
glescompose: many: ...
glescompose: PASS
```

The last line is `glescompose: PASS` when every scene ran and the canvas reported
no GL error. Otherwise it is `glescompose: FAIL at <step or scene>: <reason>`, and
the scenes after the failure do not run. The numbers decide nothing. The steps
before the scenes are `display`, `context`, `window`, `gl`, `canvas`, `surfaces`
and `second job`, and the one after them is `release`.

A line of the canvas starts with `[vioarr_canvas`. It names the shader that did
not compile, with the message of the driver, or the GL error.

When the display service does not tell the refresh rate, the program writes the
warning `glescompose: refresh rate: not known, ...` and goes on with 60 Hz. That
only changes which frames count as late. The code that asks for the rate is the
one of the GLES window test (`testing/target/gleswindow/display_mode.c`), so a
warning of that code has `gles-window:` in the middle.

## How to read the numbers

All times are in microseconds. At 60 Hz a refresh is 16667.

**average, longest, late.** The time from one `eglSwapBuffers` that returned to
the next one. The swap waits for the display, so a scene that keeps up has an
average of one refresh. An average of about two refreshes means that the board
shows every second picture. A frame is late when it took longer than one and a
half refreshes.

**upload average, longest.** The time inside `vioarr_texture_update` alone.
**finished, longest** is the same time with a `glFinish` after the upload. If it
is much longer than the first number, the driver has put a part of the work off.

The uploads are measured in 60 frames of their own, after the 300 frames whose
times are measured. The two are apart because a `glFinish` makes the processor
wait for the GPU. A server never does that, and with it the frames would take
longer than they do in a server. Without it nobody knows whether an upload is
complete when the call returns. One more `glFinish` before each upload waits for
the frame before, so that this wait does not count as upload.

An upload into a texture that the GPU still reads can take longer than this
number. The frame times of the scene hold that case.

**job gap.** The longest time between two wake-ups of a second job, which sleeps
for 1 ms in a loop on the same execution unit. A Vali program has one execution
unit, and a job gives it away only when it waits. The message loop of a server
would stand still for as long as this number says.

- A small number is a few thousand microseconds, far below a refresh. The swap
  lets other jobs run while it waits. One execution unit is enough for a server.
- A large number is near a refresh or above it. Something held the unit. If the swap
  never gives the unit away, the second job does not run at all, and the number is
  the length of the whole measurement, about 5000000 at 60 Hz.

`idle` is the scene that answers this for the swap, as the program does almost
nothing else there. In the scenes with uploads the gap also holds the upload
itself, which is work of the processor and never lets another job run. Compare
the gap of `full` with its upload time before you blame the swap. `not known`
means that the second job ended early, and a line before says why.

## Files

| File | What it holds |
| --- | --- |
| `glescompose.c` | The order of the test, and the measurement of a scene. |
| `scene.c`, `scene.h` | The scenes: places, uploads and the colour of each pixel. |
| `measure.c`, `measure.h` | The numbers of a scene. |
| `window.c` | The EGL window. |
| `surfaces.c` | The shared memory and the textures. |
| `wake_job.c` | The second job. |
| `glescompose.h` | What the files share with the two entry files. |
| `main_vali.c` | The Vali entry: a service, its lines go to the system log. |
| `main_host.c` | The Linux entry for the host test. |
| `glescompose.yaml` | The service manifest, with the capability `display-control` as `gleswindow.yaml` has it. |

## Building it and putting it on a board

```sh
python3 testing/glescompose_build.py --mesa-build build/mesa-aarch64-dll \
    --output <new directory>
python3 testing/sdtransfer_image.py --program glescompose \
    --build build/<rpi build> --prebuilt <new directory>/glescompose.run \
    --runtime-dir build/mesa-aarch64-dll/src/egl \
    --runtime-dir build/mesa-aarch64-dll/src/mesa/glapi/es2api \
    --runtime-dir build/mesa-aarch64-dll/src/gallium/targets/dri \
    --runtime-dir build/valisdk/aarch64/bin --output <image>.img
```

`--vioarr` names the Vioarr checkout when it is not the directory next to this
repository. The script stops when a file of the canvas changes during the build.
One program serves the Raspberry Pi 4 and the Compute Module 5.

## Host test

`testing/glescompose_test.py` checks the scenes and the numbers, and runs the
whole program on the host's own OpenGL ES library with a pbuffer in place of the
window. It compares the last picture of each scene with one it puts together
itself. The time in that run is a model, so the numbers in the log are known in
advance and a busy host does not change them. It also runs the program with one
fault at a time. `--mutation-check`
puts faults into the program and expects the test to fail. `--pictures` saves the
pictures.
