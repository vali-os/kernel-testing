"""Boot a generic build on QEMU with the GLES window test on Mesa's software renderer.

The program is testing/target/gleswindow. QEMU has no V3D, so a Mesa build with llvmpipe
(docs/graphics-mesa-build.md) draws on the CPU, and the EGL platform vali copies each frame
into an image of fb-display. fb-display shows it on the framebuffer that the firmware set up:
ramfb on AArch64. testing/gleswindow_boot.py boots the same program on raspi4b, where it must
fail.

The runner builds the image as testing/glesreadback_software_boot.py does. It takes six
pictures of the screen through QMP:

- before: The log of syslogd, before the program has a window.
- round1-first, round1-second, round2-first, round2-second: The window during the timed frames
  of both rounds. Every pixel must be the one of a frame: the four corner squares, the
  background of the round and the triangle. The places and colors come from the source of the
  program. The triangle must be at the place of a frame that is not older than the last one in
  the log, and at another place in the second picture.
- after: The log again, with every line, also those of the last start of the program.

The machine is stopped for each picture, so the picture and the serial log belong to the same
moment. A picture of the window counts only while the log has no end of the timed frames. The
machine can also stop while fb-display copies a frame. The triangle then has rows of two frames
that follow each other. Only such a picture is taken again, three times at most.

A wrong picture is named: upside down, mirrored, red and blue exchanged, shifted, or with a
wrong row length. The log must name llvmpipe in both rounds, and have one search for a graphics
device for each eglInitialize.

The first entry of "problems" in results.json is the cause. "numbers" and "times_ms" are for the
report. No check uses them. The only time limit is --timeout, which ends a run that hangs.

Example:

    python3 testing/gleswindow_software_boot.py --build build/v3d-arm64 \\
        --mesa-build build/mesa-aarch64-llvmpipe-s3 \\
        --firmware /usr/share/edk2/aarch64/QEMU_EFI.fd \\
        --firmware-vars /usr/share/edk2/aarch64/QEMU_VARS.fd \\
        --output build/boot-tests/gleswindow-software/arm64
"""
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess

import console_picture
import fb_display_boot
import glesreadback_boot
import glesreadback_software_boot
import gleswindow_build
import power_boot
import sdtransfer_image
import thread_end_boot
import usb_disk_boot

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PROGRAM = sdtransfer_image.PROGRAMS['gleswindow']
ROUNDS = (1, 2)

# How often a picture with rows of two frames is taken in a row.
TRIES = 3

# How far a wrong picture is compared with a shifted one, and with one of another row length.
MOST_SHIFT = 8
MOST_ROW_ERROR = 128

# The lines of the program.
STARTED = re.compile(r'gles-window: started, 2 rounds in the window of output 0')
WINDOW_SHOWN = re.compile(r'gles-window: round 1: create-window: ok, (\d+)x(\d+) after (\d+) ms')
INITIALIZED = re.compile(r'gles-window: round (\d): initialize: ok, [^\n]* after (\d+) ms on try (\d+)')
TRIED_AGAIN = re.compile(r'gles-window: round \d: initialize: try \d+ failed[^\n]*, trying again')
RENDERER = re.compile(r'gles-window: round (\d): renderer: ok, ([^\n]*)')
FRAMES = re.compile(r'gles-window: round (\d): frames (\d+)-(\d+), ')
TIMED = re.compile(r'gles-window: round (\d): timed-frames: ok, (\d+) frames, (\d+) us on average, longest (\d+) us, '
                   r'(\d+) of them late')
NEW_WINDOW = re.compile(r'gles-window: round 1: new-window: ok, made again after (\d+) ms')
START_AGAIN = re.compile(r'gles-window: round 2: start-again: ok, a new window after (\d+) ms')
PASSED = re.compile(r'gles-window: PASS')
FAILED = re.compile(r'gles-window: FAIL[^\n]*')

