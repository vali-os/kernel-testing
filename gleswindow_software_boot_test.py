"""Check gleswindow_software_boot.py without QEMU, with logs and pictures that this script makes.

A guest is a list of moments, each with a serial log and a screen, as in
fb_display_boot_test.py. The good one must pass, and one with a single fault must fail with the
name of that fault. --mutation-check changes one rule of the runner at a time, and this script
must then fail at one of its checks. Needs Python 3 alone. Run from anywhere.
"""
import argparse
import functools
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
# The functions under test come first. fb_display_boot_test puts the tree in front of the import
# path, and a changed copy of the runner would not be found after that.
import gleswindow_software_boot as runner  # noqa: E402
import console_picture  # noqa: E402
import console_picture_test as drawing  # noqa: E402
import fb_display_boot  # noqa: E402
import fb_display_boot_test as base  # noqa: E402
from fb_display_boot_test import check, make_log  # noqa: E402

WIDTH, HEIGHT = drawing.WIDTH, 480
ROWS = (HEIGHT - 2 * console_picture.MARGIN) // console_picture.CELL_HEIGHT
SCENE = runner.SCENE
CORES = 2

SERVING = f'[trace-0-1] fb-display 17: serving the {WIDTH}x{HEIGHT} framebuffer of the firmware (red first)'
IMAGE_SHOWN = '[trace-0-3] syslogd: console image 1 is on the screen'
SEARCH = '[error-0-2] MESA: vali: no device of protocol 16720 was announced before the deadline (0 others)'
LLVMPIPE = 'llvmpipe (LLVM 23.1.1, 128 bits), OpenGL ES 3.2 Mesa 26.2.6'


def say(text, level='trace'):
    return f'[{level}-0-2] gles-window: {text}'


def frames(number, first):
    return say(f'round {number}: frames {first}-{first + 9}, sequence {first}-{first + 9}, ms 20.0')


def start(number):
    """The lines of a round up to its timed frames."""
    return [SEARCH, say(f'round {number}: initialize: ok, EGL 1.5 after 2{number}00 ms on try 1'),
            say(f'round {number}: create-window: ok, {WIDTH}x{HEIGHT} after 30 ms, the screen is black'),
            say(f'round {number}: renderer: ok, {LLVMPIPE}')]


def timed(number, count=59):
    return say(f'round {number}: timed-frames: ok, {count} frames, 4{number}000 us on average, longest 90000 us, '
               '7 of them late')


BOOT = [f'[debug-1-{number}] line {number} of the boot' for number in range(20)]
BOOT += ['[trace-1-0] CpuCoreStart 1 is online']
SHOWN = BOOT + ['[debug-0-3] syslogd: started', say('started, 2 rounds in the window of output 0'), SERVING]
FIRST = SHOWN + start(1) + [frames(1, 8)]
SECOND = FIRST + [frames(1, 18)]
ROUND2 = SECOND + [timed(1), say('round 1: new-window: ok, made again after 40 ms, 68 frames shown')] + start(2)
THIRD = ROUND2 + [frames(2, 8)]
FOURTH = THIRD + [frames(2, 18)]
LAST_START = SEARCH + ' at the last start'
ENDED = FOURTH + [timed(2), LAST_START, say('round 2: start-again: ok, a new window after 2050 ms')]
PASSED = ENDED + [say('PASS')]
BACK = PASSED + [IMAGE_SHOWN]


def make_picture(rows):
    return drawing.picture(b''.join(rows), len(rows))


@functools.lru_cache(None)
def draw_log(lines):
    rows = console_picture.expected_rows(make_log(lines), drawing.COLUMNS)
    return drawing.picture(drawing.draw(rows[-ROWS:], height=HEIGHT), HEIGHT)


def log_screen(lines):
    return draw_log(tuple(lines))


@functools.lru_cache(None)
def _window_rows(number, frame):
    background = SCENE.backgrounds[number - 1]
    left = frame % SCENE.places(WIDTH) * SCENE.step
    top = SCENE.top(HEIGHT)
    return tuple(SCENE.shape_row(WIDTH, background, y - top, left) if top <= y < top + SCENE.shape
                 else SCENE.still_row(WIDTH, HEIGHT, background, y) for y in range(HEIGHT))


