#!/usr/bin/env python3
"""Check the log parsing of crashreport_boot.py without QEMU.

This script gives the functions of the runner logs built by hand: the log of a good run must
pass, and a log with one thing wrong must fail the check that is about it. It also looks for
the lines in the sources that write them. With --mutation-check it changes a copy of the
runner in one place at a time. Every changed copy must fail one of these tests.
"""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

TESTING = Path(__file__).resolve().parent
ROOT = TESTING.parent
RUNNER = TESTING / 'crashreport_boot.py'
TIMEOUT = 60
sys.path.insert(0, str(TESTING))
sys.dont_write_bytecode = True

CORES = [f'000000300 [warn-{core}-0] CpuCoreStart {core} is online' for core in (1, 2, 3)]
START = '[notice-1-101] crashreport: ending with fault'
CRASH = '[error-1-12] crashreport.dll: Crashed in module crashreport.dll, at offset 0x1040 (0x400000001040) with reason 8'
OWN = [f'[error-1-12] {i}: At offset 0x10{i}0 in module crashreport.dll (0x4000000010{i}0)' for i in range(3)]
OTHER = '[error-1-12] 3: usched_execute+1f in module c.dll'
END = '[error-1-12] __DoStackTrace end of stack trace'
LAST = '[error-1-101] Received signal 8 (Invalid memory access (segmentation fault)). Terminating application'
GOOD = [*CORES, START, CRASH, *OWN, OTHER, END, LAST]

ABORT = [line.replace('ending with fault', 'ending with abort').replace('module crashreport.dll, at', 'module c.dll, at')
         .replace('reason 8', 'reason 5').replace('signal 8', 'signal 5') for line in GOOD]

# A line that must fail one check wherever it comes: (name, line, check).
BAD_LINES = (
    ('stack not mapped', '[error-1-12] __DoStackTrace failed to map thread stack: 3', 'nothing_refused'),
    ('no stack pointer', '[error-1-12] HandleProcessCrashReport failed to load user stack value: 0x0', 'nothing_refused'),
    ('report refused', '[error-1-101] __CrashHandler: processd refused the crash report: 3', 'nothing_refused'),
    ('report not written', '[error-1-12] sys_process_report_crash_invocation failed to write the crash report of process '
     '9: 1', 'nothing_refused'),
    ('error line of the kernel', '[error-1-12] ScMapThreadMemoryRegion: thread 101 has no memory at its stack pointer '
     '0x4001', 'nothing_refused'),
    ('second trace', END, 'trace_is_complete'),
    ('crash of another program', CRASH.replace('crashreport.dll: ', 'netd.dll: '), 'one_crash_in_the_right_module'),
    ('crash outside of a module', '[error-1-12] a.dll: Crashed at address 0x0 with reason 8  [lookup failed]',
     'no_failure_line'),
    ('failure of the program', '[error-1-101] crashreport: FAIL the program still runs', 'no_failure_line'),
    ('panic', '[error-0-9] DebugPanic(Scope 1)', 'no_fatal_line'),
)

# The texts of the lines, and the files that write them.
SOURCES = (
    ('services/processd/debugger/debugger.c', ('Crashed in module %ms, at offset', ': At offset 0x', '+%x in module %ms',
                                               '__DoStackTrace end of stack trace', '__DoStackTrace failed to map',
                                               'HandleProcessCrashReport failed to load')),
    ('services/processd/requests.c', ('failed to write the crash report',)),
    ('librt/libc/signal/signal.c', ('__CrashHandler: processd refused', 'Terminating application')),
    ('kernel/api/memory.c', ('ScMapThreadMemoryRegion: thread %u has no memory at its stack pointer',)),
    ('kernel/memory/space/map.c', ('__GetAndVerifyPhysicalMapping offset',)),
    ('librt/libc/include/signal.h', ('#define SIGABRT     5 ', '#define SIGSEGV     8 ')),
    ('testing/target/crashreport/crashreport.c', ('crashreport: ending with %s',)),
)

