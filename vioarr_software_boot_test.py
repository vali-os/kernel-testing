"""Check vioarr_software_boot.py without QEMU, with logs and pictures that this script makes.

A guest is a list of moments, each with a serial log and a screen, as in fb_display_boot_test.py.
The good one must pass, and one with a single fault must fail with the name of that fault. The
script also checks that testing/vioarr_build.py stops when a source changes during the build.
--mutation-check changes one rule of the runner at a time, and this script must then fail at one of
its checks. Needs Python 3 and the Vioarr checkout next to this repository. Run from anywhere.
"""
import argparse
import functools
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
# The functions under test come first. fb_display_boot_test puts the tree in front of the import
# path, and a changed copy of the runner would not be found after that.
import vioarr_software_boot as runner  # noqa: E402
import console_picture  # noqa: E402
import console_picture_test as drawing  # noqa: E402
import fb_display_boot  # noqa: E402
import fb_display_boot_test as base  # noqa: E402
from fb_display_boot_test import check, make_log  # noqa: E402
import gleswindow_software_boot  # noqa: E402
import vioarr_build  # noqa: E402

WIDTH, HEIGHT = drawing.WIDTH, 480
ROWS = (HEIGHT - 2 * console_picture.MARGIN) // console_picture.CELL_HEIGHT
SCENE = runner.SCENE
CORES = 2
TEST, SERVER = vioarr_build.TEST, vioarr_build.SERVER

SERVING = f'[trace-0-1] fb-display 17: serving the {WIDTH}x{HEIGHT} framebuffer of the firmware (red first)'
IMAGE_SHOWN = '[trace-0-3] syslogd: console image 1 is on the screen'
SEARCH = '[error-0-2] MESA: vali: no device of protocol 16720 was announced before the deadline (1 others)'
LLVMPIPE = 'llvmpipe (LLVM 23.1.1, 128 bits)'
SCREEN_MADE = f'[trace-0-2] [vioarr_screen] {WIDTH} x {HEIGHT} at 60000 mHz, drawn by {LLVMPIPE}'
ENGINE_ENDED = '[trace-0-2] [vioarr_engine] ended after 4 frames for 10 requests'
PASS = '[debug-0-2] vioarrtest: PASS after 4 frames, the server was stopped'
EXIT = '[trace-1-8] PmTerminateProcess process 79 exitted with code: 0'


def say(text, level='debug'):
    return f'[{level}-0-2] vioarrtest: {text}'


BOOT = [f'[debug-1-{number}] line {number} of the boot' for number in range(20)]
BOOT += ['[trace-1-0] CpuCoreStart 1 is online', '[trace-1-8] __ProcessNew name=vioarr.dll',
         '[trace-1-8] PmCreateProcess registering process 79/80',
         '[trace-1-8] PmTerminateProcess process 12 exitted with code: 3']
SHOWN = BOOT + ['[debug-0-3] syslogd: started', SERVING, IMAGE_SHOWN]
CREATED = SHOWN + [SEARCH, SCREEN_MADE]
PLACE_1 = CREATED + [say(f'the screen is {WIDTH} x {HEIGHT}, the window 400 x 240'),
                     say('place 1, the window is at 80, 60')]
PLACE_2 = PLACE_1 + [say('place 2, the window is at 240, 156')]
STOPPING = PLACE_2 + [say('stopping')]
PASSED = STOPPING + [ENGINE_ENDED, PASS]
BACK = PASSED + [EXIT, IMAGE_SHOWN]


# Reading the text of a picture takes the longest here, and the pictures of the log are used many
# times.
_read_rows = functools.lru_cache(None)(console_picture.read_rows)


def read_rows(picture):
    rows, problems = _read_rows(picture)
    return list(rows), list(problems)


console_picture.read_rows = read_rows


def make_picture(rows):
    return drawing.picture(b''.join(rows), len(rows))