def window_rows(number, frame):
    return list(_window_rows(number, frame))


def window(number, frame):
    return make_picture(window_rows(number, frame))


BLACK = make_picture([bytes(WIDTH * 3)] * HEIGHT)


def good():
    return [(BOOT, BLACK), (SHOWN, log_screen(SHOWN)), (FIRST, window(1, 18)), (SECOND, window(1, 29)),
            (THIRD, window(2, 19)), (FOURTH, window(2, 28)), (PASSED, BLACK), (BACK, log_screen(BACK))]


def run(moments, smp=CORES):
    guest = base.FakeGuest(moments)
    pictures = runner.exercise(guest)
    check(not guest.stopped, 'the machine is left stopped')
    return runner.find_problems(guest.log(), pictures, smp), guest


def expect(moments, text, name):
    """The first problem must be the one with this text."""
    problems, _ = run(moments)
    check(bool(problems) and text in problems[0], f'{name}: "{text}" expected first, got {problems}')


def with_screen(position, picture):
    """The good guest with another screen at one moment."""
    moments = good()
    moments[position] = (moments[position][0], picture)
    return moments


def replace_lines(old, new):
    """The good guest, whose program writes another line from the start on."""
    moments = []
    for lines, picture in good():
        changed = [new if line == old else line for line in lines if line != old or new is not None]
        is_log = lines in (SHOWN, BACK)
        moments.append((changed, log_screen(changed) if is_log else picture))
    return moments


def test_good_run():
    problems, guest = run(good())
    check(not problems, f'the good run fails: {problems}')
    check(guest.taken == ['before', 'round1-first', 'round1-second', 'round2-first', 'round2-second', 'after', 'after'],
          f'the pictures of the good run: {guest.taken}')
    check(guest.pauses[:4] == [fb_display_boot.SHORT_PAUSE] * 4, 'the pauses before a picture are short')

    # A frame can be much newer than the log. The last of the timed ones is a good one too, and
    # one that starts again at the left.
    check(not run(with_screen(2, window(1, 67)))[0], 'the last timed frame counts')
    check(not run(with_screen(3, window(1, SCENE.places(WIDTH))))[0], 'a triangle at the left again')
    check(not run(with_screen(2, window(1, 17)))[0], 'the last frame of the log can still be shown')
    # The image of syslogd can come before the last line of the program.
    early = ENDED + [IMAGE_SHOWN, say('PASS')]
    check(not run(good()[:6] + [(early, log_screen(early))])[0], 'the console image can come before the last line')
    behind = good()
    behind.insert(-1, (BACK, log_screen(SECOND)))
    check(not run(behind)[0], 'a screen that is behind for a while is no fault')
    early = good()
    early[6] = (PASSED, log_screen(PASSED))
    check(not run(early)[0], 'the screen can be good before syslogd logs its image')
    check(not run(replace_lines(timed(1), timed(1, 60)))[0], 'the last frame can be counted too')


