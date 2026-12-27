# EGL platform tests

Host tests of the EGL platform `vali` of Mesa
(`librt/mesa/src/egl/drivers/dri2/platform_vali.c`, W1 of
[the window design](../../docs/mesa-egl-window-design.md)) and of the board
program `testing/target/gleswindow`.

```sh
systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \
    python3 testing/egl-window/egl_window_test.py --mutation-check
```

`--only <fault> ...` runs single faults.

## What is real and what is not

| Part | In the test |
| --- | --- |
| The EGL API, `src/egl/main` | Real. The tests call `eglInitialize`, `eglSwapBuffers` and the others. |
| `egl_dri2.c`, `platform_vali.c` | Real, compiled as if for Vali. |
| The display client, `src/vali` | Real, except the Vali IPC link. The transport is the one of `testing/graphics/display`. |
| The display service, `modules/graphics/display-common` | Real, with the test backend of `testing/graphics/display`. It refuses a list while one is pending, as bcm-display does, and shows a held frame when its jobs ended. |
| The DRI frontend, the V3D driver, the device layer (`gallium_dri.dll`) | A stand-in, `dri_frontend.c`. The frontend needs most of Mesa. The driver's import and the device layer have their own tests in `testing/graphics`. |
| The graphics service | A model in `machine.c`: request IDs, and jobs that end after a number of refreshes. |
| The display session of the board program, `testing/target/displayclient/display_session.c` | Real, with its own connection to the display service. So the service refuses what it refuses to a read-only session. `display_host.c` stands in for deviced and for the program's IPC client. |
| GLES 2 | A stand-in, `gl_standin.c`, for the board program only. |
| The clock | A model. One refresh passes when the client waits for an event. Its length follows from the mode of the output. |

The stand-ins refuse what the real parts refuse:

- An import needs a live shared token of the display service that is not
  imported yet, `XRGB8888`, and rows that fit the storage.
- An attach needs an image that is imported, and the right graphics device.
- Only a job that a flush sent counts for the render point.
- A flush with a throttle waits for the frame before. The tests count that.
- Drawing goes on in the old buffer until the window is invalidated, also when
  no new buffer can be had.
- Every draw checks that the display service does not use the image: no list
  that is held, pending or on the screen names it.
- New image memory holds a pattern, not zeros.
- A graphics context holds the last image it drew into, after the window is gone
  too, until it is made current again or destroyed.

The software driver is a part of the same stand-in. It keeps one buffer over the swaps, and
`driSwapBuffers` calls `putImage` with the length of its rows as the width, as
`dri_sw_winsys.c` does. The memory it passes holds exactly what the call names, so ASan sees a
read past it. Its screen is refused after a graphics driver was found, and a window must not
offer an image loader. llvmpipe itself, `drisw.c` and the time that drawing takes are not in
these tests.

A test can make a part fail in a way that the real part can fail:

- The display driver hangs: it answers nothing until it runs again, and then
  handles the calls that waited, in their order. The client drops the late
  answers.
- The display driver is gone: no message can be sent, as the kernel finds no
  receiver, and no event comes.
- The graphics driver is gone: jobs are lost, and no image can be made.
- The released events come late, the scaler stops, a buffer cannot be made or
  imported, or the hardware refuses a frame.

Two tests call the display as a second caller, next to the platform. Only so do
more events come than the client keeps, or a `presented` event for a buffer that
the platform did not give away. The service and the client in these tests are
the real ones.

## The tests

`egl-window-platform` (`platform_test.c`): the start and each of its failures,
the window values, the first picture, the order of the calls in a frame, 200
paced frames, a program that is held up inside a swap, a slow GPU, the choice of the next buffer and the limit of four,
drawing without a back buffer, both deadlines with their one log line, a refused
and a dropped frame, a buffer that cannot be made, and the swap interval. Then
the failures of stage 5: lost answers to `present_rendered` and `apply_state`, a
second try after a failed window, lost events, an event that fits no frame, a
display driver that ends or hangs, a graphics driver that ends, and a lost
render source. Each lost window must give one log line, fail every swap without
a call to the display, end within its deadlines, and start again. Last, the end
of a window and of the display: with a frame that waits, with a scaler that
stands still, and with a window that is still current.

A window that is made while the list of another client is pending, for half a second and
for longer than its 3 seconds, a mode switch of 1.6 seconds, and a new list of modes: the
window that exists keeps its mode, and the next one has the new mode. A window has the mode
that the monitor prefers, also when it is not the first of the list.

The software mode, on a display that cannot wait on rendering and copies the images, as
`fb-display` does, in a mode of 100x20 whose rows have a gap: the start with one search, a
graphics driver that was found and is never replaced, the order of a frame, 100 paced frames
with every pixel compared, a driver buffer that is larger and smaller than the window, parts
of a window, a swap without a frame, presents that are refused and tried again, a lost answer
with `OS_EBUSY` after it, no free buffer, the deadline, a new window, two lost windows, and a
display that could wait. Last, the searches of the surfaceless platform. The error of each try
of `eglInitialize` is read through `EGL_KHR_debug`, as `eglGetError` gives the same one for
all.

`egl-window-program` (`program_test.c`): the board program's own sources. A
pass of both rounds, with the new window of round 1 and the `eglTerminate` of a
current window in round 2. Then runs with a picture that is upside down, has red
and blue exchanged, lacks its last rows or does not move, without a graphics or
a display driver, with a GPU that is too slow, with a frame that the display drops,
and with a program that is held up inside a swap. The refresh rate: passes at 60, 50 and 30
Hz with their number of frames, a GPU that is too slow at each of them, two modes of one
size with either or none preferred, a window's mode that is no longer mode 0, and the
warning when no mode has the size, no display service is found, the output cannot be read
or the service has no session left. The software renderer: 60 frames in each timed round, slow
frames that pass, and frames that come too fast, which fail with each renderer. The machine with
the V3D and the one with the software driver each run with both names of the renderer.

## What only a board shows

The Compute Module 5 has shown the points below with `gleswindow` on 2026-12-22,
and so has the Raspberry Pi 4 up to its 34th frame. No board has run the steps `new-window`,
`terminate-current` and `start-again` yet, and no board test ends a driver.

- That the V3D draws into a display image: the raster store, its row length
  and the end of the picture at line 1080.
- `dri2_from_grant_token` and `dri2_query_render_point` themselves, and the
  link of `EGL.dll` with `gallium_dri.dll`.
- The IPC links and the waits on them.
- The real time of a frame.
