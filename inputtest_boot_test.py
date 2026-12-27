"""Check the log parsing and the steps of inputtest_boot.py without QEMU.

This script gives the functions of the runner logs built by hand. The log of a
good run must pass, and a log with one thing wrong must fail the check that is
about it. It also runs the steps against a stand-in for the guest, which answers
each input with the lines of the program. Run from anywhere.
"""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import inputtest_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

TOLD = ('inputtest: now press a, shift+a, Home and Delete. Then move the mouse up, press its left button and turn the '
        'wheel')
KEY = 'inputtest: device 21: key %s (0x%02x) %s, modifiers 0x%04x, held %s'
A_DOWN = KEY % ('VK_A', 0x11, 'pressed', 0, 'none')
A_UP = KEY % ('VK_A', 0x11, 'released', 0x1000, 'none')
SHIFT_DOWN = KEY % ('VK_LSHIFT', 0x50, 'pressed', 1, 'shift')
SHIFT_A = KEY % ('VK_A', 0x11, 'pressed', 0, 'shift')
SHIFT_UP = KEY % ('VK_LSHIFT', 0x50, 'released', 0x1001, 'none')
HOME = KEY % ('VK_HOME', 0x42, 'pressed', 0, 'none')
DELETE = KEY % ('VK_DELETE', 0x4C, 'pressed', 0, 'none')
MOVE = 'inputtest: device 22: pointer flags 0x0000, x 0, y -5, z 0'
BUTTON_DOWN = 'inputtest: device 22: button left pressed, modifiers 0x0000'
BUTTON_UP = 'inputtest: device 22: button left released, modifiers 0x1000'
WHEEL_UP = 'inputtest: device 22: pointer flags 0x0000, x 0, y 0, z 1'
WHEEL_DOWN = 'inputtest: device 22: pointer flags 0x0000, x 0, y 0, z -1'
FOUND = ['inputtest: device 21: is a keyboard', 'inputtest: device 22: is a mouse']
FIRST_MOVE = 'inputtest: summary: first vertical move: -5, so negative counts as up if the mouse was moved up first'
PANIC = runner.FATAL_MARKERS[0]
GOOD = [*FOUND, TOLD, A_DOWN, A_UP, SHIFT_DOWN, SHIFT_A, SHIFT_UP, MOVE, BUTTON_DOWN, BUTTON_UP, WHEEL_UP,
        WHEEL_DOWN, FIRST_MOVE, runner.PASS_TEXT]


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def failed_checks(lines):
    """The names of the checks that a log with these lines fails."""
    checks, _ = runner.check('\n'.join('[trace-1-82] ' + line for line in lines) + '\n')
    return sorted(name for name, passed in checks.items() if not passed)


def without(line):
    return [entry for entry in GOOD if entry != line]


def test_checks():
    expect(failed_checks(GOOD) == [], f'a good log passes: {failed_checks(GOOD)}')
    for line, name in ((FOUND[0], 'keyboard_found'), (FOUND[1], 'mouse_found'), (TOLD, 'person_was_told'),
                       (A_DOWN, 'key_a'), (SHIFT_A, 'key_a_with_shift'), (SHIFT_UP, 'shift_released'),
                       (MOVE, 'pointer_moved_up'), (BUTTON_DOWN, 'left_button'),
                       (BUTTON_UP, 'left_button_released'), (WHEEL_UP, 'wheel_up'),
                       (WHEEL_DOWN, 'wheel_down'), (FIRST_MOVE, 'up_is_negative')):
        expect(failed_checks(without(line)) == [name], f'a missing line fails {name}')
    down = [line.replace('y -5', 'y 5').replace('move: -5', 'move: 5') for line in GOOD]
    expect(failed_checks(down) == ['pointer_moved_up', 'up_is_negative'], 'a move with the wrong sign fails')
    for verdict in ('inputtest: PASS (mouse only, no keyboard was found)', 'inputtest: FAIL: no key event'):
        expect(failed_checks(GOOD[:-1] + [verdict]) == ['passed'], f'another last line fails: {verdict}')
    expect(failed_checks(GOOD[:-1]) == ['passed', 'verdict_is_last_line'], 'a missing last line fails')
    expect(failed_checks(GOOD + [A_DOWN]) == ['verdict_is_last_line'], 'a line after the last one fails')
    expect(failed_checks(GOOD + [PANIC]) == ['no_fatal_line'], 'a crash fails')


def test_known_gaps():
    def gaps(lines):
        return runner.check('\n'.join(lines))[1]['known_gaps']

    expect(gaps(GOOD) == ['Home', 'Delete'], 'the known gaps are reported')
    expect(gaps(GOOD + [HOME]) == ['Delete'], 'an event that came is no gap')
    expect(gaps(GOOD + [HOME, DELETE]) == [], 'no gap is left when every event came')


class FakeGuest:
    """Answers the input with the lines of the program. silent names an input without one."""

    ANSWERS = {'a': [A_DOWN, A_UP], 'shift+a': [SHIFT_DOWN, SHIFT_A, SHIFT_UP], 'home': [], 'delete': [],
               'y': [MOVE], 'left down': [BUTTON_DOWN], 'left up': [BUTTON_UP], 'wheel-up down': [WHEEL_UP],
               'wheel-up up': [], 'wheel-down down': [WHEEL_DOWN], 'wheel-down up': []}

    def __init__(self, silent=None):
        self.lines = [*FOUND, TOLD]
        self.inputs = []
        self.silent = silent

    def wait_for(self, pattern):
        return any(pattern.search(line) for line in self.lines)

    def qmp(self, execute, arguments):
        if execute == 'send-key':
            name = '+'.join(key['data'] for key in arguments['keys'])
        else:
            data = arguments['events'][0]['data']
            name = data['axis'] if 'axis' in data else f'{data["button"]} {"down" if data["down"] else "up"}'
        self.inputs.append(name)
        if name != self.silent:
            self.lines += self.ANSWERS[name]


def test_steps():
    guest = FakeGuest()
    runner.exercise(guest, guest.qmp)
    expect(guest.inputs == list(FakeGuest.ANSWERS), f'every input is sent once and in order: {guest.inputs}')
    for silent, last in (('a', 'a'), ('shift+a', 'shift+a'), ('y', 'y'), ('left up', 'left up'),
                         ('wheel-up down', 'wheel-up up')):
        guest = FakeGuest(silent)
        runner.exercise(guest, guest.qmp)
        expect(guest.inputs[-1] == last, f'the steps end after an input without a line: {silent}')
    guest = FakeGuest()
    guest.lines = []
    runner.exercise(guest, guest.qmp)
    expect(guest.inputs == [], 'nothing is sent before the program asks for it')


def main():
    for test in (test_checks, test_known_gaps, test_steps):
        test()
    for failure in FAILURES:
        print('FAIL:', failure)
    if FAILURES:
        raise SystemExit(1)
    print('inputtest_boot: ok')


if __name__ == '__main__':
    main()
