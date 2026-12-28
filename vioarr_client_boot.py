"""Boot a generic build on QEMU with the Vioarr window manager and the window client test.

The image holds three services: the real server (testing/vioarr_build.py --entry server) and the two
programs of testing/target/vioarrclient. vioarrclient shows its scenes and ends with abort(). vioarrclient2
has a window all that time, and works on after the first one is gone. testing/sdtransfer_image.py --program
vioarr --vioarr-clients builds the image. Its ramdisk is not compressed, as Mesa's software renderer is in it.

The runner takes these pictures through QMP and compares every pixel (testing/vioarr/client_picture.py):

- before: The log of syslogd, before the server has a screen.
- small, stride, replace, full, refused: The last picture of each scene, next to the second window. The
  block of the second window can have either of its colours then.
- after: The second window alone, after the first program is gone.
- black: Nothing, after both programs are gone.

A frame can still be on its way when the line of its scene is in the log. So a wrong picture is taken again
until the program goes on, and the last wrong one is named.

The log must also say, in this order, that the first program wrote PASS, that it aborted, that its process
ended, that the kernel closed its handle, that the server ended its session, and that the second program saw
it go. So the 15 seconds that the second program waits are not the only sign of that. A session that ends
for another reason, as its open could not be answered or as the server stops, is a fault.

The server says when clients can come. No open may be answered before that. One that comes earlier has no
answer, and gracht writes two lines for it. The runner counts these lines and compares them with the tries of
the programs that had no answer.

Every warning and every error of the server, of the display and of the programs is a fault, with these
exceptions: what Mesa says about the graphics device that QEMU does not have, the lines of gracht about an
open that came before the server was ready, the five lines about the requests of the scene "refused", the
crash report of the first program after its PASS, and requests that a program had sent before it ended. The
server can read these when it has ended the session already, and says that the client has no session. That is
accepted for a client whose session and process have both ended before the line, and for no other one.

processd must write the crash report of the first program with its stack trace. A report that is refused or not
complete is named with the reason of processd, and the run fails.

The kernel must have the repair of its log printer from 2026-12-28, as a flood of lines can hold a core
without it. The repaired log.c calls MemorySpaceSyncProcessPending, so its object file names that function.
The runner looks there, and checks that the kernel of the build was linked from that object and is the one in
the image. (The map of the kernel does not name the functions of the repair, as they are static.)

Two limits end a run. --stuck-after is for a run in which no program and no server line comes any more. It is
reported as stuck, with the last line of each one and whether the rest of the system still writes. --timeout
is for all of it, and a run that reaches it while lines still come is reported as slow. No other check looks
at a time.

The first entry of "problems" in results.json is the cause. "numbers" and "times_ms" are for the report.

--check-log checks the saved serial log of a Raspberry Pi 4 or 5 instead of a boot. The rules are the same,
without the pictures and without the check of the kernel. The server must be drawn by the V3D there, and an
eglInitialize that failed before it had its screen is no fault, as the server can start before the driver of the
V3D. The board must have started all four cores. A file with more than one boot counts from the last one.

Examples:

    python3 testing/vioarr_client_boot.py --build build/v3d-arm64 \\
        --mesa-build build/mesa-aarch64-llvmpipe-s3 --smp 4 \\
        --firmware /usr/share/edk2/aarch64/QEMU_EFI.fd \\
        --firmware-vars /usr/share/edk2/aarch64/QEMU_VARS.fd \\
        --output build/boot-tests/vioarr-client-arm64-smp4
    python3 testing/vioarr_client_boot.py --check-log rpi4-vioarrclient.txt
"""
import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import console_picture
import fb_display_boot
import glesreadback_boot
import glesreadback_software_boot
import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot
import usb_disk_boot
import vioarr_build
import vioarr_client_build
import vioarr_software_boot

sys.path.append(str(Path(__file__).resolve().parent / 'vioarr'))
import client_picture  # noqa: E402  It is in the directory of the host tests.

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
SERVER = 'vioarr'
FIRST, SECOND = sdtransfer_image.VIOARR_CLIENTS
RENDERER = vioarr_software_boot.RENDERER
SERVER_ENDS = vioarr_software_boot.SERVER_ENDS

# The lines of each program, in their order. Every one comes once, and there are no others.
STEPS = {
    FIRST: ('the server answered open', 'the screen is', 'hello: ok', 'small: ok', 'stride: ok', 'replace: ok',
            'full: ok', 'refused: ok', 'PASS'),
    SECOND: ('the server answered open', 'the screen is', 'window: ok', 'steady: ok', 'after: ok', 'PASS'),
}
FAILED = re.compile(rf'\] (?:{FIRST}|{SECOND}): FAIL[^\n]*')

