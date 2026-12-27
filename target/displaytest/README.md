# displaytest

Board test service for the native Raspberry Pi 4 and 5 display driver (`bcm-display`).
The color-bars-end mode runs on QEMU with `fb-display`, the module for the framebuffer that
the firmware set up. The program is never part of normal OS images. Build an image containing it with:

```sh
python3 testing/sdtransfer_image.py --program displaytest \
    --build build/rpi4 --output build/rpi4-displaytest.img
```

A service gets no command line, so `--arguments` builds the mode into the
program as the text `DISPLAYTEST_ARGUMENTS`. There are nine modes.

The program reads the mode list of the output and names its number in every
`apply_state`. All modes but `modes` and `console-back` use mode 0 of the list,
which is the mode the monitor prefers. The lines below are those of a monitor that prefers 1920x1080.

In every mode the reply of `open` carries the token of the session handle
(`docs/display-session-end-design.md`). The program imports it at once and
keeps the handle until it ends, so the display module ends its session when
the program is gone. The log shows one line for it after the line that
found the device:

```text
displaytest: session handle <id> imported, the session ends with this process
```

A token that cannot be converted or imported ends the run with `displaytest: FAIL
open returned status=<status>`. The line before it is `display-client: importing the
session token of export <id> failed: <status>`, or the same with `converting`. In both
cases the program then closes the session again.

The search for the drivers and the calls of a display session (`open`, `get_output`,
`get_mode` and `close`) are in `testing/target/displayclient`. `gleswindow` builds the same
files. Each of these four calls has 10 seconds for its answer, and so have `create_image`,
`apply_state` and `release_image`.

Every mode tries `apply_state` again while it answers `OS_EBUSY` (`apply.c`). The display
module gives that answer while the scaler has not taken an earlier list of the output, for
example that of another client that just ended. The program sleeps for half a frame of the
mode between two tries, and gives up with `OS_ETIMEOUT` after 3 seconds. Every other answer
is the result at once. Two lines can come from it:

```text
displaytest: apply_state answered <status> after <n> ms and <n> tries, an earlier list was not taken yet
displaytest: apply_state still answered OS_EBUSY after <n> ms and <n> tries
```

The first one is no failure when the status is 0. After the second one the mode ends as after
any other refused `apply_state`. The host test `graphics-displaytest-apply`
(`testing/graphics`) runs `apply.c` unchanged.

The modes that use the GPU open a graphics session as well, whose reply of
`open` carries a session handle too. The V3D board test code imports it and
closes it after the session. Its line is `<prefix>: open-session: ok, session
handle <id> imported`. A handle that cannot be imported fails the run at
`open-session`.

## color-bars (the default)

`--arguments color-bars`, or no `--arguments` at all.

On boot, `displaytest` finds the `display` protocol through `deviced`, opens a control session, creates two `XRGB8888` images of the size of the output's mode, paints image 0 solid red and image 1 with 8-bar SMPTE color bars, applies image 0, flips to image 1, waits for `presented` and `released` events, and keeps the color bars visible on HDMI0.

Expected serial log line on success:

```text
displaytest: PASS color bars active on HDMI0
```

The program does not end, so the bars stay on the screen. The line names HDMI0 on every
machine.

## color-bars-end

`--arguments color-bars-end`. The steps and the lines of the color-bars mode. 10 seconds after
the PASS line the process ends without close. The last line of the program is one that syslogd
draws:

```text
displaytest: color-bars-end: ending without close, the log should come back to the screen
```

The session ends because its process ends. So this mode covers a client that is gone. It does
not cover an orderly close. The log of syslogd then comes back to the screen.

`testing/fb_display_boot.py` runs the mode on QEMU on the module `fb-display` and checks the
pictures. It stops the machine for its picture of the bars, and the 10 seconds give it the time
for that. The mode has not run on a Raspberry Pi.

## gpu-present

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments gpu-present \
    --build build/rpi4 --output build/rpi4-displaytest-gpu.img