@functools.lru_cache(None)
def draw_log(lines):
    rows = console_picture.expected_rows(make_log(lines), drawing.COLUMNS)
    return drawing.picture(drawing.draw(rows[-ROWS:], height=HEIGHT), HEIGHT)


def log_screen(lines):
    return draw_log(tuple(lines))


@functools.lru_cache(None)
def _scene_rows(number, wrong):
    return tuple(bytes(SCENE.draw_row(y, WIDTH, HEIGHT, number, **dict(wrong))[0]) for y in range(HEIGHT))


def scene_rows(number, **wrong):
    return list(_scene_rows(number, tuple(wrong.items())))


def scene(number, **wrong):
    return make_picture(scene_rows(number, **wrong))


BLACK = make_picture([bytes(WIDTH * 3)] * HEIGHT)


def good():
    return [(BOOT, BLACK), (SHOWN, log_screen(SHOWN)), (CREATED, BLACK), (PLACE_1, scene(1)), (PLACE_2, scene(2)),
            (STOPPING, scene(2)), (PASSED, BLACK), (BACK, log_screen(BACK))]


def good_server():
    return [(BOOT, BLACK), (SHOWN, log_screen(SHOWN))] + [(CREATED, BLACK)] * (runner.BLACK_LOOKS + 2)


def run(moments, smp=CORES, entry=TEST):
    guest = base.FakeGuest(moments)
    pictures = runner.exercise(guest, entry)
    check(not guest.stopped, 'the machine is left stopped')
    return runner.find_problems(guest.log(), pictures, smp, entry), guest


def expect(moments, text, name, entry=TEST):
    """The first problem must be the one with this text."""
    problems, _ = run(moments, entry=entry)
    check(bool(problems) and text in problems[0], f'{name}: "{text}" expected first, got {problems}')


def with_screen(position, picture):
    """The good guest with another screen at one moment."""
    moments = good()
    moments[position] = (moments[position][0], picture)
    return moments


def replace_lines(old, new, moments=None):
    """A guest whose log has another line from the start on, or not that line for None."""
    changed_moments = []
    for lines, picture in moments or good():
        changed = [new if line == old else line for line in lines if line != old or new is not None]
        is_log = lines in (SHOWN, BACK)
        changed_moments.append((changed, log_screen(changed) if is_log else picture))
    return changed_moments


def test_good_run():
    problems, guest = run(good())
    check(not problems, f'the good run fails: {problems}')
    check(guest.taken == ['before', 'place-1', 'place-2', 'after', 'after'],
          f'the pictures of the good run: {guest.taken}')
    check(guest.pauses[:4] == [fb_display_boot.SHORT_PAUSE] * 4, 'the pauses before a picture are short')

    # The frame of a place can come after its line.
    late = good()
    late[3:5] = [(PLACE_1, BLACK), (PLACE_1, scene(1)), (PLACE_2, scene(1)), (PLACE_2, scene(2))]
    check(not run(late)[0], 'a frame that is on its way is no fault')
    behind = good()
    behind.insert(-1, (BACK, log_screen(PLACE_2)))
    check(not run(behind)[0], 'a screen that is behind for a while is no fault')
    early = STOPPING + [IMAGE_SHOWN, ENGINE_ENDED, PASS, EXIT]
    check(not run(good()[:6] + [(early, log_screen(early))])[0], 'the console image can come before the last line')
    soft = scene_rows(1)
    left, top = SCENE.place(1, WIDTH, HEIGHT)
    row = bytearray(soft[top + 20])
    row[(left - 3) * 3] += 2
    soft[top + 20] = bytes(row)
    check(not run(with_screen(3, make_picture(soft)))[0], 'the shadow may differ by 2')


def replace_window(rows, number, change):
    """The scene with other pixels in the window. change gets the rows of the window."""
    left, top = SCENE.place(number, WIDTH, HEIGHT)
    first, last = left * 3, (left + SCENE.window_width) * 3
    window = change([rows[top + y][first:last] for y in range(SCENE.window_height)])
    for y, line in enumerate(window):
        rows[top + y] = rows[top + y][:first] + line + rows[top + y][last:]
    return make_picture(rows)