# "<milliseconds> [<level>-<core>-<thread>] <text>"
LINE = re.compile(r'^(\d{9}) \[(trace|debug|warn|error)-\d+-(\d+)\] (.*)$', re.MULTILINE)

# The lines of the server about its sessions.
READY = re.compile(r'\[vioarr_session\] clients can come\n')
SESSION_STARTS = re.compile(r'\[vioarr_session\] client (\d+) has a session')
SESSION_ENDS = re.compile(r'\[vioarr_session\] the session of client (\d+) ends')

HANDLE_CLOSED = re.compile(r'\[vioarr_session\] the kernel closed the handle of client (\d+)')

# What gracht writes for a message whose contract is not registered yet, and how many lines that are. The
# programs give up after this many tries.
EARLY_LINES = 2
OPEN_TRIES = client_picture.read_open_tries()
EARLY = re.compile(r'get_protocol_action\(p=\d+, a=1\) protocol was not implemented|'
                   r'server_invoke_action failed to invoke server action')
# What the server writes when no driver of a GPU answers yet, and what only the log of a board has.
TRIED_AGAIN = re.compile(r'\[vioarr_screen\] eglInitialize failed on try \d+, egl error 0x[0-9a-f]+')
BOARD_RENDERER = 'V3D '
BOARD_CORES = 4
BOARD_BOOT = re.compile(r'^\d{9} \[trace-0-0\] InitializeMachine\(', re.MULTILINE)

MESA = re.compile(r'MESA(?:-EGL)?(?: \(\d+/\d+\))?: ')

# The server names each fault of the scene "refused". {client} is the number of the first program, 4096 is the
# window of the second one, and the numbers at the end are those of Vali's errno.h and oserr_t.
REFUSALS = (
    r'\[vioarr_buffer_create\] a picture at \d+ is not inside its pool',
    r'\[vioarr_request\] client {client}, object \d+: the buffer could not be made, error 22',
    r'\[vioarr_request\] client {client}, object 4096: the surface does not exist, error 2',
    r'\[vioarr_memory\] failed to attach to the memory of a token, status 12',
    r'\[vioarr_request\] client {client}, object \d+: the memory of the pool can not be used, error 126',
)

# The end of the first program. processd writes the first line and the C library the second one.
CRASH_REPORT = re.compile(rf'{FIRST}\.dll: Crashed in module [^,]+, at offset 0x[0-9a-f]+ '
                          r'\(0x[0-9a-f]+\) with reason 5')
ABORTED = re.compile(r'Received signal 5 \(Abnormal termination\)')
ABORT_CODE = -1

# The last line of a whole crash report, the line of the C library about one that was refused, and what processd
# says about the reason.
REPORT_ENDS = '__DoStackTrace end of stack trace'
REPORT_REFUSED = re.compile(r'__CrashHandler: processd refused the crash report: \d+')
REPORT_FAULT = re.compile(r'(?:__DoStackTrace|HandleProcessCrashReport) failed .*')

NO_SESSION = re.compile(r'\[vioarr_request\] client (\d+) has no session')

REPAIRED_CALL = 'MemorySpaceSyncProcessPending'
LOG_OBJECT = 'kernel/output/CMakeFiles/vali-core-output.dir/log.c.obj'


@dataclass(frozen=True)
class Line:
    time: int
    level: str
    thread: int
    text: str
    position: int


@dataclass(frozen=True)
class Process:
    id: int
    thread: int


def read_lines(log):
    return [Line(int(match[1]), match[2], int(match[3]), match[4], match.start()) for match in LINE.finditer(log)]


def find_process(log, name):
    """The process of a service and its first thread, which runs its job. None if it did not start."""
    match = re.search(rf'__StartProcess\(process={name}\.dll\).*?registering process (\d+)/(\d+)', log, re.DOTALL)
    return None if match is None else Process(int(match[1]), int(match[2]))


def find_client(log):
    """The number that the server has for the first program. Only that one makes requests that are refused.
    Returns a pattern that fits every number if there is no such line."""
    match = re.search(r'\[vioarr_request\] client (\d+), ', log)
    return match.group(1) if match else r'\d+'


def program_lines(lines, name):
    return [line for line in lines if line.text.startswith(name + ': ')]


def find_step(lines, name, step):
    """The line of a program that starts with this text, or None."""
    return next((line for line in lines if line.text.startswith(f'{name}: {step}')), None)