```

This mode checks stage 1 of `docs/display-render-wait-design.md`: the
graphics service attaches a display image and the V3D renders into it. It
runs on the Raspberry Pi 4 and on the Compute Module 5. It cannot run in
QEMU, which has neither a scaler nor a V3D.

1. As above, up to image 0 shown solid red.
2. The CPU paints image 1 dark blue (`0x00102040`). The program asks the
   display module for the shared token of image 1 (`share_image`).
3. The program finds the `graphics` protocol through `deviced`, opens a
   graphics session, checks feature bit 5 (imported buffers) and imports the
   shared token (`import_buffer`). It maps the image for the GPU.
4. It sends 16 list jobs. Each clears one tile of 64 by 64 pixels to
   `0x8040C020`, which an `XRGB8888` pixel shows as green. Together they make
   a square of 256 by 256 pixels in the middle of the image, at (832,384) on
   1920x1080.
5. It waits for all jobs itself with one `wait_jobs`, the client wait of the
   earlier proposal (section 5.0 of the render wait design). The display
   module does not wait for rendering yet.
6. It checks every pixel through its own mapping of image 1: green inside the
   square, dark blue outside. Then it closes the graphics session.
7. It presents image 1 and waits for `presented` and `released`, as the
   color bars mode does.

The GPU part is in `gpu_present.c`. It uses the calls, the result lines and
the release of the V3D board test (`testing/target/v3dtest`), and the render
list of its clear test written for a tile inside a larger image
(`V3dClearBuildListsWithStride`). Its lines start with `displaytest-gpu:`.

Expected serial log lines on success, in this order (the addresses and
numbers in the middle lines vary):

```text
displaytest: starting, arguments "gpu-present"
displaytest: image 0 (solid red) presented
displaytest: image 1 shared, token export <id>
displaytest: found graphics device <id> on driver <id>
displaytest-gpu: describe-device: ...
displaytest-gpu: create-buffers: ok, imported image of 8294400 bytes, lists 131072 bytes
displaytest-gpu: map-buffers: ok, image at GPU address 0x..., lists at 0x..., square at (832,384)
displaytest-gpu: write-list: ok, 16 tiles, render list ... bytes and tile list ... bytes each
displaytest-gpu: submit: ok, 16 list jobs, requests 1 to 16
displaytest-gpu: wait: ok, every job up to request 16 ended ... us after the last one was sent
displaytest-gpu: compare: square corners 0x8040c020 0x8040c020 0x8040c020 0x8040c020, outside 0x00102040, ...
displaytest-gpu: compare: ok, the square of 256x256 pixels holds 0x8040c020 and the other 2008064 pixels 0x00102040
displaytest-gpu: PASS
displaytest: PASS gpu-present image rendered by the V3D active on HDMI0
```

The screen then shows a green square in the middle of a dark blue picture.

A failure ends with `displaytest-gpu: FAIL at <step>: <reason>` and
`displaytest: FAIL gpu-present: the GPU did not render image 1`, or with a
`displaytest: FAIL` line of the display steps. Each step logs why. A
`compare` failure names the first wrong pixel. When the square is missing
altogether, the V3D did not write the image. When it is there but in the
wrong place or with stripes, the stride or the address of the store is
wrong.

The host test `graphics-displaytest-gpu` (`testing/graphics`) runs the GPU
part unchanged against the V3D module on the register model, with a GPU
stand-in that checks each job's lists and writes the tile.

## gpu-render-wait

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments gpu-render-wait \
    --build build/rpi4 --output build/rpi4-displaytest-render-wait.img
```

This mode checks stage 4 of `docs/display-render-wait-design.md`: the
display module waits for the GPU jobs that render an image, and the program
does not. It runs on the Raspberry Pi 4 and on the Compute Module 5, and not
in QEMU.

1. The program opens the display with contract version 2 and reads the
   device (`get_device`). The device must report version 2 or later and
   bit 0 of `Features`, the wait on rendering. Since the session handle the
   display module reports version 3.
2. As in gpu-present: image 0 is shown solid red, the CPU paints image 1
   dark blue, the program asks for the shared token of image 1, finds the
   `graphics` protocol, opens a graphics session, imports the token, maps the
   image for the GPU and writes the lists of the 16 tiles. No job is sent
   yet.
3. It ties image 1 to the graphics device (`attach_render_source`) and
   waits for `render_source_ready` with status 0. The display module has
   then mapped the progress record of the program's graphics session.
4. It sends the 16 list jobs and does not wait for them.
5. It presents image 1 at once with `present_rendered` and the request ID of
   the last job as the render point. The display module holds the present
   while a job runs, and its worker gives it to the scaler once every job up
   to that request has ended.
6. When `presented` comes for image 1, the program asks the graphics driver
   without waiting whether every job up to the render point has ended
   (`wait_jobs` with a deadline of zero), then checks every pixel through its
   own mapping, as gpu-present does. Then it closes the graphics session.

Expected serial log lines on success, in this order (numbers vary):