def test_wrong_windows():
    wrong = 'round 1: the picture of the window is wrong: '
    good_rows = window_rows(1, 18)
    flat = b''.join(good_rows)
    black = bytes(WIDTH * 3)

    def cut(pixels):
        return make_picture([pixels[y * WIDTH * 3:(y + 1) * WIDTH * 3].ljust(WIDTH * 3, b'\0') for y in range(HEIGHT)])

    def with_step(error):
        """The rows as a copy with a wrong step between the rows of the driver finds them."""
        step = (WIDTH + error) * 3
        return make_picture([flat[y * step:y * step + WIDTH * 3].ljust(WIDTH * 3, b'\0') for y in range(HEIGHT)])

    one_pixel = bytearray(flat)
    one_pixel[(HEIGHT * WIDTH - 1) * 3 + 2] ^= 1
    edge = bytearray(flat)
    edge[(SCENE.top(HEIGHT) * WIDTH + 5) * 3] ^= 1
    right = bytearray(flat)
    right[((SCENE.top(HEIGHT) + 90) * WIDTH + WIDTH - 1) * 3] ^= 1
    turned = window_rows(1, 18)
    top = SCENE.top(HEIGHT)
    turned[top:top + SCENE.shape] = turned[top:top + SCENE.shape][::-1]
    cases = (
        ('upside down', make_picture(good_rows[::-1]), 'it is upside down'),
        ('mirrored', make_picture([runner.mirror(row) for row in good_rows]), 'it is mirrored'),
        ('exchanged colors', make_picture([runner.exchange_red_and_blue(row) for row in good_rows]),
         'red and blue are exchanged'),
        ('a row down', make_picture([black] + good_rows[:-1]), 'shifted down by 1 rows'),
        ('a row up', make_picture(good_rows[1:] + [black]), 'shifted up by 1 rows'),
        ('three rows up', make_picture(good_rows[3:] + [black] * 3), 'shifted up by 3 rows'),
        ('a pixel to the right', make_picture([bytes(3) + row[:-3] for row in good_rows]),
         'shifted to the right by 1 pixels'),
        ('two pixels to the left', make_picture([row[6:] + bytes(6) for row in good_rows]),
         'shifted to the left by 2 pixels'),
        ('steps too long', with_step(32), 'the row length is wrong by 32 pixels, the steps are too long'),
        # The driver has 64 pixels more in a row, and the copy takes them as part of the window.
        ('steps too short', cut(b''.join(row + b'\x99' * (64 * 3) for row in good_rows)),
         'the row length is wrong by 64 pixels, the steps are too short'),
        ('one more pixel in a row', cut(b''.join(row + b'\x99' * 3 for row in good_rows)),
         'the row length is wrong by 1 pixels, the steps are too short'),
        ('background', window(2, 18), 'the background is 502030, the one of another round, and not 203050'),
        ('the log', log_screen(FIRST), 'the screen shows the log'),
        ('black', BLACK, 'the screen is black'),
        ('last pixel', cut(bytes(one_pixel)), f'pixel {WIDTH - 1},{HEIGHT - 1} is ffff01 and not ffff00'),
        ('size', make_picture(good_rows[:-1]), f'the picture has {WIDTH}x{HEIGHT - 1} pixels'),
        ('no triangle', make_picture([SCENE.still_row(WIDTH, HEIGHT, SCENE.backgrounds[0], y) for y in range(HEIGHT)]),
         f'row {top + 1} is no row of the triangle'),
        ('a triangle that points down', make_picture(turned), f'row {top + 1} is no row of the triangle'),
        ('a pixel in the first row of the triangle', cut(bytes(edge)), f'row {top} is no row of the triangle'),
        ('a pixel to the right of the triangle', cut(bytes(right)), f'row {top + 90} is no row of the triangle'),
        ('an old frame', window(1, 12), 'the triangle is at the place of frame 12, and the display had taken frame 17'),
    )
    for name, picture, text in cases:
        expect(with_screen(2, picture), wrong + text, name)
        problems, _ = run(with_screen(2, picture))
        check(len(problems) == 1, f'{name}: one fault has one problem: {problems}')
    expect(with_screen(4, window(1, 19)), 'round 2: the picture of the window is wrong: the background is 203050',
           'the background of the first round')

    shifted = window_rows(1, 18)
    shifted[top + 60] = SCENE.shape_row(WIDTH, SCENE.backgrounds[0], 60, 18 * SCENE.step + 4)
    expect(with_screen(2, make_picture(shifted)), wrong + f'row {top + 60} is no row', 'a row between two places')


def torn(number, newer, older, rows):
    """A copy that was stopped: the first rows of the triangle are those of the newer frame."""
    split = SCENE.top(HEIGHT) + rows
    return make_picture(window_rows(number, newer)[:split] + window_rows(number, older)[split:])


