#!/usr/bin/env python3
"""Check the log parsing of x86_smep_boot.py without QEMU.

This script gives the runner logs built by hand: the two good runs must pass, and a log with
one thing wrong must fail with the problem that is about it. It also looks for the texts of
the lines in the sources that write them, and checks that the self-test needs a build option.
With --mutation-check it changes a copy of the runner in one place at a time. Every changed
copy must fail one of these tests.

The time limits are checked with a made-up clock, and the result and the exit code of a run
with --check-log.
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
ROOT = TESTING.parent
RUNNER = TESTING / 'x86_smep_boot.py'
TIMEOUT = 60
sys.path.insert(0, str(TESTING))
sys.dont_write_bytecode = True

ON = '000000012 [debug-0-0] CpuSmepInitialize: SMEP is on, the kernel cannot run the pages of a program'
OFF = '000000012 [debug-0-0] CpuSmepInitialize: SMEP is off, the CPU does not have it'
START = '000004100 [warn-0-91] EDU INTx self-test: starting'
CALL = '000004400 [warn-0-91] EDU program access: the handler calls 0x80000010d0 next'
STOP = ('000004601 [error-0-91] edu-intx: EXECUTE_ACCESS_VIOLATION: kernel ran program memory: '
        '0x80000010d0, 0x11, 0x80000010d0')
FAULT = '000004601 [error-0-91] page fault exception ocurred, error-code: 17, at address: 0x80000010d0'
PANIC = '000004601 [error-0-91] DebugPanic(Scope 1)'
FATAL = '000004601 [error-0-91] FATAL EXCEPTION OCCURRED'
RAN = '000004602 [warn-0-91] EDU program access: the kernel ran 0x80000010d0, and the flag is set'
PASS = '000004610 [warn-0-91] EDU INTx self-test: PASS (32 device-generated interrupts)'
NO_FINISH = '000009601 [error-0-91] EDU program access: FAILED the handler did not finish'
CORES = '000004300 [error-0-91] EDU program access: FAILED the machine has 4 cores, the test needs one'
TEST_FAILED = '000004620 [error-0-91] EDU INTx self-test: FAILED status=1 cleanup=0 count=33'
LOST = '000004620 [error-0-91] EDU INTx timeout: pending=1 identification=10000ed'

STOPPED_RUN = [ON, START, CALL, STOP, FAULT, PANIC, FATAL]
RAN_RUN = [OFF, START, CALL, RAN, PASS]

# (name, lines, SMEP of the CPU, a text of the problem)
BAD_RUNS = (
    ('the function ran although SMEP is on', [ON, START, CALL, RAN, PASS], 'on', 'SMEP did not stop it'),
    ('the kernel stopped although SMEP is off', [OFF, *STOPPED_RUN[1:]], 'off', 'stopped on a CPU without SMEP'),
    ('the model has no SMEP', RAN_RUN, 'on', 'reported SMEP off, and the CPU should have it on'),
    ('the model has SMEP', STOPPED_RUN, 'off', 'reported SMEP on, and the CPU should have it off'),
    ('the kernel says off and stops', [OFF, *STOPPED_RUN[1:]], 'on', 'reported SMEP off'),
    ('the kernel says on and runs it', [ON, *RAN_RUN[1:]], 'off', 'reported SMEP on'),
    ('no line about SMEP', STOPPED_RUN[1:], 'on', 'reported SMEP not at all'),
    ('two lines about SMEP', [ON, *STOPPED_RUN], 'on', 'reported SMEP on and on'),
    ('stopped for another reason', [ON, START, CALL, FAULT, PANIC, FATAL], 'on', 'stopped for another reason'),
    ('hung without a line', [ON, START, CALL], 'on', 'hung after the call without a line'),
    ('hung without SMEP', [OFF, START, CALL], 'off', 'did not run, and nothing says why'),
    ('cut off before the call', [ON, START], 'on', 'ends before the driver announced the call'),
    ('stopped before the call', [ON, START, PANIC], 'on', 'the kernel stopped before the call'),
    ('two calls', [ON, START, CALL, *STOPPED_RUN[2:]], 'on', 'announced 2 calls'),
    ('two stops', [*STOPPED_RUN[:4], STOP, *STOPPED_RUN[4:]], 'on', 'reported 2 stops'),
    ('the stop comes first', [ON, START, STOP, CALL, PANIC], 'on', 'before the driver announced the call'),
    ('another address', [line.replace('memory: 0x80000010d0', 'memory: 0x80000020d0') for line in STOPPED_RUN], 'on',
     'stopped at 0x80000020d0, the function is at 0x80000010d0'),
    ('a later instruction', [line.replace('0x11, 0x80000010d0', '0x11, 0x80000010d4') for line in STOPPED_RUN], 'on',
     'not the first one of the function'),
    ('another error code', [line.replace(' 0x11,', ' 0x10,') for line in STOPPED_RUN], 'on', 'error code was 0x10'),
    ('another thread', [line.replace('error-0-91] edu', 'error-0-55] edu') for line in STOPPED_RUN], 'on', 'came in thread 55'),
    ('no memory of a program', [line.replace('program memory', 'memory that is no code') for line in STOPPED_RUN], 'on',
     'stopped for another reason'),
    ('goes on after the stop', STOPPED_RUN[:5], 'on', 'did not stop after its line'),
    ('another function ran', [line.replace('ran 0x80000010d0', 'ran 0x80000020d0') for line in RAN_RUN], 'off',
     'does not fit the call'),
    ('the function ran before the call', [OFF, START, RAN, CALL, PASS], 'off', 'does not fit the call'),
    ('no PASS line', RAN_RUN[:-1], 'off', 'did not log its PASS line'),
    ('the handler did not finish', [OFF, START, CALL, NO_FINISH], 'off', 'FAILED the handler did not finish'),
    ('more than one core', [ON, START, CORES], 'on', 'the machine has 4 cores'),
    # Each of these breaks one half of a check that looks at two things.
    ('the kernel stops after the function, without its line', [*RAN_RUN, PANIC], 'off', 'stopped on a CPU without SMEP'),
    ('the line of the stop without a stop', [*RAN_RUN[:3], STOP, *RAN_RUN[3:]], 'off', 'stopped on a CPU without SMEP'),
    ('the kernel stops before its line', [ON, START, CALL, PANIC, STOP], 'on', 'did not stop after its line'),
    ('another fatal scope', [line.replace('Scope 1)', 'Scope 3)') for line in STOPPED_RUN], 'on', 'did not stop after its line'),
    ('another core', [line.replace('error-0-91] edu', 'error-2-91] edu') for line in STOPPED_RUN], 'on', 'the interrupt came in'),
    ('the page was missing and written', [line.replace(' 0x11,', ' 0x3,') for line in STOPPED_RUN], 'on', 'error code was 0x3'),
    ('the function ran twice', [*RAN_RUN[:4], RAN, PASS], 'off', 'does not fit the call'),
    ('PASS before the function ran', [OFF, START, CALL, PASS, RAN], 'off', 'did not log its PASS line'),
    ('the self-test failed', [*RAN_RUN, TEST_FAILED], 'off', 'FAILED status=1'),
    ('an interrupt got lost', [*RAN_RUN, LOST], 'off', 'EDU INTx timeout'),
)

# The texts of the lines, and the files that write them.
SOURCES = (
    ('kernel/arch/x86/cpu/cpu.c', ('"CpuSmepInitialize: SMEP is on,', '"CpuSmepInitialize: SMEP is off,')),
    ('kernel/arch/x86/exceptions/exceptions.c', ('EXECUTE_ACCESS_VIOLATION: kernel ran %s: 0x%', '"program memory"',
                                                 '#define PAGE_FAULT_PRESENT  0x1 ', '#define PAGE_FAULT_FETCH    0x10 ')),
    ('kernel/debug.c', ('"DebugPanic(Scope %', )),
    ('kernel/include/debug.h', ('#define FATAL_SCOPE_KERNEL        \t0x00000001', )),
    ('testing/modules/edu-intx/program-access.c', ('the handler calls 0x%llx next"', 'the kernel ran 0x%llx, and the flag is set"',
                                                   'EDU program access: FAILED')),
    ('testing/modules/edu-intx/main.c', ('"EDU INTx self-test: PASS', '"EDU INTx self-test: FAILED', '"EDU INTx timeout: ', 'NEVER COPY THIS')),
    ('CMakeLists.txt', ('option(VALI_X86_SMEP_SELFTEST', )),
    ('testing/modules/edu-intx/CMakeLists.txt', ('if (VALI_X86_SMEP_SELFTEST)\n', )),
)

# (name, text in the runner, replacement)
MUTATIONS = (
    ('SMEP line ignored', 'if states != [smep]:', 'if False:'),
    ('a function that ran is accepted', '    if ran:\n', '    if False:\n'),
    ('a hang is accepted', "        return ['the kernel hung after the call without a line']", '        return []'),
    ('another reason is accepted', "            return ['the kernel stopped for another reason']", '            return []'),
    ('a second stop is accepted', 'if len(stops) != 1:', 'if False:'),
    ('a stop before the call is accepted', 'if position < call[0]:', 'if False:'),
    ('the address is ignored', 'if int(match[1], 16) != address:', 'if False:'),
    ('the instruction is ignored', 'if int(match[3], 16) != address:', 'if False:'),
    ('the error code is ignored', 'if int(match[2], 16) != ERROR_CODE:', 'if False:'),
    ('the thread is ignored', 'if (core, thread) != (call[1], call[2]):', 'if False:'),
    ('a kernel that goes on is accepted', 'if not any(panic > position for panic, *_ in panics):', 'if False:'),
    ('a stop without SMEP is accepted', '    if stops or panics:\n', '    if False:\n'),
    ('a function that did not run is accepted', "        return ['the function did not run, and nothing says why']", '        return []'),
    ('the address of the function that ran is ignored', ' or ran[0][3][1] != call[3][1]', ''),
    ('the order of the function that ran is ignored', ' or ran[0][0] < call[0]', ''),
    ('PASS line not needed', 'if not any(position > ran[0][0] for position, *_ in passed):', 'if False:'),
    ('failures of the driver ignored', "[f'the driver reported: {failure}' for failure in failures]", '[]'),
    ('a log without a call is accepted', 'if len(calls) != 1:', 'if len(calls) > 1:'),
    ('a second call is accepted', 'if len(calls) != 1:', 'if not calls:'),
    ('more than one core', "'-smp', '1'", "'-smp', '4'"),
    ('the CPU model is ignored', "*(['-cpu', args.cpu] if args.cpu else [])", "*[]"),
    ('the run does not end at a stop', 'return PANIC in text or PASS', 'return PASS'),
    ('a stop without its line is accepted when SMEP is off', '    if stops or panics:\n', '    if stops:\n'),
    ('a line without a stop is accepted when SMEP is off', '    if stops or panics:\n', '    if panics:\n'),
    ('a stop before the line is accepted', 'if not any(panic > position for panic, *_ in panics):', 'if not panics:'),
    ('every fatal scope counts as a stop', "PANIC = 'DebugPanic(Scope 1)'", "PANIC = 'DebugPanic(Scope '"),
    ('the core is ignored', 'if (core, thread) != (call[1], call[2]):', 'if thread != call[2]:'),
    ('only the present bit counts', 'if int(match[2], 16) != ERROR_CODE:', 'if not int(match[2], 16) & 0x01:'),
    ('a second run of the function is accepted', 'if len(ran) != 1 or ran', 'if ran'),
    ('a PASS line before the function ran is accepted', 'if not any(position > ran[0][0] for position, *_ in passed):',
     'if not passed:'),
    ('a failed self-test is ignored', '(?:program access|INTx self-test): FAILED', '(?:program access): FAILED'),
    ('a lost interrupt is ignored', r'|EDU INTx timeout[^\n]*', ''),
    ('no short limit after the call', 'deadline = time.monotonic() + CALL_TIMEOUT', 'pass'),
    ('the short limit begins again at every look', 'announced = True', 'pass'),
    ('a QEMU that ended is not seen', '        if process.poll() is not None:\n            raise', '        if False:\n            raise'),
    ('a failed run has the exit code of a good one', '        sys.exit(1)\n', '        pass\n'),
    ('the result says that every run passed', "'pass': not problems", "'pass': True"),
)


def load(path):
    spec = importlib.util.spec_from_file_location('x86_smep_boot_under_test', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Clock:
    """Stands in for the time module. A wait that never ends stops the test."""

    def __init__(self):
        self.now = 0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds
        if self.now > 1000:
            raise TimeoutError('the wait never ends')


class Machine:
    """Stands in for the serial log and for QEMU. steps has the lines that appear at a time, and
    ends is when QEMU exits by itself."""

    def __init__(self, clock, steps, ends=None):
        self.clock, self.steps, self.ends, self.returncode = clock, steps, ends, 1

    def read_text(self, errors):
        return '\n'.join(line for time, lines in self.steps if time <= self.clock.now for line in lines)

    def poll(self):
        return self.returncode if self.ends is not None and self.clock.now >= self.ends else None


def watch(runner, steps, ends=None):
    """Follows a machine with a limit of 300 seconds. Returns the seconds it took, or the error."""
    runner.time = Clock()
    machine = Machine(runner.time, steps, ends)
    try:
        runner.watch(machine, machine, 300, 'output')
    except (RuntimeError, TimeoutError) as error:
        return str(error)
    return runner.time.now


def run_main(runner, lines, smep):
    """Runs the whole runner on a saved log. Returns the exit code and what it says about the run."""
    output = io.StringIO()
    with tempfile.TemporaryDirectory(prefix='vali-x86-smep-log-') as directory:
        log = Path(directory) / 'serial.log'
        log.write_text('\n'.join(lines) + '\n')
        arguments, sys.argv = sys.argv, ['x86_smep_boot.py', '--smep', smep, '--check-log', str(log)]
        code = 0
        try:
            with contextlib.redirect_stdout(output):
                runner.main()
        except SystemExit as end:
            code = end.code
        finally:
            sys.argv = arguments
    result, _ = json.JSONDecoder().raw_decode(output.getvalue())
    return code, result['pass'], output.getvalue().splitlines()[-1]


def find_failures(runner):
    failures = []

    def expect(condition, name):
        if not condition:
            failures.append(name)

    for name, lines, smep in (('a CPU with SMEP', STOPPED_RUN, 'on'), ('a CPU without SMEP', RAN_RUN, 'off')):
        problems, _ = runner.check_log('\n'.join(lines) + '\n', smep)
        expect(not problems, f'the good run on {name}: {problems}')
    for name, lines, smep, text in BAD_RUNS:
        try:
            problems, _ = runner.check_log('\n'.join(lines) + '\n', smep)
        except (IndexError, TypeError) as error:
            problems = [repr(error)]
        expect(any(text in problem for problem in problems), f'{name}: {problems}')

    for lines, finished in ((STOPPED_RUN[:4], False), ([ON, PANIC], True), (RAN_RUN[:4], False), (RAN_RUN, True),
                            ([NO_FINISH], True)):
        expect(runner.is_finished('\n'.join(lines)) == finished, f'finished after: {lines[-1]}')

    expect(run_main(runner, STOPPED_RUN, 'on') == (0, True, 'x86 SMEP self-test: PASS'), 'the result of a good run')
    expect(run_main(runner, STOPPED_RUN[:3], 'on') == (1, False, 'x86 SMEP self-test: FAILED'), 'the result of a bad run')

    # A hang after the call ends the run 20 seconds later, and a boot that never comes there
    # after 300. A finished run gets two seconds for the lines that follow.
    expect(watch(runner, [(0, [ON]), (50, [START, CALL])]) in (70, 71), 'the limit after the call')
    expect(watch(runner, [(0, [ON]), (50, [START])]) in (300, 301), 'the limit without a call')
    expect(watch(runner, [(0, [ON]), (50, STOPPED_RUN[1:])]) in (52, 53), 'the end at a stop')
    expect('QEMU exited (1)' in str(watch(runner, [(0, [ON])], ends=30)), 'a QEMU that ends by itself')

    arguments = argparse.Namespace(qemu='qemu', cpu='IvyBridge', firmware=Path('/code.fd'))
    command = ' '.join(runner.qemu_command(arguments, Path('/esp'), Path('/vars.fd'), Path('/serial.log')))
    expect(' -smp 1 ' in command and ' -cpu IvyBridge ' in command and command.endswith(' -device edu'), 'the command of QEMU')
    arguments.cpu = None
    expect('-cpu' not in ' '.join(runner.qemu_command(arguments, Path('/esp'), Path('/vars.fd'), Path('/s'))),
           'the default CPU of QEMU')

    for path, texts in SOURCES:
        source = (ROOT / path).read_text()
        for text in texts:
            expect(text in source, f'{path} has the text: {text!r}')
    # Without the option the driver must not hold any of this.
    handler = (ROOT / 'testing/modules/edu-intx/main.c').read_text()
    plain = re.sub(r'#if defined\(EDU_PROGRAM_ACCESS\)\n.*?(?:#else\n(.*?))?#endif\n', r'\1', handler, flags=re.S)
    expect('ProgramAccess' not in plain and 'ProgramFunction' not in plain, 'main.c keeps the access behind the option')
    return failures


def run_mutant(name, mutant):
    """Returns the first test that a changed copy of the runner fails. A copy that hangs or
    does not run says nothing about the tests, so it ends the script."""
    try:
        result = subprocess.run([sys.executable, '-B', __file__, '--runner', str(mutant)], capture_output=True,
                                text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_smep_boot_test: the mutant hangs: {name}')
    if result.returncode == 0:
        raise SystemExit(f'x86_smep_boot_test: mutation not caught: {name}')
    failures = [line for line in result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode != 1 or not failures or result.stderr:
        raise SystemExit(f'x86_smep_boot_test: the mutant does not run: {name}\n{result.stdout}{result.stderr}')
    return failures[0].removeprefix('FAIL ')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each check can fail')
    parser.add_argument('--runner', type=Path, default=RUNNER, help='The runner to test (default: x86_smep_boot.py)')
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
                raise SystemExit(f'x86_smep_boot_test: "{name}" does not fit the runner')
            with tempfile.TemporaryDirectory(prefix='vali-x86-smep-boot-') as directory:
                mutant = Path(directory) / 'x86_smep_boot.py'
                mutant.write_text(source.replace(old, new))
                print(f'Rejected mutation: {name} ({run_mutant(name, mutant)[:110]})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('x86_smep_boot_test: PASS')


if __name__ == '__main__':
    main()