def with_step(rows, error):
    """The rows as a copy with a wrong step between the rows of the source finds them."""
    size = len(rows[0])
    flat = b''.join(rows)
    step = size + error * 3
    return [flat[y * step:y * step + size].ljust(size, b'\0') for y in range(len(rows))]


def with_short_steps(rows, extra):
    """The same for a source with more pixels in a row than the copy knows."""
    size = len(rows[0])
    flat = b''.join(row + b'\x99' * (extra * 3) for row in rows)
    return [flat[y * size:(y + 1) * size] for y in range(len(rows))]


def test_wrong_scenes():
    rows = scene_rows(1)
    black = bytes(WIDTH * 3)
    left, top = SCENE.place(1, WIDTH, HEIGHT)
    mirror, exchange = gleswindow_software_boot.mirror, gleswindow_software_boot.exchange_red_and_blue
    pixel = bytearray(b''.join(rows))
    pixel[-1] ^= 1
    shadow = [bytearray(row) for row in rows]
    shadow[top + 20][(left - 3) * 3] += 3
    inner = [bytearray(row) for row in rows]
    inner[top + 100][(left + 100) * 3] ^= 1
    cases = [
        ('black', BLACK, 'the screen is black'),
        ('log', log_screen(PLACE_1), 'the screen shows the log'),
        ('size', make_picture(rows[:-1]), f'the picture has {WIDTH}x{HEIGHT - 1} pixels'),
        ('last pixel', drawing.picture(bytes(pixel), HEIGHT), f'the pixel {WIDTH - 1}, {HEIGHT - 1} is ffff01'),
        ('no window', scene(1, window=False, shadow=None), 'there is no window'),
        ('other place', scene(2), 'the window is at the other place'),
        ('no shadow', scene(1, shadow=None), 'the window has no shadow'),
        ('shadow on the window', scene(1, shadow_inside=True), 'the shadow lies on the window'),
        ('shadow too low', scene(1, shadow=(0, 3)), 'the shadow is 0 pixels to the right and 3 pixels down'),
        ('shadow to the left', scene(1, shadow=(-12, 0)), 'the shadow is -12 pixels to the right and 0 pixels down'),
        ('shadow too light', make_picture([bytes(row) for row in shadow]),
         f'the pixel {left - 3}, {top + 20} is'),
        ('pixel of the window', make_picture([bytes(row) for row in inner]),
         f'the pixel {left + 100}, {top + 100} is e1e0e0, expected e0e0e0'),
    ]
    areas = (
        ('upside down', lambda area: area[::-1], 'upside down'),
        ('mirrored', lambda area: [mirror(row) for row in area], 'mirrored'),
        ('exchanged colors', lambda area: [exchange(row) for row in area], 'shown with red and blue exchanged'),
        ('two rows down', lambda area: [bytes(len(area[0]))] * 2 + area[:-2], 'shifted down by 2 rows'),
        ('a row up', lambda area: area[1:] + [bytes(len(area[0]))], 'shifted up by 1 rows'),
        ('a pixel to the right', lambda area: [bytes(3) + row[:-3] for row in area],
         'shifted to the right by 1 pixels'),
        ('three pixels to the left', lambda area: [row[9:] + bytes(9) for row in area],
         'shifted to the left by 3 pixels'),
        ('steps too long', lambda area: with_step(area, 16),
         'the row length is wrong by 16 pixels, the steps are too long'),
        ('steps too short', lambda area: with_short_steps(area, 24),
         'the row length is wrong by 24 pixels, the steps are too short'),
    )
    for name, change, text in areas:
        cases.append((name, make_picture(change(rows)), 'the screen is ' + text))
        cases.append(('window ' + name, replace_window(scene_rows(1), 1, change), 'the window is ' + text))
    check(black == rows[0][:0].ljust(WIDTH * 3, b'\0'), 'a black row')
    for name, picture, text in cases:
        expect(with_screen(3, picture), 'place 1: ' + text, name)
        problems, _ = run(with_screen(3, picture))
        check(len(problems) == 1, f'{name}: one fault has one problem: {problems}')
    expect(with_screen(4, scene(1)), 'place 2: the window is at the other place', 'a window that did not move')


