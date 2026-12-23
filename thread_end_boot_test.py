"""Check the log parsing of thread_end_boot.py without QEMU.

thread_end_boot.py decides from the serial log whether a run passed. This script
gives its functions logs built by hand: the log of a good run must pass, and a
log with one thing wrong must fail the one check that is about it. Run from
anywhere.
"""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import thread_end_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

START = '000002149 [trace-1-148] threadend: arguments "5 sleep:10 wake"'
CORES = [f'000000300 [warn-{core}-0] CpuCoreStart {core} is online' for core in (1, 2, 3)]
SLEEP = '000009898 [trace-1-984] threadend: PASS sleep rounds=10 joined=50 late=0 slowest=155 ms'
WAKE = '000024433 [trace-2-2609] threadend: PASS wake rounds=100 joined=402 late=0 slowest=42 ms'
LAST = '000044240 [trace-1-148] threadend: PASS all 2 cases'
GOOD = CORES + [START, '000007163 [trace-1-148] threadend: running sleep with 10 rounds', SLEEP,
                '000009901 [trace-1-148] threadend: running wake with 100 rounds', WAKE, LAST]
FAIL = '000009000 [error-1-984] threadend: FAIL sleep round 3: child 1 (thread 912) was not joined after 12000 ms'
LAST_FAIL = '000044240 [error-1-148] threadend: FAIL 1 of 2 cases'
PANIC = '000009000 [error-1-984] DebugPanic(Scope 0)'
CASES = [('sleep', 10), ('wake', None)]


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def failed_checks(lines, cases=CASES, smp=4):
    """The names of the checks that a log with these lines fails."""
    checks, _ = runner.check('\n'.join(lines) + '\n', cases, smp)
    return sorted(name for name, passed in checks.items() if not passed)


def without(line):
    return [entry for entry in GOOD if entry != line]


def test_good_log():
    expect(failed_checks(GOOD) == [], 'a good log passes')
    _, evidence = runner.check('\n'.join(GOOD), CASES, 4)
    expect(evidence['known_faults'] == {'invalid_state': 0, 'wake_failed': 0}, 'a good log has no known fault')
    expect(evidence['last_case_started'] == 'wake', 'the last case that started is found')


def test_failures():
    expect(failed_checks(without(LAST)) == ['last_line_passed'], 'a missing last line fails')
    expect(failed_checks(without(SLEEP)) == ['every_case_passed'], 'a missing case fails')
    expect(failed_checks(GOOD[:-1] + [WAKE, LAST]) == ['every_case_passed'], 'a case with two PASS lines fails')
    expect(failed_checks(GOOD + [FAIL]) == ['no_failure_line'], 'a FAIL line fails')
    expect(failed_checks(GOOD + [PANIC]) == ['no_fatal_line'], 'a panic after the last line fails')
    expect(failed_checks(without(START)) == ['program_started'], 'a program that did not start fails')
    expect(failed_checks(without(CORES[1])) == ['every_core_online'], 'a missing core fails')
    expect(failed_checks(GOOD[3:], smp=1) == [], 'one core needs no line of another core')
    expect(failed_checks(GOOD[:-1] + [LAST.replace('2 cases', '3 cases')]) == ['last_line_passed'],
           'a last line with another number of cases fails')
    expect(failed_checks([line for line in GOOD if line not in (SLEEP, LAST)] + [FAIL, LAST_FAIL]) ==
           ['every_case_passed', 'last_line_passed', 'no_failure_line'], 'a failed case fails')


def test_known_faults():
    """The lines of the futex fault of stage 3 are counted and do not fail the run."""
    lines = ['000008000 [warn-1-5] SchedulerQueueObject object te-waiter was in invalid state',
             '000008001 [error-1-5] __WakeSequence: queue 5 wake failed: 4']
    expect(failed_checks(GOOD + lines + lines[:1]) == [], 'the known fault does not fail a run')
    _, evidence = runner.check('\n'.join(GOOD + lines + lines[:1]), CASES, 4)
    expect(evidence['known_faults'] == {'invalid_state': 2, 'wake_failed': 1}, 'the known fault is counted')


def test_dropped_messages():
    """Messages that the kernel dropped from the log are added up and do not fail the run."""
    lines = ['[log] 10 messages were dropped before they were printed',
             '[log] 6089 messages were dropped before they were printed']
    expect(failed_checks(GOOD + lines) == [], 'dropped messages do not fail a run')
    _, evidence = runner.check('\n'.join(GOOD + lines), CASES, 4)
    expect(evidence['log_messages_dropped'] == 6099, 'dropped messages are added up')


def test_mixed_case():
    parts = [f'threadend: PASS mixed/{name} rounds=20 joined=9' for name in runner.CASES if name != 'mixed']
    lines = CORES + [START] + parts + ['threadend: PASS mixed rounds=1', 'threadend: PASS all 1 cases']
    expect(failed_checks(lines, [('mixed', None)]) == [], 'a mixed case with every part passes')
    expect(failed_checks([line for line in lines if line != parts[2]], [('mixed', None)]) == ['every_case_passed'],
           'a mixed case without one part fails')


def test_finished():
    expect(not runner.is_finished('\n'.join(without(LAST))), 'a running test is not finished')
    expect(not runner.is_finished(FAIL), 'one failed case does not end the run')
    for line in (LAST, LAST_FAIL, PANIC):
        expect(runner.is_finished(line), f'the run is finished after: {line}')


def test_arguments():
    expect(runner.parse_cases(['sleep', 'wake:500']) == [('sleep', None), ('wake', 500)], 'cases are parsed')
    for word in ('slept', 'wake:', 'wake:0', 'wake:x', ''):
        try:
            runner.parse_cases([word])
        except ValueError:
            continue
        FAILURES.append(f'"{word}" must be refused')


def main():
    for test in (test_good_log, test_failures, test_known_faults, test_dropped_messages, test_mixed_case, test_finished,
                 test_arguments):
        test()
    for failure in FAILURES:
        print('FAIL ' + failure)
    if FAILURES:
        raise SystemExit(1)
    print('thread_end_boot_test: PASS')


if __name__ == '__main__':
    main()
