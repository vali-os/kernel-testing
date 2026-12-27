"""Check the log parsing of thread_flags_boot.py without QEMU.

thread_flags_boot.py decides from the serial log whether a run passed. This script
gives its functions logs built by hand: the log of a good run must pass, and a log
with one thing wrong must fail the check that is about it. It also compares the
flags and the cases of threadflags.c with the kernel's header and with the runner.
Run from anywhere.
"""
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import thread_flags_boot as runner  # noqa: E402  The functions under test.

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'testing/target/threadflags/threadflags.c'
HEADER = ROOT / 'kernel/include/threading.h'

FAILURES = []

START = '000002149 [trace-1-148] threadflags: arguments "5"'
TRY_ENTRY = '000007163 [trace-1-148] threadflags: trying kernel-entry 0x4'
PLAIN = '000007500 [trace-1-148] threadflags: PASS no-flags the thread was created and ran'
LAST = '000007501 [trace-1-148] threadflags: PASS all 10 cases'
REFUSED = [line for name in runner.CASES[:-1] for line in
           (f'000007163 [trace-1-148] threadflags: trying {name} 0x4',
            '000007163 [error-1-148] ScThreadCreate: configuration 0x4 has bits that a program may not set: 0x4',
            f'000007164 [trace-1-148] threadflags: PASS {name} was refused')]
GOOD = [START] + REFUSED + ['000007400 [trace-1-148] threadflags: trying no-flags 0x0', PLAIN, LAST]
CREATED = 'threadflags: FAIL kernel-entry thread 912 was created, its entry function '
LAST_FAIL = '000007300 [error-1-148] threadflags: FAIL after 1 of 10 cases'
PANIC = '000007200 [error-1-912] DebugPanic(Scope 0)'


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def result(lines):
    """The names of the checks that a log with these lines fails, and the kernel entry result."""
    checks, evidence = runner.check('\n'.join(lines) + '\n')
    return sorted(name for name, passed in checks.items() if not passed), evidence['kernel_entry']


def without(text):
    return [line for line in GOOD if text not in line]


def test_good_log():
    expect(result(GOOD) == ([], 'refused'), 'a good log passes')


def test_failures():
    expect(result(without('PASS all'))[0] == ['last_line_passed'], 'a missing last line fails')
    expect(result(without('PASS forked'))[0] == ['every_case_passed'], 'a missing case fails')
    expect(result(without('PASS no-flags'))[0] == ['every_case_passed'], 'a plain thread that did not run fails')
    expect(result(without('arguments'))[0] == ['program_started'], 'a program that did not start fails')
    expect(result(GOOD + [PANIC])[0] == ['no_fatal_line'], 'a panic after the last line fails')
    expect(result([line.replace('all 10', 'all 9') for line in GOOD])[0] == ['last_line_passed'],
           'a last line with another number of cases fails')
    expect(result(GOOD + ['threadflags: FAIL creating the test thread: 5'])[0] == ['no_failure_line'],
           'a FAIL line fails')
    expect(result([])[1] == 'other', 'an empty log says nothing about the kernel entry')


def test_unrepaired_kernel():
    """The logs of a kernel from before the check."""
    failed = ['every_case_passed', 'kernel_entry_refused', 'last_line_passed', 'no_failure_line']
    expect(result([START, TRY_ENTRY, CREATED + 'ran in kernel mode (level 0)', LAST_FAIL]) == (failed, 'kernel mode'),
           'an entry function in kernel mode is found')
    expect(result([START, TRY_ENTRY, CREATED + 'ran in user mode (level 3)', LAST_FAIL]) == (failed, 'other'),
           'an entry function in user mode is no kernel entry')
    expect(result([START, TRY_ENTRY, CREATED + 'did not run: 9', LAST_FAIL]) == (failed, 'other'),
           'an entry function that did not run is no kernel entry')
    expect(result([START, TRY_ENTRY, PANIC]) ==
           (['every_case_passed', 'kernel_entry_refused', 'last_line_passed', 'no_fatal_line'], 'panic'),
           'a panic in the first case is found')
    expect(result([START, PANIC])[1] == 'other', 'a panic before the first case says nothing about it')


def test_finished():
    expect(not runner.is_finished('\n'.join(without('PASS all'))), 'a running test is not finished')
    for line in (LAST, LAST_FAIL, PANIC):
        expect(runner.is_finished(line), f'the run is finished after: {line}')


def test_program_matches_kernel():
    """threadflags.c has its own copy of the kernel's flags, as no header for programs has them."""
    pattern = re.compile(r'#define THREADING_(\w+)\s+0x([0-9a-fA-F]+)U')
    kernel = {name: int(value, 16) for name, value in pattern.findall(HEADER.read_text())}
    for name in ('KERNELMODE', 'MODEMASK', 'PROGRAM_FLAGS'):
        kernel.pop(name, None)
    source = SOURCE.read_text()
    program = {name: int(value, 16) for name, value in re.findall(r'#define __FLAG_(\w+)\s+0x([0-9a-fA-F]+)U', source)}
    unknown = program.pop('UNKNOWN')
    expect(program == kernel, f'the flags of threadflags.c {program} are those of the kernel {kernel}')
    expect(all(unknown & value == 0 for value in kernel.values()), 'the unknown bit is no flag of the kernel')

    names = re.findall(r'^    \{ "([\w-]+)",', source, re.MULTILINE)
    expect(tuple(names) + ('no-flags',) == runner.CASES, 'the runner knows the cases of threadflags.c in their order')
    expect(names[0] == runner.KERNEL_ENTRY, 'the kernel entry is tried first')


def main():
    for test in (test_good_log, test_failures, test_unrepaired_kernel, test_finished, test_program_matches_kernel):
        test()
    for failure in FAILURES:
        print('FAIL ' + failure)
    if FAILURES:
        raise SystemExit(1)
    print('thread_flags_boot_test: PASS')


if __name__ == '__main__':
    main()