def test_moments():
    late = good()
    late[3:5] = [(PLACE_2, scene(2))]
    expect(late, 'place 1: no picture was taken before the next step', 'a late picture')
    # The last wrong picture is named, and not the one of the next step.
    late[3:4] = [(PLACE_1, BLACK), (PLACE_1, scene(1, shadow=None)), (PLACE_2, scene(2))]
    expect(late, 'place 1: the window has no shadow', 'the last wrong picture')
    last = good()
    last[4:6] = [(STOPPING, scene(2))]
    expect(last, 'place 2: no picture was taken before the next step', 'a late second picture')
    before = with_screen(1, BLACK)
    expect(before, 'the program showed its image before a picture showed the log', 'no log before')


def test_after():
    back = 'the log did not come back: '
    expect(with_screen(7, BLACK), back + 'the screen is black', 'a black screen')
    expect(with_screen(7, scene(2)), back + 'the screen still shows the scene', 'a scene that stays')
    expect(with_screen(7, log_screen(STOPPING)), back + 'the screen shows an old frame of the log', 'an old frame')
    more = BACK + ['[warn-1-4] one more line']
    expect(good()[:7] + [(more, log_screen(BACK))], back + 'the last lines of the log are not on the screen',
           'a missing line')
    check(not run(good()[:7] + [(more, log_screen(more))])[0], 'a line after the program is on the screen')
    problems, _ = run(good()[:7] + [(PASSED + [EXIT], log_screen(PASSED))])
    check(problems == ['syslogd got no console image on the screen after the program'],
          f'an image from before the end does not count: {problems}')
    problems, _ = run(replace_lines(EXIT, None))
    check(problems == ['processd did not log the exit of the program'], f'no exit: {problems}')


