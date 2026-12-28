"""Check vioarr_client_boot.py without QEMU, with logs and pictures that this script makes.

A guest is a list of moments, each with a serial log and a screen, as in fb_display_boot_test.py. The good
one must pass, and one with a single fault must fail with the name of that fault. The script also checks the
part of sdtransfer_image.py that puts the window client test into an image. --mutation-check changes one rule
of the runner at a time, and this script must then fail at one of its checks. Needs Python 3 and the Vioarr
checkout next to this repository. Run from anywhere.
"""
import argparse
import contextlib
import functools
import io
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
# The functions under test come first, see vioarr_software_boot_test.py.
import vioarr_client_boot as runner  # noqa: E402
import client_picture  # noqa: E402
import console_picture  # noqa: E402
import console_picture_test as drawing  # noqa: E402
import fb_display_boot_test as base  # noqa: E402
from fb_display_boot_test import check, make_log  # noqa: E402
import sdhci_card  # noqa: E402
import sdtransfer_image  # noqa: E402
import vioarr_build  # noqa: E402

WIDTH, HEIGHT = 1024, 768
CORES = 2
PICTURES = client_picture.Pictures(WIDTH, HEIGHT)
FIRST, SECOND = runner.FIRST, runner.SECOND

IMAGE_SHOWN = '[trace-0-3] syslogd: console image 1 is on the screen'
SEARCH = '[error-0-84] MESA: vali: no device of protocol 16720 was announced before the deadline (1 others)'
MESA = '[warn-0-84] MESA-EGL: egl: failed to create dri2 screen'
SCREEN_MADE = f'[trace-0-84] [vioarr_screen] {WIDTH} x {HEIGHT} at 60000 mHz, drawn by llvmpipe (LLVM 23.1.1)'
EARLY = ['[error-0-84] get_protocol_action(p=36500, a=1) protocol was not implemented',
         '[warn-0-84] server_invoke_action failed to invoke server action']


def first(text, level='debug'):
    return f'[{level}-1-101] vioarrclient: {text}'


def second(text, level='debug'):
    return f'[{level}-1-111] vioarrclient2: {text}'


def start(name, process):
    return [f'[trace-1-12] __ProcessNew name={name}.dll', f'[trace-1-12] __StartProcess(process={name}.dll)',
            f'[trace-1-12] PmCreateProcess registering process {process}/{process + 1}']


def leave(process, code):
    return f'[trace-1-12] PmTerminateProcess process {process} exitted with code: {code}'


BOOT = [f'[debug-1-{number}] line {number} of the boot' for number in range(20)]
BOOT += ['[trace-1-0] CpuCoreStart 1 is online'] + start('vioarr', 83) + start(FIRST, 100) + start(SECOND, 110)
SHOWN = BOOT + ['[debug-0-3] syslogd: started',
                f'[trace-0-1] fb-display 17: serving the {WIDTH}x{HEIGHT} framebuffer of the firmware (red first)',
                IMAGE_SHOWN]
CREATED = SHOWN + EARLY + [SEARCH, MESA, SCREEN_MADE]
READY = '[trace-0-84] [vioarr_session] clients can come'
HELLO = CREATED + [
    READY,
    '[trace-0-84] [vioarr_session] client 150 has a session', first('the server answered open on try 3 with 0'),
    '[trace-0-84] [vioarr_session] client 151 has a session', second('the server answered open on try 3 with 0'),
    first(f'the screen is {WIDTH} x {HEIGHT}'), second(f'the screen is {WIDTH} x {HEIGHT}'),
    first('hello: ok, the second client is there'), second('window: ok, 320 x 200 at 664, 528')]
SMALL = HELLO + [first('small: ok, 60 frames')]
STRIDE = SMALL + [first('stride: ok, 2 frames with 1348 bytes per row')]
REPLACE = STRIDE + [first('replace: ok, 3 releases')]
FULL = REPLACE + [first('full: ok, 30 frames of 1024 x 768, average 9 us, longest 9 us')]
REFUSALS = ['[error-0-84] [vioarr_buffer_create] a picture at 800 is not inside its pool',
            '[error-0-84] [vioarr_request] client 150, object 21: the buffer could not be made, error 22',
            '[error-0-84] [vioarr_request] client 150, object 4096: the surface does not exist, error 2',
            '[error-0-84] [vioarr_memory] failed to attach to the memory of a token, status 12',
            '[error-0-84] [vioarr_request] client 150, object 22: the memory of the pool can not be used, error 126']
REFUSED = FULL + REFUSALS + [first('refused: ok, 3 errors')]
PASS = first('PASS hello small stride replace full refused, and leave ends the process with abort now')
REPORT = ['[error-1-12] ARM64 crash: ESR=0x0 FAR=0x0 PSTATE=0x0 SP=0x0',
          '[error-1-12] vioarrclient.dll: Crashed in module c.dll, at offset 0xd130 (0x400000042130) with reason 5']
TRACE = ['[error-1-12] __DoStackTrace 0x400101080d40 => 0x400101082000',
         '[error-1-12] 0: At offset 0x92c0 in module vioarrclient.dll (0x4000000092c0)',
         '[error-1-12] __DoStackTrace end of stack trace']
NOT_MAPPED = '[error-1-12] __DoStackTrace failed to map thread stack: 3'
REPORT_REFUSED = '[error-1-101] __CrashHandler: processd refused the crash report: 3'
NO_SESSION = '[error-0-84] [vioarr_request] client 150 has no session'
SIGNAL = '[error-1-101] Received signal 5 (Abnormal termination). Terminating application'
FIRST_EXIT, SECOND_EXIT = leave(100, -1), leave(110, 0)
FIRST_CLOSED = '[trace-0-84] [vioarr_session] the kernel closed the handle of client 150'
SECOND_CLOSED = '[trace-0-84] [vioarr_session] the kernel closed the handle of client 151'
FIRST_ENDS = '[trace-0-84] [vioarr_session] the session of client 150 ends'
SECOND_ENDS = '[trace-0-84] [vioarr_session] the session of client 151 ends'
STEADY = second('steady: ok, 87 commits until the first client was gone')
LEFT = REFUSED + [PASS] + REPORT + TRACE + [SIGNAL, FIRST_EXIT]
AFTER = LEFT + [FIRST_CLOSED, FIRST_ENDS, STEADY, second('after: ok, the window still works')]
SECOND_PASS = second('PASS window steady after')
OVER = AFTER + [SECOND_CLOSED, SECOND_ENDS, SECOND_PASS]
END = OVER + [SECOND_EXIT]


def make_picture(pixels, width=WIDTH, height=HEIGHT):
    return console_picture.Picture(b'P6\n%d %d\n255\n' % (width, height) + pixels)


@functools.lru_cache(None)
def draw(scene, block=0, steady=True):
    return make_picture(b''.join(PICTURES.draw(scene, block, steady)))


BLACK = make_picture(bytes(WIDTH * HEIGHT * 3))


@functools.lru_cache(None)
def log_screen():
    rows = console_picture.expected_rows(make_log(SHOWN), drawing.COLUMNS)
    return drawing.picture(drawing.draw(rows[-drawing.ROWS:]))