# The lines of Mesa.
SEARCH = glesreadback_boot.DEVICE_SEARCH_LINE
NOT_USED = re.compile(r'vali: software rendering is not used[^\n]*')


class Scene:
    """The picture of the program, from its source."""

    def __init__(self, header, scene, program):
        def number(text, name):
            return int(re.search(rf'#define {name}\s+(\d+)U', text).group(1))

        # These lines give the squares and the triangle their places.
        for line in ('square.Left = (corner & 1U) != 0 ? scene->Width - GLES_WINDOW_CORNER : 0;',
                     'square.Top = (corner & 2U) != 0 ? scene->Height - GLES_WINDOW_CORNER : 0;',
                     '(scene->Width - GLES_WINDOW_SHAPE) / GLES_WINDOW_STEP + 1U;',
                     'square.Left = (scene->Frame % places) * GLES_WINDOW_STEP;',
                     'square.Top = (scene->Height - GLES_WINDOW_SHAPE) / 2U;'):
            if line not in scene:
                raise ValueError('gleswindow places its picture in another way than this runner expects')
        self.corner = number(header, 'GLES_WINDOW_CORNER')
        self.shape = number(header, 'GLES_WINDOW_SHAPE')
        self.step = number(header, 'GLES_WINDOW_STEP')
        colors = {name: bytes.fromhex(value) for name, value in
                  re.findall(r'#define (GLES_WINDOW_\w+)\s+0x00([0-9A-F]{6})U', header)}
        names = scene.split('colors[GLES_WINDOW_CORNERS] = {')[1].split('}')[0].replace(',', ' ').split()
        self.corners = [colors[name] for name in names]
        self.white = colors['GLES_WINDOW_WHITE']
        rounds = program.split('g_rounds[__ROUNDS] = {')[1].split('};')[0]
        self.backgrounds = [bytes.fromhex(value) for value in re.findall(r'\{ 0x00([0-9A-F]{6})U,', rounds)]
        if len(self.corners) != 4 or len(self.backgrounds) != len(ROUNDS):
            raise ValueError('gleswindow has another number of corners or rounds')
        # The frames before the timed ones, and the timed ones.
        self.first_timed = number(program, '__CHECK_FRAMES')
        self.timed = number(program, '__SOFTWARE_FRAMES')

    def top(self, height):
        """The first row of the triangle."""
        return (height - self.shape) // 2

    def places(self, width):
        """The number of places of the triangle."""
        return (width - self.shape) // self.step + 1

    def still_row(self, width, height, background, y):
        """A row of pixels without the triangle."""
        if y < self.corner:
            left, right = self.corners[:2]
        elif y >= height - self.corner:
            left, right = self.corners[2:]
        else:
            return background * width
        return left * self.corner + background * (width - 2 * self.corner) + right * self.corner

    def shape_row(self, width, background, row, left):
        """A row of the triangle, whose tip is in the middle of its first row. A pixel belongs to
        it when the middle of the pixel is inside, and no middle is on an edge."""
        first = (self.shape - 1 - row) // 2 + (self.shape - 1 - row) % 2
        white = self.shape - 2 * first
        return background * (left + first) + self.white * white + background * (width - left - first - white)


TARGET = PROGRAM.directory
SCENE = Scene(*((TARGET / name).read_text() for name in ('window_scene.h', 'window_scene.c', 'gleswindow.c')))


def find_shift(picture, still, rows):
    """How far the picture is shifted, as a text, or None."""
    for count in range(1, MOST_SHIFT + 1):
        for shift, name in ((count, 'down'), (-count, 'up')):
            if all(picture.line(y) == still[y - shift] for y in rows if y - shift in still):
                return f'shifted {name} by {count} rows'
        size = count * 3
        if all(picture.line(y)[size:] == still[y][:-size] for y in rows):
            return f'shifted to the right by {count} pixels'
        if all(picture.line(y)[:-size] == still[y][size:] for y in rows):
            return f'shifted to the left by {count} pixels'
    return None