```text
displaytest: starting, arguments "gpu-render-wait"
displaytest: found device <id> on driver <id>
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: the display waits on rendering: version 3, features 0x1
displaytest: image 0 (solid red) presented
displaytest: image 1 shared, token export <id>
displaytest: found graphics device <id> on driver <id>
displaytest-gpu: describe-device: ...
displaytest-gpu: create-buffers: ok, imported image of 8294400 bytes, lists 131072 bytes
displaytest-gpu: map-buffers: ok, image at GPU address 0x..., lists at 0x..., square at (832,384)
displaytest-gpu: write-list: ok, 16 tiles, render list ... bytes and tile list ... bytes each
bcm-display: image 2 of session 1 follows the progress record of graphics device <id> (session generation <n>)
displaytest: image 1 follows the jobs of graphics device <id>
displaytest-gpu: submit: ok, 16 list jobs, requests 1 to 16
displaytest: image 1 presented with render point 16, <n> us after present_rendered answered
displaytest-gpu: ended: ok, every job up to request 16 had ended when the image was shown
displaytest-gpu: compare: square corners 0x8040c020 0x8040c020 0x8040c020 0x8040c020, outside 0x00102040, ...
displaytest-gpu: compare: ok, the square of 256x256 pixels holds 0x8040c020 and the other 2008064 pixels 0x00102040
displaytest-gpu: release: ...
displaytest-gpu: PASS
displaytest: PASS gpu-render-wait image shown by the display module after the V3D jobs ended
```

The line of `bcm-display` comes from the display module. As two programs
write to the log, it may also come just after the line that follows it
above. Since stage 5 the module logs one more line when it held the present
and a wake of the progress record ended its wait, before the `presented`
line, once for the life of the module:

```text
bcm-display: render wait for image 2 of session 1, graphics device <id>: a wake of the progress record ended the wait, held presents follow the record from now on
```

That line shows that the futex path ran. It is missing when the jobs ended
before the present came, and when the record changed between the module's
reading and its wait, which ends the wait at once. No line of the module may
say `the worker polls held presents every 16 ms from now on`, which means
that a futex call failed and the module went back to polling. The image and session numbers in it are the slots display-common gave
the images. No line
of the display module may say that an image was shown before its jobs ended
(`display: image ... is shown on output 0 before job ... ended`). That
warning means the module waited 2 seconds or found the graphics session no
longer open, and showed the image anyway. The screen then shows a green
square in the middle of a dark blue picture, as in gpu-present.

A failure ends with `displaytest-gpu: FAIL at <step>: <reason>` and
`displaytest: FAIL gpu-render-wait: the display module did not show the
finished image 1`, or with a `displaytest: FAIL` line of the display steps.
A device without the wait on rendering fails at once with `displaytest: FAIL
the display cannot wait on rendering`. A failed attach gives `displaytest:
FAIL render_source_ready for image slot <n> returned <status>`, and the
display module logs why, with a line that starts `bcm-display: image`.

What the checks can prove:

- `ended: ok` shows that every job had ended at the moment the program
  asked, which is after `presented`. The graphics service answers this
  question from the same knowledge as the progress record. A display module
  that showed the image too early is caught only when a job still ran when
  the program asked. The 16 jobs take far less than a frame, so an early
  present is likely to go unseen. A failure of this line always means an
  early present.
- `compare: ok` shows that the image the program checks holds every tile
  the GPU wrote. It does not show what the scaler read when it took the
  list. Only the screen shows that.
- The time in the `presented` line counts from the answer to
  `present_rendered` to the frame time of the list the scaler took. When
  the jobs had not ended at the present, it included up to one worker
  period (16 ms) of polling in stage 4 (26199 us on the Compute Module 5).
  Since stage 5 the record's wake ends the module's wait, so it holds the
  rest of the rendering, the wake and up to one frame.
- That the display module held the present at all can only be seen from
  that time: the jobs can end before the present arrives, and the module
  then shows the image in the request as `present` would.

The host test `graphics-displaytest-gpu` (`testing/graphics`) runs the parts
of this mode unchanged against the V3D module on the register model. It
checks that the preparation sends no job, that the jobs go out without a
wait of the program, and that the check of the ended jobs fails when it is
asked before the jobs ended.

## session-end

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments session-end \
    --build build/rpi4 --output build/rpi4-displaytest-session-end.img