def good():
    return [(BOOT, BLACK), (SHOWN, log_screen()), (CREATED, BLACK), (HELLO, BLACK), (SMALL, draw('small', 1)),
            (STRIDE, draw('stride')), (REPLACE, draw('replace', 1)), (FULL, draw('full')),
            (REFUSED, draw('refused')), (LEFT, draw(None, 1)), (AFTER, draw('after')), (OVER, BLACK), (END, BLACK)]


def run(moments, smp=CORES, ending=None):
    guest = base.FakeGuest(moments)
    pictures = runner.exercise(guest)
    check(not guest.stopped, 'the machine is left stopped')
    return runner.find_problems(guest.log(), pictures, smp, ending), guest


def expect(moments, text, name, only=True):
    """The first problem must be the one with this text. With only there is no other one."""
    problems, _ = run(moments)
    check(bool(problems) and text in problems[0], f'{name}: "{text}" expected first, got {problems}')
    check(not only or len(problems) == 1, f'{name}: one fault has one problem: {problems}')


def with_screen(lines, picture):
    """The good guest with another screen at the moment with this log."""
    return [(moment, picture if moment is lines else shown) for moment, shown in good()]


def change_log(change):
    """The good guest with a changed log. change gets the lines of a moment and returns the new ones."""
    return [(change(list(lines)), picture) for lines, picture in good()]


def replaced(old, *new):
    """The good guest with other lines in the place of one."""
    def change(lines):
        index = lines.index(old) if old in lines else None
        return lines if index is None else lines[:index] + list(new) + lines[index + 1:]
    return change_log(change)


def added(after, *new):
    return replaced(after, after, *new)


def test_good_run():
    problems, guest = run(good())
    check(not problems, f'the good run fails: {problems}')
    check(guest.taken == ['before', 'small', 'stride', 'replace', 'full', 'refused', 'after', 'black'],
          f'the pictures of the good run: {guest.taken}')

    late = good()
    late.insert(4, (SMALL, draw(None)))
    late.insert(-2, (OVER, draw('after')))
    check(not run(late)[0], 'a frame that is on its way is no fault')
    swapped = change_log(lambda lines: [{SECOND_ENDS: SECOND_PASS, SECOND_PASS: SECOND_ENDS}.get(line, line)
                                        for line in lines])
    check(not run(swapped)[0], 'the second session can end after the last line')
    check(not run(change_log(lambda lines: [line for line in lines if line not in EARLY]))[0],
          'a server that is ready at once is no fault')
    check(not run(good()[:-1] + [(END + ['[warn-1-71] PCI segment 0 is not there'], BLACK)])[0],
          'a warning of another program is no fault')
    names = ('before',) + client_picture.SCENES + (client_picture.AFTER, 'black')
    check(runner.find_problems(make_log(END), {}, CORES) == [f'there is no picture "{name}"' for name in names],
          'a picture that was not taken')
    check(run(good(), 4)[0] == ['2 of 4 cores came online'], 'a core that is missing')


def test_pictures():
    cases = (
        (SMALL, BLACK, 'small: the screen is black'),
        (SMALL, draw('small', 0, False), 'small: the window of the second program is missing'),
        (STRIDE, draw(None), 'stride: the window of the first program is missing'),
        (STRIDE, draw('small'), 'stride: the screen shows the scene "small"'),
        (FULL, draw('refused'), 'full: the screen shows the scene "refused"'),
        (AFTER, draw('refused'), 'after: the screen shows the scene "refused"'),
        (AFTER, draw('after', 1), 'after: the pixel 808, 612 is 804000, expected ffd000'),
        (REPLACE, make_picture(bytes(WIDTH * 3), WIDTH, 1), 'replace: the picture has 1024x1 pixels'),
    )
    for lines, picture, text in cases:
        expect(with_screen(lines, picture), text, text)
    wrong = bytearray(draw('refused').pixels)
    wrong[-1] ^= 1
    expect(with_screen(REFUSED, make_picture(bytes(wrong))),
           'refused: the pixel 1023, 767 is 000001, expected 000000', 'the last pixel')

    missed = [moment for moment in good() if moment[0] is not STRIDE]
    expect(missed, 'stride: no picture was taken before the program went on', 'a scene that was too short')
    last = good()
    last[5:6] = [(STRIDE, BLACK), (STRIDE, draw(None))]
    expect(last, 'stride: the window of the first program is missing', 'the last wrong picture is named')
    expect(good()[:-2] + [(OVER, draw('after')), (END, draw('after'))],
           'the screen did not turn black after both programs', 'a window that stays')
    expect(with_screen(SHOWN, BLACK), 'the program showed its image before a picture showed the log', 'no log before')


def test_order():
    """The line of the second program must not be the only sign that the first one is gone."""
    def move(line, before):
        def change(lines):
            if line in lines and before in lines:
                lines.remove(line)
                lines.insert(lines.index(before), line)
            return lines
        return change_log(change)

    expect(move(STEADY, FIRST_ENDS), 'the line of the second program that it is gone came before the end of its session',
           'a session that is still there')
    expect(move(STEADY, PASS), 'the second program took the first one as gone while that one still worked',
           'a second program that is too early')
    expect(move(FIRST_CLOSED, FIRST_EXIT), 'the report of its closed handle came before the end of its process',
           'a handle that is closed too early')
    expect(move(FIRST_ENDS, FIRST_CLOSED), 'the end of its session came before the report of its closed handle',
           'a session that ends for another reason')
    expect(replaced(FIRST_CLOSED), 'the kernel did not report the handle of the first program', 'no report',
           only=False)
    expect(replaced(FIRST_CLOSED, SECOND_CLOSED), 'the kernel did not report the handle of the first program',
           'the report of the other handle', only=False)
    expect(replaced(SECOND_CLOSED), 'the server ended the sessions of the clients 150, 151, and the kernel closed the '
           'handles of 150', 'the second session ends for another reason')
    expect(move(FIRST_EXIT, SIGNAL), 'the end of its process came before its abort', 'an exit before the abort')
    expect(replaced(FIRST_ENDS), 'the server did not end the session of the first program', 'a session that stays',
           only=False)
    expect(replaced(FIRST_ENDS, SECOND_ENDS), 'the server did not end the session of the first program',
           'the end of the other session', only=False)
    expect(move(SIGNAL, PASS), 'the guest crashed: ', 'an abort just before the last line', only=False)
    expect(replaced(SIGNAL), 'the first program did not abort', 'no abort')
    expect(replaced(FIRST_EXIT), 'processd did not log the end of the first program', 'no exit')
    expect(replaced(FIRST_EXIT, leave(100, 0)), 'the first program ended with the exit code 0, expected -1', 'exit 0')
    expect(move(SECOND_ENDS, STEADY), 'the server had 0 sessions after the first program, expected 1',
           'both sessions end')
    expect(replaced(SECOND_ENDS), 'the server started the sessions of the clients 150, 151 and ended those of 150',
           'the second session stays')
    expect(added(HELLO[len(CREATED)], '[trace-0-84] [vioarr_session] client 152 has a session'),
           'the server had 2 sessions after the first program, expected 1', 'one session too many', only=False)
    expect(replaced(SECOND_EXIT), 'processd did not log the end of the second program', 'no second exit')
    expect(replaced(SECOND_EXIT, leave(110, -1)), 'the second program ended with the exit code -1, expected 0',
           'the exit code of the second program')


