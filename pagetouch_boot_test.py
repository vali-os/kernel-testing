"""Check the log parsing of pagetouch_boot.py without QEMU.

This script gives the functions of the runner logs built by hand: the log of a good
run must pass, and a log with one thing wrong must fail the check that is about it. It
also compares the numbers of the runner with the ones in pagetouch.c.
With --mutation-check it also changes a copy of the runner in one place at a time.
Every changed copy must fail one of these tests. Run from anywhere.
"""
import argparse
import importlib.util
from pathlib import Path
import re
import subprocess
import sys
import tempfile

TESTING = Path(__file__).resolve().parent
RUNNER = TESTING / 'pagetouch_boot.py'
PROGRAM = TESTING / 'target/pagetouch/pagetouch.c'
sys.path.insert(0, str(TESTING))
sys.dont_write_bytecode = True

CORES = [f'000000300 [warn-{core}-0] CpuCoreStart {core} is online' for core in (1, 2, 3)]
START = '[trace-1-84] pagetouch: arguments "5 touch nearby"'
TOUCH = ['[trace-1-84] pagetouch: running touch', '[trace-1-84] pagetouch: PASS touch threads=8 pages=2048']
NEARBY = ['[trace-1-84] pagetouch: running nearby', '[trace-1-84] pagetouch: PASS nearby threads=4 pages=8192']
READONLY = ['[trace-1-84] pagetouch: running readonly', '[trace-1-84] pagetouch: PASS readonly threads=1 pages=128']
LAST = '[trace-1-84] pagetouch: PASS all 2 parts'
GOOD = [*CORES, START, *TOUCH, *NEARBY, LAST]
PARTS = ['touch', 'nearby']

FAIL = '[error-2-91] pagetouch: FAIL touch round 3 page 28: thread 7 wrote 0x7d08 and 0x0 is there'
LAST_FAIL = '[error-1-84] pagetouch: FAIL 1 of 2 parts'
PANIC = '[error-3-81] DebugPanic(Scope 1)'
CRASH = '[error-1-12] pagetouch.dll: Crashed in module pagetouch.dll, at offset 0x13c1 (0x80000013c1) with reason 8'

# Seconds a changed copy may take. The tests need far less than one.
TIMEOUT = 60

# (what is changed, old text, new text). Each old text must be in the runner once.
MUTATIONS = [
    ('the part that can stop a kernel runs by default', "('touch', 'nearby', 'fresh')", "('touch', 'nearby', 'fresh', 'readonly')"),
    ('a part does not run by default', "('touch', 'nearby', 'fresh')", "('touch', 'fresh')"),
    ('the part that can stop a kernel may come first', 'if LAST_PART in parts[:-1]:', 'if False:'),
    ('the part that can stop a kernel is always refused', 'if LAST_PART in parts[:-1]:', 'if LAST_PART in parts:'),
    ('a program that did not start passes', "'pagetouch: arguments' in text", 'True'),
    ('a missing core passes', "evidence['cores_online'] == smp", 'True'),
    ('a missing part passes', '[name for name, _ in passes] == list(parts)', 'True'),
    ('a part with too few pages passes', 'all(PARTS.get(name) == pages for name, pages in passes)', 'True'),
    ('the pages of a part are not the ones of the program', "'fresh': 4 * 64 * 16", "'fresh': 4 * 64 * 8"),
    ('a missing last line passes', 'last is not None and int(last.group(1)) == len(parts)', 'True'),
    ('the number of parts in the last line is ignored', 'last is not None and int(last.group(1)) == len(parts)',
     'last is not None'),
    ('a FAIL line passes', "not evidence['failures']", 'True'),
    ('a panic passes', "not evidence['fatal_lines']", 'True'),
    ('the part that ran last is not reported', 'running[-1] if running else None', 'running[0] if running else None'),
    ('the runner does not see the end of a good run', 'LAST_PASS.search(text) is not None or ', ''),
    ('the runner waits after a failed run', ' or LAST_FAIL.search(text) is not None', ''),
    ('the runner waits after a panic', '\n            or any(marker in text for marker in FATAL_MARKERS))', ')'),
    ('one failed check ends the run', r"r'pagetouch: FAIL \d+ of \d+ parts'", "r'pagetouch: FAIL'"),
]


