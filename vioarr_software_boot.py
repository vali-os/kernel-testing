"""Boot a generic build on QEMU with the Vioarr window manager on Mesa's software renderer.

testing/vioarr_build.py builds the server from the Vioarr checkout next to this repository. QEMU has
no V3D, so a Mesa build with llvmpipe (docs/graphics-mesa-build.md) draws on the CPU. The EGL
platform vali copies each frame into an image of fb-display, which shows it on the framebuffer that
the firmware set up. The runner builds the image as testing/glesreadback_software_boot.py does and
takes pictures of the screen through QMP.

--entry test (default) boots the test entry (testing/target/vioarr), which shows a scene and ends:

- before: The log of syslogd, before the server has a screen.
- place-1, place-2: The scene with the window at its first and at its second place. Every pixel is
  compared (testing/vioarr/scene_picture.py). A frame can still be on its way when the line of its
  place is in the log. So a wrong picture is taken again until the next step begins, and the last
  wrong one is named.
- after: The log again, with the last line of the program and every later one.

The log must also name llvmpipe, have one search for a graphics device for each eglInitialize, at
least 2 frames and no more than the requests, and the exit code 0.

--entry server boots the entry of the real server, which shows black without clients and does not
end. The pictures are before, black-1 and black-2, some seconds later. The runner then stops QEMU.

The machine is stopped for each picture, so the picture and the serial log belong to the same
moment. The first entry of "problems" in results.json is the cause. "numbers" and "times_ms" are for
the report. No check uses them. The only time limit is --timeout, which ends a run that hangs.

Example:

    python3 testing/vioarr_software_boot.py --build build/v3d-arm64 \\
        --mesa-build build/mesa-aarch64-llvmpipe-s3 \\
        --firmware /usr/share/edk2/aarch64/QEMU_EFI.fd \\
        --firmware-vars /usr/share/edk2/aarch64/QEMU_VARS.fd \\
        --output build/boot-tests/vioarr-software/arm64
"""
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys

import console_picture
import fb_display_boot
import glesreadback_boot
import glesreadback_software_boot
import gleswindow_software_boot
import power_boot
import sdtransfer_image
import thread_end_boot
import usb_disk_boot
import vioarr_build

sys.path.append(str(Path(__file__).resolve().parent / 'vioarr'))
import scene_picture  # noqa: E402  It is in the directory of the host tests.

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PROGRAM = sdtransfer_image.PROGRAMS['vioarr']
PLACES = (1, 2)

# How far the search for a shadow at another place goes.
MOST_SHADOW_SHIFT = 12

# How often the runner looks at the guest between the two black pictures, with a pause each time.
BLACK_LOOKS = 40

# The lines of the test entry.
SCREEN = re.compile(r'vioarrtest: the screen is (\d+) x (\d+), the window \d+ x \d+')
PLACE_LINES = {number: re.compile(rf'vioarrtest: place {number}, the window is at -?\d+, -?\d+') for number in PLACES}
STOPPING = re.compile(r'vioarrtest: stopping')
PASSED = re.compile(r'vioarrtest: PASS after (\d+) frames, the server was stopped')
FAILED = re.compile(r'vioarrtest: FAIL[^\n]*')
STEP_FAILED = re.compile(r'\[error-\d+-\d+\] (vioarrtest: (?!FAIL)[^\n]*)')

# The lines of the server.
RENDERER = re.compile(r'\[vioarr_screen\] (\d+) x (\d+) at (\d+) mHz, drawn by ([^\n]*)')
TRIED_AGAIN = re.compile(r'\[vioarr_screen\] eglInitialize failed on try \d+')
ENDED = re.compile(r'\[vioarr_engine\] ended after (\d+) frames for (\d+) requests')
SERVER_ENDS = re.compile(r'\[vioarr\] the server ends[^\n]*')
SERVER_ERROR = re.compile(r'\[(?:error|warn)-\d+-\d+\] (\[vioarr[^\n]*)')

# The lines of processd about the process of the server.
STARTED = re.compile(r'__ProcessNew name=vioarr\.dll.*?registering process (\d+)/', re.DOTALL)

SCENE = scene_picture.Scene(vioarr_build.TEST_SOURCE, vioarr_build.DEFAULT_VIOARR / 'core/engine/vioarr_canvas.c')


class Part:
    """The window in a picture, with the members of a picture that the checks use."""

    def __init__(self, picture, left, top):
        self.picture, self.left, self.top = picture, left, top
        self.width, self.height = SCENE.window_width, SCENE.window_height

    def line(self, y, first=0, last=None):
        last = self.width if last is None else last
        return self.picture.line(self.top + y, self.left + first, self.left + last)