def test_crashes():
    expect(added(FIRST_ENDS, SIGNAL), 'the guest crashed: ', 'a second abort')
    early = [line for line in SMALL] + [SIGNAL]
    expect(good()[:5] + [(early, BLACK)], 'the guest crashed: ', 'an abort before the last line', only=False)
    expect(replaced(SIGNAL, SIGNAL.replace('-101]', '-111]')), 'the guest crashed: ', 'the abort of the second program',
           only=False)
    expect(replaced(SIGNAL, SIGNAL.replace('signal 5 (Abnormal termination)', 'signal 8 (Invalid memory access)')),
           'the guest crashed: ', 'another signal', only=False)
    expect(replaced(REPORT[1], REPORT[1].replace('vioarrclient.dll', 'vioarrclient2.dll')), 'the guest crashed: ',
           'the crash of the second program')
    expect(replaced(REPORT[1], REPORT[1].replace('vioarrclient.dll', 'vioarr.dll')), 'the guest crashed: ',
           'the crash of the server')
    expect(replaced(REPORT[1], REPORT[1].replace('reason 5', 'reason 8')), 'the guest crashed: ', 'another reason')
    for marker in runner.FATAL_MARKERS:
        log = make_log(END + [f'[error-0-0] {marker} 1'])
        check(len(runner.find_crashes(log)) == 1, f'{marker} is a crash')
    check(runner.find_crashes(make_log(END)) == [], 'the abort of the first program is no crash')


def test_report():
    """A crash report without its stack trace is named with the reason, once."""
    def ending(*lines):
        return change_log(lambda all_lines: [line for line in all_lines if line not in TRACE + [SIGNAL]]
                          if SIGNAL not in all_lines else [
                              other for line in all_lines if line not in TRACE
                              for other in (list(lines) + [line] if line == SIGNAL else [line])])

    text = 'processd did not write the whole crash report of the first program: '
    expect(ending(NOT_MAPPED, REPORT_REFUSED), text + '__DoStackTrace failed to map thread stack: 3; __CrashHandler: '
           'processd refused the crash report: 3', 'a stack that was not mapped')
    expect(ending('[error-1-12] HandleProcessCrashReport failed to load user stack value: 0x0'),
           text + 'HandleProcessCrashReport failed to load user stack value: 0x0', 'no stack pointer')
    expect(ending(), text + 'it gave no reason', 'no trace at all')
    expect(ending(*TRACE[:-1]), text + 'it gave no reason', 'a trace that stops')
    expect(added(FIRST_ENDS, REPORT_REFUSED.replace('-101]', '-111]')),
           'a program or the server reported a problem: __CrashHandler: processd refused',
           'a report of the second program')


def test_late_requests():
    """The server can read the last requests of a program after its end. A client that lives has a session."""
    text = 'a program or the server reported a problem: [vioarr_request] client '
    problems, guest = run(added(FIRST_ENDS, *[NO_SESSION] * 5))
    check(not problems, f'requests of a program that ended are no fault: {problems}')
    check(runner.read_numbers(guest.log())['late_requests'] == 5, 'the late requests are counted')
    other = NO_SESSION.replace('150', '151')
    check(not run(added(SECOND_EXIT, other))[0], 'requests of the second program after its end are no fault')
    expect(added(FIRST_ENDS, other), text + '151 has no session', 'a program that still works')
    expect(added(SECOND_ENDS, other), text + '151 has no session', 'a program whose session ended, and it did not')
    expect(added(FIRST_EXIT, NO_SESSION), text + '150 has no session', 'a session that is still there')
    expect(added(FIRST_ENDS, NO_SESSION.replace('150', '152')), text + '152 has no session', 'a client without an open')
    expect(added(READY, NO_SESSION), text + '150 has no session', 'a request before the session')
    unknown = change_log(lambda lines: [line for line in lines if 'client 150, object' not in line]
                         + ([NO_SESSION] if lines == END else []))
    check(any(text + '150 has no session' in problem for problem in run(unknown)[0]),
          'a client that nothing names')


def test_server():
    def problem(line, after=STEADY):
        return added(after, line)

    expect(problem('[error-0-84] [vioarr_session] failed to answer client 151, code 32'),
           'a program or the server reported a problem: [vioarr_session] failed to answer client 151', 'no answer')
    expect(problem('[error-0-90] [vioarr_session_handles] failed to wait for closed handles, code 5'),
           'a program or the server reported a problem: [vioarr_session_handles]', 'a fault of the handles')
    expect(problem('[warn-0-1] display: session 1 is not known'), 'the display reported a problem: display: session',
           'a warning of the display')
    expect(problem('[error-0-1] fb-display 17: no frame'), 'the display reported a problem: fb-display 17',
           'an error of the display module')
    expect(problem('[warn-0-84] gracht: slow receiver 150 does not read its messages'),
           'a program or the server reported a problem: gracht: slow receiver', 'a slow receiver')
    expect(problem('[error-1-111] gracht: something is wrong'), 'a program or the server reported a problem: gracht',
           'an error of the second program')
    expect(problem(EARLY[0]), 'a program or the server reported a problem: get_protocol_action', 'a late early line')
    ends = '[error-0-84] [vioarr] the server ends after 90 frames: the screen is lost'
    expect(problem(ends), 'the server ended: [vioarr] the server ends after 90 frames', 'a server that ends', only=False)

    for line in REFUSALS:
        expect(replaced(line), 'the server did not log a refused request: ', 'a missing refusal')
        expect(added(line, line), 'a program or the server reported a problem: [vioarr', 'a refusal twice')
    expect(replaced(REFUSALS[2], REFUSALS[2].replace('150', '151')), 'the server did not log a refused request: ',
           'a refusal of the other program', only=False)
    expect(change_log(lambda lines: [line for line in lines if line != REFUSALS[0]] + (
        [REFUSALS[0]] if lines == END else [])), 'the server did not log a refused request: ', 'a late refusal',
           only=False)
    expect(replaced(SCREEN_MADE, SCREEN_MADE.replace('llvmpipe', 'softpipe')),
           'the server was not drawn by llvmpipe: softpipe', 'another renderer')