def load(path):
    """The runner at this path as a module."""
    spec = importlib.util.spec_from_file_location('pagetouch_boot_under_test', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def program_pages():
    """The pages that each part of pagetouch.c reports."""
    text = PROGRAM.read_text()
    numbers = {name: int(value) for name, value in re.findall(r'^#define __(\w+)\s+(\d+)$', text, re.M)}
    return {'touch': numbers['TOUCH_ROUNDS'] * numbers['TOUCH_PAGES'],
            'nearby': numbers['NEARBY_THREADS'] * numbers['NEARBY_ROUNDS'] * numbers['NEARBY_PAGES'],
            'fresh': numbers['FRESH_THREADS'] * numbers['FRESH_ROUNDS'] * numbers['FRESH_PAGES'],
            'readonly': numbers['READONLY_ROUNDS'] * numbers['READONLY_PAGES']}


def find_failures(runner):
    """The names of the tests that this runner fails."""
    failures = []

    def expect(condition, message):
        if not condition:
            failures.append(message)

    def failed_checks(lines, parts=PARTS, smp=4):
        checks, _ = runner.check('\n'.join(lines) + '\n', parts, smp)
        return sorted(name for name, passed in checks.items() if not passed)

    def without(line):
        return [entry for entry in GOOD if entry != line]

    expect(runner.PARTS == program_pages(), 'the runner knows the pages of the program')
    expect(tuple(runner.DEFAULT_PARTS) == ('touch', 'nearby', 'fresh'), 'the part readonly is left out')
    expect(runner.order_problem(['readonly', 'touch']) is not None, 'the part readonly must be the last one')
    expect(runner.order_problem(['touch', 'readonly']) is None, 'the part readonly may be the last one')
    expect(runner.order_problem(['readonly']) is None, 'the part readonly may be the only one')

    expect(failed_checks(GOOD) == [], 'a good log passes')
    expect(failed_checks([START, *READONLY, LAST.replace('2', '1')], ['readonly'], 1) == [],
           'a good log of the part readonly with one core passes')
    expect(failed_checks(without(CORES[1])) == ['every_core_online'], 'a missing core fails')
    expect(failed_checks(without(START)) == ['program_started'], 'a program that did not start fails')
    expect(failed_checks(without(TOUCH[1])) == ['every_part_passed'], 'a missing part fails')
    expect(failed_checks([*CORES, START, *NEARBY, *TOUCH, LAST]) == ['every_part_passed'], 'a wrong order fails')
    expect(failed_checks([line.replace('2048', '2016') for line in GOOD]) == ['every_page_used'], 'missing pages fail')
    expect(failed_checks(without(LAST)) == ['last_line_passed'], 'a missing last line fails')
    expect(failed_checks([*GOOD[:-1], LAST.replace('2 parts', '3 parts')]) == ['last_line_passed'],
           'a wrong number of parts fails')
    expect(failed_checks([*GOOD, FAIL]) == ['no_failure_line'], 'a FAIL line fails')
    for line in (PANIC, CRASH):
        expect(failed_checks([*GOOD, line]) == ['no_fatal_line'], f'a crash fails: {line}')
    stopped = [*CORES, START, *TOUCH, NEARBY[0], PANIC]
    expect(runner.check('\n'.join(stopped), PARTS, 4)[1]['part_started'] == 'nearby', 'the part that ran last is reported')

    expect(not runner.is_finished('\n'.join(without(LAST))), 'a running test is not finished')
    expect(not runner.is_finished(FAIL), 'one failed check does not end the run')
    for line in (LAST, LAST_FAIL, PANIC, CRASH):
        expect(runner.is_finished(line), f'the run is finished after: {line}')
    return failures


def run_mutant(name, mutant):
    """Tests a changed copy of the runner in a process of its own and returns the first
    test that it fails. A copy that hangs or does not run says nothing about the tests, so
    it ends the script."""
    try:
        result = subprocess.run([sys.executable, '-B', __file__, '--runner', str(mutant)], capture_output=True,
                                text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'pagetouch_boot_test: the mutant hangs: {name}')
    if result.returncode == 0:
        raise SystemExit(f'pagetouch_boot_test: mutation not caught: {name}')
    failures = [line for line in result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode != 1 or not failures or result.stderr:
        raise SystemExit(f'pagetouch_boot_test: the mutant does not run: {name}\n{result.stdout}{result.stderr}')
    return failures[0].removeprefix('FAIL ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each check can fail')
    parser.add_argument('--runner', type=Path, default=RUNNER, help='The runner to test (default: pagetouch_boot.py)')
    args = parser.parse_args()

    failures = find_failures(load(args.runner))
    for failure in failures:
        print('FAIL ' + failure)
    if failures:
        raise SystemExit(1)

    if args.mutation_check:
        source = RUNNER.read_text()
        for name, old, new in MUTATIONS:
            if source.count(old) != 1:
                raise SystemExit(f'pagetouch_boot_test: "{name}" does not fit the runner')
            with tempfile.TemporaryDirectory(prefix='vali-pagetouch-boot-') as directory:
                mutant = Path(directory) / 'pagetouch_boot.py'
                mutant.write_text(source.replace(old, new))
                found = run_mutant(name, mutant)
            print(f'Rejected mutation: {name} ({found})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('pagetouch_boot_test: PASS')


if __name__ == '__main__':
    main()
