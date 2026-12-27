"""Boot Vali on QEMU with the display board test (testing/target/displaytest) on fb-display.

The image comes from testing/sdtransfer_image.py --program displaytest --arguments
color-bars-end and a generic build. fb-display shows images on the framebuffer that the
firmware set up: ramfb on AArch64, the VGA card on AMD64. The program opens a control
session, shows a red image and then color bars. 10 seconds later its process ends without
close. The runner takes three pictures of the screen through QMP:

- before: The log of syslogd, before the program has shown an image.
- during: The color bars. Every pixel must be the one that the program painted. The colors
  come from its source.
- after: The log again, with the last line of the program and every later one.

The machine is stopped for each picture, so the picture and the serial log belong to the
same moment. For the bars the log must have the PASS line of the program and not yet its
last line. The run fails with "the picture came after the hold" when the last line is there,
as the picture can then be a good one of the wrong moment.

There is no picture of the red image. The program goes on at once after it, and a picture
would only be right by chance.

The session ends because the process of the client ends. The run says nothing about a client
that closes its session. results.json has this as "session_end".

The first entry of "problems" names what went wrong: the module did not start, the program
did not find the display, a request was refused, a picture is wrong, or the log did not come
back, and what the screen shows in its place. "times_ms" has times of the guest. No check
uses them.

Every step waits for the guest. The only time limit of the host is --timeout, which ends a
run that hangs. A log that never comes back ends that way too.

Example:

    python3 testing/fb_display_boot.py --disk <image>.img --output <new directory> \\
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

import console_picture
import power_boot
import sdtransfer_image
import thread_end_boot
import usb_disk_boot

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
ARGUMENTS = 'color-bars-end'
SOURCE = Path(__file__).resolve().parent / 'target/displaytest/displaytest.c'

# The lines of the program.
STARTED = re.compile(r'displaytest: starting, arguments "color-bars-end"')
FOUND = re.compile(r'displaytest: found device \d+ on driver \d+')
MODE = re.compile(r'displaytest: output 0 mode 0 is (\d+)x(\d+) @ \d+ mHz')
RED_SHOWN = re.compile(r'displaytest: image 0 \(solid red\) presented')
BARS_SHOWN = re.compile(r'displaytest: PASS color bars active on HDMI0')
ENDING = re.compile(r'displaytest: color-bars-end: ending without close, the log should come back to the screen')
NOT_FOUND = re.compile(r'displaytest: FAIL (?:no display device found|looking for the display device)[^\n]*')
FAILED = re.compile(r'(?:displaytest: FAIL|display-client:)[^\n]*')

# The line of display-common for a session whose process is gone, and the one of syslogd for
# a console image that came on the screen.
SESSION_ENDS = re.compile(r'display: session \d+ ends, its client closed the session handle')
IMAGE_SHOWN = console_picture.IMAGE_SHOWN

# Seconds between two looks at the guest, and the short ones between two pictures before the
# program shows its image. The log is alone on the screen for less than a second then.
PAUSE = 0.2
SHORT_PAUSE = 0.02

SESSION_END = 'the process of the client ended without close, an orderly close is not covered'


def read_bar_colors(source):
    """The colors of the bars from left to right, from the source of the program."""
    body = source.split('__PaintColorBars(\n')[1].split('\n}\n')[0]
    if '(x * 8U) / image->Width' not in body:
        raise ValueError('displaytest places its bars in another way than this runner expects')
    colors = [bytes.fromhex(value) for value in re.findall(r'0x00([0-9A-F]{6})U', body)]
    if len(colors) != 8:
        raise ValueError('displaytest has no 8 color bars')
    return colors


BAR_COLORS = read_bar_colors(SOURCE.read_text())


def bar_line(width):
    """One row of pixels of the bars, as in a picture of QEMU."""
    return b''.join(BAR_COLORS[x * 8 // width] for x in range(width))


def shows_bars(picture):
    return picture.pixels == bar_line(picture.width) * picture.height


def compare_bars(picture, size):
    """What is wrong with the picture of the bars. size is the one of the mode."""
    if (picture.width, picture.height) != size:
        return [f'the picture has {picture.width}x{picture.height} pixels and the mode {size[0]}x{size[1]}']
    line = bar_line(picture.width)
    for y in range(picture.height):
        shown = picture.line(y)
        if shown != line:
            x = next(x for x in range(picture.width) if shown[x * 3:x * 3 + 3] != line[x * 3:x * 3 + 3])
            return [f'pixel {x},{y} is {shown[x * 3:x * 3 + 3].hex()} and the bar there is '
                    f'{line[x * 3:x * 3 + 3].hex()}']
    return []


def rows_until_end(log, columns):
    """The number of console rows up to the last line of the program, or None without it."""
    match = ENDING.search(log)
    return None if match is None else len(console_picture.expected_rows(log[:match.end()], columns))


def check_log_is_back(picture, log):
    """What is wrong with a picture that was taken after the program ended."""
    if shows_bars(picture):
        return ['the screen still shows the color bars']
    if not picture.pixels.strip(b'\0'):
        return ['the screen is black']
    end, problems = console_picture.find_position(picture, log)
    if problems:
        return problems
    if end < rows_until_end(log, picture.columns):
        return ['the screen shows an old frame of the log, without the last line of the program']
    if end < len(console_picture.expected_rows(log, picture.columns)):
        return ['the last lines of the log are not on the screen']
    return []


class Guest:
    """The running guest, its serial log and its screen."""

    def __init__(self, process, qmp, out, timeout):
        self.process = process
        self.qmp = qmp
        self.out = out
        self.end = time.monotonic() + timeout
        self.timed_out = False

    def log(self):
        return thread_end_boot.read_log(self.out)

    def goes_on(self, pause=PAUSE):
        """Waits a moment. Returns False when nothing can come any more."""
        if self.process.poll() is not None or any(marker in self.log() for marker in FATAL_MARKERS):
            return False
        if time.monotonic() > self.end:
            self.timed_out = True
            return False
        time.sleep(pause)
        return True

    def picture(self, name):
        """Stops the machine, and returns its picture and the serial log of that moment."""
        self.qmp('stop')
        picture = console_picture.dump(self.qmp, self.out / f'{name}.ppm')
        return picture, self.log()

    def resume(self):
        self.qmp('cont')


def wait_for(guest, pattern, pause=PAUSE, failed=FAILED):
    """Waits for a line. Returns False when it cannot come any more. failed is the line of a
    program that gave up."""
    while not pattern.search(guest.log()):
        if failed.search(guest.log()) or not guest.goes_on(pause):
            return False
    return True


def take_before(guest, first_image=RED_SHOWN, failed=FAILED):
    """Takes pictures until one shows the log. Returns what is wrong with the last one. A
    picture can show a line that syslogd has drawn in part, so one that is wrong counts only
    when the program has shown its image. The machine stays stopped while a picture is
    checked, so the guest only gets the short pauses between two of them. first_image is the
    line after the first image of the program, and failed the one of a program that gave up."""
    while True:
        picture, log = guest.picture('before')
        shown = console_picture.find_position(picture, log)[0] is not None
        guest.resume()
        if first_image.search(log):
            return ['the program showed its image before a picture showed the log']
        if shown:
            return []
        if failed.search(log) or not guest.goes_on(SHORT_PAUSE):
            return ['no picture showed the log']


def take_during(guest):
    """Takes the one picture of the bars, after the PASS line."""
    picture, log = guest.picture('during')
    guest.resume()
    if ENDING.search(log):
        return ['the picture came after the hold']
    mode = MODE.search(log)
    if mode is None:
        return ['the program did not log the mode']
    return ['the picture of the bars is wrong: ' + text
            for text in compare_bars(picture, (int(mode.group(1)), int(mode.group(2))))]


def find_missing_ends(log):
    """What the log does not say after the last line of the program."""
    ending = ENDING.search(log)
    if ending is None:
        return ['the program did not end']
    problems = []
    if SESSION_ENDS.search(log, ending.end()) is None:
        problems.append('the module did not end the session of the process that is gone')
    if IMAGE_SHOWN.search(log, ending.end()) is None:
        problems.append('syslogd got no console image on the screen after the program')
    return problems


def take_after(guest):
    """Takes pictures until one shows the whole log again and the log says why. syslogd logs
    its image after it came on the screen, so the picture can be good before that line is
    there. Returns what is wrong with the last picture."""
    while True:
        picture, log = guest.picture('after')
        guest.resume()
        problems = check_log_is_back(picture, log)
        if (not problems and not find_missing_ends(log)) or not guest.goes_on():
            return ['the log did not come back: ' + text for text in problems]


def exercise(guest):
    """Takes the pictures at their moments. Returns the problems of each one. A picture whose
    moment never came is not in the answer, and the log then says why."""
    pictures = {}
    if not wait_for(guest, re.compile('syslogd: '), SHORT_PAUSE):
        return pictures
    pictures['before'] = take_before(guest)
    if not wait_for(guest, BARS_SHOWN):
        return pictures
    pictures['during'] = take_during(guest)
    if not wait_for(guest, ENDING):
        return pictures
    pictures['after'] = take_after(guest)
    return pictures


def find_problems(log, pictures):
    """What went wrong, the cause before what follows from it."""
    problems = ['the guest crashed: ' + line for line in log.splitlines()
                if any(marker in line for marker in FATAL_MARKERS)]
    not_found = NOT_FOUND.search(log)
    refused = [line for line in FAILED.findall(log) if not NOT_FOUND.match(line)]
    if console_picture.SERVING.search(log) is None:
        problems.append('the module did not start')
    if STARTED.search(log) is None:
        problems.append('the program did not start')
    elif not_found:
        problems.append('the program did not find the display: ' + not_found.group(0))
    elif FOUND.search(log) is None and not refused:
        problems.append('the program did not find the display')
    if refused:
        problems.append('a request was refused: ' + refused[0])
    elif FOUND.search(log) and BARS_SHOWN.search(log) is None:
        problems.append('the program did not show the bars')

    for name in ('before', 'during', 'after'):
        problems += pictures.get(name, [f'there is no picture "{name}"'])
    return problems + find_missing_ends(log)


def time_of(log, match):
    """The time of the guest in the line of a match, in milliseconds."""
    line = log[log.rfind('\n', 0, match.start()) + 1:match.end()]
    stamp = re.match(r'(\d{9}) \[', line)
    return None if stamp is None else int(stamp.group(1))


def read_times(log):
    """Times of the guest, for the report alone."""
    times = {}
    for name, pattern in (('module_serves', console_picture.SERVING), ('first_console_image', IMAGE_SHOWN),
                          ('display_found', FOUND), ('red_image_shown', RED_SHOWN), ('bars_shown', BARS_SHOWN),
                          ('program_ends', ENDING)):
        match = pattern.search(log)
        times[name] = None if match is None else time_of(log, match)
    ending = ENDING.search(log)
    for name, pattern in (('session_ends', SESSION_ENDS), ('log_is_back', IMAGE_SHOWN)):
        match = pattern.search(log, ending.end()) if ending else None
        times[name] = None if match is None else time_of(log, match)
    return times


def qemu_command(executable, arch, machine, out, disk, firmware, smp):
    """The machine of the other boot tests, with a display and QMP on stdio."""
    command = thread_end_boot.qemu_command(executable, arch, out, disk, firmware, smp)
    if arch == 'aarch64':
        # QEMU virt has no display. ramfb gives UEFI a framebuffer, see virtio_boot.py.
        command += ['-device', 'ramfb']
    else:
        command[command.index('-machine') + 1] = machine
    return command + ['-qmp', 'stdio']


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--disk', type=Path, required=True,
                        help='Image from testing/sdtransfer_image.py --program displaytest --arguments '
                             'color-bars-end. It is not changed')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--machine', choices=['q35', 'pc'], default='q35', help='The AMD64 machine (default: q35)')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=600, help='Seconds until a run that hangs is ended')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    disk = args.disk.resolve()
    image = json.loads(disk.with_suffix('.json').read_text())
    if (image['program'], image['arguments']) != ('displaytest', ARGUMENTS) or image['platform'].startswith('rpi'):
        parser.error(f'{disk} is no image of displaytest with {ARGUMENTS} for a generic build')
    arch = image['arch']
    if arch == 'aarch64' and args.machine != 'q35':
        parser.error('--machine is for AMD64')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = qemu_command(executable, arch, args.machine, out, disk, args.firmware, args.smp)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshot must be writable even when the host's default
        # /var/tmp is not.
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
                                   bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
        try:
            guest = Guest(process, usb_disk_boot.Qmp(process), out, args.timeout)
            pictures = exercise(guest)
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    text = thread_end_boot.read_log(out)
    problems = find_problems(text, pictures)
    if exit_code is not None:
        problems.insert(0, f'QEMU ended by itself with {exit_code}')
    if guest.timed_out:
        problems.append('the run did not finish in time')
    serving = console_picture.SERVING.search(text)
    result = {'arch': arch, 'machine': args.machine if arch != 'aarch64' else 'virt',
              'image_sha256': sdtransfer_image.sha256(disk), 'build': image['build'],
              'mode': None if serving is None else [int(serving.group(2)), int(serving.group(3))],
              'session_end': SESSION_END, 'pictures': pictures, 'times_ms': read_times(text),
              'problems': problems, 'pass': not problems}
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2), flush=True)
    if problems:
        raise SystemExit('fb-display boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