def test_opens():
    """The server says when clients can come, and gracht writes two lines for each open before that."""
    tries = f'try {runner.OPEN_TRIES} '
    check(runner.OPEN_TRIES == 72, f'the tries of the programs: {tries}')
    expect(replaced(READY), 'the server said 0 times that clients can come, expected once', 'no line', only=False)
    expect(added(READY, READY), 'the server said 2 times that clients can come, expected once', 'two lines')
    for before, name in ((HELLO[len(CREATED) + 1], 'a session'), (HELLO[len(CREATED) + 2], 'an answer')):
        early = change_log(lambda lines: lines if READY not in lines else [
            other for line in lines if line != before for other in ([before, READY] if line == READY else [line])])
        expect(early, 'an open was answered before the server said that clients can come', f'{name} too early')

    # two programs with two tries that had no answer
    most = 2 * runner.EARLY_LINES * 2
    check(not run(added(EARLY[-1], *EARLY * 3))[0], 'every try can have its lines')
    expect(added(EARLY[-1], *EARLY * 3, EARLY[0]), f'gracht wrote {most + 1} lines about an early open, and the '
           f'programs had tries for {most}', 'more lines than tries')
    silent = SHOWN + EARLY * (2 * runner.OPEN_TRIES) + [SEARCH, SCREEN_MADE]
    lines = runner.read_lines(make_log(silent))
    check(runner.check_opens(make_log(silent), lines) == [], 'a server that never gets ready')
    silent += EARLY
    check(runner.check_opens(make_log(silent), runner.read_lines(make_log(silent))) != [], 'more than all tries')


def test_programs():
    expect(replaced(SHOWN[-2]), 'the display module did not start', 'no display module')
    for name, process in (('vioarr', 83), (FIRST, 100), (SECOND, 110)):
        lines = start(name, process)
        expect(change_log(lambda all_lines: [line for line in all_lines if line not in lines])[:9],
               f'{name} did not start', f'{name} is missing', only=False)
    failed = SMALL + [first('FAIL stride: there is no frame event', 'error')]
    moments = good()[:5] + [(failed, BLACK)] * 20
    expect(moments, 'vioarrclient failed: FAIL stride: there is no frame event', 'a scene that fails', only=False)
    check(len(run(moments)[1].pauses) <= 7, 'a program that failed ends the run')
    expect(good()[:6], 'vioarrclient did not finish, it has no line "replace: ok"', 'a program that hangs', only=False)
    expect(replaced(REPLACE[-1], REPLACE[-1], first('replace: ok, 3 releases')),
           'vioarrclient wrote "replace: ok, 3 releases" where "full: ok" was expected', 'a scene twice')
    expect(added(SECOND_PASS, second('one more')), 'vioarrclient2 wrote "one more" after its last line', 'one more line')
    lost = change_log(lambda lines: [line for line in lines if line != FIRST_EXIT]
                      + ['[log] 12 messages were dropped'])
    problems, _ = run(lost)
    check(problems[-1] == 'the log lost messages, so a missing line may be one of them', f'a lossy log: {problems}')


def test_limits():
    """A run that is slow is told from one that is stuck."""
    log = make_log(REPLACE)
    progress = runner.Progress(300, 1800)
    boot = make_log(BOOT[:5])
    check(progress.look(boot, 0) is None and progress.look(make_log(BOOT[:6]), 299) is None, 'the boot goes on')
    check(progress.look(make_log(BOOT[:6]), 598) is None and progress.look(log, 599) is None, 'each line counts')
    noise = log + '000009999 [trace-0-1] something else\n'
    check(progress.look(noise, 898) is None, 'just below the limit')
    check(progress.look(noise, 899) == 'stuck', 'other lines are no progress of the programs')
    check(not progress.system_is_silent(), 'the rest of the system still writes')
    silent = runner.Progress(300, 1800)
    silent.look(log, 0)
    check(silent.look(log, 300) == 'stuck' and silent.system_is_silent(), 'a system that is silent')
    slow = runner.Progress(300, 1800)
    slow.look(log, 1600)
    check(slow.look(log, 1799) is None and slow.look(log, 1800) == 'slow', 'the time is over')

    text = runner.describe_ending(log, 'stuck', True)
    check('the run is stuck, and the whole system writes nothing' in text and 'vioarrclient at' in text
          and 'replace: ok, 3 releases' in text and 'the server at' in text, f'the end of a stuck run: {text}')
    check('the rest of the system still writes' in runner.describe_ending(log, 'stuck', False), 'a system that lives')
    text = runner.describe_ending(make_log(BOOT), 'slow', False)
    check('the run is slow' in text and 'vioarrclient2: no line' in text, f'the end of a slow run: {text}')
    problems, _ = run(good()[:6], ending='the run is stuck')
    check(problems[0] == 'the run is stuck', 'the limit comes before what follows from it')


def test_guest():
    """The guest of a real run ends at a crash and at a limit."""
    class Process:
        code = None

        def poll(self):
            return self.code

    with tempfile.TemporaryDirectory(prefix='vali-vioarr-guest-') as directory:
        out = Path(directory)
        guest = runner.Guest(Process(), None, out, 1000, 500)
        for lines, expected in ((SMALL, True), (END, True), (SMALL + [SIGNAL], False)):
            (out / 'serial.log').write_text(make_log(lines))
            check(guest.goes_on(0) is expected, f'the guest goes on: {expected}')
        (out / 'serial.log').write_text(make_log(SMALL))
        check(guest.ending is None, 'a crash is no limit')
        check(not runner.Guest(Process(), None, out, -1, 500).goes_on(0), 'the time is over')
        guest.process.code = 0
        check(not guest.goes_on(0), 'QEMU has ended')


SYMBOLS = '''  Symbol {
    Name: MemorySpaceSyncProcessPending
    Value: 0
    Section: IMAGE_SYM_UNDEFINED (0)
  }
'''
SECTIONS = '''  Section {
    Number: 1
    Name: .text (2E 74)
    VirtualSize: 0x0
    RawDataSize: 3196
  }
  Section {
    Name: .rdata (2E 72)
    RawDataSize: 7
  }
'''
KERNEL_MAP = ('00010a74 00000c7c     4         log.c.obj:(.text)\n'
              '0005edf8 00000007     8         log.c.obj:(.rdata)\n')


def test_kernel():
    faults = runner.find_kernel_faults
    check(faults(SYMBOLS, SECTIONS, KERNEL_MAP, b'k', b'k') == [], 'a repaired kernel')
    for name, arguments, text in (
            ('no call', (SYMBOLS.replace('Pending', 'Other'), SECTIONS, KERNEL_MAP, b'k', b'k'), 'no repaired log'),
            ('defined here', (SYMBOLS.replace('IMAGE_SYM_UNDEFINED', '.text'), SECTIONS, KERNEL_MAP, b'k', b'k'),
             'no repaired log'),
            ('another object', (SYMBOLS, SECTIONS.replace('3196', '3000'), KERNEL_MAP, b'k', b'k'), 'was not linked'),
            ('no object in the map', (SYMBOLS, SECTIONS, '', b'k', b'k'), 'was not linked'),
            ('an old image', (SYMBOLS, SECTIONS, KERNEL_MAP, b'k', b'old'), 'run make install_prepare')):
        found = faults(*arguments)
        check(len(found) == 1 and text in found[0], f'{name}: {found}')
    source = (sdtransfer_image.ROOT / 'kernel/output/log.c').read_text()
    check(runner.REPAIRED_CALL + '();' in source, 'log.c of the kernel has the repair')
    with tempfile.TemporaryDirectory(prefix='vali-vioarr-build-') as directory:
        refused(lambda: runner.check_kernel(Path(directory), Path(directory)), 'which log printer', 'no object')