def test_two_frames():
    """A picture with rows of two frames is taken again, and no other wrong one."""
    def with_first(pictures):
        moments = good()
        return moments[:2] + [(FIRST, picture) for picture in pictures] + moments[3:]

    problems, guest = run(with_first([torn(1, 19, 18, 100), torn(1, 20, 19, 2), window(1, 21)]))
    check(not problems and guest.taken.count('round1-first') == 3, f'two such pictures are no fault: {problems}')
    places = SCENE.places(WIDTH)
    check(not run(with_first([torn(1, places, places - 1, 100), window(1, 59)]))[0], 'a triangle that starts again')
    three = with_first([torn(1, 19 + step, 18 + step, 100) for step in range(3)])
    expect(three, 'round 1: every picture has rows of two frames', 'three such pictures')
    check(run(three)[1].taken.count('round1-first') == 3, 'there are three tries')
    for name, picture in (('two frames too far', torn(1, 20, 18, 100)), ('the older one above', torn(1, 18, 19, 100))):
        expect(with_first([picture, window(1, 21)]),
               'the triangle has rows of frames that do not follow each other', name)
    three_parts = window_rows(1, 18)
    split = SCENE.top(HEIGHT)
    three_parts[split + 50:split + 90] = window_rows(1, 19)[split + 50:split + 90]
    expect(with_first([make_picture(three_parts), window(1, 21)]),
           'the triangle has rows of frames that do not follow each other', 'one block of an older copy')
    upside_down = make_picture(window_rows(1, 18)[::-1])
    expect(with_first([upside_down, window(1, 21)]), 'it is upside down', 'a wrong picture has one try')


def test_moments():
    expect(with_screen(3, window(1, 18)), 'round 1: the triangle did not move between two pictures', 'no movement')
    late = good()
    late[3] = (SECOND + [timed(1)], window(1, 40))
    expect(late, 'the picture came after the timed frames', 'a late picture')
    late[3] = (SECOND + [timed(1)], BLACK)
    expect(late, 'the picture came after the timed frames', 'a late picture of the next window')
    before = good()
    before[1] = (SHOWN, BLACK)
    expect(before, 'the program showed its image before a picture showed the log', 'no log before')


def test_after():
    back = 'the log did not come back: '
    expect(with_screen(7, BLACK), back + 'the screen is black', 'a black screen')
    expect(with_screen(7, window(2, 40)), back + 'the screen still shows the window', 'a window that stays')
    expect(with_screen(7, log_screen(SECOND)), back + 'the screen shows an old frame of the log', 'an old frame')
    more = BACK + ['[warn-1-4] one more line']
    expect(good()[:7] + [(more, log_screen(BACK))], back + 'the last lines of the log are not on the screen',
           'a missing line')
    check(not run(good()[:7] + [(more, log_screen(more))])[0], 'a line after the program is on the screen')
    rows = console_picture.expected_rows(make_log(BACK), drawing.COLUMNS)[-ROWS:]
    rows[3] = rows[2]
    expect(with_screen(7, drawing.picture(drawing.draw(rows, height=HEIGHT), HEIGHT)),
           back + 'the rows on the screen are not in the serial log', 'an old row')
    problems, _ = run(good()[:7] + [(PASSED, log_screen(PASSED))])
    check(problems == ['syslogd got no console image on the screen after the program'],
          f'no line of syslogd: {problems}')
    early = SHOWN + [IMAGE_SHOWN] + PASSED[len(SHOWN):]
    problems, _ = run(good()[:7] + [(early, log_screen(early))])
    check(len(problems) == 1, 'an image of syslogd from before the program does not count')