# (name, text in the runner, replacement)
MUTATIONS = (
    ('module of the crash ignored', "('crashreport.dll', module, str(number))]", "('crashreport.dll', crashes[0][1], str(number))]"),
    ('a trace without the calls accepted', "trace.count('crashreport.dll') >= OWN_CALLS", "len(trace) >= OWN_CALLS"),
    ('two calls are enough', 'OWN_CALLS = 3', 'OWN_CALLS = 2'),
    ('end of the trace not needed', 'text.count(TRACE_END) == 1', 'True'),
    ('refused report accepted', "not evidence['refused']", 'True'),
    ('failure line accepted', "not evidence['failures']", 'True'),
    ('fatal line accepted', "not evidence['fatal_lines']", 'True'),
    ('way to end ignored', 'STARTED.findall(text) == [ending]', 'True'),
    ('cores ignored', "evidence['cores_online'] == smp", 'True'),
    ('run without an end', 'LAST_LINE.search(text) is not None', 'False'),
)


def load(path):
    spec = importlib.util.spec_from_file_location('crashreport_boot_under_test', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def find_failures(runner):
    failures = []

    def expect(condition, name):
        if not condition:
            failures.append(name)

    def expect_only(lines, check, name, ending='fault', smp=4):
        checks, _ = runner.check('\n'.join(lines), ending, smp)
        expect([key for key, value in checks.items() if not value] == ([check] if check else []), name)

    expect_only(GOOD, None, 'a good fault run passes')
    expect_only(ABORT, None, 'a good abort run passes', 'abort')
    expect_only(GOOD, 'every_core_online', 'a missing core is found', smp=8)
    for name, line, check in BAD_LINES:
        expect_only(GOOD[:-1] + [line] + GOOD[-1:], check, name)
    expect_only([line for line in GOOD if line != END], 'trace_is_complete', 'a trace that stops')
    expect_only([line for line in GOOD if line != OWN[1]], 'trace_has_the_calls', 'a trace with a call missing')
    expect_only([line.replace('module crashreport.dll, at', 'module c.dll, at') for line in GOOD],
                'one_crash_in_the_right_module', 'a crash in another module')
    checks, _ = runner.check('\n'.join(GOOD), 'abort', 4)
    expect(not checks['program_ended_as_asked'], 'the wrong way to end is found')
    expect(not runner.is_finished('\n'.join(GOOD[:-1])), 'a report without the last line is not finished')
    for line in (LAST, BAD_LINES[-2][1], BAD_LINES[-1][1]):
        expect(runner.is_finished(line), f'the run is finished after: {line}')
    for path, texts in SOURCES:
        source = (ROOT / path).read_text()
        for text in texts:
            expect(text in source, f'{path} has the text: {text}')
    return failures


def run_mutant(name, mutant):
    """Returns the first test that a changed copy of the runner fails. A copy that hangs or
    does not run says nothing about the tests, so it ends the script."""
    try:
        result = subprocess.run([sys.executable, '-B', __file__, '--runner', str(mutant)], capture_output=True,
                                text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'crashreport_boot_test: the mutant hangs: {name}')
    if result.returncode == 0:
        raise SystemExit(f'crashreport_boot_test: mutation not caught: {name}')
    failures = [line for line in result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode != 1 or not failures or result.stderr:
        raise SystemExit(f'crashreport_boot_test: the mutant does not run: {name}\n{result.stdout}{result.stderr}')
    return failures[0].removeprefix('FAIL ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each check can fail')
    parser.add_argument('--runner', type=Path, default=RUNNER, help='The runner to test (default: crashreport_boot.py)')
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
                raise SystemExit(f'crashreport_boot_test: "{name}" does not fit the runner')
            with tempfile.TemporaryDirectory(prefix='vali-crashreport-boot-') as directory:
                mutant = Path(directory) / 'crashreport_boot.py'
                mutant.write_text(source.replace(old, new))
                print(f'Rejected mutation: {name} ({run_mutant(name, mutant)})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('crashreport_boot_test: PASS')


if __name__ == '__main__':
    main()