def name_area_fault(area, rows, square):
    """What is wrong with an area that has a square in each corner, or None for another fault. rows
    has the rows of pixels that are known, by their number."""
    if all(area.line(y) == rows[area.height - 1 - y] for y in rows if area.height - 1 - y in rows):
        return 'upside down'
    if all(area.line(y) == gleswindow_software_boot.mirror(line) for y, line in rows.items()):
        return 'mirrored'
    if all(area.line(y) == gleswindow_software_boot.exchange_red_and_blue(line) for y, line in rows.items()):
        return 'shown with red and blue exchanged'
    return (gleswindow_software_boot.find_shift(area, rows, sorted(rows))
            or gleswindow_software_boot.find_row_error(area, rows, square))


def find_shadow_shift(picture, number):
    """How far the shadow is from its place, as a text, or None."""
    for count in range(1, MOST_SHADOW_SHIFT + 1):
        for x, y in ((count, 0), (-count, 0), (0, count), (0, -count)):
            if differs(picture, number, shadow=(x, y)) is None:
                return f'the shadow is {x} pixels to the right and {y} pixels down from its place'
    return None


def differs(picture, number, **wrong):
    return SCENE.find_difference(picture.pixels, picture.width, picture.height, number, **wrong)


def find_scene_fault(picture, log, number):
    """What is wrong with a picture of the scene, or None."""
    size = SCREEN.search(log)
    if (picture.width, picture.height) != (int(size.group(1)), int(size.group(2))):
        return f'the picture has {picture.width}x{picture.height} pixels and the screen {size.group(1)}x{size.group(2)}'
    pixel = differs(picture, number)
    if pixel is None:
        return None
    if not picture.pixels.strip(b'\0'):
        return 'the screen is black'
    if differs(picture, number, window=False, shadow=None) is None:
        return 'there is no window'
    if differs(picture, sum(PLACES) - number) is None:
        return 'the window is at the other place'

    # The rows above and below the window with its shadow have the background alone.
    width, height = picture.width, picture.height
    left, top = SCENE.place(number, width, height)
    first = top + SCENE.shadow_y
    last = first + SCENE.window_height + SCENE.shadow_height
    rows = {y: SCENE.painted_row(y, width, height, SCENE.background_color, SCENE.background_square)
            for y in range(height) if not first <= y < last}
    if any(picture.line(y) != line for y, line in rows.items()):
        fault = name_area_fault(picture, rows, min(SCENE.background_square, first))
        if fault:
            return 'the screen is ' + fault
        return 'the screen shows the log' if not console_picture.read_rows(picture)[1] else pixel

    window = Part(picture, left, top)
    rows = {y: SCENE.painted_row(y, SCENE.window_width, SCENE.window_height, SCENE.window_color, SCENE.window_square)
            for y in range(SCENE.window_height)}
    if any(window.line(y) != line for y, line in rows.items()):
        if differs(picture, number, shadow_inside=True) is None:
            return 'the shadow lies on the window'
        fault = name_area_fault(window, rows, SCENE.window_square)
        return 'the window is ' + fault if fault else pixel
    if differs(picture, number, shadow=None) is None:
        return 'the window has no shadow'
    return find_shadow_shift(picture, number) or pixel


def take_place(guest, number):
    """Takes pictures of a place until one is right or the next step begins. The machine stays
    stopped while a picture is checked, so that the guest does not get to the next step by then."""
    following = PLACE_LINES.get(number + 1, STOPPING)
    problem = 'no picture was taken before the next step'
    while True:
        picture, log = guest.picture(f'place-{number}')
        late = following.search(log) or FAILED.search(log)
        if not late:
            problem = find_scene_fault(picture, log, number)
        guest.resume()
        if problem is None:
            return []
        if late or not guest.goes_on(fb_display_boot.SHORT_PAUSE):
            return [f'place {number}: {problem}']


def check_log_is_back(picture, log):
    """What is wrong with a picture that was taken after the last line of the program."""
    if not picture.pixels.strip(b'\0'):
        return ['the screen is black']
    if differs(picture, PLACES[-1]) is None:
        return ['the screen still shows the scene']
    end, problems = console_picture.find_position(picture, log)
    if problems:
        return problems
    passed = PASSED.search(log)
    if end < len(console_picture.expected_rows(log[:passed.end()], picture.columns)):
        return ['the screen shows an old frame of the log, without the last line of the program']
    if end < len(console_picture.expected_rows(log, picture.columns)):
        return ['the last lines of the log are not on the screen']
    return []


def find_missing_ends(log):
    """What the log does not say after the scene. The server gives the screen back before the program
    writes its last line, so the image of syslogd can come before that line."""
    stopping = STOPPING.search(log)
    if stopping is None or PASSED.search(log) is None:
        return []
    problems = []
    if console_picture.IMAGE_SHOWN.search(log, stopping.end()) is None:
        problems.append('syslogd got no console image on the screen after the program')
    if read_exit_code(log) is None:
        problems.append('processd did not log the exit of the program')
    return problems