def test_log():
    expect(replace_lines(SERVING, None), 'the module did not start', 'no module')
    expect(replace_lines(say('started, 2 rounds in the window of output 0'), None), 'the program did not start',
           'no program')
    for number in runner.ROUNDS:
        line = say(f'round {number}: renderer: ok, {LLVMPIPE}')
        expect(replace_lines(line, line.replace('llvmpipe', 'softpipe')),
               f'round {number} was not drawn by llvmpipe: softpipe', 'another renderer')
        expect(replace_lines(line, None), f'round {number} was not drawn by llvmpipe: None', 'no renderer')
        expect(replace_lines(timed(number), timed(number, 599)), f'round {number} has 599 timed frames and not 60',
               'timed seconds')
        expect(replace_lines(timed(number), timed(number, 58)), f'round {number} has 58 timed frames', 'fewer frames')

    # The searches for a graphics device.
    expect(replace_lines(LAST_START, None), 'eglInitialize was called 3 times and looked for a graphics device 2 times',
           'a start without a search')
    twice = [(lines + [SEARCH] if PASSED[-1] in lines else lines, picture) for lines, picture in good()]
    twice[-1] = (twice[-1][0], log_screen(twice[-1][0]))
    expect(twice, 'eglInitialize was called 3 times and looked for a graphics device 4 times', 'one more search')
    line = start(1)[1]
    again = list(BACK)
    again[again.index(line):again.index(line)] = [
        say('round 1: initialize: try 1 failed after 2100 ms, trying again', 'warn'), SEARCH]
    check(not runner.check_rounds(make_log(again)), 'a start that is tried again has a search of its own')
    refused = SHOWN + ['[error-0-2] MESA: vali: software rendering is not used next to a graphics device',
                       say('FAIL at round 1 initialize: eglInitialize failed after 9 ms', 'error')]
    expect([(SHOWN, log_screen(SHOWN)), (refused, log_screen(refused))], 'Mesa found a graphics device', 'a V3D')

    failed = FIRST + [say('round 1: timed-frames: frame 20: eglSwapBuffers failed', 'error'),
                      say('FAIL at round 1 timed-frames: frame 20: eglSwapBuffers failed', 'error')]
    _, guest = run([(failed, window(1, 18))] * 20)
    check(len(guest.pauses) <= 1, f'a program that failed ends the run, {len(guest.pauses)} waits came after it')
    expect(good()[:3] + [(failed, window(1, 18))], 'the program failed: gles-window: FAIL at round 1 timed-frames',
           'a program that failed')
    expect(good()[:5], 'the program did not finish', 'a program that hangs')
    check('there is no picture "after"' in run(good()[:5])[0], 'a missing picture is named')
    panic = SHOWN + ['[error-0-0] ' + runner.FATAL_MARKERS[0]]
    expect([(SHOWN, log_screen(SHOWN)), (panic, log_screen(panic))], 'the guest crashed', 'crash')
    check(run(good(), 4)[0] == ['2 of 4 cores came online'], 'a core that is missing')


def test_numbers():
    numbers = runner.read_numbers(make_log(BACK))
    check(numbers['initialize_ms'] == {'round1': 2100, 'round2': 2200} and numbers['start_again_ms'] == 2050
          and numbers['create_window_ms'] == 30 and numbers['new_window_ms'] == 40, f'the numbers: {numbers}')
    check(numbers['frames']['round2'] == {'count': 59, 'mean_us': 42000, 'longest_us': 90000, 'late': 7},
          f'the frames: {numbers}')
    times = runner.read_times(make_log(BACK))
    check(times['log_is_back'] == 10 * BACK.index(IMAGE_SHOWN)
          and times['program_passed'] == 10 * BACK.index(say('PASS')),
          f'the times are those of the lines: {times}')
    check(runner.read_times(make_log(SHOWN))['log_is_back'] is None, 'a line that is missing has no time')


def test_source():
    """The picture that the runner expects is the one of the program's source."""
    names = ('window_scene.h', 'window_scene.c', 'gleswindow.c')
    header, scene, program = ((runner.TARGET / name).read_text() for name in names)
    check([color.hex() for color in SCENE.corners] == ['ff0000', '00ff00', '0000ff', 'ffff00'], 'the corners')
    check([color.hex() for color in SCENE.backgrounds] == ['203050', '502030'], 'the backgrounds')
    check((SCENE.corner, SCENE.shape, SCENE.step, SCENE.first_timed, SCENE.timed) == (128, 192, 8, 8, 60), 'the sizes')
    for old, new in (('* GLES_WINDOW_STEP;', '* 2U;'), ('scene->Height - GLES_WINDOW_CORNER : 0', '0 : 0'),
                     ('(scene->Height - GLES_WINDOW_SHAPE) / 2U', '0U')):
        check(old in scene, f'the source has "{old}"')
        try:
            runner.Scene(header, scene.replace(old, new), program)
        except ValueError:
            continue
        check(False, f'a changed source is taken: {new}')

    # A pixel is white when its middle lies between the two sides, which meet in the middle of
    # the upper edge and end at the lower corners.
    for row in range(SCENE.shape):
        expected = b''.join(SCENE.white if abs(2 * x + 1 - SCENE.shape) * 2 < 2 * row + 1 else bytes(3)
                            for x in range(SCENE.shape))
        check(SCENE.shape_row(SCENE.shape, bytes(3), row, 0) == expected, f'row {row} of the triangle')

    # The lines that the runner waits for are those of the program.
    for text in ('%s: started, %u rounds in the window of output 0',
                 'initialize: ok, EGL %d.%d after %llu ms on try %u',
                 'initialize: try %u failed after %llu ms, trying again', 'create-window: ok, %dx%d after %llu ms',
                 'renderer: ok, %.*s, %.*s', 'frames %llu-%llu, sequence',
                 'timed-frames: ok, %u frames, %u us on average, longest %u us, %u of them late',
                 'new-window: ok, made again after %llu ms', 'start-again: ok, a new window after %llu ms',
                 '%s: PASS', '%s: FAIL at round %u %s: %s'):
        check(text in program, f'the program has this line: {text}')


