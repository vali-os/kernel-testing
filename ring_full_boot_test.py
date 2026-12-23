"""Check the log parsing of ring_full_boot.py without QEMU.

ring_full_boot.py decides from the serial log how each case went. This script gives
its functions logs built by hand: the log of a good boot must pass, and a log with
one thing wrong must fail the case that it is about. Run from anywhere.
"""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ring_full_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

FLOOD, SUBSCRIBER, END, WAITERS = runner.GROUPS
SEEN = {'qemu_exited_by_itself': False, 'timed_out': False, 'busy_after': False, 'seconds': 40.0}

START = '000002149 [trace-1-82] ringfull: arguments "5 flood"'
RUN_1 = '000007163 [trace-1-148] ringfull: running case 1'
DETAIL = '000007900 [trace-1-150] ringfull: case 1: 600 requests sent, a ring holds 408 answers'
RUN_2 = '000009163 [trace-1-150] ringfull: running case 2'
PASS_1 = '000009898 [trace-1-148] ringfull: PASS case 1'
PASS_2 = '000009899 [trace-1-148] ringfull: PASS case 2'
LAST = '000009900 [trace-1-148] ringfull: PASS all'
GOOD = [START, RUN_1, DETAIL, RUN_2, PASS_1, PASS_2, LAST]
FAIL_1 = '000009898 [error-1-148] ringfull: FAIL case 1 a call to the service got no answer'
LAST_FAIL = '000009900 [error-1-148] ringfull: FAIL 1 cases'
STOP = '000009000 [error-1-148] ringfull: FAIL the service is not there'
PANIC = '000009000 [error-1-984] DebugPanic(Scope 0)'


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def judge(lines, group=FLOOD, **seen):
    """The result words of the cases of a group, in order."""
    results = runner.judge('\n'.join(lines) + '\n', group, {**SEEN, **seen})
    expect(tuple(results) == group.cases, f'every case of {group.name} has a result')
    return [result for result, _ in results.values()]


def test_groups():
    expect(runner.CASES == (1, 2, 3, 4, 5, 6), 'the groups hold every case once')


def test_good_log():
    expect(judge(GOOD) == ['pass', 'pass'], 'a good log passes')
    expect(judge(['ringfull: running case 5', 'ringfull: PASS case 5', LAST], END) == ['pass'],
           'a group of one case passes')


def test_failures():
    lines = [START, RUN_1, RUN_2, FAIL_1, PASS_2, LAST_FAIL]
    expect(judge(lines) == ['fail', 'pass'], 'a FAIL line fails its case only')
    results = runner.judge('\n'.join(lines), FLOOD, SEEN)
    expect(results[1][1] == 'a call to the service got no answer', 'the reason comes from the FAIL line')
    expect(judge([line for line in GOOD if line != PASS_1]) == ['missing', 'pass'], 'a missing PASS line fails')
    expect(judge(GOOD + [FAIL_1]) == ['fail', 'pass'], 'a FAIL line counts more than a PASS line')
    expect(judge([START, STOP]) == ['missing', 'missing'], 'a test that could not start fails every case')
    expect(judge([START]) == ['missing', 'missing'], 'a log without results fails every case')


def test_crash():
    expect(judge([START, RUN_1, PANIC]) == ['crash', 'missing'], 'a panic belongs to the case that ran')
    expect(judge([START, RUN_1, RUN_2, PANIC]) == ['missing', 'crash'], 'a panic in the second case')
    expect(judge(GOOD + [PANIC]) == ['pass', 'crash'], 'a panic after the last line belongs to the last case')
    expect(judge([START, RUN_1, PANIC, RUN_2]) == ['crash', 'missing'], 'only the lines before the panic count')
    expect(judge([START, PANIC]) == ['crash', 'missing'], 'a panic before the first case belongs to the first')
    results = runner.judge('\n'.join([START, RUN_1, PANIC, RUN_2]), FLOOD, SEEN)
    expect(results[1][1] == PANIC, 'the reason is the line of the panic')


def test_other_ends():
    expect(judge([START, RUN_1], timed_out=True) == ['hang', 'missing'], 'a hang belongs to the case that ran')
    expect(judge([START, RUN_1, RUN_2], timed_out=True) == ['missing', 'hang'], 'a hang in the second case')
    expect(judge([START, RUN_1, PANIC], timed_out=True) == ['crash', 'missing'], 'a crash counts more than a hang')
    expect(judge([START, RUN_1], timed_out=True, qemu_exited_by_itself=True) == ['ended', 'missing'],
           'a guest that ended is no hang')
    expect(judge(GOOD, busy_after=True) == ['pass', 'busy'], 'a core at full load after the test fails the last case')
    expect(judge([START, RUN_1, RUN_2, PASS_1, 'ringfull: FAIL case 2 x', LAST_FAIL], busy_after=True) ==
           ['pass', 'fail'], 'a failed case keeps its reason')


def test_finished():
    expect(not runner.is_finished('\n'.join([START, RUN_1, DETAIL, PASS_1])), 'a running test is not finished')
    expect(not runner.is_finished(FAIL_1), 'one failed case does not end the boot')
    for line in (LAST, LAST_FAIL, STOP, PANIC):
        expect(runner.is_finished(line), f'the boot is finished after: {line}')


def test_evidence():
    before = '000001000 [warn-0-1] a warning of the boot'
    problems = ['000008000 [warn-1-5] queue 5 wake failed: 4', '000008001 [error-1-5] queue 61 wake failed: 4']
    receiver = '000008002 [warn-1-5] the receiver 77 does not read'
    dropped = '[log] 10 messages were dropped before they were printed'
    found = runner.evidence('\n'.join([START, before, RUN_1, DETAIL] + problems + [receiver, dropped]))
    expect(found['problems'] == {'queue N wake failed: N': 2, 'the receiver N does not read': 1},
           'warnings since the first case are counted without their numbers')
    expect(found['receiver_lines'] == [receiver], 'the line about a receiver is kept')
    expect(found['details'] == ['case 1: 600 requests sent, a ring holds 408 answers'], 'the numbers are kept')
    expect(found['log_messages_dropped'] == 10, 'dropped messages are added up')
    expect(runner.evidence(START)['problems'] == {}, 'a boot without a case has no problems to count')


def test_expected():
    results = {1: ('fail', 'x'), 2: ('pass', ''), 3: ('hang', 'y')}
    expect(runner.is_expected(results, (1, 3)), 'exactly the named cases failed')
    expect(not runner.is_expected(results, (1,)), 'a case that failed and was not named')
    expect(not runner.is_expected(results, (1, 2, 3)), 'a named case that passed')
    expect(not runner.is_expected(results, ()), 'without names no case may fail')
    expect(runner.is_expected({2: ('pass', '')}, ()), 'without names every case must pass')


def test_arguments():
    expect(runner.parse_cases('3,1,3') == (1, 3), 'cases are parsed')
    for text in ('', '7', '0', '1;3', 'flood'):
        try:
            runner.parse_cases(text)
        except argparse.ArgumentTypeError:
            continue
        FAILURES.append(f'"{text}" must be refused')


def main():
    for test in (test_groups, test_good_log, test_failures, test_crash, test_other_ends, test_finished, test_evidence,
                 test_expected, test_arguments):
        test()
    for failure in FAILURES:
        print('FAIL ' + failure)
    if FAILURES:
        raise SystemExit(1)
    print('ring_full_boot_test: PASS')


if __name__ == '__main__':
    main()