def refused(call, text, name):
    try:
        call()
    except SystemExit as error:
        check(text in str(error), f'{name}: {error}')
        return
    except Exception as error:
        check(False, f'{name} stops with another error: {error!r}')
    check(False, f'{name} is accepted')


def test_image():
    with tempfile.TemporaryDirectory(prefix='vali-vioarr-image-') as directory:
        root = Path(directory)
        kernel, image = root / 'kernel.mos', root / 'test.img'
        kernel.write_bytes(b'kernel')
        refused(lambda: runner.check_image(image, kernel), 'has no test.json', 'an image without facts')
        good_facts = {'program': 'vioarr', 'vioarr_clients': [1], 'kernel_sha256': sdtransfer_image.sha256(kernel)}
        for change, text in (({}, None), ({'program': 'gleswindow'}, 'does not hold'),
                             ({'vioarr_clients': []}, 'does not hold'), ({'kernel_sha256': 'x'}, 'another kernel')):
            image.with_suffix('.json').write_text(json.dumps({**good_facts, **change}))
            if text is None:
                runner.check_image(image, kernel)
            else:
                refused(lambda: runner.check_image(image, kernel), text, f'an image with {change}')

        # the files of the two programs in the ramdisk
        found = sdtransfer_image.runtime_files
        sdtransfer_image.runtime_files = lambda build, dll, directories: [(dll, Path('bin/extra.dll'))]
        try:
            clients, work = root / 'clients', root / 'work'
            clients.mkdir()
            work.mkdir()
            (clients / 'vioarrclient.run').write_bytes(b'first')
            refused(lambda: sdtransfer_image.vioarr_client_files(root, work, clients, []), 'has no vioarrclient2.run',
                    'one program alone')
            (clients / 'vioarrclient2.run').write_bytes(b'second')
            files = {str(target): source for source, target in
                     sdtransfer_image.vioarr_client_files(root, work, clients, [])}
        finally:
            sdtransfer_image.runtime_files = found
        check(set(files) == {f'services/{name}{end}' for name in (FIRST, SECOND) for end in ('.dll', '.yaml')}
              | {'bin/extra.dll'}, f'the files of the clients: {files}')
        check(files['services/vioarrclient.dll'].read_bytes() == b'first'
              and files['services/vioarrclient2.dll'].read_bytes() == b'second', 'each program has its own file')
        for name in (FIRST, SECOND):
            check(files[f'services/{name}.yaml'].read_text().endswith(f'  path: /service/{name}\n'),
                  f'the manifest of {name}')


def make_build(root):
    """A build directory with only what an image is made from. Its mkvafs writes the names of the files of the
    ramdisk and its own arguments."""
    for name, text in (('CMakeCache.txt', 'VALI_ARCH:STRING=aarch64\nVALI_PLATFORM:STRING=generic\n'),
                       ('deploy/hdd/system/bin/c.dll', 'c'), ('deploy/hdd/system/services/netd.dll', 'netd'),
                       ('deploy/hdd/boot/kernel.mos', 'kernel'), ('boot-assets/boot.efi', 'boot'),
                       ('tools/host/bin/mkvafs', '#!/bin/sh\n(echo "$@"; cd "$7" && find . -type f) > "$6"\n')):
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_text(text)
    (root / 'tools/host/bin/mkvafs').chmod(0o755)
    return root


def test_build_image():
    """The image of the runner holds the three services with their manifests."""
    models = []

    def run_mkcdk(stage, output, size, model, log, mkcdk):
        models.append(model.read_text())
        output.write_bytes((stage / 'deploy/hdd/boot/initrd.mos').read_bytes())

    kept = (sdtransfer_image.runtime_files, sdhci_card.run_mkcdk, sdhci_card.find_mkcdk, sdhci_card.mkcdk_version)
    sdtransfer_image.runtime_files = lambda build, dll, directories: []
    sdhci_card.run_mkcdk, sdhci_card.find_mkcdk = run_mkcdk, lambda mkcdk: 'mkcdk'
    sdhci_card.mkcdk_version = lambda mkcdk: '1'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-vioarr-build-') as directory:
            root = Path(directory)
            build, clients = make_build(root / 'build'), root / 'clients'
            clients.mkdir()
            for name in ('server', FIRST, SECOND):
                (clients / f'{name}.run').write_bytes(name.encode())
            out = root / 'out'
            out.mkdir()
            args = argparse.Namespace(system_image=None, mesa_build=None, program=clients / 'server.run',
                                      clients=clients, runtime_dir=[], mkcdk=None, entry='server')
            check_kernel, runner.check_kernel = runner.check_kernel, lambda build, work: None
            try:
                image = runner.find_image(args, build, out)
                args.clients = None
                refused(lambda: runner.find_image(args, build, out), '--program needs --clients', 'no clients')
            finally:
                runner.check_kernel = check_kernel
            content = image.read_text().splitlines()
            facts = json.loads(image.with_suffix('.json').read_text())
            check([client['name'] for client in facts['vioarr_clients']] == [FIRST, SECOND],
                  'the description of the image has both programs')
            refused(lambda: sdtransfer_image.build_image(build, out / 'other.img', '', program_name='gleswindow',
                                                         prebuilt=clients / 'server.run', vioarr_clients=clients),
                    'is for the program vioarr', 'clients next to another program')
            runner.check_image(image, build / 'deploy/hdd/boot/kernel.mos')
    finally:
        (sdtransfer_image.runtime_files, sdhci_card.run_mkcdk, sdhci_card.find_mkcdk,
         sdhci_card.mkcdk_version) = kept
    check('--compression none' in content[0], f'the ramdisk is not compressed: {content[0]}')
    services = {line for line in content[1:] if line.startswith('./services/')}
    check(services == {'./services/netd.dll'} | {f'./services/{name}{end}' for name in ('vioarr', FIRST, SECOND)
                                                 for end in ('.dll', '.yaml')}, f'the services: {services}')
    check('vali-data' in models[0], 'the data partition stays')


def test_command():
    for arch, cpu, expected in (('aarch64', None, 'cortex-a57'), ('aarch64', 'max', 'max'), ('x86_64', None, None),
                                ('x86_64', 'max', 'max')):
        command = runner.qemu_command('qemu', arch, Path('/out'), Path('/image'), Path('/firmware'), 1, cpu)
        check(command[command.index('-smp') + 1] == '1', 'the number of cores')
        check((command[command.index('-cpu') + 1] if '-cpu' in command else None) == expected
              and command.count('-cpu') <= 1, f'the CPU model of {arch} with {cpu}: {command}')


BOARD_START = '[trace-0-0] InitializeMachine(bootInformation=0x87a50)'
TRIED_AGAIN = '[error-0-84] [vioarr_screen] eglInitialize failed on try 1, egl error 0x3001'
BOARD_SCREEN = '[trace-0-84] [vioarr_screen] 1920 x 1080 at 60000 mHz, drawn by V3D 4.2.14.0'


