# Vioarr test entry

This program is the Vioarr window manager with an entry of its own. The server comes from the
sibling repository `vioarr` as it is. `main_vali.c` starts it, shows a scene of two surfaces,
moves one of them, and ends the server and the process. The real server
(`core/vioarr_vali.c` in the Vioarr checkout) shows black without clients and does not end by
itself, so only this entry shows that the log comes back to the screen. It is part of stage 9.2
of [the Vioarr design](../../../docs/vioarr-design.md).

The surfaces are made with the functions that the requests of a client reach: a pool in shared
memory, a buffer, a surface with a level and a shadow, and a commit. No client can connect yet.

The program never goes into a normal system image. Test scripts put it into an image of their own.
It is a system service, and `vioarr.yaml` is its manifest.

## Building and running

The build needs the Vioarr checkout next to this repository and a Vali build of Mesa
(`docs/graphics-mesa-build.md`). The Mesa build also gives the SDK, the compiler and the
architecture.

```sh
python3 testing/vioarr_build.py --mesa-build build/mesa-aarch64-llvmpipe-s3 \
    --output <new directory>
```

`--entry server` builds the real server in its place. Next to `vioarr.run` is `vioarr.json` with
the SHA-256 of every source.

`testing/vioarr_software_boot.py` builds the program, boots it on QEMU and compares the screen.
BUILDING.md has the commands under "Vioarr on QEMU". `testing/vioarr/server_picture_test.py` runs
the same entry on the workstation.

## What a person sees

1. The system log.
2. A black screen for a few seconds.
3. The scene for 10 seconds: a blue-grey background, and a light grey window of 400x240 pixels
   with a soft shadow. The window is an eighth of the screen away from the left and from the top.
4. The same for 10 seconds, with the window 160 pixels further to the right and 96 further down.
5. The system log again, with the last line of the program.

The background has a square of 64 pixels in each corner, and the window one of 32 pixels. In both
the colours are red at the top left, green at the top right, blue at the bottom left and yellow at
the bottom right. They show what is wrong with a picture:

| Picture | Cause |
| --- | --- |
| Blue at the top left, red at the bottom left | The picture is upside down. |
| Green at the top left | The picture is mirrored. |
| Blue where red belongs, and light blue where yellow belongs | Red and blue are exchanged. |
| Slanted squares, or rows that wrap around | The length of a row is wrong. |
| Only the squares of the window are wrong | The texture of the window is wrong, and the screen is right. |
| No shadow, or a dark window | The shadow program is wrong. |

The screen must have 640x480 pixels or more.

## Output

The lines of this program start with `vioarrtest: `, and those of the server with `[vioarr`. The
numbers here are from QEMU.

```
[vioarr_screen] 1024 x 768 at 60000 mHz, drawn by llvmpipe (LLVM 23.1.1, 128 bits)
vioarrtest: the screen is 1024 x 768, the window 400 x 240
vioarrtest: place 1, the window is at 128, 96
vioarrtest: place 2, the window is at 288, 192
vioarrtest: stopping
[vioarr_engine] ended after 4 frames for 10 requests
vioarrtest: PASS after 4 frames, the server was stopped
```

| Line | Meaning |
| --- | --- |
| `[vioarr_screen]` | The server has its window. The rate is the one of the display, or 60000 after a warning that names what failed. |
| `the screen is` | The scene is being made. |
| `place 1`, `place 2` | The frame with the window at this place was given to the display. The program now waits for 10 seconds. |
| `stopping` | The surfaces are freed, and then the server ends. |
| `[vioarr_engine] ended` | The display belongs to the log again. Several requests can be answered by one frame. |
| `PASS` | Both places were shown and the server ended because it was stopped. The exit code is 0. |
| `FAIL` | The end of the line has the reason why the server ended. The line of the step that failed comes before it. The exit code is 1. |

A line of the level trace goes to the serial port only, as syslogd does not draw it on the screen.
The two lines of the server are of that level.

When the screen is lost while the window stands still, the program notices it at its next frame.
That can take 10 seconds.