def find_row_error(picture, still, corner):
    """A copy that went on by a wrong number of pixels from one row to the next, as a text, or
    None. Only the rows of the upper squares are compared, as each of them has three colors."""
    width = picture.width
    pixels = b''.join(still[y] for y in range(corner))
    for error in range(1, MOST_ROW_ERROR + 1):
        # The steps are too long, so each row begins further to the right.
        step = (width + error) * 3
        count = len(pixels) // step
        if all(picture.line(y) == pixels[y * step:y * step + width * 3] for y in range(count)):
            return f'the row length is wrong by {error} pixels, the steps are too long'
        # They are too short: the driver has more pixels in a row than the window, and those
        # show too. Their color is not known.
        long = width + error
        good = True
        for y in range(1, corner):
            shown = picture.line(y)
            x = 0
            while x < width and good:
                row, column = divmod(y * width + x, long)
                count = min(width - x, long - column)
                known = max(0, min(count, width - column))
                good = shown[x * 3:(x + known) * 3] == still[row][column * 3:(column + known) * 3]
                x += count
            if not good:
                break
        if good:
            return f'the row length is wrong by {error} pixels, the steps are too short'
    return None


def mirror(line):
    """A row of pixels from right to left."""
    return b''.join(line[x:x + 3] for x in range(len(line) - 3, -1, -3))


def exchange_red_and_blue(line):
    return b''.join(line[x:x + 3][::-1] for x in range(0, len(line), 3))


