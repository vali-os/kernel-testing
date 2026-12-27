"""Boot Vali on QEMU with the input board test (testing/target/inputtest) and send it input.

The image comes from testing/sdtransfer_image.py --program inputtest and a
generic AArch64 build. QEMU gets an xHCI controller with a USB keyboard and a
USB mouse. When the program says what to do, the runner does it through QMP: a,
shift+a, Home and Delete, the pointer up, the left button, one step of the wheel up
and one down. Then it waits for the last line of the program, about 60 seconds later.

The run passes when the program named both devices, logged a without and with
shift held, the move up as a negative number, the left button, the step up as z 1 and
the step down as z -1, ended with "inputtest: PASS (keyboard and mouse)", and the log
has no crash.

The HID code has no event for Home and Delete yet. The run does not fail on them.
known_gaps in results.json and in the output lists the ones that gave no line, so a
run after a repair shows an empty list.

Every step waits for a line of the guest. The only time limit of the host is
--timeout, which ends a run that hangs.

Example:

    python3 testing/inputtest_boot.py --disk <image>.img --output <new directory> \\
        --firmware /usr/share/edk2/aarch64/QEMU_EFI.fd \\
        --firmware-vars /usr/share/edk2/aarch64/QEMU_VARS.fd
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import time

import power_boot
import sdtransfer_image
import thread_end_boot
import usb_disk_boot

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS

PROGRAM_LINE = re.compile(r'inputtest: [^\n]*')
VERDICT = re.compile(r'inputtest: (?:PASS|FAIL)[^\n]*')
INSTRUCTION = re.compile(r'inputtest: now press a, shift\+a, Home and Delete\. Then move the mouse up')
KEY = r'inputtest: device \d+: key %s \(0x[0-9a-f]+\) %s, modifiers 0x[0-9a-f]+, held %s\b'
A_PRESSED = re.compile(KEY % ('VK_A', 'pressed', 'none'))
A_WITH_SHIFT = re.compile(KEY % ('VK_A', 'pressed', 'shift'))
SHIFT_RELEASED = re.compile(KEY % ('VK_LSHIFT', 'released', 'none'))
MOVED_UP = re.compile(r'inputtest: device \d+: pointer flags 0x0000, x 0, y -\d+, z 0\b')
BUTTON_PRESSED = re.compile(r'inputtest: device \d+: button left pressed')
BUTTON_RELEASED = re.compile(r'inputtest: device \d+: button left released')
WHEEL_UP = re.compile(r'inputtest: device \d+: pointer flags 0x0000, x 0, y 0, z 1\b')
WHEEL_DOWN = re.compile(r'inputtest: device \d+: pointer flags 0x0000, x 0, y 0, z -1\b')

# What a passing log must hold, by the name of the check.
REQUIRED = {
    'keyboard_found': re.compile(r'inputtest: device \d+: is a keyboard'),
    'mouse_found': re.compile(r'inputtest: device \d+: is a mouse'),
    'person_was_told': INSTRUCTION,
    'key_a': A_PRESSED,
    'key_a_with_shift': A_WITH_SHIFT,
    'shift_released': SHIFT_RELEASED,
    'pointer_moved_up': MOVED_UP,
    'left_button': BUTTON_PRESSED,
    'left_button_released': BUTTON_RELEASED,
    'wheel_up': WHEEL_UP,
    'wheel_down': WHEEL_DOWN,
    'up_is_negative': re.compile(r'inputtest: summary: first vertical move: -\d+'),
}

# What the HID code does not send yet (modules/input/hid-common/report_handler.c).
KNOWN_GAPS = {
    'Home': re.compile(KEY % ('VK_HOME', 'pressed', 'none')),
    'Delete': re.compile(KEY % ('VK_DELETE', 'pressed', 'none')),
}

PASS_TEXT = 'inputtest: PASS (keyboard and mouse)'


def fatal_lines(text):
    return [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]


def check(text):
    """The checks of a serial log and the lines that prove them."""
    lines = PROGRAM_LINE.findall(text)
    verdicts = VERDICT.findall(text)
    evidence = {
        'program_lines': lines,
        'verdicts': verdicts,
        'fatal_lines': fatal_lines(text),
        'known_gaps': [name for name, pattern in KNOWN_GAPS.items() if not pattern.search(text)],
    }
    checks = {name: pattern.search(text) is not None for name, pattern in REQUIRED.items()}
    checks['passed'] = verdicts == [PASS_TEXT]
    checks['verdict_is_last_line'] = bool(verdicts) and lines[-1] == verdicts[-1]
    checks['no_fatal_line'] = not evidence['fatal_lines']
    return checks, evidence


def send_keys(qmp, *keys):
    qmp('send-key', {'keys': [{'type': 'qcode', 'data': key} for key in keys]})


def press_button(qmp, button):
    """Presses and releases a mouse button. A step of the wheel is a button in QEMU."""
    for down in (True, False):
        qmp('input-send-event', {'events': [{'type': 'btn', 'data': {'down': down, 'button': button}}]})


def move_up(qmp):
    qmp('input-send-event', {'events': [{'type': 'rel', 'data': {'axis': 'y', 'value': -5}}]})


class Guest:
    """The running guest and its serial log."""

    def __init__(self, process, out, timeout):
        self.process = process
        self.out = out
        self.end = time.monotonic() + timeout
        self.timed_out = False

    def wait_for(self, pattern):
        """Waits for a line. Returns False when it cannot come any more: the program is
        finished, the guest crashed, QEMU ended or the run hangs."""
        while True:
            text = thread_end_boot.read_log(self.out)
            if pattern.search(text):
                return True
            if VERDICT.search(text) or fatal_lines(text) or self.process.poll() is not None:
                return False
            if time.monotonic() > self.end:
                self.timed_out = True
                return False
            time.sleep(0.2)


def exercise(guest, qmp):
    """Does what the program asks for. The first step without its line ends it, and the
    checks of the log then name what is missing."""
    # QEMU gives input to the device that the guest started last. The keyboard and the
    # mouse take different kinds, so both get theirs.
    steps = (
        (INSTRUCTION, lambda: send_keys(qmp, 'a')),
        (A_PRESSED, lambda: send_keys(qmp, 'shift', 'a')),
        (SHIFT_RELEASED, lambda: (send_keys(qmp, 'home'), send_keys(qmp, 'delete'), move_up(qmp))),
        (MOVED_UP, lambda: press_button(qmp, 'left')),
        (BUTTON_RELEASED, lambda: press_button(qmp, 'wheel-up')),
        (WHEEL_UP, lambda: press_button(qmp, 'wheel-down')),
    )
    for pattern, action in steps:
        if not guest.wait_for(pattern):
            return
        action()


def qemu_command(executable, arch, out, disk, firmware, smp):
    """The machine of the other boot tests, with the USB devices and QMP on stdio."""
    command = thread_end_boot.qemu_command(executable, arch, out, disk, firmware, smp)
    return command + ['-qmp', 'stdio', '-device', 'qemu-xhci,id=usbxhci',
                      '-device', 'usb-kbd,bus=usbxhci.0,port=1', '-device', 'usb-mouse,bus=usbxhci.0,port=2']


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--disk', type=Path, required=True,
                        help='Image from testing/sdtransfer_image.py --program inputtest. It is not changed')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=1200, help='Seconds until a run that hangs is ended')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    disk = args.disk.resolve()
    image = json.loads(disk.with_suffix('.json').read_text())
    if image['program'] != 'inputtest' or image['platform'].startswith('rpi'):
        parser.error(f'{disk} is no image of inputtest for a generic build')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    arch = image['arch']
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = qemu_command(executable, arch, out, disk, args.firmware, args.smp)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    started = time.monotonic()
    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshot must be writable even when the host's default
        # /var/tmp is not.
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
                                   bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
        try:
            guest = Guest(process, out, args.timeout)
            exercise(guest, usb_disk_boot.Qmp(process))
            guest.wait_for(VERDICT)
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    checks, evidence = check(thread_end_boot.read_log(out))
    checks['qemu_did_not_exit'] = exit_code is None
    checks['finished_in_time'] = not guest.timed_out
    result = {'arch': arch, 'image_sha256': sdtransfer_image.sha256(disk), 'build': image['build'],
              'seconds': round(time.monotonic() - started, 1), 'checks': checks, **evidence,
              'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('input boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
