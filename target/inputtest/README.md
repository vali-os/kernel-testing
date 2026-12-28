# Input board test

This program logs what a keyboard and a mouse send. It is part of stage 9.0 of
[the Vioarr design](../../../docs/vioarr-design.md). No keyboard and no mouse had
run on a Raspberry Pi before it, and the Vioarr server needs to know how the
events look there.

The program never goes into a normal system image. It is a service without a
capability, as any program may subscribe to an input driver.

## At the board

Plug a USB keyboard, a USB mouse or both in before the board starts. One of them is
enough. The test only asks for the events of what it finds, and its last line says
what it checked. The program waits for 10 seconds and then logs every event for 60
seconds. Two seconds into them it writes what to do with the devices it found, and
once more when a new kind of device arrives:

1. With a keyboard, press a, then shift and a together, then Home and Delete.
2. With a mouse, move it **up**, away from you. This must be the first move, because
   the test notes the sign of the first vertical move. Then press its left button and
   turn the wheel.

Move the mouse only for a moment. A mouse sends more than a hundred events in a
second, and a serial line of 115200 baud carries about 150 of these lines in a
second. The lines that do not fit come later. When the system log runs full, syslogd
writes how many messages were dropped. The summary comes last, so it is not lost.

To see a device arrive or leave, plug one in or out within the 60 seconds.

## On a machine without a serial port

syslogd draws the log on the screen, from debug level up, and the screen holds few lines. For such
a machine the image is built with `--arguments "<seconds> screen"`, for example `"1200 screen"`:

- The lines of the test are debug lines. Without the option they are trace lines, which the screen
  does not show.
- The test listens for the given time, at most 3600 seconds.
- The moves of 2 seconds share one line. Every key and every button still has its own. While
  nothing is touched, nothing scrolls, so take the hands off before a photo.

```
inputtest: device 23: 214 pointer events, moved x 180, y -42, z 0
```

## Output

```
inputtest: started, every key and pointer event is logged for 60 seconds
inputtest: device 21: found, driver 912
inputtest: device 21: is a keyboard
inputtest: now press a, shift+a, Home and Delete. Then move the mouse up, press its left button and turn the wheel
inputtest: device 21: key VK_A (0x11) pressed, modifiers 0x0000, held none
inputtest: device 21: key VK_LSHIFT (0x50) pressed, modifiers 0x0001, held shift
inputtest: device 21: key VK_A (0x11) pressed, modifiers 0x0000, held shift
inputtest: device 22: pointer flags 0x0000, x 0, y -3, z 0
inputtest: device 22: button left pressed, modifiers 0x0000
inputtest: device 21: gone
inputtest: summary: 2 input devices
inputtest: summary: device 21: keyboard, gone
inputtest: summary: device 22: mouse
inputtest: summary: 12 key events, 140 pointer events
inputtest: summary: mouse buttons: left, wheel: moved
inputtest: summary: first vertical move: -3, so negative counts as up if the mouse was moved up first
inputtest: PASS (keyboard and mouse)
```

- **modifiers** is the number the driver sent. The bits are `VK_MODIFIER_*` in
  `os/keycodes.h`. 0x1000 marks a release. The USB driver only sets a shift,
  control or alt bit in the event of that key itself.
- **held** is the state of shift, control and alt that the program keeps itself
  from the press and the release of these keys. Vioarr needs the same logic. A
  key that is held on one keyboard counts for all of them, and a keyboard that
  leaves gives up what was held on it.
- **has no type yet** comes when the driver was asked before it had set the device
  up. The program asks again every second, 10 times at most.
- **z** is the wheel. A step away from you is positive, a step towards you is negative.
  Some mice give a second event for the wheel when they move at the same time.
- A press and a release count as one key event each. A mouse button is neither a
  key event nor a pointer event.

The last line is one of these:

| Line | Meaning |
| --- | --- |
| `inputtest: PASS (keyboard and mouse)` | a key event and a pointer event came |
| `inputtest: PASS (mouse only, no keyboard was found)` | a pointer event came. Nothing is known about keyboards |
| `inputtest: PASS (keyboard only, no mouse was found)` | a key event came. Nothing is known about mice |
| `inputtest: FAIL: no input device` | deviced named no input device. A line before it tells when deviced itself could not be reached |
| `inputtest: FAIL: no keyboard and no mouse among the input devices` | there was a device, and its driver named another type or none |
| `inputtest: FAIL: no key event` | a keyboard was found, and no key event came |
| `inputtest: FAIL: no pointer event` | a mouse was found, and no pointer event came |

A device counts as found from the moment its driver names the type, also when it leaves
later. Some mice and wireless receivers also present themselves as a keyboard. With
such a mouse alone the test ends with `no key event`, and the summary shows `keyboard`
among its types.

## What the driver does not send

From reading `modules/input/hid-common/report_handler.c` on 2026-12-26:

- Home, End, Insert, Delete, Page Up, Page Down and the keys of the keypad give no
  event. So pressing Home and Delete writes no line today. The test asks for them so
  that a later run shows when they work.

## Files

| File | What it holds |
| --- | --- |
| `inputtest.c` | The events, the questions to deviced and the drivers, and the summary lines. |
| `devices.c`, `devices.h` | The list of devices, and which question comes next. |
| `modifiers.c`, `modifiers.h` | The state of shift, control and alt. |
| `key_names.c`, `key_names.h` | The names of the key codes. |
| `summary.c`, `summary.h` | The counts, and the rule for the last line. |
| `options.c`, `options.h` | The time to listen, and whether the lines are for a screen. |
| `inputtest.yaml` | The service manifest. |

## Building it

```sh
python3 testing/sdtransfer_image.py --program inputtest \
    --build build/<rpi build> --output <image>.img
```

## On QEMU

`testing/inputtest_boot.py` boots an image with this program on generic AArch64 and
sends the keys, the moves, the button and the wheel to a USB keyboard and a USB mouse:

```sh
python3 testing/sdtransfer_image.py --program inputtest --build build/<generic AArch64 build> \
    --output <image>.img
python3 testing/inputtest_boot.py --disk <image>.img --output <new directory> \
    --firmware /usr/share/edk2/aarch64/QEMU_EFI.fd \
    --firmware-vars /usr/share/edk2/aarch64/QEMU_VARS.fd
```

It reports missing lines for Home and Delete and does not fail on them.

## Host test

`testing/inputtest_test.py --mutation-check` runs the program against a model of
deviced and of the input drivers, and then with one fault at a time in a copy of
the program.