def find_abort(lines, process):
    """The line of the C library about the abort of a process, or None."""
    return next((line for line in lines if process and line.thread == process.thread
                 and ABORTED.search(line.text)), None)


def step_pattern(name, step):
    return re.compile(rf'\] {name}: {re.escape(step)}[^\n]*\n')


def find_crashes(log):
    """The lines of a crash, without the ones that belong to the abort of the first program."""
    if not any(marker in log for marker in FATAL_MARKERS):
        return []
    lines = read_lines(log)
    passed = find_step(lines, FIRST, 'PASS')
    process = find_process(log, FIRST)
    left = [CRASH_REPORT, ABORTED]
    crashes = []
    position = 0
    for text in log.splitlines(keepends=True):
        if any(marker in text for marker in FATAL_MARKERS):
            line = next((line for line in lines if line.position == position), None)
            pattern = next((pattern for pattern in left if pattern.search(text)), None)
            if (line and pattern and passed and process and passed.position < position
                    and (pattern is CRASH_REPORT or line.thread == process.thread)):
                left.remove(pattern)
            else:
                crashes.append(text.strip())
        position += len(text)
    return crashes


class Progress:
    """When the programs and the server wrote their last line, on the clock of the host. During the boot
    every line counts, as they are not there yet."""

    def __init__(self, stuck_after, end):
        self.stuck_after = stuck_after
        self.end = end
        self.own = self.every = None
        self.own_changed = self.every_changed = None

    def look(self, log, now):
        """Returns None, 'stuck' or 'slow'."""
        every = log.count('\n')
        own = log.count(f'] {FIRST}') + log.count('] [vioarr')
        if own != self.own or (own == 0 and every != self.every):
            self.own_changed = now
        if every != self.every:
            self.every_changed = now
        self.own, self.every = own, every
        if now - self.own_changed >= self.stuck_after:
            return 'stuck'
        return 'slow' if now >= self.end else None

    def system_is_silent(self):
        return self.every_changed == self.own_changed


class Guest(fb_display_boot.Guest):
    """The running guest with the two limits. ending is None, 'slow' or 'stuck' once a limit was reached."""

    def __init__(self, process, qmp, out, timeout, stuck_after):
        super().__init__(process, qmp, out, timeout)
        self.progress = Progress(stuck_after, self.end)
        self.ending = None

    def goes_on(self, pause=fb_display_boot.PAUSE):
        log = self.log()
        if self.process.poll() is not None or find_crashes(log):
            return False
        self.ending = self.progress.look(log, time.monotonic())
        if self.ending is not None:
            return False
        time.sleep(pause)
        return True


def describe_ending(log, ending, silent):
    """Says which limit ended the run, and what each program did last."""
    lines = read_lines(log)
    last = []
    for name, start in ((FIRST, FIRST + ': '), (SECOND, SECOND + ': '), ('the server', '[vioarr')):
        line = next((line for line in reversed(lines) if line.text.startswith(start)), None)
        last.append(f'{name} at {line.time} ms: {line.text}' if line else f'{name}: no line')
    if ending == 'slow':
        text = 'the run is slow: the time was over while lines still came, --timeout can be longer'
    elif silent:
        text = 'the run is stuck, and the whole system writes nothing any more'
    else:
        text = 'the run is stuck, but the rest of the system still writes lines'
    return text + '. Last lines: ' + '; '.join(last)


def find_picture_fault(picture, log, scene):
    """What is wrong with a picture of a scene, or None."""
    size = RENDERER.search(log)
    size = int(size.group(1)), int(size.group(2))
    if (picture.width, picture.height) != size:
        return f'the picture has {picture.width}x{picture.height} pixels and the screen {size[0]}x{size[1]}'
    pictures = client_picture.Pictures(*size)
    pixel = pictures.find_difference(picture.pixels, scene)
    if pixel is None:
        return None
    if not picture.pixels.strip(b'\0'):
        return 'the screen is black'
    if pictures.find_difference(picture.pixels, scene, steady=False) is None:
        return 'the window of the second program is missing'
    if scene != client_picture.AFTER and pictures.find_difference(picture.pixels, None) is None:
        return 'the window of the first program is missing'
    for other in client_picture.SCENES:
        if pictures.find_difference(picture.pixels, other) is None:
            return f'the screen shows the scene "{other}"'
    return pixel