def test_log():
    expect(replace_lines(SERVING, None), 'the module did not start', 'no module')
    expect(replace_lines(BOOT[-3], None), 'the program did not start', 'no program')
    expect(replace_lines(SCREEN_MADE, SCREEN_MADE.replace('llvmpipe', 'softpipe')),
           'the server was not drawn by llvmpipe: softpipe', 'another renderer')
    expect(replace_lines(SCREEN_MADE, None), 'the server was not drawn by llvmpipe: None', 'no renderer')
    expect(replace_lines(SEARCH, None), 'eglInitialize was called 1 times and looked for a graphics device 0 times',
           'no search')
    more = [(lines + [SEARCH] if PASS in lines else lines, picture) for lines, picture in good()]
    more[-1] = (more[-1][0], log_screen(more[-1][0]))
    expect(more, 'eglInitialize was called 1 times and looked for a graphics device 2 times', 'one more search')
    tried = make_log([SEARCH, '[error-0-2] [vioarr_screen] eglInitialize failed on try 1, egl error 0x3001', SEARCH,
                      SCREEN_MADE])
    check(not runner.check_screen(tried), 'a start that is tried again has a search of its own')

    every = replace_lines(ENGINE_ENDED, ENGINE_ENDED.replace('for 10', 'for 4'))
    check(not run(every)[0], 'every request can have a frame of its own')
    for frames, requests in ((1, 10), (11, 10)):
        line = ENGINE_ENDED.replace('4 frames for 10', f'{frames} frames for {requests}')
        expect(replace_lines(ENGINE_ENDED, line), f'the server drew {frames} frames for {requests} requests', 'frames')
    expect(replace_lines(ENGINE_ENDED, ENGINE_ENDED.replace('4', '5')),
           'the program counts 4 frames and the engine 5', 'two counts')
    expect(replace_lines(ENGINE_ENDED, None), 'the engine did not log its end', 'no end')
    # exit(EXIT_FAILURE) gives 1.
    for code in (1, -1):
        expect(replace_lines(EXIT, EXIT.replace('code: 0', f'code: {code}')),
               f'the program ended with the exit code {code}', 'exit')
    warning = '[warn-0-2] [vioarr_display] open got no answer, code 110'
    expect(replace_lines(SEARCH, SEARCH, [(lines + [warning] if PASS in lines else lines, picture)
                                          for lines, picture in good()[:-1]]
                         + [(BACK + [warning], log_screen(BACK + [warning]))]),
           'the server reported a problem: [vioarr_display] open got no answer', 'a warning of the server')

    refused = SHOWN + ['[error-0-2] MESA: vali: software rendering is not used next to a graphics device',
                       say('FAIL after 0 frames, the server did not start', 'error')]
    expect([(SHOWN, log_screen(SHOWN)), (refused, log_screen(refused))], 'Mesa found a graphics device', 'a V3D')
    small = CREATED + [say('the screen is smaller than 640 x 480', 'error'), say('FAIL after 1 frames', 'error')]
    small_run = [(SHOWN, log_screen(SHOWN))] + [(small, log_screen(small))] * 20
    expect(small_run, 'the program reported a problem: vioarrtest: the screen is smaller', 'a small screen')
    check('the program failed: vioarrtest: FAIL after 1 frames' in run(small_run)[0], 'the last line is named')
    check(len(run(small_run)[1].pauses) <= 2, 'a program that failed ends the run')
    lost = PLACE_1 + [say('FAIL after 3 frames, the screen was lost', 'error')]
    check(len(run(good()[:3] + [(lost, BLACK)] * 20)[1].pauses) <= 4, 'a program that fails at a place ends the run')
    expect(good()[:5], 'the program did not finish', 'a program that hangs')
    check('there is no picture "after"' in run(good()[:5])[0], 'a missing picture is named')
    panic = SHOWN + ['[error-0-0] ' + runner.FATAL_MARKERS[0]]
    expect([(SHOWN, log_screen(SHOWN)), (panic, log_screen(panic))], 'the guest crashed', 'crash')
    check(run(good(), 4)[0] == ['2 of 4 cores came online'], 'a core that is missing')


def test_server():
    problems, guest = run(good_server(), entry=SERVER)
    check(not problems, f'the good run of the server fails: {problems}')
    check(guest.taken == ['before', 'black-1', 'black-2'], f'the pictures of the server: {guest.taken}')
    check(len(guest.pauses) >= runner.BLACK_LOOKS, 'the runner looks at the server for a while')

    silent = [line for line in CREATED if 'syslogd: ' not in line]
    expect([(silent, BLACK)], 'there is no picture "before"', 'a server without the first picture', SERVER)
    unseen = good_server()
    unseen[1] = (SHOWN, BLACK)
    expect(unseen, 'the program showed its image before a picture showed the log', 'no log before the server', SERVER)
    late = good_server()
    late[2] = (CREATED, log_screen(CREATED))
    check(not run(late, entry=SERVER)[0], 'the screen can turn black after the line')
    never = good_server()[:2] + [(CREATED, log_screen(CREATED))] * 5
    expect(never, 'the screen did not turn black', 'a log that stays', SERVER)
    back = good_server()
    back[-2:] = [(CREATED, log_screen(CREATED))] * 2
    expect(back, 'the screen did not stay black', 'a log that comes back', SERVER)
    end = '[error-0-2] [vioarr] the server ends after 1 frames: the screen is lost'
    ended = CREATED + [end, EXIT.replace('code: 0', 'code: 1')]
    problems, _ = run(good_server()[:8] + [(ended, log_screen(ended))] * runner.BLACK_LOOKS, entry=SERVER)
    check(problems[:2] == ['the server reported a problem: ' + end.split('] ', 1)[1],
                           'the server ended with the exit code 1'], f'a server that ends: {problems}')
    panic = CREATED + ['[error-0-0] ' + runner.FATAL_MARKERS[0]]
    expect(good_server()[:20] + [(panic, BLACK)] * runner.BLACK_LOOKS, 'the guest crashed', 'a late crash', SERVER)
    expect(replace_lines(SCREEN_MADE, SCREEN_MADE.replace('llvmpipe', 'softpipe'), good_server()),
           'the server was not drawn by llvmpipe', 'another renderer', SERVER)


