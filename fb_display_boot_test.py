"""Check fb_display_boot.py without QEMU, with logs and pictures that this script makes.

A guest is a list of moments, each with a serial log and a screen. The good one must pass,
and one with a single fault must fail with the name of that fault. --mutation-check changes
one rule of the runner at a time, in a directory of its own, and this script must then fail
at one of its checks. Needs Python 3 alone. Run from anywhere.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import console_picture  # noqa: E402
import console_picture_test as drawing  # noqa: E402
import fb_display_boot as runner  # noqa: E402  The functions under test.

SIZE = (drawing.WIDTH, drawing.HEIGHT)
BLACK = bytes(SIZE[0] * SIZE[1] * 3)

SERVING = f'[trace-0-1] fb-display 17: serving the {SIZE[0]}x{SIZE[1]} framebuffer of the firmware (red first)'
STARTED = '[trace-0-2] displaytest: starting, arguments "color-bars-end"'
FOUND = '[trace-0-2] displaytest: found device 17 on driver 234'
MODE = f'[trace-0-2] displaytest: output 0 mode 0 is {SIZE[0]}x{SIZE[1]} @ 60000 mHz'
RED = '[trace-0-2] displaytest: image 0 (solid red) presented'
BARS = '[trace-0-2] displaytest: PASS color bars active on HDMI0'
ENDING = ('[debug-0-2] displaytest: color-bars-end: ending without close, the log should come back to the '
          'screen')
SESSION_ENDS = '[trace-0-1] display: session 1 ends, its client closed the session handle'
IMAGE_SHOWN = '[trace-0-3] syslogd: console image 1 is on the screen'
LATER = '[warn-1-4] a line that came while the bars were on the screen'
NOT_FOUND = '[error-0-2] displaytest: FAIL no display device found within 10 s'
REFUSED = '[error-0-2] displaytest: FAIL apply_state status=5'

BOOT = [f'[debug-0-{number}] line {number} of the boot' for number in range(20)]


def check(condition, text):
    if not condition:
        raise SystemExit('FAIL: ' + text)


def make_log(lines):
    return ''.join(f'{number * 10:09} {line}\n' for number, line in enumerate(lines))


def draw_log(lines):
    """The screen of syslogd for a log."""
    rows = console_picture.expected_rows(make_log(lines), drawing.COLUMNS)
    return drawing.picture(drawing.draw(rows[-drawing.ROWS:]))


def draw_bars():
    return drawing.picture(runner.bar_line(SIZE[0]) * SIZE[1])


class FakeGuest:
    """Goes to the next moment whenever the runner waits. The last moment stays."""

    def __init__(self, moments):
        self.moments = moments
        self.position = 0
        self.stopped = False
        self.taken = []
        self.pauses = []

    def log(self):
        return make_log(self.moments[self.position][0])

    def goes_on(self, pause=runner.PAUSE):
        check(not self.stopped, 'the runner waits while the machine is stopped')
        if self.position + 1 == len(self.moments):
            return False
        self.position += 1
        self.pauses.append(pause)
        return True

    def picture(self, name):
        check(not self.stopped, 'the machine is stopped twice')
        self.stopped = True
        self.taken.append(name)
        return self.moments[self.position][1], self.log()

    def resume(self):
        check(self.stopped, 'the machine goes on without a stop')
        self.stopped = False


SHOWN = BOOT + ['[debug-0-3] syslogd: started', STARTED, SERVING, FOUND, MODE]
DURING = SHOWN + [RED, BARS]
ENDED = DURING + [LATER, ENDING]
BACK = ENDED + [SESSION_ENDS, IMAGE_SHOWN]


def good():
    return [(BOOT, drawing.picture(BLACK)), (SHOWN, draw_log(SHOWN)), (DURING, draw_bars()),
            (DURING + [LATER], draw_bars()), (ENDED, draw_bars()), (BACK, draw_bars()), (BACK, draw_log(BACK))]


def run(moments):
    guest = FakeGuest(moments)
    pictures = runner.exercise(guest)
    check(not guest.stopped, 'the machine is left stopped')
    return runner.find_problems(guest.log(), pictures), guest


def expect(moments, text, name):
    """The first problem must be the one with this text."""
    problems, _ = run(moments)
    check(bool(problems) and text in problems[0], f'{name}: "{text}" expected first, got {problems}')


def ends_with(picture, log=BACK):
    """A guest whose screen stays like this after the program."""
    return good()[:5] + [(log, picture)]


def test_good_run():
    problems, guest = run(good())
    check(not problems, f'the good run fails: {problems}')
    check(guest.taken.count('during') == 1, 'there is one picture of the bars')

    # The screen can be behind the log for a while, before the program and after it.
    late = good()
    late.insert(1, (SHOWN, draw_log(SHOWN[:18])))
    late.insert(-1, (BACK, draw_log(DURING)))
    late.insert(1, (SHOWN, drawing.picture(BLACK)))
    problems, guest = run(late)
    check(not problems, 'a screen that is behind for a while is no fault')
    check(guest.pauses[:2] == [runner.SHORT_PAUSE] * 2 and guest.pauses[-1] == runner.PAUSE,
          f'the pauses before the program are short: {guest.pauses}')
    behind = ENDED + [SESSION_ENDS]
    late = ends_with(draw_log(behind), behind) + [(BACK, draw_log(BACK))]
    check(not run(late)[0], 'the screen can be good before syslogd logs its image')

    times = runner.read_times(make_log(BACK))
    check(times['program_ends'] == 10 * BACK.index(ENDING) and times['log_is_back'] == 10 * BACK.index(IMAGE_SHOWN),
          f'the times are those of the lines: {times}')
    check(runner.read_times(make_log(DURING))['log_is_back'] is None, 'a line that is missing has no time')


def test_missing_steps():
    without = BOOT + ['[debug-0-3] syslogd: started', STARTED, NOT_FOUND]
    expect([(BOOT, drawing.picture(BLACK)), (without, draw_log(without))], 'the module did not start', 'no module')
    unfound = without[:-1] + [SERVING, NOT_FOUND]
    expect([(unfound, draw_log(unfound))], 'the program did not find the display: displaytest: FAIL no display',
           'no display')
    absent = BOOT + ['[debug-0-3] syslogd: started', SERVING]
    expect([(absent, draw_log(absent))], 'the program did not start', 'no program')
    refused = SHOWN + [REFUSED]
    expect([(SHOWN, draw_log(SHOWN)), (refused, draw_log(refused))],
           'a request was refused: displaytest: FAIL apply_state status=5', 'refused')
    without_bars = SHOWN + [RED]
    expect([(SHOWN, draw_log(SHOWN)), (without_bars, draw_bars())], 'the program did not show the bars',
           'a program that stops after the red image')
    problems, _ = run([(SHOWN, draw_log(SHOWN)), (refused, draw_log(refused))])
    check('the program did not show the bars' not in problems, 'a refused request is the cause and stands alone')
    panic = SHOWN + ['[error-0-0] ' + runner.FATAL_MARKERS[0]]
    expect([(SHOWN, draw_log(SHOWN)), (panic, draw_log(panic))], 'the guest crashed', 'crash')
    expect(good()[:4], 'there is no picture "after"', 'a program that does not end')
    check('the program did not end' in run(good()[:4])[0], 'a program that does not end is named')


def test_end_after_a_failure():
    """The program logs nothing more after a failure, so the runner must not wait for the
    time limit. The guest here goes on for many moments, and none of them may be used."""
    cases = (('before syslogd', BOOT + [STARTED, NOT_FOUND], drawing.picture(BLACK)),
             ('before the picture of the log', BOOT + ['[debug-0-3] syslogd: started', STARTED, NOT_FOUND],
              drawing.picture(BLACK)),
             ('before the bars', SHOWN + [REFUSED], draw_log(SHOWN + [REFUSED])),
             ('before the end', DURING + [REFUSED], draw_bars()))
    for name, lines, screen in cases:
        _, guest = run([(lines, screen)] * 20)
        check(not guest.pauses, f'a failure {name} ends the run, {len(guest.pauses)} waits came after it')


class FakeProcess:
    """A process that runs, or one that ended."""

    def __init__(self, code=None):
        self.code = code

    def poll(self):
        return self.code


def test_guest():
    """The class of the runner, with a process and a QMP connection that are none."""
    with tempfile.TemporaryDirectory(prefix='vali-fb-display-guest-') as directory:
        out = Path(directory)
        calls = []

        def qmp(execute, arguments=None):
            calls.append(execute)
            if execute == 'screendump':
                # The log grows until the machine is stopped, so it is read after that.
                Path(arguments['filename']).write_bytes(b'P6\n1 1\n255\n\1\2\3')
                (out / 'serial.log').write_text('at the picture\n')

        def make(process, timeout):
            return runner.Guest(process, qmp, out, timeout)

        # The limits are the start of the run and a day later, so no speed of the host
        # changes an answer.
        day = 24 * 60 * 60
        guest = make(FakeProcess(), day)
        check(guest.log() == '' and guest.goes_on(0) and not guest.timed_out, 'a guest that runs goes on')
        guest = make(FakeProcess(), 0)
        guest.end = time.monotonic() - 1
        check(not guest.goes_on(0) and guest.timed_out, 'a limit that has passed ends the wait')
        guest = make(FakeProcess(1), day)
        check(not guest.goes_on(0) and not guest.timed_out, 'a process that ended ends the wait')
        for marker in runner.FATAL_MARKERS:
            (out / 'serial.log').write_text(f'000000001 [error-0-0] {marker}\n')
            guest = make(FakeProcess(), day)
            check(not guest.goes_on(0) and not guest.timed_out, f'a crash ends the wait: {marker}')

        guest = make(FakeProcess(), day)
        picture, log = guest.picture('during')
        check(calls == ['stop', 'screendump'], f'the machine is stopped before the picture: {calls}')
        check(picture.pixels == b'\1\2\3' and log == 'at the picture\n', 'the picture and the log of that moment')
        check((out / 'during.ppm').exists(), 'the picture has its name')
        guest.resume()
        check(calls[-1] == 'cont', 'the machine goes on')


def test_before():
    moments = good()
    moments[1] = (SHOWN, drawing.picture(BLACK))
    expect(moments, 'the program showed its image before a picture showed the log', 'a black screen before')


def test_during():
    def with_picture(picture, log=DURING):
        moments = good()
        moments[2] = (log, picture)
        if log != DURING:
            del moments[3]
        return moments

    wrong = 'the picture of the bars is wrong'
    pixels = bytearray(draw_bars().pixels)
    pixels[(50 * SIZE[0] + 7) * 3] ^= 1
    expect(with_picture(drawing.picture(bytes(pixels))), f'{wrong}: pixel 7,50 is feffff and the bar there is ffffff',
           'one pixel')
    for y in (0, SIZE[1] - 1):
        x = SIZE[0] - 1
        pixels = bytearray(draw_bars().pixels)
        pixels[(y * SIZE[0] + x) * 3 + 2] = 1
        expect(with_picture(drawing.picture(bytes(pixels))),
               f'{wrong}: pixel {x},{y} is 000001 and the bar there is 000000', f'the last pixel of row {y}')
    swapped = b''.join(runner.bar_line(SIZE[0])[x * 3:x * 3 + 3][::-1] for x in range(SIZE[0])) * SIZE[1]
    expect(with_picture(drawing.picture(swapped)), wrong, 'red and blue exchanged')
    red = drawing.picture(b'\xff\0\0' * (SIZE[0] * SIZE[1]))
    expect(with_picture(red), wrong, 'the red image')
    expect(with_picture(draw_log(DURING)), wrong, 'the log over the bars')
    large = console_picture.Picture(b'P6\n8 2\n255\n' + runner.bar_line(8) * 2)
    expect(with_picture(large), f'{wrong}: the picture has 8x2 pixels', 'another size')

    # Good or bad, a picture from after the hold says nothing about the bars.
    for picture in (draw_bars(), draw_log(ENDED)):
        problems, _ = run(with_picture(picture, ENDED))
        check(problems == ['the picture came after the hold'], f'a late picture is named alone: {problems}')


def test_after():
    back = 'the log did not come back: '
    expect(ends_with(draw_bars()), back + 'the screen still shows the color bars', 'bars that stay')
    expect(ends_with(drawing.picture(BLACK)), back + 'the screen is black', 'a black screen')
    expect(ends_with(draw_log(DURING)), back + 'the screen shows an old frame of the log', 'an old frame')
    last = BACK + ['[warn-1-4] one more line']
    expect(ends_with(draw_log(BACK), last), back + 'the last lines of the log are not on the screen', 'a missing line')

    # One old row in the middle, as a lost update_rows leaves it.
    rows = console_picture.expected_rows(make_log(BACK), drawing.COLUMNS)[-drawing.ROWS:]
    rows[3] = rows[2]
    expect(ends_with(drawing.picture(drawing.draw(rows))), back + 'the rows on the screen are not in the serial log',
           'an old row')

    for line, text in ((SESSION_ENDS, 'the module did not end the session of the process that is gone'),
                       (IMAGE_SHOWN, 'syslogd got no console image on the screen after the program')):
        log = [entry for entry in BACK if entry != line]
        check(run(ends_with(draw_log(log), log))[0] == [text], f'a missing line is named: {line}')
    # Lines from before the end of the program do not count.
    early = DURING + [SESSION_ENDS, IMAGE_SHOWN, ENDING]
    check(len(run(ends_with(draw_log(early), early))[0]) == 2, 'the two lines must come after the program')


def test_source():
    source = runner.SOURCE.read_text()
    check([color.hex() for color in runner.BAR_COLORS] ==
          ['ffffff', 'ffff00', '00ffff', '00ff00', 'ff00ff', 'ff0000', '0000ff', '000000'], 'the colors of the bars')
    line = runner.bar_line(1366)
    check(line[170 * 3:172 * 3].hex() == 'ffffffffff00', 'a bar begins where the program begins it')
    for old, new in (('(x * 8U) / image->Width', '(x * 8U) / image->Height'), ('0x00FF00FFU', 'MAGENTA')):
        try:
            runner.read_bar_colors(source.replace(old, new))
        except ValueError:
            continue
        check(False, f'a changed source is taken: {new}')
    # The lines that the runner waits for are those of the program.
    for text in ('displaytest: starting, arguments', 'displaytest: found device %u on driver %u',
                 'displaytest: output 0 mode 0 is %ux%u @ %u mHz', 'displaytest: image 0 (solid red) presented',
                 'displaytest: PASS color bars active on HDMI0', 'displaytest: FAIL no %s device found',
                 'displaytest: FAIL looking for the %s device',
                 'displaytest: color-bars-end: ending without close, the log should come back to the screen'):
        check(text in source, f'the program has this line: {text}')
    service = (runner.SOURCE.parents[3] / 'modules/graphics/display-common/service.c').read_text()
    check('display: session %u ends, its client closed the session handle' in service, 'the line of display-common')


def test_command():
    for arch, machine, wanted in (('aarch64', 'q35', 'ramfb'), ('amd64', 'pc', 'pc'), ('amd64', 'q35', 'q35')):
        command = runner.qemu_command('qemu', arch, machine, Path('/out'), Path('/disk'), Path('/firmware'), 4)
        check(wanted in command and command[-2:] == ['-qmp', 'stdio'], f'the machine of {arch} {machine}: {command}')


TESTS = (test_good_run, test_missing_steps, test_end_after_a_failure, test_guest, test_before, test_during,
         test_after, test_source, test_command)

# A name, the text in fb_display_boot.py (found exactly once) and what replaces it.
MUTATIONS = (
    ('late-picture-counts', "    if ENDING.search(log):\n        return ['the picture came after the hold']\n", ''),
    ('size-of-the-bars-ignored', '    if (picture.width, picture.height) != size:', '    if False:'),
    ('one-row-of-the-bars-checked', 'for y in range(picture.height):\n        shown',
     'for y in range(1):\n        shown'),
    ('last-column-of-the-bars-ignored', '        if shown != line:', '        if shown[:-3] != line[:-3]:'),
    ('last-row-of-the-bars-ignored', 'for y in range(picture.height):\n        shown',
     'for y in range(picture.height - 1):\n        shown'),
    ('bars-placed-wrong', 'BAR_COLORS[x * 8 // width]', 'BAR_COLORS[x // (width // 8) % 8]'),
    ('bars-that-stay-not-named', '    if shows_bars(picture):', '    if False:'),
    ('black-screen-not-named', "    if not picture.pixels.strip(b'\\0'):", '    if False:'),
    ('old-frame-accepted', '    if end < rows_until_end(log, picture.columns):\n'
     "        return ['the screen shows an old frame of the log, without the last line of the program']\n"
     '    if end < len(console_picture.expected_rows(log, picture.columns)):\n'
     "        return ['the last lines of the log are not on the screen']\n", ''),
    ('missing-last-line-accepted', '    if end < len(console_picture.expected_rows(log, picture.columns)):',
     '    if False:'),
    ('old-row-accepted', '    if problems:\n        return problems\n    if end',
     '    if problems:\n        return []\n    if end'),
    ('one-try-after-the-program', 'if (not problems and not find_missing_ends(log)) or not guest.goes_on():',
     'if True:'),
    ('lines-after-the-program-not-waited-for', 'if (not problems and not find_missing_ends(log)) or',
     'if not problems or'),
    ('one-try-before-the-program',
     '        if failed.search(log) or not guest.goes_on(SHORT_PAUSE):\n', '        if True:\n'),
    ('long-pauses-before-the-program', 'or not guest.goes_on(SHORT_PAUSE):', 'or not guest.goes_on():'),
    ('before-picture-with-the-program', '        if first_image.search(log):', '        if False:'),
    ('machine-left-stopped', "    picture, log = guest.picture('during')\n    guest.resume()\n",
     "    picture, log = guest.picture('during')\n"),
    ('missing-picture-accepted', "pictures.get(name, [f'there is no picture \"{name}\"'])", 'pictures.get(name, [])'),
    ('missing-module-accepted', '    if console_picture.SERVING.search(log) is None:', '    if False:'),
    ('missing-program-not-named', '    if STARTED.search(log) is None:', '    if False:'),
    ('missing-display-is-a-refusal', '    elif not_found:', '    elif False:'),
    ('refusal-accepted', '    if refused:', '    if False:'),
    ('missing-bars-not-named', '    elif FOUND.search(log) and BARS_SHOWN.search(log) is None:',
     '    elif False:'),
    ('waits-after-a-failure', '        if failed.search(guest.log()) or not guest.goes_on(pause):',
     '        if not guest.goes_on(pause):'),
    ('pictures-after-a-failure', '        if failed.search(log) or not guest.goes_on(SHORT_PAUSE):',
     '        if not guest.goes_on(SHORT_PAUSE):'),
    ('time-limit-ignored', '            self.timed_out = True\n            return False\n',
     '            self.timed_out = True\n'),
    ('time-limit-not-noted', '            self.timed_out = True\n', ''),
    ('ended-process-waited-for', 'if self.process.poll() is not None or any(', 'if any('),
    ('crash-waited-for', ' or any(marker in self.log() for marker in FATAL_MARKERS):', ':'),
    ('picture-of-a-running-machine', "        self.qmp('stop')\n", ''),
    ('crash-accepted', 'if any(marker in line for marker in FATAL_MARKERS)]', 'if False]'),
    ('session-that-stays-accepted', 'if SESSION_ENDS.search(log, ending.end()) is None:', 'if False:'),
    ('early-session-end-counts', 'if SESSION_ENDS.search(log, ending.end()) is None:',
     'if SESSION_ENDS.search(log) is None:'),
    ('early-console-image-counts', 'if IMAGE_SHOWN.search(log, ending.end()) is None:',
     'if IMAGE_SHOWN.search(log) is None:'),
    ('changed-program-accepted', "    if '(x * 8U) / image->Width' not in body:", '    if False:'),
    ('no-display-for-virt', "        command += ['-device', 'ramfb']\n", '        pass\n'),
    ('machine-ignored', "command[command.index('-machine') + 1] = machine", 'pass'),
)


def mutation_check(runner_name, test_name, mutations):
    """Changes the runner, one rule at a time, and runs its test. Both are file names in
    testing. testing/gleswindow_software_boot_test.py uses this too."""
    testing = Path(__file__).resolve().parent
    source = (testing / runner_name).read_text()
    for name, before, after in mutations:
        if source.count(before) != 1:
            raise SystemExit(f'{name}: the text is not there exactly once')
        # Each mutant has a directory of its own, so no byte code of another one is used.
        # The links let it find the other files of the tree.
        with tempfile.TemporaryDirectory(prefix='vali-boot-runner-') as directory:
            tree = Path(directory) / 'testing'
            tree.mkdir()
            for entry in testing.iterdir():
                if entry.name not in (runner_name, test_name, '__pycache__'):
                    (tree / entry.name).symlink_to(entry)
            shutil.copy(testing / test_name, tree)
            (tree / runner_name).write_text(source.replace(before, after))
            for entry in ('services', 'modules'):
                (Path(directory) / entry).symlink_to(testing.parent / entry)
            # Only a hang runs into the limit, and it stops this script.
            result = subprocess.run([sys.executable, '-B', str(tree / test_name)], capture_output=True,
                                    text=True, timeout=600)
        if result.returncode == 0:
            raise SystemExit('Undetected regression: ' + name)
        if not result.stderr.startswith('FAIL: '):
            raise SystemExit(f'{name}: the test stopped for another reason:\n{result.stdout}{result.stderr}')
        print(f'Rejected mutation: {name} ({result.stderr.strip()[:110]})', flush=True)
    print(f'All {len(mutations)} mutations rejected')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    for test in TESTS:
        test()
    print('fb-display boot runner: the good run and every fault by its name passed')
    if args.mutation_check:
        mutation_check('fb_display_boot.py', Path(__file__).name, MUTATIONS)


if __name__ == '__main__':
    main()