def take_scene(guest, name, scene, following):
    """Takes pictures of a scene until one is right or the program goes on with the line following. The
    machine stays stopped while a picture is checked."""
    problem = 'no picture was taken before the program went on'
    while True:
        picture, log = guest.picture(scene)
        late = step_pattern(name, following).search(log) or FAILED.search(log)
        if not late:
            problem = find_picture_fault(picture, log, scene)
        guest.resume()
        if problem is None:
            return []
        if late or not guest.goes_on(fb_display_boot.SHORT_PAUSE):
            return [f'{scene}: {problem}']


def take_black(guest):
    """Takes pictures until one is black."""
    while True:
        picture, _ = guest.picture('black')
        guest.resume()
        if not picture.pixels.strip(b'\0'):
            return []
        if not guest.goes_on(fb_display_boot.SHORT_PAUSE):
            return ['the screen did not turn black after both programs']


def read_exit(log, process):
    """The line of processd about the end of a process, as its position and the exit code, or None."""
    if process is None:
        return None
    match = re.search(rf'PmTerminateProcess process {process.id} exitted with code: (-?\d+)\n', log)
    return None if match is None else (match.start(), int(match.group(1)))


def is_over(log):
    """Whether the server has ended both sessions and processd has seen both programs end."""
    return (len(SESSION_ENDS.findall(log)) >= 2
            and all(read_exit(log, find_process(log, name)) is not None for name in (FIRST, SECOND)))


def exercise(guest):
    """Takes the pictures at their moments. Returns the problems of each one. A picture whose moment never
    came is not in the answer, and the log then says why."""
    pictures = {}
    if not fb_display_boot.wait_for(guest, re.compile('syslogd: '), fb_display_boot.SHORT_PAUSE, FAILED):
        return pictures
    pictures['before'] = fb_display_boot.take_before(guest, RENDERER, FAILED)
    moments = [(FIRST, scene) for scene in client_picture.SCENES] + [(SECOND, client_picture.AFTER)]
    for name, scene in moments:
        step = scene + ': ok'
        if not fb_display_boot.wait_for(guest, step_pattern(name, step), fb_display_boot.SHORT_PAUSE, FAILED):
            return pictures
        pictures[scene] = take_scene(guest, name, scene, STEPS[name][STEPS[name].index(step) + 1])
    if not fb_display_boot.wait_for(guest, step_pattern(SECOND, 'PASS'), failed=FAILED):
        return pictures
    pictures['black'] = take_black(guest)
    while not is_over(guest.log()) and guest.goes_on():
        pass
    return pictures


def check_steps(lines):
    """Each program must have written its lines in their order, once, and no others."""
    problems = []
    for name, steps in STEPS.items():
        texts = [line.text[len(name) + 2:] for line in program_lines(lines, name)]
        failed = next((text for text in texts if text.startswith('FAIL')), None)
        if failed:
            problems.append(f'{name} failed: {failed}')
            continue
        for step, text in zip(steps, texts):
            if not text.startswith(step):
                problems.append(f'{name} wrote "{text}" where "{step}" was expected')
                break
        else:
            if len(texts) < len(steps):
                problems.append(f'{name} did not finish, it has no line "{steps[len(texts)]}"')
            elif len(texts) > len(steps):
                problems.append(f'{name} wrote "{texts[len(steps)]}" after its last line')
    return problems


def count_sessions(log, position):
    """How many sessions the server had at a place in the log."""
    return (sum(match.start() < position for match in SESSION_STARTS.finditer(log))
            - sum(match.start() < position for match in SESSION_ENDS.finditer(log)))


def check_order(log, lines):
    """What must happen between the last line of the first program and the next one of the second."""
    passed = find_step(lines, FIRST, 'PASS')
    steady, after = find_step(lines, SECOND, 'steady: ok'), find_step(lines, SECOND, 'after: ok')
    if steady is None:
        return []
    if passed is None or steady.position < passed.position:
        return ['the second program took the first one as gone while that one still worked']

    process = find_process(log, FIRST)
    aborted = find_abort(lines, process)
    exited = read_exit(log, process)
    client = find_client(log)
    closed = re.search(rf'\[vioarr_session\] the kernel closed the handle of client {client}\n', log)
    session = re.search(rf'\[vioarr_session\] the session of client {client} ends', log)
    problems = []
    if aborted is None:
        problems.append('the first program did not abort')
    if exited is None:
        problems.append('processd did not log the end of the first program')
    elif exited[1] != ABORT_CODE:
        problems.append(f'the first program ended with the exit code {exited[1]}, expected {ABORT_CODE}')
    if closed is None:
        problems.append('the kernel did not report the handle of the first program')
    if session is None:
        problems.append('the server did not end the session of the first program')

    # Each event with its place in the log. One that is missing has been named above.
    events = [('the last line of the first program', passed.position),
              ('its abort', aborted.position if aborted else None),
              ('the end of its process', exited[0] if exited else None),
              ('the report of its closed handle', closed.start() if closed else None),
              ('the end of its session', session.start() if session else None),
              ('the line of the second program that it is gone', steady.position)]
    events = [event for event in events if event[1] is not None]
    for (earlier, first), (later, second) in zip(events, events[1:]):
        if second < first:
            problems.append(f'{later} came before {earlier}')
    if after is not None and session is not None and count_sessions(log, after.position) != 1:
        problems.append(f'the server had {count_sessions(log, after.position)} sessions after the first program, '
                        'expected 1')
    return problems