def test_numbers():
    numbers = runner.read_numbers(make_log(BACK))
    check(numbers == {'screen': [WIDTH, HEIGHT], 'refresh_mhz': 60000, 'renderer': LLVMPIPE, 'frames': 4,
                      'requests': 10, 'exit_code': 0}, f'the numbers: {numbers}')
    times = runner.read_times(make_log(BACK))
    check(times['log_is_back'] == 10 * (len(BACK) - 1) and times['program_passed'] == 10 * BACK.index(PASS),
          f'the times are those of the lines: {times}')
    check(runner.read_times(make_log(SHOWN))['log_is_back'] is None, 'a line that is missing has no time')


def test_sources():
    """The lines that the runner waits for are those of the program and of the server."""
    program = vioarr_build.TEST_SOURCE.read_text()
    check('#define __PREFIX "vioarrtest"' in program, 'the start of the lines')
    for text in ('DEBUG("%s: the screen is %i x %i, the window %i x %i"',
                 'DEBUG("%s: place %i, the window is at %i, %i"',
                 'DEBUG("%s: stopping"', 'DEBUG("%s: PASS after %u frames, %s"', 'ERROR("%s: FAIL after %u frames, %s"',
                 'return "the server was stopped";'):
        check(text in program, f'the program has this line: {text}')
    core = vioarr_build.DEFAULT_VIOARR / 'core'
    for name, text in (('engine/screen/vioarr_screen_egl.c', '[vioarr_screen] %i x %i at %u mHz, drawn by %s'),
                       ('engine/screen/vioarr_screen_egl.c', '[vioarr_screen] eglInitialize failed on try %i'),
                       ('engine/core/vioarr_engine_vali.c', '[vioarr_engine] ended after %u frames for %u requests'),
                       ('vioarr_vali.c', '[vioarr] the server ends after %u frames')):
        check(text in (core / name).read_text(), f'{name} has this line: {text}')


def test_entry():
    """A program that was built with another entry is refused."""
    refused = []
    with tempfile.TemporaryDirectory(prefix='vali-vioarr-entry-') as directory:
        program = Path(directory) / 'vioarr.run'
        program.with_suffix('.json').write_text('{"entry": "server"}')
        for entry in (TEST, SERVER):
            runner.check_entry(refused.append, argparse.Namespace(program=program, entry=entry))
    check(len(refused) == 1 and 'has the entry "server" and not "test"' in refused[0], f'the entry: {refused}')


def test_build():
    """The build stops when a source is changed, added or removed meanwhile."""
    with tempfile.TemporaryDirectory(prefix='vali-vioarr-sources-') as directory:
        root = Path(directory)
        for name in vioarr_build.SOURCE_FILES + ('core/engine/one.c', 'protocols/vioarr.gr', 'libs/common/list.c'):
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(name)
        sources = vioarr_build.Sources(root, TEST)
        check(len(sources.hashes) == 7 and 'testing/target/vioarr/main_vali.c' in sources.hashes, 'the hashes')
        check(len(vioarr_build.Sources(root, SERVER).hashes) == 6, 'the real server has no source of a test')
        sources.require_unchanged()
        for name, change in (('core/engine/one.c', lambda path: path.write_text('changed')),
                             ('libs/common/list.c', lambda path: path.unlink()),
                             ('protocols/new.gr', lambda path: path.write_text('new'))):
            sources = vioarr_build.Sources(root, TEST)
            change(root / name)
            try:
                sources.require_unchanged()
            except SystemExit as error:
                check(name in str(error) and 'changed during the build' in str(error), f'the message: {error}')
                continue
            check(False, f'{name} was changed and the build goes on')


