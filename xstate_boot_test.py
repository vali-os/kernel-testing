"""Check the log parsing of xstate_boot.py without QEMU.

This script gives the functions of the runner logs built by hand: the log of a good
run must pass, and a log with one thing wrong must fail the check that is about it.
With --mutation-check it also changes a copy of the runner in one place at a time.
Every changed copy must fail one of these tests. Run from anywhere.
"""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

TESTING = Path(__file__).resolve().parent
RUNNER = TESTING / 'xstate_boot.py'
sys.path.insert(0, str(TESTING))
sys.dont_write_bytecode = True

START = '[trace-1-84] xstate: arguments "5 signal control" registers xmm'
START_YMM = START.replace('xmm', 'ymm')
# The first line of the program from before AVX.
START_OLD = START.replace(' registers xmm', '')
SAVE = '[debug-0-0] X86ExtendedStateInitialize: saving with XSAVE, groups x87, SSE and AVX (0x7), 832 bytes'
PASSES = ['[trace-1-84] xstate: PASS signal signals=256 repeats=0 late=0',
          '[trace-1-84] xstate: PASS control signals=256 repeats=2 late=7']
BUSY_PASS = '[trace-1-84] xstate: PASS busy signals=2000 repeats=0 late=0'
BUSY_LATE = '[error-2-83] xstate: FAIL busy round 3: the handler ran 0 times, sleep returned 7'
SELF_PASS = '[trace-1-84] xstate: PASS self signals=256'
FILE_PASS = '[trace-1-84] xstate: PASS file signals=256'
# Four threads on each of four cores, as the program logs them.
THREADS = [f'[trace-1-84] xstate: thread {i + 1} core {i % 4} rounds=49 switched=47' for i in range(16)]
THREADS_PASS = '[trace-1-84] xstate: PASS threads signals=0'
COST = ['[trace-1-84] xstate: cost without registers: round trip ns min=3000 median=3100 max=90000',
        '[trace-1-84] xstate: cost with registers: round trip ns min=4000 median=4200 max=95000',
        '[trace-1-84] xstate: PASS cost signals=0']
LAST_COST = '[trace-1-84] xstate: PASS all 1 parts'
LAST = '[trace-1-84] xstate: PASS all 2 parts'
LAST_FILE = '[trace-1-84] xstate: PASS all 3 parts'
LAST_BUSY = '[trace-1-84] xstate: PASS all 3 parts'
LAST_ALL = '[trace-1-84] xstate: PASS all 5 parts'
GOOD = [START, *PASSES, LAST]
PARTS = ['signal', 'control']

# Lines of the boot of 2026-12-27 with a C library from before the repair.
LATE = '[error-2-83] xstate: FAIL signal round 8: the handler ran 0 times, sleep returned 7'
FAIL = '[error-1-84] xstate: FAIL signal round 0: XMM registers changed, mask 0x3f'
LAST_FAIL = '[error-1-84] xstate: FAIL 2 of 2 parts'
PANIC = '[error-3-81] DebugPanic(Scope 1)'
CRASH = '[error-1-12] xstate.dll: Crashed in module xstate.dll, at offset 0x13c1 (0x80000013c1) with reason 8'

# Seconds a changed copy may take. The tests need far less than one.
TIMEOUT = 60