def check_last_end(log, lines):
    """The end of the second program, which closes its session itself."""
    if find_step(lines, SECOND, 'PASS') is None:
        return []
    problems = []
    exited = read_exit(log, find_process(log, SECOND))
    if exited is None:
        problems.append('processd did not log the end of the second program')
    elif exited[1] != 0:
        problems.append(f'the second program ended with the exit code {exited[1]}, expected 0')
    starts, ends = SESSION_STARTS.findall(log), SESSION_ENDS.findall(log)
    if len(starts) != 2 or sorted(starts) != sorted(ends):
        problems.append(f'the server started the sessions of the clients {", ".join(starts) or "none"} and ended '
                        f'those of {", ".join(ends) or "none"}')
    elif HANDLE_CLOSED.findall(log) != ends:
        problems.append(f'the server ended the sessions of the clients {", ".join(ends)}, and the kernel closed the '
                        f'handles of {", ".join(HANDLE_CLOSED.findall(log)) or "none"}')
    return problems


def check_opens(log, lines):
    """The server must say once that clients can come, before the first open is answered. An open before that
    has two lines of gracht, so there can not be more of these than the programs had tries without an answer."""
    ready = [match.start() for match in READY.finditer(log)]
    started = SESSION_STARTS.search(log)
    answers = [find_step(lines, name, 'the server answered open') for name in STEPS]
    problems = []
    if started and len(ready) != 1:
        problems.append(f'the server said {len(ready)} times that clients can come, expected once')
    elif started and min([started.start()] + [line.position for line in answers if line]) < ready[0]:
        problems.append('an open was answered before the server said that clients can come')

    tries = read_tries(log)
    most = EARLY_LINES * sum(OPEN_TRIES if count is None else count - 1 for count in tries.values())
    early = len(EARLY.findall(log))
    if early > most:
        problems.append(f'gracht wrote {early} lines about an early open, and the programs had tries for {most}')
    return problems


def find_refusals(log, lines):
    """The places of the lines of the server about the scene "refused", and the ones that are missing."""
    first, last = find_step(lines, FIRST, 'full: ok'), find_step(lines, FIRST, 'refused: ok')
    found, problems = set(), []
    for pattern in REFUSALS:
        pattern = pattern.replace('{client}', find_client(log))
        match = next((line for line in lines if first and first.position < line.position
                      and (last is None or line.position < last.position)
                      and re.fullmatch(pattern, line.text)), None)
        if match is not None:
            found.add(match.position)
        elif last is not None:
            problems.append('the server did not log a refused request: ' + pattern)
    return found, problems


def find_late_requests(log, lines):
    """The places of the lines about requests that a program had sent before it ended. The session and the
    process of the client must both have ended before the line."""
    first_client = find_client(log)
    clients = set(SESSION_STARTS.findall(log))
    if first_client not in clients:
        return set()  # nothing says which program has which number
    found = set()
    for line in lines:
        match = NO_SESSION.fullmatch(line.text)
        if match is None or match.group(1) not in clients:
            continue
        client = match.group(1)
        ended = next((end for end in SESSION_ENDS.finditer(log) if end.group(1) == client), None)
        exited = read_exit(log, find_process(log, FIRST if client == first_client else SECOND))
        if ended and exited and max(ended.start(), exited[0]) < line.position:
            found.add(line.position)
    return found


def check_report(log, lines):
    """processd must have written the whole crash report of the first program."""
    passed, aborted = find_step(lines, FIRST, 'PASS'), find_abort(lines, find_process(log, FIRST))
    if passed is None or aborted is None:
        return []
    report = [line.text for line in lines if passed.position < line.position < aborted.position]
    if REPORT_ENDS in report:
        return []
    reasons = [text for text in report if REPORT_FAULT.fullmatch(text)] + [
        text for text in report if REPORT_REFUSED.fullmatch(text)]
    return ['processd did not write the whole crash report of the first program: '
            + ('; '.join(reasons) or 'it gave no reason')]