TESTS = (test_good_run, test_wrong_scenes, test_moments, test_after, test_log, test_server, test_numbers, test_sources,
         test_entry, test_build)

# A name, the text in vioarr_software_boot.py (found exactly once) and what replaces it.
MUTATIONS = (
    ('size-ignored', '    if (picture.width, picture.height) != (int(size.group(1)), int(size.group(2))):',
     '    if picture.width != int(size.group(1)):'),
    ('scene-not-compared', '    if pixel is None:\n        return None\n', '    if True:\n        return None\n'),
    ('black-scene-not-named', "    if not picture.pixels.strip(b'\\0'):\n        return 'the screen is black'\n", ''),
    ('missing-window-not-named', "        return 'there is no window'\n", '        return pixel\n'),
    ('other-place-not-named', "        return 'the window is at the other place'\n", '        return pixel\n'),
    ('upside-down-not-named', "        return 'upside down'\n", "        return 'wrong'\n"),
    ('mirrored-not-named', 'gleswindow_software_boot.mirror(line) for', 'line for'),
    ('exchange-not-named', 'gleswindow_software_boot.exchange_red_and_blue(line) for', 'line for'),
    ('shift-not-named', 'gleswindow_software_boot.find_shift(area, rows, sorted(rows))', 'None'),
    ('row-length-not-named', 'gleswindow_software_boot.find_row_error(area, rows, square))', 'None)'),
    ('log-in-the-scene-not-named', "'the screen shows the log' if not console_picture.read_rows(picture)[1] else pixel",
     'pixel'),
    ('window-not-looked-at', '    if any(window.line(y) != line for y, line in rows.items()):', '    if False:'),
    ('shadow-on-the-window-not-named', "            return 'the shadow lies on the window'\n",
     '            return pixel\n'),
    ('fault-of-the-window-is-one-of-the-screen', "return 'the window is ' + fault", "return 'the screen is ' + fault"),
    ('missing-shadow-not-named', "        return 'the window has no shadow'\n", '        return pixel\n'),
    ('moved-shadow-not-named', 'find_shadow_shift(picture, number) or pixel', 'pixel'),
    ('shadow-moves-down-only', 'for x, y in ((count, 0), (-count, 0), (0, count), (0, -count)):',
     'for x, y in ((0, count), (0, -count)):'),
    ('one-try-at-a-place', '        if late or not guest.goes_on(fb_display_boot.SHORT_PAUSE):\n            return [f',
     '        if True:\n            return [f'),
    ('picture-of-the-next-step-counts', '        if not late:\n', '        if True:\n'),
    ('waits-at-a-place-after-a-failure', ' or FAILED.search(log)\n', '\n'),
    ('machine-left-stopped', "            problem = find_scene_fault(picture, log, number)\n        guest.resume()\n",
     "            problem = find_scene_fault(picture, log, number)\n"),
    ('second-place-not-looked-at', '    for number in PLACES:\n', '    for number in PLACES[:1]:\n'),
    ('black-screen-after-not-named', "        return ['the screen is black']\n", "        return ['nothing']\n"),
    ('scene-that-stays-not-named', '    if differs(picture, PLACES[-1]) is None:', '    if False:'),
    ('old-log-not-named', '    if end < len(console_picture.expected_rows(log[:passed.end()], picture.columns)):',
     '    if False:'),
    ('missing-last-line-accepted', '    if end < len(console_picture.expected_rows(log, picture.columns)):',
     '    if False:'),
    ('one-try-after-the-program', 'if (not problems and not find_missing_ends(log)) or not guest.goes_on():',
     'if True:'),
    ('early-console-image-counts', 'IMAGE_SHOWN.search(log, stopping.end()) is None:',
     'IMAGE_SHOWN.search(log) is None:'),
    ('missing-exit-accepted', '    if read_exit_code(log) is None:\n', '    if False:\n'),
    ('exit-of-any-process-counts', "rf'PmTerminateProcess process {started.group(1)} exitted",
     "rf'PmTerminateProcess process \\d+ exitted"),
    ('exit-code-ignored', '    if code not in (None, 0):', '    if False:'),
    ('exit-code-of-a-failure-accepted', '    if code not in (None, 0):', '    if code not in (None, 0, 1):'),
    ('first-picture-of-the-server-not-needed', "        names = ('before', 'black-1', 'black-2')\n",
     "        names = ('black-1', 'black-2')\n"),
    ('renderer-ignored', "    if renderer is None or 'llvmpipe' not in renderer.group(4):", '    if False:'),
    ('searches-ignored', '    if searches != starts:', '    if False:'),
    ('second-try-not-counted', 'starts = 1 + len(TRIED_AGAIN.findall(log))', 'starts = 1'),
    ('one-frame-accepted', '    elif not 2 <= frames <= requests:', '    elif not 1 <= frames <= requests:'),
    ('more-frames-than-requests-accepted', '    elif not 2 <= frames <= requests:', '    elif not 2 <= frames:'),
    ('a-frame-for-every-request-refused',
     '    elif not 2 <= frames <= requests:', '    elif not 2 <= frames < requests:'),
    ('two-counts-accepted', '    elif int(PASSED.search(log).group(1)) != frames:', '    elif False:'),
    ('missing-end-accepted', "        problems.append('the engine did not log its end')\n", '        pass\n'),
    ('graphics-device-not-named', '    if not_used:', '    if False:'),
    ('warning-of-the-server-ignored', 'SERVER_ERROR.findall(log)]', '[]]'),
    ('failed-step-not-named', 'STEP_FAILED.findall(log)]', '[]]'),
    ('failure-not-named', '        if failed:\n', '        if False:\n'),
    ('unfinished-program-accepted', '        elif PASSED.search(log) is None:', '        elif False:'),
    ('missing-module-accepted', '    if console_picture.SERVING.search(log) is None:', '    if False:'),
    ('missing-program-not-named', '    if STARTED.search(log) is None:', '    if False:'),
    ('crash-accepted', 'if any(marker in line for marker in FATAL_MARKERS)]', 'if False]'),
    ('cores-ignored', '    if cores != smp:', '    if False:'),
    ('missing-picture-accepted', "pictures.get(name, [f'there is no picture \"{name}\"'])", 'pictures.get(name, [])'),
    ('server-turns-black-at-once', "        if not guest.goes_on(fb_display_boot.SHORT_PAUSE):\n"
     "            return ['the screen did not turn black']\n", "        return ['the screen did not turn black']\n"),
    ('server-that-does-not-turn-black-accepted', "            return ['the screen did not turn black']\n",
     '            return []\n'),
    ('server-that-does-not-stay-black-accepted',
     "['the screen did not stay black'] if picture.pixels.strip(b'\\0') else []",
     '[]'),
    ('server-not-watched', '    for _ in range(BLACK_LOOKS):', '    for _ in range(0):'),
    ('exit-of-the-server-accepted', '        if read_exit_code(log) is not None:\n', '        if False:\n'),
    ('renderer-of-the-real-server-ignored', "        names = ('before', 'black-1', 'black-2')\n"
     '        problems += check_screen(log)\n', "        names = ('before', 'black-1', 'black-2')\n"),
    ('any-entry-accepted', '        if built != args.entry:', '        if False:'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    for test in TESTS:
        test()
    print('vioarr software boot runner: the good runs and every fault by its name passed', flush=True)
    if args.mutation_check:
        base.mutation_check('vioarr_software_boot.py', Path(__file__).name, MUTATIONS)


if __name__ == '__main__':
    main()
