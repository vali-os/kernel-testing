# Window client test

Two programs that use the Vioarr window manager through its contract, as every window client does
(`protocols/vioarr.gr` in the Vioarr checkout). They are part of stage 9.3 of
[the Vioarr design](../../../docs/vioarr-design.md). Both are built from the same sources, and
`main_vali.c` picks the role.

- **vioarrclient** shows the scenes below and then ends with `abort()`, while the server still has
  work for it.
- **vioarrclient2** keeps a small window at the bottom right during all that time. After the first
  program is gone it checks that its own window still works.

The two find each other without a connection. The server gives the focus to each window that is
shown, and to the window before it when that one is gone. So each program knows from its focus events that
the other one is there. The second one takes the first one as gone when it has kept the focus for 15
seconds.

The programs never go into a normal system image. They are system services, and a test image needs
both of them next to the server. A program that is alone fails.

## The scenes

| Scene | What it does | What is checked |
| --- | --- | --- |
| `hello` | A small grey window | The second program takes the focus away |
| `small` | 600x400, a bar that moves for 60 frames with two buffers | Only the old and the new bar are named as damage |
| `stride` | A picture with a gap after each row, at an offset in its pool | No pixel from outside of the picture is shown, which would be magenta |
| `replace` | Three commits without a wait | Three releases, and the last buffer is shown |
| `full` | 30 frames of the whole screen | Nothing about the time. The numbers are for the log |
| `refused` | A buffer outside of its pool, the window of the other program, a used token | One error for each, and the window works afterwards |
| `leave` | One buffer committed, one set, a frame event and a sync open | Nothing here. The second program and the test look at what is left |

Every scene but the last checks that each commit gave one release and one frame event. Its last
picture stays for 3 seconds. A wait that sees nothing for 60 seconds ends the test.

## Output

Every line starts with the name of the program. There is one line for each step and none for a frame.
The first program writes these lines, with other numbers:

```
vioarrclient: the server answered open on try 2 with 0
vioarrclient: the screen is 1280 x 800
vioarrclient: hello: ok, the second client is there
vioarrclient: small: ok, 60 frames
vioarrclient: stride: ok, 2 frames with 1348 bytes per row
vioarrclient: replace: ok, 3 releases
vioarrclient: full: ok, 30 frames of 1280 x 800, average 18066 us, longest 34000 us from the commit to the frame event
vioarrclient: refused: ok, 3 errors
vioarrclient: PASS hello small stride replace full refused, and leave ends the process with abort now
```

The second program ends with `vioarrclient2: PASS window steady after` and the exit code 0. A failure
is `<program>: FAIL <scene>: <reason>` and the exit code of `EXIT_FAILURE`, which is -1. The first
program never has the exit code 0, as its pass ends with `abort()`. The C library then writes a crash
report to the log, which belongs to a pass.

The server drops an `open` that comes before it has its screen, and does not answer. So the programs
try again, 72 times at most, which is less than two and a half minutes. A server that has no room for one more session is a failure at once.

## Building and testing

```sh
python3 testing/vioarr_client_build.py --mesa-build build/mesa-aarch64-llvmpipe-s3 \
    --output <new directory>
python3 testing/vioarr_client_test.py --mutation-check
```

The first command builds both programs for Vali. The second one runs them on the host against the
real server code, without Vali and without a GPU. `--log same-time` prints the log of one run.
