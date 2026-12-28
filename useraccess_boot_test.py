"""Check the log parsing of useraccess_boot.py without QEMU.

This script gives the functions of the runner logs built by hand: the log of a good
run must pass, and a log with one thing wrong must fail the check that is about it. It
also compares the numbers and names of the runner with the ones in useraccess.c.
With --mutation-check it also changes a copy of the runner in one place at a time.
Every changed copy must fail one of these tests. Run from anywhere.
"""
import argparse
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

TESTING = Path(__file__).resolve().parent
RUNNER = TESTING / 'useraccess_boot.py'
PROGRAM = TESTING / 'target/useraccess/useraccess.c'
sys.path.insert(0, str(TESTING))
sys.dont_write_bytecode = True

CORES = [f'000000300 [warn-{core}-0] CpuCoreStart {core} is online' for core in (1, 2, 3)]
START = '[trace-1-84] useraccess: arguments "5 pointers fresh"'
POINTERS = ['[trace-1-84] useraccess: running pointers', '[trace-1-84] useraccess: PASS pointers calls=7']
REFUSED = '[trace-1-84] useraccess: fresh memory is refused'
FRESH = ['[trace-1-84] useraccess: running fresh', REFUSED, '[trace-1-84] useraccess: PASS fresh calls=7']
LAST = '[trace-1-84] useraccess: PASS all 2 parts'
GOOD = [*CORES, START, *POINTERS, *FRESH, LAST]
PARTS = ['pointers', 'fresh']

# The names of the part cost, as the runner must know them.
COST_NAMES = ('nothing', 'clock', 'wake', 'wait', 'wait-deadline', 'event', 'event-deadline', 'send-64', 'send-64-deadline',
              'send-4096', 'query-1', 'query-64', 'query-1024')
COST = [f'[trace-1-84] useraccess: cost {name} calls=500 batches=200 batch ns min=100000 low=110000 median=120000 high=130000'
        for name in COST_NAMES]
GOOD_COST = [START, '[trace-1-84] useraccess: running cost', *COST, '[trace-1-84] useraccess: PASS cost calls=13',
             LAST.replace('2', '1')]

FAIL = '[error-2-91] useraccess: FAIL pointers wait with memory that is gone: the kernel answered 5 and not 2'
LAST_FAIL = '[error-1-84] useraccess: FAIL 1 of 2 parts'
PANIC = '[error-3-81] DebugPanic(Scope 1)'
CRASH = '[error-1-12] useraccess.dll: Crashed in module useraccess.dll, at offset 0x13c1 (0x80000013c1) with reason 8'

# Seconds a changed copy may take. The tests need far less than one.
TIMEOUT = 60

# (what is changed, old text, new text). Each old text must be in the runner once.
MUTATIONS = [
    ('the part cost runs by default', "'amd64': ('pointers', 'fresh', 'unmap', 'flags')", "'amd64': ('pointers', 'fresh', 'unmap', 'flags', 'cost')"),
    ('a kernel may refuse new memory', "DEFAULT_FRESH = 'works'", "DEFAULT_FRESH = 'refused'"),
    ('the part flags runs on AArch64', "'aarch64': ('pointers', 'fresh', 'unmap')", "'aarch64': ('pointers', 'fresh', 'unmap', 'flags')"),
    ('a program that did not start passes', "'useraccess: arguments' in text", 'True'),
    ('a missing core passes', "evidence['cores_online'] == smp", 'True'),
    ('a missing part passes', '[name for name, _ in passes] == list(parts)', 'True'),
    ('a part with too few calls passes', 'all(PARTS.get(name) == calls for name, calls in passes)', 'True'),
    ('the calls of a part are not the ones of the program', "'unmap': 256", "'unmap': 128"),
    ('the answer to new memory does not matter', "evidence['fresh'] == [fresh]", 'True'),
    ('a call without a time passes', "set(evidence['costs']) == set(COSTS)", 'True'),
    ('a call with too few batches passes', "cost['batches'] == BATCHES", 'True'),
    ('the time of a batch is given for a call', 'int(value) / int(calls)', 'int(value) / 1'),
    ('the median is another number', "('min', 'low', 'median', 'high')", "('min', 'median', 'low', 'high')"),
    ('a missing last line passes', 'last is not None and int(last.group(1)) == len(parts)', 'True'),
    ('the number of parts in the last line is ignored', 'last is not None and int(last.group(1)) == len(parts)',
     'last is not None'),
    ('a FAIL line passes', "not evidence['failures']", 'True'),
    ('a panic passes', "not evidence['fatal_lines']", 'True'),
    ('the part that ran last is not reported', 'running[-1] if running else None', 'running[0] if running else None'),
    ('the runner does not see the end of a good run', 'LAST_PASS.search(text) is not None or ', ''),
    ('the runner waits after a failed run', ' or LAST_FAIL.search(text) is not None', ''),
    ('the runner waits after a panic', '\n            or any(marker in text for marker in FATAL_MARKERS))', ')'),
    ('one failed check ends the run', r"r'useraccess: FAIL \d+ of \d+ parts'", "r'useraccess: FAIL'"),
    ('the summary of the boots takes the fastest one', 'round(statistics.median(quotients), 3)', 'min(quotients)'),
    ('the range leaves the slowest boot out', "'highest': max(quotients)", "'highest': statistics.median(quotients)"),
    ('the speed of the machine counts', "boot[name]['median'] / boot[CONTROL]['median']", "boot[name]['median'] / 10"),
    ('ranges that overlap count as faster', "new['highest'] < old['lowest']", "new['relative'] < old['relative']"),
    ('ranges that overlap count as slower', "new['lowest'] > old['highest']", "new['relative'] > old['relative']"),
    ('a failed run can be compared', "not result['pass'] or ", ''),
    ('a run without times can be compared', " or not result['cost']", ''),
    ('runs of two machines can be compared', "('host', 'arch', 'kvm', 'smp')", "('arch', 'kvm', 'smp')"),
    ('a run with KVM can be compared with one without', "('host', 'arch', 'kvm', 'smp')", "('host', 'arch', 'smp')"),
]