def find_warnings(log, lines, board=False):
    """Every warning and error of the server, the display, the driver of the V3D and the programs that has no
    reason. board is for the log of a board, where the server can start before the driver of the V3D."""
    processes = [find_process(log, name) for name in (SERVER, FIRST, SECOND)]
    threads = {process.thread for process in processes if process}
    ready = READY.search(log)
    screen = RENDERER.search(log)
    first_program = processes[1]
    refused, problems = find_refusals(log, lines)
    late = find_late_requests(log, lines)
    for line in lines:
        of_display = re.match(r'(?:fb-|bcm-)?display\b', line.text) is not None
        of_gpu = re.match(r'graphics-v3d|V3D \d', line.text) is not None
        if line.level not in ('warn', 'error') or not (
                line.thread in threads or line.text.startswith('[vioarr') or of_display or of_gpu):
            continue
        is_search = (screen is None or line.position < screen.start()) and (
            MESA.match(line.text) or (board and TRIED_AGAIN.fullmatch(line.text)))
        is_early = EARLY.search(line.text) and (ready is None or line.position < ready.start())
        # find_crashes judges the abort, check_report its report, and check_steps the last line of a program
        is_judged = ABORTED.search(line.text) or FAILED.search('] ' + line.text) or (
            first_program and line.thread == first_program.thread and REPORT_REFUSED.fullmatch(line.text))
        if is_search or is_early or line.position in refused | late or is_judged:
            continue
        source = 'the display' if of_display else 'the driver of the V3D' if of_gpu else 'a program or the server'
        problems.append(f'{source} reported a problem: {line.text}')
    return problems


def check_board_screen(log):
    """The server of a board must have a screen, and the V3D must draw it."""
    screen = RENDERER.search(log)
    if screen is None:
        return ['the server got no screen']
    if not screen.group(4).startswith(BOARD_RENDERER):
        return ['the server was not drawn by the V3D: ' + screen.group(4)]
    return []


def find_log_problems(log, smp, ending=None, board=False):
    """What the log says went wrong, the cause before what follows from it."""
    lines = read_lines(log)
    problems = ['the guest crashed: ' + line for line in find_crashes(log)]
    problems += [ending] if ending else []
    if not board and console_picture.SERVING.search(log) is None:
        problems.append('the display module did not start')
    problems += [f'{name} did not start' for name in (SERVER, FIRST, SECOND) if find_process(log, name) is None]
    server_ends = SERVER_ENDS.search(log)
    if server_ends:
        problems.append('the server ended: ' + server_ends.group(0))
    problems += check_board_screen(log) if board else vioarr_software_boot.check_screen(log)
    problems += check_steps(lines) + check_opens(log, lines) + find_warnings(log, lines, board)
    problems += check_report(log, lines) + check_order(log, lines) + check_last_end(log, lines)
    cores = 1 + len(set(thread_end_boot.CORE_ONLINE.findall(log)))
    if cores != smp:
        problems.append(f'{cores} of {smp} cores came online')
    return problems


def find_problems(log, pictures, smp, ending=None):
    """What went wrong in a run on QEMU. ending is the text of describe_ending."""
    problems = find_log_problems(log, smp, ending)
    for name in ('before',) + client_picture.SCENES + (client_picture.AFTER, 'black'):
        problems += pictures.get(name, [f'there is no picture "{name}"'])
    return problems + find_lost_lines(log, problems)


def find_lost_lines(log, problems):
    if problems and thread_end_boot.DROPPED.search(log):
        return ['the log lost messages, so a missing line may be one of them']
    return []


def check_board_log(content):
    """Checks the bytes of a serial log from a board. Returns the result."""
    log = content.decode(errors='replace').replace('\r', '')
    boots = [match.start() for match in BOARD_BOOT.finditer(log)]
    log = log[boots[-1]:] if boots else log
    lines = read_lines(log)
    problems = [] if boots else ['the log does not begin at the start of the system']
    problems += find_log_problems(log, BOARD_CORES, board=True)
    problems += find_lost_lines(log, problems)
    return {'boots': len(boots), 'numbers': read_numbers(log), 'times_ms': read_times(log),
            'last_line': f'{lines[-1].time} ms: {lines[-1].text}' if lines else None,
            'problems': problems, 'pass': not problems}