def make_board_log(*changes):
    """The log of a good run on a board. Each change is a line and the lines in its place."""
    served = next(line for line in END if 'fb-display 17: serving' in line)
    lines = [BOARD_START] + [f'[warn-{core}-{core}] CpuCoreStart {core} is online' for core in (2, 3)]
    for line in END:
        if line != served:
            lines += [TRIED_AGAIN, BOARD_SCREEN] if line == SCREEN_MADE else [line]
    for old, *new in changes:
        check(old in lines, f'the board log has the line {old}')
        index = lines.index(old)
        lines[index:index + 1] = new
    return make_log(lines)


def test_board_log():
    """The saved log of a board has the same rules without the pictures."""
    def expect_only(text, *changes):
        problems = runner.check_board_log(make_board_log(*changes).encode())['problems']
        check(len(problems) == 1 and text in problems[0], f'a board log: "{text}" expected alone, got {problems}')

    good_log = make_board_log()
    result = runner.check_board_log(good_log.encode())
    check(result['pass'] and result['problems'] == [] and result['boots'] == 1
          and result['numbers']['screen'] == [1920, 1080] and result['last_line'].endswith(SECOND_EXIT[13:]),
          f'the good log of a board: {result}')

    # a terminal program can add the end of a line of Windows, noise and the log of an earlier start
    firmware = b'MESS:00:00:07.672097:0: brfs: File read\r\n\xff\xfe\r\n'
    for content in (firmware + good_log.replace('\n', '\r\n').encode(), make_log(SMALL).encode() + good_log.encode()):
        check(runner.check_board_log(content)['pass'], 'a board log with something in front of it')
    both = runner.check_board_log(make_board_log((SECOND_PASS,)).encode() + good_log.encode())
    check(both['pass'] and both['boots'] == 2, f'the last start counts: {both}')

    expect_only('the server was not drawn by the V3D: llvmpipe',
                (BOARD_SCREEN, BOARD_SCREEN.replace('V3D 4.2.14.0', 'llvmpipe (LLVM 23.1.1, 128 bits)')))
    expect_only('[vioarr_screen] eglInitialize failed', (READY, READY, TRIED_AGAIN))
    expect_only('reported a problem: MESA: vali: no device', (READY, READY, SEARCH))
    expect_only('the driver of the V3D reported a problem: graphics-v3d-hardware: MMU fault',
                (STEADY, '[error-1-304] graphics-v3d-hardware: MMU fault at GPU address 0x1000 by client 1', STEADY))
    expect_only('the driver of the V3D reported a problem: V3D 49',
                (STEADY, '[error-1-304] V3D 49: the GPU did not answer', STEADY))
    expect_only('the display reported a problem: bcm-display',
                (STEADY, '[warn-2-259] bcm-display: the frame came late', STEADY))
    expect_only('3 of 4 cores came online', ('[warn-3-3] CpuCoreStart 3 is online',))
    expect_only('the log does not begin at the start of the system', (BOARD_START,))
    expect_only('processd did not write the whole crash report', (TRACE[-1],))

    # a log that was cut off, and one of a server that never got its screen
    cut = runner.check_board_log(good_log[:good_log.index(STEADY)].encode())['problems']
    check(cut == ['vioarrclient2 did not finish, it has no line "steady: ok"'], f'a log that stops early: {cut}')
    no_screen = make_log([BOARD_START] + BOOT + [SEARCH, TRIED_AGAIN])
    problems = runner.check_board_log(no_screen.encode())['problems']
    check(problems[0] == 'the server got no screen' and not any('reported' in problem for problem in problems),
          f'a board without a driver: {problems}')
    lost = make_board_log((STEADY, '[log] 3 messages were dropped'))
    check(runner.check_board_log(lost.encode())['problems'][-1].startswith('the log lost messages'), 'a lossy log')

    expect(replaced(SEARCH, SEARCH, TRIED_AGAIN, SEARCH), 'eglInitialize failed', 'QEMU has no driver that comes late')


def test_board_option():
    """--check-log stands alone, and every other command line boots."""
    kept, sys.argv = sys.argv, ['runner', '--build', 'x', '--output', 'y']
    try:
        check(runner.read_board_log_option() is None, 'a boot has no saved log')
        sys.argv = ['runner', '--check-log', 'log.txt']
        check(runner.read_board_log_option() == Path('log.txt'), 'the saved log')
        sys.argv += ['--smp', '4']
        with contextlib.redirect_stderr(io.StringIO()) as text:
            refused(runner.read_board_log_option, '2', 'another option next to the saved log')
        check('--check-log takes no other option' in text.getvalue(), 'the reason')
    finally:
        sys.argv = kept


def test_numbers():
    numbers = runner.read_numbers(make_log(END))
    check(numbers['screen'] == [WIDTH, HEIGHT] and numbers['open_tries'] == {FIRST: 3, SECOND: 3}
          and numbers['early_open_lines'] == 2 and '30 frames' in numbers['full'], f'the numbers: {numbers}')
    times = runner.read_times(make_log(END))
    check(times['vioarrclient2 steady: ok'] == 10 * END.index(STEADY)
          and times['first_session_ends'] == 10 * END.index(FIRST_ENDS), f'the times: {times}')


def test_sources():
    """The lines that the runner waits for are those of the programs, the server and Vali."""
    root = sdtransfer_image.ROOT
    programs = ''.join((client_picture.DIRECTORY / name).read_text()
                       for name in ('client.c', 'connection.c', 'scenes.c', 'steady.c'))
    for steps in runner.STEPS.values():
        for step in steps:
            check(f'"%s: {step}' in programs, f'the programs have this line: {step}')
    check('"%s: FAIL %s: %s"' in programs and '#define CLIENT_SECOND_IDS 0x1000U' in
          (client_picture.DIRECTORY / 'client.h').read_text(), 'the failure and the foreign window')
    core = vioarr_build.DEFAULT_VIOARR / 'core'
    for name, text in (
            ('vioarr_session_vali.c', '[vioarr_session] client %i has a session'),
            ('vioarr_session_vali.c', '[vioarr_session] the session of client %i ends'),
            ('vioarr_session_vali.c', '[vioarr_session] the kernel closed the handle of client %i'),
            ('vioarr_session_vali.c', '"[vioarr_session] clients can come"'),
            ('vioarr_session_vali.c', '[vioarr_session] failed to answer client'),
            ('vioarr_request.c', '[vioarr_request] client %i, object %u: %s, error %i'),
            ('vioarr_request.c', '"[vioarr_request] client %i has no session"'),
            ('engine/screen/vioarr_screen_egl.c', '"[vioarr_screen] eglInitialize failed on try %i, egl error 0x%x"'),
            ('vioarr_request.c', '"the surface does not exist"'),
            ('vioarr_memory.c', '"the buffer could not be made"'),
            ('vioarr_memory.c', '"the memory of the pool can not be used"'),
            ('engine/vioarr_buffer.c', '[vioarr_buffer_create] a picture at %i is not inside its pool'),
            ('engine/memory/vioarr_ram_vali.c', 'failed to attach to the memory of a token, status %u')):
        check(text in (core / name).read_text(), f'{name} has this line: {text}')
    gracht = (root / 'librt/libgracht/runtime/server.c').read_text() + (
        root / 'librt/libgracht/runtime/shared.c').read_text()
    check('get_protocol_action(p=%u, a=%u) protocol was not implemented' in gracht
          and 'server_invoke_action failed to invoke server action' in gracht, 'the lines of gracht')
    debugger = (root / 'services/processd/debugger/debugger.c').read_text()
    library = (root / 'librt/libc/signal/signal.c').read_text()
    for text in ('Crashed in module %ms, at offset', f'"{runner.REPORT_ENDS}"', '"__DoStackTrace failed to map ',
                 '"HandleProcessCrashReport failed to load '):
        check(text in debugger, f'processd has this line of a crash report: {text}')
    for text in ('Received signal %i (%s). Terminating application',
                 '__CrashHandler: processd refused the crash report: %u'):
        check(text in library, f'the C library has this line: {text}')
    process = (root / 'services/processd/process.c').read_text()
    check('__StartProcess(process=%ms)' in process and 'registering process %u/%u' in process
          and 'PmTerminateProcess process %u exitted with code: %i' in process, 'the lines of processd')