def load(path):
    """The runner at this path as a module."""
    spec = importlib.util.spec_from_file_location('useraccess_boot_under_test', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def program_numbers():
    """The number in the PASS line of each part of useraccess.c, the names of the part cost and
    its batches."""
    text = PROGRAM.read_text()
    numbers = {name: int(value) for name, value in re.findall(r'^#define __(\w+)\s+(\d+)$', text, re.M)}
    tables = {name: re.findall(r'^    \{ "([\w-]+)",', body, re.M)
              for name, body in re.findall(r'^static const struct __\w+ (g_\w+)\[\] = \{\n(.*?)^\};', text, re.M | re.S)}
    calls = len(tables['g_calls'])
    parts = {'pointers': calls, 'fresh': calls, 'unmap': numbers['UNMAP_ROUNDS'], 'flags': numbers['FLAG_ROUNDS'],
             'cost': len(tables['g_costs'])}
    return parts, tables['g_costs'], numbers['COST_BATCHES']


def find_failures(runner):
    """The names of the tests that this runner fails."""
    failures = []

    def expect(condition, message):
        if not condition:
            failures.append(message)

    def failed_checks(lines, parts=PARTS, smp=4, fresh='refused'):
        checks, _ = runner.check('\n'.join(lines) + '\n', parts, smp, fresh)
        return sorted(name for name, passed in checks.items() if not passed)

    def compared(before, after):
        """What compare says about the call wait of two lists of boots with these medians."""
        boots = [[{'nothing': {'median': 10}, 'wait': {'median': median}} for median in side] for side in (before, after)]
        line = runner.compare(runner.summarize(boots[0]), runner.summarize(boots[1]))[2]
        return re.split(r'%  ', line)[1]

    def refuses(**changes):
        """Whether --compare refuses a second run with these changes."""
        good = {'host': 'a CPU', 'arch': 'amd64', 'kvm': True, 'smp': 1, 'pass': True, 'boots': [{'load': 1.0}],
                'cost': runner.summarize([{'nothing': {'median': 5}, 'wait': {'median': 5}}])}
        with tempfile.TemporaryDirectory(prefix='vali-useraccess-compare-') as directory:
            paths = [Path(directory) / name for name in ('before.json', 'after.json')]
            paths[0].write_text(json.dumps(good))
            paths[1].write_text(json.dumps({**good, **changes}))
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    runner.compare_files(paths)
            except SystemExit:
                return True
        return False

    def without(line):
        return [entry for entry in GOOD if entry != line]

    parts, names, batches = program_numbers()
    expect(runner.PARTS == parts, 'the runner knows the numbers of the program')
    expect(tuple(runner.COSTS) == tuple(names) == COST_NAMES, 'the runner knows the measured calls of the program')
    expect(runner.BATCHES == batches, 'the runner knows the batches of the program')
    expect(runner.DEFAULT_PARTS['amd64'] == ('pointers', 'fresh', 'unmap', 'flags'), 'the part cost is left out')
    expect(runner.DEFAULT_FRESH == 'works', 'new memory must work by default')
    expect(runner.DEFAULT_PARTS['aarch64'] == ('pointers', 'fresh', 'unmap'), 'AArch64 has no part flags')

    expect(failed_checks(GOOD) == [], 'a good log passes')
    expect(failed_checks(GOOD_COST, ['cost'], 1) == [], 'a good log of the part cost with one core passes')
    expect(failed_checks(without(CORES[1])) == ['every_core_online'], 'a missing core fails')
    expect(failed_checks(without(START)) == ['program_started'], 'a program that did not start fails')
    expect(failed_checks(without(POINTERS[1])) == ['every_part_passed'], 'a missing part fails')
    expect(failed_checks([line.replace('fresh calls=7', 'fresh calls=6') for line in GOOD]) == ['every_call_made'],
           'missing calls fail')
    expect(failed_checks(GOOD, fresh='works') == ['fresh_memory_as_expected'], 'new memory that is refused fails')
    works = [line.replace('is refused', 'works') for line in GOOD]
    expect(failed_checks(works, fresh='works') == [], 'new memory that works passes when it must work')
    expect(failed_checks(works) == ['fresh_memory_as_expected'], 'new memory that works fails when it must not')
    expect(failed_checks([line for line in GOOD_COST if line != COST[3]], ['cost'], 1) == ['cost_reported'],
           'a call without a time fails')
    expect(failed_checks([line.replace('batches=200', 'batches=20') for line in GOOD_COST], ['cost'], 1) == ['cost_reported'],
           'too few batches fail')
    expect(failed_checks(without(LAST)) == ['last_line_passed'], 'a missing last line fails')
    expect(failed_checks([*GOOD[:-1], LAST.replace('2 parts', '3 parts')]) == ['last_line_passed'],
           'a wrong number of parts fails')
    expect(failed_checks([*GOOD, FAIL]) == ['no_failure_line'], 'a FAIL line fails')
    for line in (PANIC, CRASH):
        expect(failed_checks([*GOOD, line]) == ['no_fatal_line'], f'a crash fails: {line}')
    stopped = [*CORES, START, *POINTERS, FRESH[0], PANIC]
    expect(runner.check('\n'.join(stopped), PARTS, 4, 'refused')[1]['part_started'] == 'fresh', 'the part that ran last is reported')

    expect(runner.read_costs(COST[3]) == {'wait': {'batches': 200, 'min': 200.0, 'low': 220.0, 'median': 240.0, 'high': 260.0}},
           'the times are given for one call')
    boots = [{'nothing': {'median': 10}, 'wait': {'median': median}} for median in (30, 10, 20)]
    expect(runner.summarize(boots)['wait'] == {'median_ns': 20, 'medians_ns': [30, 10, 20], 'relative': 2.0, 'lowest': 1.0,
                                               'highest': 3.0}, 'the summary has the median and the range of the boots')
    boots = [{'nothing': {'median': speed * 10}, 'wait': {'median': speed * 20}} for speed in (1, 2, 3)]
    expect(runner.summarize(boots)['wait']['highest'] == 2.0, 'the speed of the machine does not change the quotient')
    expect(compared([20, 21, 22], [10, 11, 19]) == 'faster', 'every boot faster is a difference')
    expect(compared([20, 21, 22], [23, 30, 31]) == 'slower', 'every boot slower is a difference')
    expect(compared([20, 21, 22], [10, 11, 20]) == 'no difference shown', 'a range that overlaps below is no difference')
    expect(compared([20, 21, 22], [22, 30, 31]) == 'no difference shown', 'a range that overlaps above is no difference')
    expect(not refuses(), 'two runs that fit are compared')
    for change in ({'pass': False}, {'cost': {}}, {'host': 'another CPU'}, {'kvm': False}):
        expect(refuses(**change), f'a run that does not fit is refused: {change}')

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
        raise SystemExit(f'useraccess_boot_test: the mutant hangs: {name}')
    if result.returncode == 0:
        raise SystemExit(f'useraccess_boot_test: mutation not caught: {name}')
    failures = [line for line in result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode != 1 or not failures or result.stderr:
        raise SystemExit(f'useraccess_boot_test: the mutant does not run: {name}\n{result.stdout}{result.stderr}')
    return failures[0].removeprefix('FAIL ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each check can fail')
    parser.add_argument('--runner', type=Path, default=RUNNER, help='The runner to test (default: useraccess_boot.py)')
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
                raise SystemExit(f'useraccess_boot_test: "{name}" does not fit the runner')
            with tempfile.TemporaryDirectory(prefix='vali-useraccess-boot-') as directory:
                mutant = Path(directory) / 'useraccess_boot.py'
                mutant.write_text(source.replace(old, new))
                found = run_mutant(name, mutant)
            print(f'Rejected mutation: {name} ({found})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('useraccess_boot_test: PASS')


if __name__ == '__main__':
    main()