def read_tries(log):
    """On which try the server answered each program, or None."""
    tries = {}
    for name in STEPS:
        match = re.search(rf'\] {name}: the server answered open on try (\d+)', log)
        tries[name] = int(match.group(1)) if match else None
    return tries


def read_numbers(log):
    """The numbers of the run, for the report alone."""
    renderer = RENDERER.search(log)
    full = find_step(read_lines(log), FIRST, 'full: ok')
    return {'screen': [int(renderer.group(1)), int(renderer.group(2))] if renderer else None,
            'renderer': renderer.group(4) if renderer else None,
            'open_tries': read_tries(log),
            'early_open_lines': len(EARLY.findall(log)),
            'late_requests': len(find_late_requests(log, read_lines(log))),
            'full': full.text if full else None}


def read_times(log):
    """Times of the guest, for the report alone."""
    lines = read_lines(log)
    times = {}
    for name, steps in STEPS.items():
        for step in steps:
            line = find_step(lines, name, step)
            times[f'{name} {step}'] = line.time if line else None
    for name, pattern in (('screen_made', RENDERER), ('clients_can_come', READY), ('first_session', SESSION_STARTS),
                          ('first_session_ends', SESSION_ENDS)):
        match = pattern.search(log)
        times[name] = None if match is None else fb_display_boot.time_of(log, match)
    return times


def find_kernel_faults(symbols, sections, kernel_map, linked, staged):
    """Whether the kernel of a build has the repaired log printer. symbols and sections are what llvm-readobj
    says about the object of log.c, linked is the kernel that the linker wrote, and staged the one that goes
    into an image. Returns what speaks against it."""
    faults = []
    if not re.search(rf'Name: {REPAIRED_CALL}\n[^}}]*Section: IMAGE_SYM_UNDEFINED', symbols):
        faults.append(f'log.c of the kernel does not call {REPAIRED_CALL}, so it has no repaired log printer')
    size = re.search(r'Name: \.text\b[^}]*?RawDataSize: (\d+)', sections)
    part = re.search(r'^\s*[0-9a-f]+ ([0-9a-f]+)\s+\d+\s+(?:\S*/)?log\.c\.obj:\(\.text\)$', kernel_map, re.MULTILINE)
    if size is None or part is None or int(size.group(1)) != int(part.group(1), 16):
        faults.append('the kernel was not linked from this object of log.c')
    if linked != staged:
        faults.append('the kernel for the image is not the one that was linked last, run make install_prepare')
    return faults


def check_kernel(build, work):
    """Stops when the kernel of a build does not have the repaired log printer."""
    log_object = build / LOG_OBJECT
    if not log_object.is_file():
        raise SystemExit(f'{build} has no {LOG_OBJECT}, so nothing says which log printer its kernel has')
    staged = work / 'kernel-staged.mos'
    subprocess.run([str(build / 'tools/host/bin/lzss'), 'd', str(build / 'deploy/hdd/boot/kernel.mos'), str(staged)],
                   check=True, capture_output=True, timeout=300)
    faults = find_kernel_faults(sdtransfer_image.readobj(build, '--symbols', log_object),
                                sdtransfer_image.readobj(build, '--sections', log_object),
                                (build / 'bin/kernel.map').read_text(), (build / 'bin/kernel.mos').read_bytes(),
                                staged.read_bytes())
    if faults:
        raise SystemExit(f'{build} is refused: ' + '; '.join(faults))


def check_image(image, kernel):
    """Stops when an image of an earlier run has other services or another kernel than this one."""
    file = image.with_suffix('.json')
    if not file.is_file():
        raise SystemExit(f'{image} has no {file.name}, so nothing says which kernel it has')
    facts = json.loads(file.read_text())
    if facts.get('program') != SERVER or not facts.get('vioarr_clients'):
        raise SystemExit(f'{image} does not hold the server with the window client test')
    if facts.get('kernel_sha256') != sdtransfer_image.sha256(kernel):
        raise SystemExit(f'{image} has another kernel than the build, so nothing says which log printer it has')


def find_programs(args, out):
    """The server with its DLL directories, and the directory with the two clients. They are built into the
    output directory if the arguments name a Mesa build."""
    if args.mesa_build is not None:
        server = vioarr_build.build(args.mesa_build, out / 'server', entry=vioarr_build.SERVER)
        vioarr_client_build.build(args.mesa_build, out / 'clients')
        return Path(server['program']), [Path(path) for path in server['runtime_dirs']], out / 'clients'
    if args.clients is None:
        raise SystemExit('--program needs --clients, the output directory of testing/vioarr_client_build.py')
    vioarr_software_boot.check_entry(sys.exit, args)
    program, runtime_dirs = glesreadback_boot.find_program(args, out)
    return program, runtime_dirs, args.clients.resolve()


