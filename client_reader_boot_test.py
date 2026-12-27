"""Check the log parsing of client_reader_boot.py without QEMU.

This script gives the functions of the runner logs built by hand: the log of a
good run must pass, and a log with one thing wrong must fail the check that is
about it. Run from anywhere.
"""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import client_reader_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

CONTENT = b'service:\n'
IDLE = {'100': 0.4, '101': 3.0}
START = '[trace-1-82] clientreader: arguments "5"'
READ = f'[trace-0-3402] clientreader: read /data/netd.yaml bytes={len(CONTENT)} sum={sum(CONTENT)}'
STDIO = ['[trace-0-3402] clientreader: characters pushed back were read again',
         '[trace-0-3402] clientreader: wrote /data/clientreader.bin and read it back bytes=70003',
         '[trace-0-3402] clientreader: changed one byte of /data/clientreader.bin',
         '[trace-0-3402] clientreader: every seek reached its byte',
         '[trace-0-3402] clientreader: seek after ungetc, append with seek and full memory passed']
MAPPINGS = '[trace-0-3402] clientreader: the kernel wrote and read across two mappings, border 0x8100005000, 2 made'
NO_NEIGHBOURS = '[error-0-3402] clientreader: FAIL found no two neighbouring mappings in 32'
RETURNED = ['[trace-1-82] clientreader: process 3401 (calls) returned 0',
            '[trace-1-82] clientreader: process 3410 (openfile) returned 0']
GONE = ['[trace-1-12] PmRemoveExitedProcesses process 3401 is gone',
        '[trace-1-12] PmRemoveExitedProcesses process 3410 is gone']
PASSES = [f'[trace-1-82] clientreader: PASS {step}' for step in runner.STEPS]
LAST = '[trace-1-82] clientreader: PASS all'
GOOD = [START, READ, *STDIO, MAPPINGS, RETURNED[0], PASSES[0], GONE[0], READ, RETURNED[1], PASSES[1], GONE[1],
        PASSES[2], LAST]
FAIL = '[error-1-82] clientreader: FAIL console calls (process 3401) did not end: 12'
LAST_FAIL = '[error-1-82] clientreader: FAIL 1 steps'
PANIC = '[error-1-82] DebugPanic(Scope 0)'


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def failed_checks(lines, load=IDLE):
    """The names of the checks that a log with these lines fails."""
    checks, _ = runner.check('\n'.join(lines) + '\n', CONTENT, load)
    return sorted(name for name, passed in checks.items() if not passed)


def without(line):
    return [entry for entry in GOOD if entry != line]


def test_checks():
    expect(failed_checks(GOOD) == [], 'a good log passes')
    expect(failed_checks(without(START)) == ['program_started'], 'a program that did not start fails')
    expect(failed_checks(without(LAST)) == ['last_line_passed'], 'a missing last line fails')
    for line in PASSES:
        expect(failed_checks(without(line)) == ['every_step_passed'], f'a missing line fails: {line}')
    expect(failed_checks(GOOD + [FAIL]) == ['no_failure_line'], 'a FAIL line fails')
    expect(failed_checks(GOOD + [PANIC]) == ['no_fatal_line'], 'a panic fails')
    expect(failed_checks(GOOD[:1] + GOOD[2:]) == ['file_content'], 'a file that was read once fails')
    for line in STDIO:
        expect(failed_checks(without(line)) == ['stdio_checks_passed'], f'a missing line fails: {line}')
    expect(failed_checks(without(MAPPINGS)) == ['copies_across_two_mappings'], 'a missing copy over two mappings fails')
    expect(failed_checks([NO_NEIGHBOURS if line == MAPPINGS else line for line in GOOD]) ==
           ['copies_across_two_mappings', 'neighbouring_mappings_found', 'no_failure_line'],
           'a run without two neighbouring mappings fails by name')
    wrong = [line.replace(f'sum={sum(CONTENT)}', 'sum=1') for line in GOOD]
    expect(failed_checks(wrong) == ['file_content'], 'wrong file content fails')


def test_processes():
    expect(failed_checks(without(GONE[1])) == ['no_process_left'], 'a process that did not end fails')
    stays = '[warn-1-12] PmRemoveExitedProcesses process 3410 still runs 5000 ms after it reported its exit, removing it'
    expect(failed_checks(without(GONE[1]) + [stays]) == ['no_process_left'], 'a process that processd gave up fails')
    expect(failed_checks(GOOD + [stays]) == ['no_process_left'], 'giving up a process fails even with a later end')
    expect(failed_checks(without(RETURNED[0])) == ['no_process_left'], 'a process that never returned fails')


def test_load():
    expect(failed_checks(GOOD, {'100': 0.4, '101': 98.6}) == ['guest_is_idle'], 'a busy core fails')
    expect(failed_checks(GOOD, None) == ['guest_is_idle'], 'a load that was not measured fails')


def test_finished():
    expect(not runner.is_finished('\n'.join(without(LAST))), 'a running test is not finished')
    expect(not runner.is_finished(FAIL), 'one failed step does not end the run')
    for line in (LAST, LAST_FAIL, PANIC):
        expect(runner.is_finished(line), f'the run is finished after: {line}')


def main():
    for test in (test_checks, test_processes, test_load, test_finished):
        test()
    for failure in FAILURES:
        print('FAIL ' + failure)
    if FAILURES:
        raise SystemExit(1)
    print('client_reader_boot_test: PASS')


if __name__ == '__main__':
    main()