```

This mode checks E5 of `docs/display-session-end-design.md`: the control
session of a client that ends without `close` goes to the next client. It
runs on the Raspberry Pi 4 and on the Compute Module 5, and not in QEMU,
which has no scaler, so the display module serves no session there.

The program starts a second process of itself, the child, from
`/initfs/services/displaytest.dll` with the arguments `--api-path
/service/displaytest-child-<case> --session-end-child <case>`. It gives the child
`display-control` and asks processd for its `child_exited` event. processd
gives a capability to a child only when the spawner holds `grant-control`
(`PmAuthorizeSpawn` in `services/processd/process.c`), so the image of this
mode holds `displaytest-session-end.yaml` as the program's manifest, which
gives both. The console-back mode uses that manifest too. The other modes keep
`displaytest.yaml`.

Two cases run one after the other:

1. Case `exit`. The child finds the display, opens the control session with
   version 3, imports its session handle, shows a blue picture
   (`0x000000FF`) and ends with `exit(0)`, without `close` and with its
   handle open.
2. The program waits for `child_exited` (40 seconds at most) and checks that
   the child exited with code 0 and no crash report. Then it tries to open
   the control session every 20 ms, while `open` answers `EBUSY`, for 3
   seconds at most. It imports its handle, shows a green picture
   (`0x0000FF00`), then closes its session and its handle.
3. Case `crash`. As case `exit`, but the child shows a magenta picture
   (`0x00FF00FF`) and ends with `abort()`. The C library sends processd a
   crash report and then reports exit code 1, so `child_exited` must say
   `crashed`.
4. The program opens again as in step 2, shows its green picture and keeps
   it.

The program never opens while the child runs, as an open before the
child's would take control from it.

Expected serial log lines on success, in this order. The lines of the
child come from another process and can come between the program's lines.
The child's steps that it shares with the program (finding the device, the
session handle, the mode, the picture) log with `displaytest:` as well.

```text
displaytest: starting, arguments "session-end"
displaytest: found device <id> on driver <id>
displaytest: session-end case exit: starting the child
displaytest: started the child as process <id>, group <id>
displaytest-child: case exit: starting
displaytest: found device <id> on driver <id>
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: picture 0x000000ff presented
displaytest-child: case exit: picture shown, ending with exit(0) and without close
display: session 1 ends, its client closed the session handle
displaytest: session-end case exit: processd reported the end of the child: exit code 0, exited
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: session-end case exit: control session open <n> ms after the child ended (<n> tries)
displaytest: picture 0x0000ff00 presented
displaytest: session-end case exit: passed, the program shows its picture
displaytest: control session closed, and its handle
displaytest: session-end case crash: starting the child
displaytest: started the child as process <id>, group <id>
displaytest-child: case crash: starting
displaytest: found device <id> on driver <id>
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: picture 0x00ff00ff presented
displaytest-child: case crash: picture shown, ending with abort() and without close
display: session <n> ends, its client closed the session handle
displaytest: session-end case crash: processd reported the end of the child: exit code 1, crashed
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: session-end case crash: control session open <n> ms after the child ended (<n> tries)
displaytest: picture 0x0000ff00 presented
displaytest: session-end case crash: passed, the program shows its picture
displaytest: PASS session-end: the control session of a child that ended by exit and by a crash went to the program
```

The `display:` lines come from display-common in the display module. In
the case `exit` that line can also come before the `child_exited` line,
when the C library closes the child's handles before processd sends the
event. After `abort()` the crash handler of the C library logs its own lines
and processd writes a crash report of the child, which belong to a pass of
this case. The screen shows blue, green, magenta and green, and keeps green.

A failure ends with one `FAIL` line that names the case:

- `displaytest: FAIL session-end case <case>: starting the child returned
  <status>`, after `displaytest: starting /initfs/services/displaytest.dll
  with "<arguments>" failed: <status>`. `OS_EPERMISSIONS` there means that
  the program does not hold `grant-control`: the image was built with
  `displaytest.yaml`.
- `displaytest: FAIL session-end case <case>: no child_exited for process
  <id> within 40 s: <status>`. processd never reported the child's end.
- `displaytest: FAIL session-end case exit: the child ended with exit code
  <n>, not with exit(0) after its last step` and `displaytest: FAIL
  session-end case crash: the child ended with exit code <n> and no crash
  report, not with abort() after its last step`. The child failed before its
  picture, and its own `displaytest-child: FAIL` line says why.
- `displaytest: FAIL session-end case <case>: the control session of the
  child still lived <n> ms after it ended`. The display module did not end
  the session of the closed handle. This is the line a module without the
  session handle gives.
- `displaytest: FAIL session-end case <case>: open returned <status>`,
  `...: showing the program's picture returned <status>` and `displaytest:
  FAIL session-end: closing the program's session returned <status>`.

What the checks can prove:

- The `control session open` line shows that the display module ended the
  child's session after the child was gone, without `close` and without a
  disconnect, as gracht sees no disconnect on Vali. The time in it counts
  from the `child_exited` event, which processd sends just before it lets go
  of the child's process, which closes the child's handles.
- The case `crash` shows that a child that ends by `abort()` reaches
  processd's reported state and loses its handles, as `child_exited` came
  with `crashed`. A process that the kernel ends without the C library, or
  that fails before the C library knows its process ID, never reaches it
  (`protocols/process.gr`), and this test does not cover that.

The host test `graphics-displaytest-session-end` (`testing/graphics`) runs
`session_end.c` unchanged against a script that stands in for processd, the
child and the display module. It checks the order of the steps, that the
program does not open before `child_exited`, the pause and the limit of the
tries, every `FAIL` line, the child's end of each case and its command line.
It cannot show that processd reports a crash, that the kernel closes the
child's handles, or that the display module ends the session.

## graphics-end

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments graphics-end \
    --build build/rpi4 --output build/rpi4-displaytest-graphics-end.img
```

This mode checks stage 4 of `docs/display-session-end-design.md`: the
graphics session of a client that ends without `close` goes with everything
it held. It runs on the Raspberry Pi 4 and on the Compute Module 5, and not
in QEMU, which has neither a scaler nor a V3D.

What it observes: a grant token has one live import in the whole graphics
service. A second `import_buffer` of the same token answers `OS_EBUSY`, in any
session, until the storage of the first import is gone, which needs its
buffer, its mapping and so its session to be gone. The child imports the
image and never releases it. So the program can import the image only when
the service ended the child's session.

1. The program opens the display, shows image 0 solid red, paints image 1
   green and asks the display module for its shared token (`share_image`).
2. Case `exit`. It starts a second process of itself, the child, with the
   arguments `--api-path /service/displaytest-graphics-child-<case>
   --graphics-end-child <case> --image-token <token>`. The token is written as
   the hexadecimal digits of its 13 words. The child needs no capability: it
   talks to `deviced` and to the graphics driver only. So the program needs no
   `grant-control`, and the image of this mode holds `displaytest.yaml` as the
   other modes do.
3. The child finds the graphics driver, opens a graphics session, imports its
   session handle, imports the image, maps it for the GPU, creates a buffer of
   1 MiB and ends with `exit(0)`, without a release or `close` and with its
   handle open.
4. The program waits for `child_exited` (40 seconds at most) and checks that
   the child exited with code 0 and no crash report. A child that failed
   before its import ends with `exit(1)`, so the case fails and the import
   below cannot pass for the wrong reason.
5. The program opens a graphics session and tries to import the image every
   20 ms, while `import_buffer` answers `EBUSY`, for 3 seconds at most. Then
   it closes its session and its handle, so the next child can import.
6. Case `crash`: the same, but the child ends with `abort()`, and
   `child_exited` must say `crashed`.
7. The program shows image 1.

Expected serial log lines on success, in this order. The lines of the child
come from another process and can come between the program's lines.

```text
displaytest: starting, arguments "graphics-end"
displaytest: image 0 (solid red) presented
displaytest: image 1 shared, token export <id>
displaytest: found graphics device <id> on driver <id>
displaytest: graphics-end case exit: starting the child
displaytest: started the child as process <id>, group <id>
displaytest: found graphics device <id> on driver <id>
displaytest-graphics-child: case exit: starting
displaytest-graphics-child: describe-device: ...
displaytest-graphics-child: open-session: ok, session handle <id> imported
displaytest-graphics-child: describe-gpu: ...
displaytest-graphics-child: case exit: image imported and mapped, ending with exit(0) and without close
graphics: session <n> ends, its client closed the session handle
displaytest: graphics-end case exit: processd reported the end of the child: exit code 0, exited
displaytest-graphics-end: open-session: ok, session handle <id> imported
displaytest: graphics-end case exit: image imported <n> ms after the child ended (<n> tries), the session of the child is gone
displaytest-graphics-end: release: session ok
displaytest: graphics-end case crash: starting the child
...
displaytest-graphics-child: case crash: image imported and mapped, ending with abort() and without close
graphics: session <n> ends, its client closed the session handle
displaytest: graphics-end case crash: processd reported the end of the child: exit code <n>, crashed
...
displaytest: graphics-end case crash: image imported <n> ms after the child ended (<n> tries), the session of the child is gone
displaytest-graphics-end: release: session ok
displaytest: PASS graphics-end: the graphics session of a child that ended by exit and by a crash is gone
displaytest: image 1 (solid green) presented
```

The `graphics:` lines come from the graphics core in the V3D module and can
come before or after the `child_exited` line. The screen shows red during the
cases and green after the pass.

A failure ends with one `FAIL` line that names the case. `displaytest: FAIL
graphics-end case <case>: the import of the child still lived <n> ms after it
ended` is the line a graphics service without the session handle gives. The
others name the call that failed, as in the session-end mode, or are lines of
the V3D board test code with the prefixes above.

The host test `graphics-displaytest-graphics-end` (`testing/graphics`) runs
`graphics_end.c` unchanged against the V3D module on the register model, the
child with a connection of its own. The child's handle is closed some pauses
after its end, and the program's import must be refused until then. It cannot
show that processd starts the child without capabilities and reports its end,
or that the kernel closes the handles of a process that ended.

## modes

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments modes \
    --build build/rpi4 --output build/rpi4-displaytest-modes.img
```