# (what is changed, old text, new text). Each old text must be in the runner once.
MUTATIONS = [
    ('the part that stops an old kernel runs by default', "('signal', 'control', 'busy', 'file', 'threads')",
     "('signal', 'control', 'busy', 'self', 'file', 'threads')"),
    ('the part busy does not run by default', "('signal', 'control', 'busy', 'file', 'threads')",
     "('signal', 'control', 'file', 'threads')"),
    ('a late handler is allowed without the option', "['late'] if allow_late_handler else []", "['late']"),
    ('the option does not reach the program', "['late'] if allow_late_handler else []", '[]'),
    ('a program that did not start passes', "'xstate: arguments' in text", 'True'),
    ('the registers that the program reports do not matter', "evidence['registers'] == [registers]", 'True'),
    ('no reported registers pass', "evidence['registers'] == [registers]", "evidence['registers'] in ([registers], [])"),
    ('two first lines pass', "evidence['registers'] == [registers]", "registers in evidence['registers']"),
    ('a run with ymm passes where xmm is wanted', "evidence['registers'] == [registers]",
     "evidence['registers'][-1:] >= [registers]"),
    ('a run with another CPU needs no --registers', 'registers is None and cpu is None and not kvm', 'registers is None and not kvm'),
    ('a run with KVM needs no --registers', 'registers is None and cpu is None and not kvm', 'registers is None and cpu is None'),
    ('--registers is ignored', '        return DEFAULT_REGISTERS\n    return registers\n',
     '        return DEFAULT_REGISTERS\n    return registers and DEFAULT_REGISTERS\n'),
    ('the default CPU must report ymm', "DEFAULT_REGISTERS = 'xmm'", "DEFAULT_REGISTERS = 'ymm'"),
    ('the line of the kernel is not reported', "'save_method': SAVE_LINE.findall(text),", "'save_method': [],"),
    ('a missing part passes', '[name for name, _ in passes] == list(parts)', 'True'),
    ('a part with too few signals passes', 'all(PARTS.get(name) == count for name, count in passes)', 'True'),
    ('a missing last line passes', 'last is not None and int(last.group(1)) == len(parts)', 'True'),
    ('the number of parts in the last line is ignored', 'last is not None and int(last.group(1)) == len(parts)',
     'last is not None'),
    ('a FAIL line passes', "not evidence['failures']", 'True'),
    ('a panic passes', "not evidence['fatal_lines']", 'True'),
    ('the part threads does not run by default', "'file', 'threads')\n\n", "'file')\n\n"),
    ('all threads on one of several cores pass', "len(evidence['threads_on_core']) >= 2", 'True'),
    ('a run with one core fails', 'or smp == 1 or', 'or'),
    ('a core without a thread fails', "len(evidence['threads_on_core']) >= 2",
     "len(evidence['threads_on_core']) == smp"),
    ('a core without a thread is not reported', "if str(core) not in threads_on_core]", 'if False]'),
    ('a core with a thread is reported as one without', "if str(core) not in threads_on_core]", ']'),
    ('the threads per core are not reported', "'threads_on_core': count_threads(text),", "'threads_on_core': {},"),
    ('a missing thread passes', "sum(evidence['threads_on_core'].values()) == PATTERN_THREADS", 'True'),
    ('missing numbers of the part cost pass', "set(evidence['round_trip_ns']) == {'with', 'without'}", 'True'),
    ('the part cost runs by default', "DEFAULT_PARTS = ('signal',", "DEFAULT_PARTS = ('cost', 'signal',"),
    ('KVM runs without the CPU of the host', "return command + ['-cpu', 'host']", 'return command'),
    ('KVM is not used', "command[command.index('-accel') + 1] = 'kvm'", 'pass'),
    ('the runner does not see the end of a good run', 'LAST_PASS.search(text) is not None or ', ''),
    ('the runner waits after a failed run', ' or LAST_FAIL.search(text) is not None', ''),
    ('the runner waits after a panic', '\n            or any(marker in text for marker in FATAL_MARKERS))', ')'),
    ('one failed check ends the run', r"r'xstate: FAIL \d+ of \d+ parts'", "r'xstate: FAIL'"),
]