def take_after(guest):
    """Takes pictures until one shows the whole log again and the log says why. Returns what is
    wrong with the last picture."""
    while True:
        picture, log = guest.picture('after')
        guest.resume()
        problems = check_log_is_back(picture, log)
        if (not problems and not find_missing_ends(log)) or not guest.goes_on():
            return ['the log did not come back: ' + text for text in problems]


def take_black(guest):
    """Takes pictures until one is black. Returns what is wrong with the last one."""
    while True:
        picture, _ = guest.picture('black-1')
        guest.resume()
        if not picture.pixels.strip(b'\0'):
            return []
        if not guest.goes_on(fb_display_boot.SHORT_PAUSE):
            return ['the screen did not turn black']


def exercise_server(guest):
    """The pictures of the real server."""
    pictures = {}
    if not fb_display_boot.wait_for(guest, re.compile('syslogd: '), fb_display_boot.SHORT_PAUSE, SERVER_ENDS):
        return pictures
    pictures['before'] = fb_display_boot.take_before(guest, RENDERER, SERVER_ENDS)
    if not fb_display_boot.wait_for(guest, RENDERER, failed=SERVER_ENDS):
        return pictures
    pictures['black-1'] = take_black(guest)

    # Nothing may happen any more. A crash or the end of the server would come in this time.
    for _ in range(BLACK_LOOKS):
        if not guest.goes_on():
            return pictures
    picture, _ = guest.picture('black-2')
    guest.resume()
    pictures['black-2'] = ['the screen did not stay black'] if picture.pixels.strip(b'\0') else []
    return pictures


def exercise(guest, entry):
    """Takes the pictures at their moments. Returns the problems of each one. A picture whose
    moment never came is not in the answer, and the log then says why."""
    if entry == vioarr_build.SERVER:
        return exercise_server(guest)
    pictures = {}
    if not fb_display_boot.wait_for(guest, re.compile('syslogd: '), fb_display_boot.SHORT_PAUSE, FAILED):
        return pictures
    pictures['before'] = fb_display_boot.take_before(guest, SCREEN, FAILED)
    for number in PLACES:
        if not fb_display_boot.wait_for(guest, PLACE_LINES[number], fb_display_boot.SHORT_PAUSE, FAILED):
            return pictures
        pictures[f'place-{number}'] = take_place(guest, number)
    if not fb_display_boot.wait_for(guest, PASSED, failed=FAILED):
        return pictures
    pictures['after'] = take_after(guest)
    return pictures


def read_exit_code(log):
    """The exit code of the server that processd logged, or None."""
    started = STARTED.search(log)
    if started is None:
        return None
    match = re.search(rf'PmTerminateProcess process {started.group(1)} exitted with code: (-?\d+)', log)
    return None if match is None else int(match.group(1))


def check_screen(log):
    """What the log says about the renderer and the searches for a graphics device."""
    problems = []
    renderer = RENDERER.search(log)
    if renderer is None or 'llvmpipe' not in renderer.group(4):
        problems.append(f'the server was not drawn by llvmpipe: {renderer.group(4) if renderer else None}')
    starts = 1 + len(TRIED_AGAIN.findall(log))
    searches = len(glesreadback_boot.DEVICE_SEARCH_LINE.findall(log))
    if searches != starts:
        problems.append(f'eglInitialize was called {starts} times and looked for a graphics device {searches} times')
    return problems


def check_end(log):
    """What the log says about the frames and the end of a program that passed."""
    problems = []
    ended = ENDED.search(log)
    frames, requests = (int(value) for value in ended.groups()) if ended else (None, None)
    if frames is None:
        problems.append('the engine did not log its end')
    elif not 2 <= frames <= requests:
        problems.append(f'the server drew {frames} frames for {requests} requests')
    elif int(PASSED.search(log).group(1)) != frames:
        problems.append(f'the program counts {PASSED.search(log).group(1)} frames and the engine {frames}')
    code = read_exit_code(log)
    if code not in (None, 0):
        problems.append(f'the program ended with the exit code {code}')
    return problems