This mode checks the mode switch of stage 3c of
`docs/display-mode-setting-design.md`. It runs on the Raspberry Pi 4 and on the
Compute Module 5, and not in QEMU. For every mode of the list, in order:

1. Make one image of the mode's size and paint it.
2. Show it with `apply_state` and wait up to 5 seconds for `presented`. The display
   module stops the output and starts it in the new mode, so the screen is black for a
   moment.
3. Release the image before, print one line and hold the mode for 4 seconds.

At the end it shows mode 0 again. A mode whose image cannot be made is skipped, and the
mode before stays on. After a mode that fails, mode 0 is shown again before the next
one.

The picture is dark blue with a white border at the outermost pixels of all four
edges, and as many yellow blocks as the number of the mode, ten in a row. Mode 0 has no
block. A missing part of the border means that the screen or the scaler shows a wrong
size. Some televisions cut the edges off themselves.

Expected serial log lines on success, for a monitor with an EDID (sizes, counts and
times vary):

```text
displaytest: starting, arguments "modes"
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: modes: the output has 22 modes, each is held for 4 s
bcm-display: starting the output in 1920x1080 @ 60000 mHz, 148500 kHz, HDMI
displaytest: mode 0: 1920x1080 @ 60000 mHz (preferred): shown after <n> ms, apply_state answered after <n> ms
bcm-display: starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, HDMI
displaytest: mode 1: 3840x2160 @ 30000 mHz: shown after <n> ms, apply_state answered after <n> ms
...
displaytest: mode 0: 1920x1080 @ 60000 mHz (preferred): shown after <n> ms, apply_state answered after <n> ms
displaytest: PASS modes: 22 shown, 0 skipped, 0 failed, mode 0 is shown again
```

The pixel clock is in the line of the display module before each mode, as the
contract does not give it to a client.

Without a monitor, or with one whose EDID cannot be read, the list is the fallback of
the EDID library, driven as DVI and without a preferred mode: 1024x768, 800x600 and
640x480. The last line is then `displaytest: PASS modes: 3 shown, 0 skipped, 0 failed,
mode 0 is shown again`.

Other lines:

- `displaytest: mode <n>: <size>: skipped, its image could not be made: <status>`.
- `displaytest: mode <n>: <size>: failed, apply_state answered <status> after <n> ms`.
  The display module logged why, and the output was off.
- `displaytest: mode <n>: <size>: failed, no presented event <n> ms after apply_state:
  <status>`. The module started the output, but the scaler did not take the list.
- `displaytest: FAIL modes: <n> shown, <n> skipped, <n> failed, mode 0 is shown again`.
  At least one mode failed. The others were still tried. A skipped mode does not fail
  the test.
- `displaytest: FAIL modes: <n> shown, <n> skipped, <n> failed, mode 0 cannot be shown
  again: <status>`. When this happens after a failed mode, the modes after it were not
  tried.

The host test `graphics-displaytest-modes` (`testing/graphics`) runs `modes.c`
unchanged against a model of the display module: the order of the modes, skipped and
failed modes, mode 0 after a failure, that at most two images live at a time, and the
border and the blocks of the picture at five sizes. It cannot show that a screen
accepts a mode.

## hotplug

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments hotplug \
    --build build/rpi4 --output build/rpi4-displaytest-hotplug.img