TESTS = (test_good_run, test_wrong_windows, test_two_frames, test_moments, test_after, test_log, test_numbers,
         test_source)

# A name, the text in gleswindow_software_boot.py (found exactly once) and what replaces it.
MUTATIONS = (
    ('late-picture-counts', '        if has_timed_frames_end(log, number):', '        if False:'),
    ('size-ignored', '    if (picture.width, picture.height) != size:', '    if picture.width != size[0]:'),
    ('black-window-not-named', "    if not picture.pixels.strip(b'\\0'):\n        return None, 'the screen is black'\n",
     ''),
    ('squares-ignored', '    if any(picture.line(y) != line for y, line in still.items()):', '    if False:'),
    ('last-pixel-ignored', '    if any(picture.line(y) != line for y, line in still.items()):',
     '    if any(picture.line(y)[:-3] != line[:-3] for y, line in still.items()):'),
    ('one-background-for-both-rounds', 'SCENE.backgrounds[number - 1]', 'SCENE.backgrounds[0]'),
    ('triangle-ignored', '    if problem is not None:\n        return None, problem\n',
     '    if problem is not None:\n        return None, None\n'),
    ('upside-down-not-named', "        return 'it is upside down'\n", "        return 'it is wrong'\n"),
    ('mirrored-not-named', 'picture.line(y) == mirror(still[y])', 'False'),
    ('exchange-not-named', 'picture.line(y) == exchange_red_and_blue(still[y])', 'False'),
    ('shift-down-not-named', "for shift, name in ((count, 'down'), (-count, 'up')):",
     "for shift, name in ((-count, 'up'),):"),
    ('shift-up-not-named', "for shift, name in ((count, 'down'), (-count, 'up')):",
     "for shift, name in ((count, 'down'),):"),
    ('one-shift-tried', 'range(1, MOST_SHIFT + 1)', 'range(1, 2)'),
    ('shift-right-not-named', 'picture.line(y)[size:] == still[y][:-size]', 'False'),
    ('shift-left-not-named', 'picture.line(y)[:-size] == still[y][size:]', 'False'),
    ('long-steps-not-named', 'picture.line(y) == pixels[y * step:y * step + width * 3]', 'False'),
    ('short-steps-not-named', '        good = True\n', '        good = False\n'),
    ('row-error-of-one-not-tried', 'range(1, MOST_ROW_ERROR + 1)', 'range(2, MOST_ROW_ERROR + 1)'),
    ('log-in-the-window-not-named', '    if not console_picture.read_rows(picture)[1]:', '    if False:'),
    ('other-round-not-named', 'if middle != background and middle in SCENE.backgrounds:', 'if False:'),
    ('first-row-of-the-triangle-ignored', ' or picture.line(top) != background * width:', ':'),
    ('place-between-two-accepted', 'left % SCENE.step == 0 and ', ''),
    ('row-of-the-triangle-half-checked', 'if good and line == SCENE.shape_row(width, background, row, left) else None',
     'if good else None'),
    ('any-two-frames-taken-again', '    if follows and lefts == ', '    if lefts == '),
    ('any-blocks-taken-again', '    if follows and lefts == [newer] * split + [older] * (len(lefts) - split):',
     '    if follows or newer == older:'),
    ('start-at-the-left-not-followed', '(older // SCENE.step + 1) % SCENE.places(width)', 'older // SCENE.step + 1'),
    ('one-try-for-two-frames', '\nTRIES = 3', '\nTRIES = 1'),
    ('more-tries-for-two-frames', '\nTRIES = 3', '\nTRIES = 9'),
    ('wrong-picture-taken-again', "        if problem != '':", '        if problem is None:'),
    ('old-frame-accepted', '    oldest = last_frame(log, number)\n    frames = range(oldest, ',
     '    oldest = last_frame(log, number)\n    frames = range(0, '),
    ('last-frame-refused', 'range(oldest, SCENE.first_timed + SCENE.timed)', 'range(oldest, SCENE.timed)'),
    ('still-triangle-accepted', '    if None not in lefts and lefts[0] == lefts[1]:', '    if False:'),
    ('second-picture-at-once', "        first = (last_frame(guest.log(), number) or 0) + 1\n", ''),
    ('machine-left-stopped', '        picture, log = guest.picture(name)\n        guest.resume()\n',
     '        picture, log = guest.picture(name)\n'),
    ('second-round-not-looked-at', '    for number in ROUNDS:\n        if not take_round',
     '    for number in ROUNDS[:1]:\n        if not take_round'),
    ('window-that-stays-not-named', '(0, picture.width - 1)] == SCENE.corners:', '(0, picture.width - 1)] == []:'),
    ('black-screen-not-named', "        return ['the screen is black']\n", "        return ['nothing']\n"),
    ('old-log-not-named', '    if end < rows_until_start_again(log, picture.columns):', '    if False:'),
    ('missing-last-line-accepted', '    if end < len(console_picture.expected_rows(log, picture.columns)):',
     '    if False:'),
    ('old-row-accepted', '    if problems:\n        return problems\n    if end < rows_until',
     '    if problems:\n        return []\n    if end < rows_until'),
    ('one-try-after-the-program', 'if (not problems and not find_missing_image(log)) or not guest.goes_on():',
     'if True:'),
    ('image-of-syslogd-not-waited-for', 'if (not problems and not find_missing_image(log)) or', 'if not problems or'),
    ('early-console-image-counts', 'console_picture.IMAGE_SHOWN.search(log, match.end()) is None:',
     'console_picture.IMAGE_SHOWN.search(log) is None:'),
    ('renderer-ignored', "        if 'llvmpipe' not in renderers.get(number, ''):", '        if False:'),
    ('number-of-frames-ignored', '        if timed.get(number) not in (SCENE.timed - 1, SCENE.timed):',
     '        if False:'),
    ('searches-ignored', '    if searches != starts:', '    if False:'),
    ('more-searches-accepted', '    if searches != starts:', '    if searches < starts:'),
    ('fewer-searches-accepted', '    if searches != starts:', '    if searches > starts:'),
    ('second-try-not-counted', '(INITIALIZED, TRIED_AGAIN, START_AGAIN))', '(INITIALIZED, START_AGAIN))'),
    ('graphics-device-not-named', '    if not_used:', '    if False:'),
    ('failure-not-named', '    if failed:', '    if False:'),
    ('unfinished-program-accepted', '    elif PASSED.search(log) is None:', '    elif False:'),
    ('missing-module-accepted', '    if console_picture.SERVING.search(log) is None:', '    if False:'),
    ('missing-program-not-named', '    if STARTED.search(log) is None:', '    if False:'),
    ('crash-accepted', 'if any(marker in line for marker in FATAL_MARKERS)]', 'if False]'),
    ('cores-ignored', '    if cores != smp:', '    if False:'),
    ('missing-picture-accepted', "pictures.get(name, [f'there is no picture \"{name}\"'])", 'pictures.get(name, [])'),
    ('waits-after-a-failure', 'FramesFrom(number, first), fb_display_boot.SHORT_PAUSE, FAILED)',
     'FramesFrom(number, first), fb_display_boot.SHORT_PAUSE)'),
    ('long-pauses-before-a-picture', 'FramesFrom(number, first), fb_display_boot.SHORT_PAUSE, FAILED)',
     'FramesFrom(number, first), failed=FAILED)'),
    ('changed-program-accepted', '            if line not in scene:', '            if False:'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    for test in TESTS:
        test()
    print('gleswindow software boot runner: the good run and every fault by its name passed', flush=True)
    if args.mutation_check:
        base.mutation_check('gleswindow_software_boot.py', Path(__file__).name, MUTATIONS)


if __name__ == '__main__':
    main()