def find_problems(log, pictures, smp, entry):
    """What went wrong, the cause before what follows from it."""
    problems = ['the guest crashed: ' + line for line in log.splitlines()
                if any(marker in line for marker in FATAL_MARKERS)]
    not_used = gleswindow_software_boot.NOT_USED.search(log)
    if console_picture.SERVING.search(log) is None:
        problems.append('the module did not start')
    if STARTED.search(log) is None:
        problems.append('the program did not start')
    if not_used:
        problems.append('Mesa found a graphics device: ' + not_used.group(0))
    problems += ['the server reported a problem: ' + text for text in SERVER_ERROR.findall(log)]
    problems += ['the program reported a problem: ' + text for text in STEP_FAILED.findall(log)]
    if entry == vioarr_build.SERVER:
        names = ('before', 'black-1', 'black-2')
        problems += check_screen(log)
        if read_exit_code(log) is not None:
            problems.append(f'the server ended with the exit code {read_exit_code(log)}')
    else:
        names = ('before', 'place-1', 'place-2', 'after')
        failed = FAILED.search(log)
        if failed:
            problems.append('the program failed: ' + failed.group(0))
        elif PASSED.search(log) is None:
            problems.append('the program did not finish')
        else:
            problems += check_screen(log) + check_end(log)
    cores = 1 + len(set(thread_end_boot.CORE_ONLINE.findall(log)))
    if cores != smp:
        problems.append(f'{cores} of {smp} cores came online')

    for name in names:
        problems += pictures.get(name, [f'there is no picture "{name}"'])
    return problems + (find_missing_ends(log) if entry == vioarr_build.TEST else [])


def read_numbers(log):
    """The numbers of the server, for the report alone."""
    renderer, ended = RENDERER.search(log), ENDED.search(log)
    return {'screen': [int(renderer.group(1)), int(renderer.group(2))] if renderer else None,
            'refresh_mhz': int(renderer.group(3)) if renderer else None,
            'renderer': renderer.group(4) if renderer else None,
            'frames': int(ended.group(1)) if ended else None,
            'requests': int(ended.group(2)) if ended else None,
            'exit_code': read_exit_code(log)}


def read_times(log):
    """Times of the guest, for the report alone."""
    times = {}
    for name, pattern in (('module_serves', console_picture.SERVING),
                          ('first_console_image', console_picture.IMAGE_SHOWN), ('program_starts', STARTED),
                          ('screen_made', RENDERER), ('place_1', PLACE_LINES[1]), ('place_2', PLACE_LINES[2]),
                          ('stopping', STOPPING), ('engine_ended', ENDED), ('program_passed', PASSED)):
        match = pattern.search(log)
        times[name] = None if match is None else fb_display_boot.time_of(log, match)
    stopping = STOPPING.search(log)
    match = console_picture.IMAGE_SHOWN.search(log, stopping.end()) if stopping else None
    times['log_is_back'] = None if match is None else fb_display_boot.time_of(log, match)
    return times


def check_entry(parser_error, args):
    """Stops when --program was built with another entry than the one the runner expects."""
    description = args.program.resolve().with_suffix('.json') if args.program else None
    if description is not None and description.exists():
        built = json.loads(description.read_text()).get('entry')
        if built != args.entry:
            parser_error(f'{args.program} has the entry "{built}" and not "{args.entry}"')


class Builder:
    """testing/vioarr_build.py with the entry of this run, for the shared code that builds the image."""

    __name__ = vioarr_build.__name__

    def __init__(self, entry):
        self.entry = entry

    def build(self, mesa_build, output):
        return vioarr_build.build(mesa_build, output, entry=self.entry)


def run(args, build, out, logs):
    """Builds the image, boots it and takes the pictures. Returns the result."""
    image, facts = glesreadback_software_boot.find_image(args, out, logs, PROGRAM, Builder(args.entry))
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
            pictures = exercise(guest, args.entry)
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    text = thread_end_boot.read_log(out)
    problems = find_problems(text, pictures, args.smp, args.entry)
    if exit_code is not None:
        problems.insert(0, f'QEMU ended by itself with {exit_code}')
    if guest.timed_out:
        problems.append('the run did not finish in time')
    return {'arch': arch, 'smp': args.smp, 'entry': args.entry, 'build': str(build), 'image': str(image), **facts,
            'pictures': pictures, 'numbers': read_numbers(text), 'times_ms': read_times(text),
            'program_lines': re.findall(r'(?:vioarrtest: |\[vioarr)[^\n]*', text),
            'mesa_lines': glesreadback_boot.MESA_LINE.findall(text),
            'problems': problems, 'pass': not problems}


def add_options(parser):
    parser.add_argument('--entry', choices=(vioarr_build.SERVER, vioarr_build.TEST), default=vioarr_build.TEST,
                        help='The entry of the server that the image has or gets (default: test)')


def main():
    args = glesreadback_software_boot.parse_arguments(__doc__, vioarr_build, add_options)
    check_entry(sys.exit, args)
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
    print(json.dumps({key: result[key] for key in ('entry', 'smp', 'pictures', 'numbers', 'times_ms', 'problems',
                                                   'pass')}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('vioarr software boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