```

This mode checks the hot plug of a monitor (stage 4b of `docs/display-hotplug-design.md`).
It runs on the Raspberry Pi 4 and on the Compute Module 5, and not in QEMU. Start the board
with a monitor connected, and watch the serial log, as it says when to move the cable:

1. The program reads the output, shows a picture in mode 0 and prints the state, the
   number of the list and the number of modes.
2. It asks for the HDMI cable to be pulled, and waits up to 60 seconds for
   `output_changed` with the state "not connected".
3. It shows another picture with `present`. The output must run on without a monitor.
4. It asks for the cable to be put back, and waits up to 60 seconds for "connected".
5. It reads the output and mode 0 of its list again, and shows a picture in that mode with
   `apply_state`.

The pictures are those of the `modes` mode, and the yellow blocks count them: none before
the pull, one while the cable is out (nobody sees it), two at the end.

A wait ends when the newest event has the state it waits for. A cable that bounces sends
more events. They are counted and do not fail the test.

Expected serial log lines of the program on success (times, sizes and counts vary). The
README of `bcm-display` has the lines of the module between them:

```text
displaytest: starting, arguments "hotplug"
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
displaytest: hotplug: monitor connected, mode list 2 with 22 modes, mode 0 is 1920x1080 @ 60000 mHz
displaytest: hotplug: picture 0 shown after <n> ms
displaytest: hotplug: PULL the HDMI cable now, within 60 s
displaytest: hotplug: event 1: monitor not connected, <n> ms after the first picture
displaytest: hotplug: picture 1 shown after <n> ms
displaytest: hotplug: PUT the HDMI cable BACK now, within 60 s
displaytest: hotplug: event 2: monitor connected, <n> ms after the event before
displaytest: hotplug: monitor connected, mode list 2 with 22 modes, mode 0 is 1920x1080 @ 60000 mHz
displaytest: hotplug: picture 2 shown after <n> ms
displaytest: PASS hotplug: 2 events, mode 0 of list 2 is shown
```

The same monitor keeps its list number. Another monitor in step 4 has a list with the next
number, and the test passes with it too.

A failure ends with `displaytest: FAIL hotplug: step <n> (<name>) failed: <status>, <n>
events`. The line before it says which call failed. The steps are `first picture`, `pull the
cable`, `present without a monitor`, `put the cable back` and `picture in the new list`.
`displaytest: hotplug: no event with the state "not connected" within 60 s` means that no
event came, or only events with another state. The lines with `bcm-display: hot plug` then
show whether the module saw the cable move.

The host test `graphics-displaytest-hotplug` (`testing/graphics`) runs `hotplug.c`
unchanged against a model of the display module and of the cable: the good run line by
line, another monitor, a cable that bounces, each call that can fail, and both waits that
run out. It cannot show that a board sees the cable or that a screen shows the picture.

## console-back

```sh
python3 testing/sdtransfer_image.py --program displaytest --arguments console-back \
    --build build/rpi4 --output build/rpi4-displaytest-console-back.img