def name_fault(picture, still, background):
    """What is wrong with a picture whose squares or background are wrong."""
    rows = sorted(still)
    if all(picture.line(y) == still[picture.height - 1 - y] for y in rows if picture.height - 1 - y in still):
        return 'it is upside down'
    if all(picture.line(y) == mirror(still[y]) for y in rows):
        return 'it is mirrored'
    if all(picture.line(y) == exchange_red_and_blue(still[y]) for y in rows):
        return 'red and blue are exchanged'
    fault = find_shift(picture, still, rows) or find_row_error(picture, still, SCENE.corner)
    if fault:
        return fault
    if not console_picture.read_rows(picture)[1]:
        return 'the screen shows the log'
    middle = picture.line(0, picture.width // 2, picture.width // 2 + 1)
    if middle != background and middle in SCENE.backgrounds:
        return f'the background is {middle.hex()}, the one of another round, and not {background.hex()}'
    y = next(y for y in rows if picture.line(y) != still[y])
    shown, line = picture.line(y), still[y]
    x = next(x for x in range(picture.width) if shown[x * 3:x * 3 + 3] != line[x * 3:x * 3 + 3])
    return f'pixel {x},{y} is {shown[x * 3:x * 3 + 3].hex()} and not {line[x * 3:x * 3 + 3].hex()}'


def find_triangle(picture, background):
    """Finds the triangle. Returns its left side in pixels, or None, and what is wrong with it.
    The text is empty for a picture that has the rows of two frames."""
    top = SCENE.top(picture.height)
    width = picture.width

    def left_of(row):
        """The left side that a row of the triangle tells, or None."""
        line = picture.line(top + row)
        x = next((x for x in range(width) if line[x * 3:x * 3 + 3] == SCENE.white), None)
        if x is None:
            return None
        left = x - (SCENE.shape_row(width, background, row, 0).index(SCENE.white) // 3)
        good = left % SCENE.step == 0 and 0 <= left // SCENE.step < SCENE.places(width)
        return left if good and line == SCENE.shape_row(width, background, row, left) else None

    # The first row has no pixel of the triangle.
    lefts = [left_of(row) for row in range(1, SCENE.shape)]
    if None in lefts or picture.line(top) != background * width:
        row = lefts.index(None) + 1 if None in lefts else 0
        return None, f'row {top + row} is no row of the triangle'
    if len(set(lefts)) == 1:
        return lefts[0], None

    # The copy goes from the top to the bottom, so the newer frame is above the older one.
    newer, older = lefts[0], lefts[-1]
    split = lefts.index(older)
    follows = newer // SCENE.step == (older // SCENE.step + 1) % SCENE.places(width)
    if follows and lefts == [newer] * split + [older] * (len(lefts) - split):
        return None, ''
    return None, 'the triangle has rows of frames that do not follow each other'


def last_frame(log, number):
    """The last frame of a round that the log has, or None."""
    frames = [int(match.group(3)) for match in FRAMES.finditer(log) if int(match.group(1)) == number]
    return frames[-1] if frames else None


def check_window(picture, log, number):
    """Checks a picture of the window. Returns the left side of the triangle, or None, and what
    is wrong. The text is empty for a picture that has the rows of two frames."""
    size = WINDOW_SHOWN.search(log)
    if size is None:
        return None, 'the program did not log the size of its window'
    size = (int(size.group(1)), int(size.group(2)))
    if (picture.width, picture.height) != size:
        return None, f'the picture has {picture.width}x{picture.height} pixels and the window {size[0]}x{size[1]}'
    if not picture.pixels.strip(b'\0'):
        return None, 'the screen is black'

    background = SCENE.backgrounds[number - 1]
    top = SCENE.top(picture.height)
    still = {y: SCENE.still_row(*size, background, y) for y in range(picture.height)
             if not top <= y < top + SCENE.shape}
    if any(picture.line(y) != line for y, line in still.items()):
        return None, name_fault(picture, still, background)
    left, problem = find_triangle(picture, background)
    if problem is not None:
        return None, problem

    # The log has every frame that the display took, so none before the last one can be shown.
    oldest = last_frame(log, number)
    frames = range(oldest, SCENE.first_timed + SCENE.timed)
    if not any(frame % SCENE.places(size[0]) * SCENE.step == left for frame in frames):
        return left, (f'the triangle is at the place of frame {left // SCENE.step}, and the display had taken '
                      f'frame {oldest} before')
    return left, None


def has_timed_frames_end(log, number):
    return any(int(match.group(1)) == number for match in TIMED.finditer(log))


def take_window(guest, number, name):
    """Takes a picture of the window during the timed frames of a round. Returns the left side
    of the triangle, or None, and what is wrong."""
    for _ in range(TRIES):
        picture, log = guest.picture(name)
        guest.resume()
        if has_timed_frames_end(log, number):
            return None, ['the picture came after the timed frames']
        left, problem = check_window(picture, log, number)
        if problem != '':
            return left, [] if problem is None else [f'round {number}: the picture of the window is wrong: {problem}']
        if not guest.goes_on(fb_display_boot.SHORT_PAUSE):
            break
    return None, [f'round {number}: every picture has rows of two frames']


class FramesFrom:
    """A line with timed frames of a round, whose first frame is not before a given one. It is
    used in place of a pattern."""

    def __init__(self, number, first):
        self.number = number
        self.first = first

    def search(self, log):
        return any(int(match.group(1)) == self.number and int(match.group(2)) >= self.first
                   for match in FRAMES.finditer(log))


def take_round(guest, number, pictures):
    """Takes the two pictures of a round. The second one waits for ten more frames in the log.
    Returns False when the frames did not come."""
    first = 0
    lefts = []
    for name in ('first', 'second'):
        if not fb_display_boot.wait_for(guest, FramesFrom(number, first), fb_display_boot.SHORT_PAUSE, FAILED):
            return False
        left, problems = take_window(guest, number, f'round{number}-{name}')
        pictures[f'round{number}-{name}'] = problems
        lefts.append(left)
        first = (last_frame(guest.log(), number) or 0) + 1
    if None not in lefts and lefts[0] == lefts[1]:
        pictures[f'round{number}-second'] = [f'round {number}: the triangle did not move between two pictures']
    return True


def rows_until_start_again(log, columns):
    """The number of console rows up to the last start of the program."""
    match = START_AGAIN.search(log)
    return len(console_picture.expected_rows(log[:match.end()], columns)) if match else 0


def check_log_is_back(picture, log):
    """What is wrong with a picture that was taken after the program passed."""
    if not picture.pixels.strip(b'\0'):
        return ['the screen is black']
    if [picture.line(y, x, x + 1) for y in (0, picture.height - 1) for x in (0, picture.width - 1)] == SCENE.corners:
        return ['the screen still shows the window']
    end, problems = console_picture.find_position(picture, log)
    if problems:
        return problems
    if end < rows_until_start_again(log, picture.columns):
        return ['the screen shows an old frame of the log, without the last start of the program']
    if end < len(console_picture.expected_rows(log, picture.columns)):
        return ['the last lines of the log are not on the screen']
    return []


def find_missing_image(log):
    """What the log does not say after the last window of the program. The program closes the
    display before it writes PASS, so the image of syslogd can come before that line."""
    match = START_AGAIN.search(log)
    if match is None or console_picture.IMAGE_SHOWN.search(log, match.end()) is None:
        return ['syslogd got no console image on the screen after the program']
    return []


def take_after(guest):
    """Takes pictures until one shows the whole log again and the log says why. Returns what is
    wrong with the last picture."""
    while True:
        picture, log = guest.picture('after')
        guest.resume()
        problems = check_log_is_back(picture, log)
        if (not problems and not find_missing_image(log)) or not guest.goes_on():
            return ['the log did not come back: ' + text for text in problems]


def exercise(guest):
    """Takes the pictures at their moments. Returns the problems of each one. A picture whose
    moment never came is not in the answer, and the log then says why."""
    pictures = {}
    if not fb_display_boot.wait_for(guest, re.compile('syslogd: '), fb_display_boot.SHORT_PAUSE, FAILED):
        return pictures
    pictures['before'] = fb_display_boot.take_before(guest, WINDOW_SHOWN, FAILED)
    for number in ROUNDS:
        if not take_round(guest, number, pictures):
            return pictures
    if not fb_display_boot.wait_for(guest, PASSED, failed=FAILED):
        return pictures
    pictures['after'] = take_after(guest)
    return pictures


def check_rounds(log):
    """What the log of a program that passed says about the renderer, the searches for a
    graphics device and the frames."""
    problems = []
    renderers = {int(match.group(1)): match.group(2) for match in RENDERER.finditer(log)}
    timed = {int(match.group(1)): int(match.group(2)) for match in TIMED.finditer(log)}
    for number in ROUNDS:
        if 'llvmpipe' not in renderers.get(number, ''):
            problems.append(f'round {number} was not drawn by llvmpipe: {renderers.get(number)}')
        # The last frame of a step can come on the screen after its last swap.
        if timed.get(number) not in (SCENE.timed - 1, SCENE.timed):
            problems.append(f'round {number} has {timed.get(number)} timed frames and not {SCENE.timed}')
    starts = sum(len(pattern.findall(log)) for pattern in (INITIALIZED, TRIED_AGAIN, START_AGAIN))
    searches = len(SEARCH.findall(log))
    if searches != starts:
        problems.append(f'eglInitialize was called {starts} times and looked for a graphics device {searches} times')
    return problems


def find_problems(log, pictures, smp):
    """What went wrong, the cause before what follows from it."""
    problems = ['the guest crashed: ' + line for line in log.splitlines()
                if any(marker in line for marker in FATAL_MARKERS)]
    failed = FAILED.search(log)
    not_used = NOT_USED.search(log)
    if console_picture.SERVING.search(log) is None:
        problems.append('the module did not start')
    if STARTED.search(log) is None:
        problems.append('the program did not start')
    if not_used:
        problems.append('Mesa found a graphics device: ' + not_used.group(0))
    if failed:
        problems.append('the program failed: ' + failed.group(0))
    elif PASSED.search(log) is None:
        problems.append('the program did not finish')
    else:
        problems += check_rounds(log)
    cores = 1 + len(set(thread_end_boot.CORE_ONLINE.findall(log)))
    if cores != smp:
        problems.append(f'{cores} of {smp} cores came online')

    for name in ('before', 'round1-first', 'round1-second', 'round2-first', 'round2-second', 'after'):
        problems += pictures.get(name, [f'there is no picture "{name}"'])
    return problems + find_missing_image(log)


def read_numbers(log):
    """The numbers of the program, for the report alone."""
    def last_group(pattern):
        match = pattern.search(log)
        return None if match is None else int(match.group(match.lastindex))

    numbers = {'create_window_ms': last_group(WINDOW_SHOWN), 'new_window_ms': last_group(NEW_WINDOW),
               'start_again_ms': last_group(START_AGAIN), 'initialize_ms': {}, 'frames': {},
               'copies': 'the log has no time of a copy, a frame has the drawing and both copies in it'}
    for match in INITIALIZED.finditer(log):
        numbers['initialize_ms'][f'round{match.group(1)}'] = int(match.group(2))
    for match in TIMED.finditer(log):
        numbers['frames'][f'round{match.group(1)}'] = {
            'count': int(match.group(2)), 'mean_us': int(match.group(3)), 'longest_us': int(match.group(4)),
            'late': int(match.group(5))}
    return numbers


def read_times(log):
    """Times of the guest, for the report alone."""
    times = {}
    for name, pattern in (('module_serves', console_picture.SERVING),
                          ('first_console_image', console_picture.IMAGE_SHOWN), ('program_starts', STARTED),
                          ('window_shown', WINDOW_SHOWN), ('last_window', START_AGAIN), ('program_passed', PASSED)):
        match = pattern.search(log)
        times[name] = None if match is None else fb_display_boot.time_of(log, match)
    last = START_AGAIN.search(log)
    match = console_picture.IMAGE_SHOWN.search(log, last.end()) if last else None
    times['log_is_back'] = None if match is None else fb_display_boot.time_of(log, match)
    return times


def run(args, build, out, logs):
    """Builds the image, boots it and takes the pictures. Returns the result."""
    image, facts = glesreadback_software_boot.find_image(args, out, logs, PROGRAM, gleswindow_build)
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = fb_display_boot.qemu_command(executable, arch, 'q35', out, image, args.firmware, args.smp)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshot must be writable even when the host's default
        # /var/tmp is not.
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
                                   bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
        try:
            guest = fb_display_boot.Guest(process, usb_disk_boot.Qmp(process), out, args.timeout)
            pictures = exercise(guest)
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    text = thread_end_boot.read_log(out)
    problems = find_problems(text, pictures, args.smp)
    if exit_code is not None:
        problems.insert(0, f'QEMU ended by itself with {exit_code}')
    if guest.timed_out:
        problems.append('the run did not finish in time')
    serving = console_picture.SERVING.search(text)
    return {'arch': arch, 'smp': args.smp, 'build': str(build), 'image': str(image), **facts,
            'mode': None if serving is None else [int(serving.group(2)), int(serving.group(3))],
            'pictures': pictures, 'numbers': read_numbers(text), 'times_ms': read_times(text),
            'program_lines': re.findall(r'gles-window: [^\n]*', text),
            'mesa_lines': glesreadback_boot.MESA_LINE.findall(text),
            'problems': problems, 'pass': not problems}


def main():
    args = glesreadback_software_boot.parse_arguments(__doc__, gleswindow_build)
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    try:
        result = run(args, args.build.resolve(), out, logs)
    finally:
        if not args.keep_images:
            (out / 'system.img').unlink(missing_ok=True)
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({key: result[key] for key in ('pictures', 'numbers', 'times_ms', 'problems', 'pass')}, indent=2),
          flush=True)
    if not result['pass']:
        raise SystemExit('gleswindow software boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