def load(path):
    """The runner at this path as a module."""
    spec = importlib.util.spec_from_file_location('xstate_boot_under_test', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def find_failures(runner):
    """The names of the tests that this runner fails."""
    failures = []

    def expect(condition, message):
        if not condition:
            failures.append(message)

    def failed_checks(lines, parts=PARTS, smp=4, registers='xmm'):
        checks, _ = runner.check('\n'.join(lines) + '\n', parts, smp, registers)
        return sorted(name for name, passed in checks.items() if not passed)

    def without(line):
        return [entry for entry in GOOD if entry != line]

    expect(failed_checks(GOOD) == [], 'a good log passes')
    expect(failed_checks([START, *PASSES, FILE_PASS, LAST_FILE], [*PARTS, 'file']) == [],
           'a good log with the part file passes')
    expect(failed_checks([START, *PASSES, BUSY_PASS, SELF_PASS, FILE_PASS, LAST_ALL],
                         [*PARTS, 'busy', 'self', 'file']) == [],
           'a good log with every part passes')
    expect(failed_checks([START, *PASSES, SELF_PASS, LAST_FILE], [*PARTS, 'file']) == ['every_part_passed'],
           'another part than the one asked for fails')
    expect(failed_checks([START, LATE, PASSES[1], LAST_FAIL]) ==
           ['every_part_passed', 'last_line_passed', 'no_failure_line'], 'a late handler fails')
    expect(runner.check('\n'.join(GOOD), PARTS, 4, 'xmm')[1]['late_handlers'] == {'signal': 0, 'control': 7},
           'the late handlers are reported')
    expect(runner.program_arguments(PARTS, False) == '5 signal control', 'a late handler is not allowed by default')
    expect(runner.program_arguments(PARTS, True) == '5 late signal control', 'late comes before the parts')
    expect(failed_checks([START, *PASSES, BUSY_PASS.replace('2000', '256'), LAST_BUSY], [*PARTS, 'busy']) ==
           ['every_signal_taken'], 'too few rounds of the part busy fail')
    expect(failed_checks([START, *PASSES, BUSY_LATE, LAST_FAIL], [*PARTS, 'busy']) ==
           ['every_part_passed', 'last_line_passed', 'no_failure_line'], 'a late handler of the part busy fails')
    expect(set(runner.DEFAULT_PARTS) == {'signal', 'control', 'busy', 'file', 'threads'},
           'the parts self and cost are left out')

    def failed_threads(lines, smp=4):
        return failed_checks([START, *lines, THREADS_PASS, LAST_COST], ['threads'], smp)

    def placement(lines, smp=4):
        evidence = runner.check('\n'.join(lines), ['threads'], smp, 'xmm')[1]
        return evidence['threads_on_core'], evidence['cores_without_thread']

    def moved(cores):
        # The threads of the cores that are named run on another core.
        lines = THREADS
        for old, new in cores.items():
            lines = [line.replace(f' core {old} ', f' core {new} ') for line in lines]
        return lines

    unused, together = moved({0: 1}), moved({1: 0, 2: 0, 3: 0})
    lonely = [line.replace(' core 3 ', ' core 2 ') if i < 12 else line for i, line in enumerate(THREADS)]
    expect(failed_threads(THREADS) == [], 'threads on all cores pass')
    expect(placement(THREADS) == ({'0': 4, '1': 4, '2': 4, '3': 4}, []), 'the threads of all cores are reported')
    expect(failed_threads(unused) == [], 'a core without a thread passes')
    expect(placement(unused) == ({'1': 8, '2': 4, '3': 4}, [0]), 'a core without a thread is reported')
    expect(failed_threads(lonely) == [], 'a core with one thread passes')
    expect(placement(lonely) == ({'0': 4, '1': 4, '2': 7, '3': 1}, []), 'a core with one thread is reported')
    expect(failed_threads(together) == ['threads_on_several_cores'], 'all threads on one of four cores fail')
    expect(placement(together) == ({'0': 16}, [1, 2, 3]), 'the cores beside the only one in use are reported')
    expect(failed_threads(together, 1) == [], 'a run with one core passes')
    expect(placement(together, 1) == ({'0': 16}, []), 'the threads of a run with one core are reported')
    expect(failed_threads(THREADS[:-1]) == ['every_thread_reported'], 'a missing thread fails')
    expect(runner.check('\n'.join(GOOD), PARTS, 4, 'xmm')[1]['cores_without_thread'] == [],
           'a run without the part threads reports no core')
    expect(runner.count_threads('\n'.join(THREADS)) == {'0': 4, '1': 4, '2': 4, '3': 4}, 'the threads are counted')
    expect(failed_checks([START, *COST, LAST_COST], ['cost']) == [], 'a good log of the part cost passes')
    for line in COST[:2]:
        expect(failed_checks([START, *[entry for entry in COST if entry != line], LAST_COST], ['cost']) ==
               ['cost_reported'], f'a missing number fails: {line}')
    expect(runner.check('\n'.join(COST), ['cost'], 1, 'xmm')[1]['round_trip_ns']['with'] ==
           {'min': 4000, 'median': 4200, 'max': 95000}, 'the numbers are reported')
    expect(runner.use_kvm(['qemu', '-accel', 'tcg,thread=multi', '-smp', '1']) ==
           ['qemu', '-accel', 'kvm', '-smp', '1', '-cpu', 'host'], 'KVM uses the CPU of the host')
    expect(failed_checks(without(START)) == ['program_started', 'wanted_registers_checked'],
           'a program that did not start fails')

    good_ymm = [SAVE, START_YMM, *PASSES, LAST]
    expect(failed_checks(good_ymm, registers='ymm') == [], 'a good log with the YMM registers passes')
    expect(failed_checks(GOOD, registers='ymm') == ['wanted_registers_checked'],
           'half of the registers fail where all are wanted')
    expect(failed_checks(good_ymm) == ['wanted_registers_checked'], 'the YMM registers fail where XMM is wanted')
    expect(failed_checks([START_OLD, *PASSES, LAST]) == ['wanted_registers_checked'],
           'a program that does not name its registers fails')
    expect(failed_checks([START, *good_ymm], registers='ymm') == ['wanted_registers_checked'],
           'a program that has started twice fails')
    expect(runner.check('\n'.join(good_ymm), PARTS, 4, 'ymm')[1]['save_method'] ==
           ['XSAVE, groups x87, SSE and AVX (0x7), 832 bytes'], 'the line of the kernel is reported')
    expect(runner.wanted_registers(None, None, False) == 'xmm', 'the default CPU must report xmm')
    expect(runner.wanted_registers(None, 'Haswell', False) is None, 'another CPU needs --registers')
    expect(runner.wanted_registers(None, None, True) is None, 'KVM needs --registers')
    for registers in ('xmm', 'ymm'):
        expect(runner.wanted_registers(registers, 'Haswell', False) == registers, f'--registers {registers} is used')
    for line in PASSES:
        expect(failed_checks(without(line)) == ['every_part_passed'], f'a missing line fails: {line}')
    expect(failed_checks([START, PASSES[1], PASSES[0], LAST]) == ['every_part_passed'], 'a wrong order fails')
    expect(failed_checks([line.replace('signal signals=256', 'signal signals=255') for line in GOOD]) ==
           ['every_signal_taken'], 'a missing signal fails')
    expect(failed_checks(without(LAST)) == ['last_line_passed'], 'a missing last line fails')
    expect(failed_checks([START, *PASSES, LAST_FILE]) == ['last_line_passed'], 'a wrong number of parts fails')
    expect(failed_checks(GOOD + [FAIL]) == ['no_failure_line'], 'a FAIL line fails')
    for line in (PANIC, CRASH):
        expect(failed_checks(GOOD + [line]) == ['no_fatal_line'], f'a crash fails: {line}')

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
        raise SystemExit(f'xstate_boot_test: the mutant hangs: {name}')
    if result.returncode == 0:
        raise SystemExit(f'xstate_boot_test: mutation not caught: {name}')
    failures = [line for line in result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode != 1 or not failures or result.stderr:
        raise SystemExit(f'xstate_boot_test: the mutant does not run: {name}\n{result.stdout}{result.stderr}')
    return failures[0].removeprefix('FAIL ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each check can fail')
    parser.add_argument('--runner', type=Path, default=RUNNER, help='The runner to test (default: xstate_boot.py)')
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
                raise SystemExit(f'xstate_boot_test: "{name}" does not fit the runner')
            with tempfile.TemporaryDirectory(prefix='vali-xstate-boot-') as directory:
                mutant = Path(directory) / 'xstate_boot.py'
                mutant.write_text(source.replace(old, new))
                found = run_mutant(name, mutant)
            print(f'Rejected mutation: {name} ({found})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('xstate_boot_test: PASS')


if __name__ == '__main__':
    main()