```

This mode checks that the log of syslogd comes back to the screen (stage 7c of
`docs/display-console-design.md`). It runs on the Raspberry Pi 4 and on the Compute Module
5, and not in QEMU. Start the board with a monitor connected and watch the screen:

1. The program finds the display and opens no session for 6 seconds. The log of the boot is
   on the screen.
2. It opens the control session and shows a picture with one yellow block. It takes the first
   mode whose size is not 1920x1080, which is the size of the console, and passes over a mode
   whose image cannot be made. When none is left it says so and takes mode 0.
3. The picture stays for 4 seconds. After 2 of them the program writes the lines 1 to 3 to
   the log.
4. It closes its session. The log is back for 6 seconds, with the lines 1 to 3. An old frame
   of the console would not have them.
5. It starts a second process of itself, the child. The child shows a picture with two yellow
   blocks in the same way, writes the lines 4 to 6 and ends with `abort()` while the picture
   is on the screen. The program waits up to 40 seconds for processd to report the end. The
   log is back for 6 seconds, with the lines 4 to 6 and the crash report of the child.

The log stays on the screen at the end. The pictures are those of the `modes` mode.

The child needs `display-control`, so the image of this mode holds
`displaytest-session-end.yaml` as its manifest, as in the session-end mode. The program starts
it with the arguments `--api-path /service/displaytest-console-back-child
--console-back-child`.

syslogd draws the levels debug, warning and error, and no trace lines. `NOTICE` writes trace
lines. So the numbered lines, the lines that say where the log should be, and the PASS line
have the debug level and are on the screen as well. The others are only on the serial port.

Expected lines on success, for a monitor whose mode 0 is 1920x1080 at 60 Hz and whose mode 1
is 3840x2160 at 30 Hz. Times and numbers vary. The lines of syslogd and `bcm-display` come
from other processes, so they can come a little earlier or later:

```text
displaytest: starting, arguments "console-back"
displaytest: found device <id> on driver <id>
displaytest: console-back: the log should be on the screen now, for 6 s, no client has opened the display
syslogd: drawing the log on display <id> (driver <id>)
syslogd: made console image 1 of 1920x1080
bcm-display: starting the output in 1920x1080 @ 60000 mHz, 148500 kHz, HDMI
syslogd: console image 1 is on the screen
syslogd: applied console image 1 in mode 0 of list 2, 1920x1080 at 60000 mHz
bcm-display: first frame interrupt <n> ms after the output start
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
bcm-display: starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, HDMI
syslogd: console image 1 is off the screen
displaytest: console-back: picture 1 shown in mode 1, 3840x2160 @ 30000 mHz, after <n> ms
bcm-display: first frame interrupt <n> ms after the output start
displaytest: console-back: line 1, written while picture 1 is on the screen
displaytest: console-back: line 2, written while picture 1 is on the screen
displaytest: console-back: line 3, written while picture 1 is on the screen
bcm-display: starting the output in 1920x1080 @ 60000 mHz, 148500 kHz, HDMI
displaytest: control session closed, and its handle
displaytest: console-back: the log should be BACK on the screen now with the lines 1 to 3, for 6 s
syslogd: console image 1 is on the screen
bcm-display: first frame interrupt <n> ms after the output start
displaytest: started the child as process <id>, group <id>
displaytest: found device <id> on driver <id>
displaytest-child: console-back: starting
displaytest: session handle <id> imported, the session ends with this process
displaytest: output 0 mode 0 is 1920x1080 @ 60000 mHz
bcm-display: starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, HDMI
syslogd: console image 1 is off the screen
displaytest: console-back: picture 2 shown in mode 1, 3840x2160 @ 30000 mHz, after <n> ms
bcm-display: first frame interrupt <n> ms after the output start
displaytest: console-back: line 4, written while picture 2 is on the screen
displaytest: console-back: line 5, written while picture 2 is on the screen
displaytest: console-back: line 6, written while picture 2 is on the screen
displaytest-child: console-back: ending with abort() and without close, picture 2 is on the screen
(the crash report of processd, about 20 error lines)
displaytest: console-back: processd reported the crash of the child, exit code -1
displaytest: console-back: the log should be BACK on the screen now with the lines 4 to 6, for 6 s
display: session <n> ends, its client closed the session handle
bcm-display: starting the output in 1920x1080 @ 60000 mHz, 148500 kHz, HDMI
syslogd: console image 1 is on the screen
bcm-display: first frame interrupt <n> ms after the output start
displaytest: PASS console-back: the steps of the test went as expected, the screen and the lines of syslogd are the check for the console itself
```

**The PASS line is not enough.** The program cannot see the console. The run is good when the
log has `syslogd: console image 1 is on the screen` three times, and when the screen showed
the log three times, the second time with the lines 1 to 3 and the third time with the lines
4 to 6.

Other lines:

- `displaytest: FAIL console-back: step <n> (<name>) failed: <status>`. The lines before it
  say which call failed. The steps are `console before any client`, `picture in another mode`,
  `lines while the picture is shown`, `close the session` and `client that dies`. An `open` or
  `close` that failed also has a line with `displaytest: FAIL` of its own before that, as in
  the session-end mode. A session that is open stays open after a failure.
- `displaytest: console-back: mode <n>: <size> is passed over, its image could not be made:
  <status>`. No failure, the next mode is tried.
- `displaytest: console-back: no usable mode of another size than 1920x1080, mode 0 is shown`.
  The test goes on, but it does not show the return from another mode.
- `displaytest: console-back: the child ended with exit code <n> and no crash report`. With
  exit code 1 the child failed before its end, and its `displaytest-child: FAIL console-back`
  line says so.
- `displaytest: console-back: the child crashed after <n> ms, before it can have held its
  picture`. It crashed by itself, and not at its last step.

On a monitor without a mode of 1920x1080 at 60 Hz, or with a smaller preferred mode, the
console can have another size. Compare the size in the `applied console image` line of syslogd
with the one in the `picture 1 shown` line. When they are equal, the run did not cover the
return from another mode.

The host test `graphics-displaytest-console-back` (`testing/graphics`) runs `console_back.c`
unchanged, with `modes.c` and `apply.c`, against a model of the display module with a console:
the good run line by line, the choice of the mode, a busy `apply_state`, each call that can
fail in both processes, and a child that ends too late, cleanly or too early. It cannot show
that a board has the log on the screen, or that the end of a process ends its session.