def find_image(args, build, out):
    """The image to boot. It is built as system.img in the output directory unless the arguments name one."""
    with tempfile.TemporaryDirectory(prefix='vali-vioarr-kernel-', dir=out) as directory:
        check_kernel(build, Path(directory))
    if args.system_image is not None:
        image = args.system_image.resolve()
        check_image(image, build / 'deploy/hdd/boot/kernel.mos')
        return image
    program, runtime_dirs, clients = find_programs(args, out)
    image = out / 'system.img'
    sdtransfer_image.build_image(build, image, '', sdhci_card.find_mkcdk(args.mkcdk), keep_work=out,
                                 program_name=SERVER, prebuilt=program, runtime_dirs=runtime_dirs,
                                 vioarr_clients=clients, compression='none', keep_data_partition=True)
    return image


def qemu_command(executable, arch, out, image, firmware, smp, cpu):
    """The machine of the other boot tests with a display. cpu is QEMU's name of a CPU model, or None for the
    one of the other tests."""
    command = fb_display_boot.qemu_command(executable, arch, 'q35', out, image, firmware, smp)
    if cpu is None:
        return command
    if '-cpu' in command:
        command[command.index('-cpu') + 1] = cpu
        return command
    return command + ['-cpu', cpu]


def run(args, build, out):
    """Builds the image, boots it and takes the pictures. Returns the result."""
    image = find_image(args, build, out)
    facts = json.loads(image.with_suffix('.json').read_text())
    arch = facts['arch']
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = qemu_command(executable, arch, out, image, args.firmware, args.smp, args.cpu)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshot must be writable even when the host's default
        # /var/tmp is not.
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
                                   bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
        try:
            guest = Guest(process, usb_disk_boot.Qmp(process), out, args.timeout, args.stuck_after)
            pictures = exercise(guest)
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    text = thread_end_boot.read_log(out)
    ending = describe_ending(text, guest.ending, guest.progress.system_is_silent()) if guest.ending else None
    problems = find_problems(text, pictures, args.smp, ending)
    if exit_code is not None:
        problems.insert(0, f'QEMU ended by itself with {exit_code}')
    return {'arch': arch, 'smp': args.smp, 'cpu': args.cpu, 'build': str(build), 'image': facts,
            'pictures': pictures, 'ending': guest.ending, 'numbers': read_numbers(text), 'times_ms': read_times(text),
            'program_lines': [line.text for line in read_lines(text) if line.text.startswith((FIRST, '[vioarr'))],
            'problems': problems, 'pass': not problems}


def read_board_log_option():
    """The file of --check-log, or None for a boot. A boot needs options that a saved log does not have."""
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument('--check-log', type=Path)
    args, others = parser.parse_known_args()
    if args.check_log is not None and others:
        parser.error('--check-log takes no other option')
    return args.check_log


def add_options(parser):
    parser.add_argument('--check-log', type=Path,
                        help='Check the saved serial log of a Raspberry Pi 4 or 5 and boot nothing. Alone on the '
                             'command line')
    parser.add_argument('--clients', type=Path,
                        help='With --program: output directory of testing/vioarr_client_build.py')
    parser.add_argument('--cpu', help='CPU model of QEMU, for example max (default: the one of the other boot '
                                      'tests, cortex-a57 on AArch64 and the default of QEMU on AMD64)')
    parser.add_argument('--stuck-after', type=int, default=300,
                        help='Seconds without a line of the programs or the server until the run ends as stuck '
                             '(default: 300)')
    parser.set_defaults(timeout=1800, entry=vioarr_build.SERVER)


def main():
    board_log = read_board_log_option()
    if board_log is not None:
        result = check_board_log(board_log.read_bytes())
        print(json.dumps(result, indent=2))
        raise SystemExit(0 if result['pass'] else 1)

    args = glesreadback_software_boot.parse_arguments(__doc__, vioarr_build, add_options)
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    try:
        result = run(args, args.build.resolve(), out)
    finally:
        if not args.keep_images:
            (out / 'system.img').unlink(missing_ok=True)
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({key: result[key] for key in ('smp', 'cpu', 'pictures', 'ending', 'numbers', 'times_ms',
                                                   'problems', 'pass')}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('vioarr client boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