TESTS = (test_good_run, test_pictures, test_order, test_crashes, test_report, test_late_requests, test_server, test_opens, test_programs, test_limits, test_guest,
         test_kernel, test_image, test_build_image, test_command, test_board_log, test_board_option,
         test_numbers, test_sources)

# A name, the text in vioarr_client_boot.py (found exactly once) and what replaces it.
MUTATIONS = (
    ('size-ignored', '    if (picture.width, picture.height) != size:', '    if False:'),
    ('picture-not-compared', '    if pixel is None:\n        return None\n', '    if True:\n        return None\n'),
    ('black-scene-not-named', "        return 'the screen is black'\n", '        return pixel\n'),
    ('second-window-not-named', "        return 'the window of the second program is missing'\n", '        return pixel\n'),
    ('first-window-not-named', "        return 'the window of the first program is missing'\n", '        return pixel\n'),
    ('other-scene-not-named', "            return f'the screen shows the scene \"{other}\"'\n", '            return pixel\n'),
    ('one-try-for-a-scene', "        if late or not guest.goes_on(fb_display_boot.SHORT_PAUSE):\n            return [f'{scene}",
     "        if True:\n            return [f'{scene}"),
    ('late-picture-counts', '        if not late:\n', '        if True:\n'),
    ('machine-left-stopped', '            problem = find_picture_fault(picture, log, scene)\n        guest.resume()\n',
     '            problem = find_picture_fault(picture, log, scene)\n'),
    ('window-may-stay', "            return ['the screen did not turn black after both programs']", '            return []'),
    ('one-try-for-black', "        if not guest.goes_on(fb_display_boot.SHORT_PAUSE):\n            return ['the screen did",
     "        if True:\n            return ['the screen did"),
    ('end-not-waited-for', '    while not is_over(guest.log()) and guest.goes_on():', '    while False:'),
    ('failure-does-not-end-the-run',
     "fb_display_boot.wait_for(guest, step_pattern(name, step), fb_display_boot.SHORT_PAUSE, FAILED)",
     "fb_display_boot.wait_for(guest, step_pattern(name, step), fb_display_boot.SHORT_PAUSE, re.compile('never'))"),
    ('failure-not-named', '        if failed:\n', '        if False:\n'),
    ('wrong-step-accepted', '            if not text.startswith(step):', '            if False:'),
    ('unfinished-program-accepted', '            if len(texts) < len(steps):', '            if False:'),
    ('more-lines-accepted', '            elif len(texts) > len(steps):', '            elif False:'),
    ('early-steady-accepted', '    if passed is None or steady.position < passed.position:', '    if passed is None:'),
    ('missing-abort-accepted', '    if aborted is None:\n', '    if False:\n'),
    ('missing-exit-accepted', "        problems.append('processd did not log the end of the first program')\n",
     '        pass\n'),
    ('exit-code-of-the-first-ignored', '    elif exited[1] != ABORT_CODE:', '    elif False:'),
    ('session-that-stays-accepted', "        problems.append('the server did not end the session of the first program')\n",
     '        pass\n'),
    ('missing-report-accepted', "        problems.append('the kernel did not report the handle of the first program')\n",
     '        pass\n'),
    ('report-of-any-client-accepted', "the kernel closed the handle of client {client}\\n', log)",
     "the kernel closed the handle of client \\d+\\n', log)"),
    ('report-has-no-place', "              ('the report of its closed handle', closed.start() if closed else None),\n", ''),
    ('second-report-not-needed', '    elif HANDLE_CLOSED.findall(log) != ends:', '    elif False:'),
    ('ready-line-not-needed',
     "        problems.append(f'the server said {len(ready)} times that clients can come, expected once')\n", '        pass\n'),
    ('two-ready-lines-accepted', '    if started and len(ready) != 1:', '    if started and len(ready) < 1:'),
    ('early-session-accepted', 'min([started.start()] + [', 'min(['),
    ('early-answer-accepted', ' + [line.position for line in answers if line]', ''),
    ('early-lines-not-counted', '    if early > most:', '    if False:'),
    ('answered-try-has-lines', 'else count - 1 for', 'else count for'),
    ('unanswered-program-has-no-tries', 'OPEN_TRIES if count is None', '0 if count is None'),
    ('order-ignored', '        if second < first:', '        if False:'),
    ('sessions-not-counted', '    if after is not None and session is not None and count_sessions(', '    if False and count_sessions('),
    ('second-exit-not-needed', "        problems.append('processd did not log the end of the second program')\n",
     '        pass\n'),
    ('exit-code-of-the-second-ignored', '    elif exited[1] != 0:', '    elif False:'),
    ('last-session-may-stay', '    if len(starts) != 2 or sorted(starts) != sorted(ends):', '    if False:'),
    ('every-abort-accepted', '                left.remove(pattern)\n', '                pass\n'),
    ('abort-before-the-last-line-accepted', 'passed.position < position\n', 'passed.position\n'),
    ('abort-of-any-program-accepted', '(pattern is CRASH_REPORT or line.thread == process.thread)', 'True'),
    ('crash-of-any-program-accepted', "rf'{FIRST}\\.dll: Crashed", "r'\\w+\\.dll: Crashed"),
    ('every-reason-accepted', 'with reason 5', 'with reason'),
    ('every-signal-accepted', r"r'Received signal 5 \(Abnormal termination\)'", "r'Received signal'"),
    ('crash-accepted', "['the guest crashed: ' + line for line in find_crashes(log)]", '[]'),
    ('missing-refusal-accepted', '        elif last is not None:\n', '        elif False:\n'),
    ('refusal-of-any-client-accepted', "pattern.replace('{client}', find_client(log))",
     "pattern.replace('{client}', r'\\d+')"),
    ('session-of-any-client-ends', "the session of client {client} ends', log)",
     "the session of client \\d+ ends', log)"),
    ('late-refusal-accepted', '                      and (last is None or line.position < last.position)\n', ''),
    ('refusals-twice-accepted', 'line.position in refused', "line.text.startswith('[vioarr') and refused"),
    ('late-early-line-accepted', 'EARLY.search(line.text) and (ready is None or line.position < ready.start())',
     'EARLY.search(line.text)'),
    ('early-lines-refused', 'or is_early or', 'or'),
    ('mesa-refused', 'if is_search or', 'if'),
    ('late-mesa-accepted', '(screen is None or line.position < screen.start()) and (', '('),
    ('display-not-looked-at', "startswith('[vioarr') or of_display or", "startswith('[vioarr') or"),
    ('other-threads-of-the-server-ignored', "or line.text.startswith('[vioarr') or of_display", 'or of_display'),
    ('threads-of-the-programs-ignored', 'line.thread in threads or', ''),
    ('warnings-ignored', "if line.level not in ('warn', 'error')", "if line.level != 'error'"),
    ('end-of-the-server-not-named', '    if server_ends:\n', '    if False:\n'),
    ('renderer-ignored', 'else vioarr_software_boot.check_screen(log)', 'else []'),
    ('missing-module-accepted', '    if not board and console_picture.SERVING.search(log) is None:', '    if False:'),
    ('missing-program-not-named', 'if find_process(log, name) is None]', 'if False]'),
    ('cores-ignored', '    if cores != smp:', '    if False:'),
    ('missing-picture-accepted', "pictures.get(name, [f'there is no picture \"{name}\"'])", 'pictures.get(name, [])'),
    ('lost-lines-not-named', '    if problems and thread_end_boot.DROPPED.search(log):', '    if False:'),
    ('lost-lines-of-qemu-not-named', '    return problems + find_lost_lines(log, problems)', '    return problems'),
    ('lost-lines-of-a-board-not-named', '    problems += find_lost_lines(log, problems)\n', ''),
    ('board-may-have-no-screen', "        return ['the server got no screen']\n", '        return []\n'),
    ('board-may-draw-on-the-cpu', '    if not screen.group(4).startswith(BOARD_RENDERER):', '    if False:'),
    ('board-is-asked-for-llvmpipe', 'check_board_screen(log) if board else', '[] if False else'),
    ('board-needs-the-firmware-screen', '    if not board and console_picture', '    if console_picture'),
    ('failed-try-of-a-board-refused', '(board and TRIED_AGAIN.fullmatch(line.text))', 'False'),
    ('failed-try-on-qemu-accepted', '(board and TRIED_AGAIN', '(TRIED_AGAIN'),
    ('gpu-not-looked-at', 'or of_display or of_gpu)', 'or of_display)'),
    ('board-display-not-looked-at', '(?:fb-|bcm-)?display', '(?:fb-)?display'),
    ('cores-of-a-board', 'BOARD_CORES = 4', 'BOARD_CORES = 3'),
    ('first-boot-counts', 'log[boots[-1]:]', 'log[boots[0]:]'),
    ('begin-of-a-board-log-not-needed', "[] if boots else ['the log does not begin at the start of the system']", '[]'),
    ('line-ends-stay', ".replace('\\r', '')", ''),
    ('board-option-with-others', '    if args.check_log is not None and others:', '    if False:'),
    ('limit-not-named', '    problems += [ending] if ending else []\n', ''),
    ('other-lines-are-progress', '        if own != self.own or (own == 0 and every != self.every):',
     '        if own != self.own or every != self.every:'),
    ('boot-is-no-progress', '        if own != self.own or (own == 0 and every != self.every):', '        if own != self.own:'),
    ('never-stuck', "            return 'stuck'\n", '            return None\n'),
    ('never-slow', "        return 'slow' if now >= self.end else None", '        return None'),
    ('silence-not-seen', '        return self.every_changed == self.own_changed', '        return False'),
    ('silence-always-seen', '        return self.every_changed == self.own_changed', '        return True'),
    ('guest-goes-on-after-a-crash', ' or find_crashes(log):\n            return False', ':\n            return False'),
    ('guest-has-no-limit', '        if self.ending is not None:\n            return False\n', ''),
    ('kernel-without-the-repair', "    if not re.search(rf'Name: {REPAIRED_CALL}", "    if not re.search(rf'Name: "),
    ('repair-defined-anywhere', 'Section: IMAGE_SYM_UNDEFINED', 'Section: '),
    ('kernel-of-another-object', 'int(size.group(1)) != int(part.group(1), 16)', 'False'),
    ('old-kernel-in-the-image', '    if linked != staged:', '    if False:'),
    ('build-without-the-object', '    if not log_object.is_file():\n        raise SystemExit(f', '    if False:\n        raise SystemExit(f'),
    ('image-without-facts', '    if not file.is_file():\n        raise SystemExit(f', '    if False:\n        raise SystemExit(f'),
    ('image-of-another-program', "facts.get('program') != SERVER or", ''),
    ('image-without-clients', " or not facts.get('vioarr_clients')", ''),
    ('image-with-another-kernel', "    if facts.get('kernel_sha256') != sdtransfer_image.sha256(kernel):", '    if False:'),
    ('compressed-ramdisk', "compression='none'", "compression='aplib'"),
    ('no-data-partition', 'keep_data_partition=True', 'keep_data_partition=False'),
    ('image-without-the-clients', 'vioarr_clients=clients,', 'vioarr_clients=None,'),
    ('clients-not-named', '    if args.clients is None:', '    if False:'),
    ('cpu-ignored', "        command[command.index('-cpu') + 1] = cpu\n", '        pass\n'),
    ('report-not-needed', '    if REPORT_ENDS in report:', '    if True:'),
    ('report-has-no-reason', "('; '.join(reasons) or 'it gave no reason')", "'it gave no reason'"),
    ('refused-report-named-twice', ' and REPORT_REFUSED.fullmatch(line.text))', ' and False)'),
    ('refused-report-of-any-program', 'first_program and line.thread == first_program.thread and REPORT', 'REPORT'),
    ('late-requests-refused', 'line.position in refused | late or', 'line.position in refused or'),
    ('request-with-a-session-accepted', 'max(ended.start(), exited[0])', 'exited[0]'),
    ('request-of-a-living-client-accepted', 'max(ended.start(), exited[0])', 'ended.start()'),
    ('late-requests-of-the-second-program-refused', 'FIRST if client == first_client else SECOND', 'FIRST'),
    ('unnamed-client-accepted', '    if first_client not in clients:\n', '    if False:\n'),
    ('request-without-an-open-accepted', '        if match is None or match.group(1) not in clients:\n            continue\n',
     '        if match is None:\n            continue\n        if match.group(1) not in clients:\n'
     '            found.add(line.position)\n            continue\n'),
    ('cpu-of-amd64-ignored', "    return command + ['-cpu', cpu]", '    return command'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    for test in TESTS:
        test()
    print('vioarr client boot runner: the good run and every fault by its name passed', flush=True)
    if args.mutation_check:
        base.mutation_check('vioarr_client_boot.py', Path(__file__).name, MUTATIONS)


if __name__ == '__main__':
    main()
