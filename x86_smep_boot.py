#!/usr/bin/env python3
"""Boot the SMEP self-test on QEMU and check that the kernel cannot run a program's memory.

The image comes from an AMD64 build directory configured with -DVALI_X86_SMEP_SELFTEST=ON,
after `make` and `make install_prepare`. The runner stages it as an EFI tree under --output and
boots QEMU q35 with an EDU device and one core. The EDU driver (testing/modules/edu-intx,
program-access.h) logs the address of one of its functions and raises an interrupt. Its handler
runs in kernel mode and calls that function.

--smep says what the CPU model has. The kernel must report the same (CpuSmepInitialize), so a
model that differs from what was expected fails the run. The same image must pass both:
- on:  the kernel stops at the first instruction of the function, in the driver's thread, and
       says that it ran program memory. That one line has the address, the error code and the
       instruction. The driver logs nothing more.
- off: the function runs and sets its flag, and the driver logs its PASS line.

A run that ends in another way is named: the kernel stopped for another reason, it hung without
a line, or the log ends before the call. Of the dump that follows the kernel's line, only the
line that says the kernel stopped is used. The registers and the stack depend on the build.

--check-log checks a saved serial log instead of booting.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

import x86_io_map_boot

SMEP = re.compile(r'CpuSmepInitialize: SMEP is (on|off),')
CALL = re.compile(r'EDU program access: the handler calls 0x([0-9a-f]+) next$')
RAN = re.compile(r'EDU program access: the kernel ran 0x([0-9a-f]+), and the flag is set$')
STOPPED = re.compile(r'EXECUTE_ACCESS_VIOLATION: kernel ran program memory: 0x([0-9a-f]+), 0x([0-9a-f]+), 0x([0-9a-f]+)$')
PANIC = 'DebugPanic(Scope 1)'
PASS = 'EDU INTx self-test: PASS'
FAILED = re.compile(r'EDU (?:program access|INTx self-test): FAILED[^\n]*|EDU INTx timeout[^\n]*')

# The error code of the fault: the page is present, and the access was an instruction fetch of
# the kernel (PAGE_FAULT_* in kernel/arch/x86/exceptions/exceptions.c).
ERROR_CODE = 0x11

# Seconds that the machine gets for the end once the driver has announced the call.
CALL_TIMEOUT = 20


def find(lines, pattern):
    """The lines that match, as (position, core, thread, match) tuples."""
    return [(position, core, thread, match) for position, core, thread, message in lines
            if (match := pattern.search(message))]


def is_finished(text):
    """Whether the log holds a line after which nothing more is expected."""
    return PANIC in text or PASS in text or FAILED.search(text) is not None


def check_stop(call, stops, ran, panics):
    """The problems of a run on a CPU with SMEP."""
    if ran:
        return ['the kernel ran the function of the driver, and SMEP did not stop it']
    if not stops:
        if panics:
            return ['the kernel stopped for another reason']
        return ['the kernel hung after the call without a line']
    problems = []
    position, core, thread, match = stops[0]
    address = int(call[3][1], 16)
    if len(stops) != 1:
        problems.append(f'the kernel reported {len(stops)} stops')
    if position < call[0]:
        problems.append('the kernel stopped before the driver announced the call')
    if int(match[1], 16) != address:
        problems.append(f'the kernel stopped at 0x{match[1]}, the function is at 0x{address:x}')
    if int(match[3], 16) != address:
        problems.append(f'the instruction was at 0x{match[3]}, not the first one of the function')
    if int(match[2], 16) != ERROR_CODE:
        problems.append(f'the error code was 0x{match[2]}, not 0x{ERROR_CODE:x}')
    if (core, thread) != (call[1], call[2]):
        problems.append(f'the interrupt came in thread {thread}, and the driver is thread {call[2]}')
    if not any(panic > position for panic, *_ in panics):
        problems.append('the kernel did not stop after its line')
    return problems


def check_ran(call, stops, ran, panics, passed):
    """The problems of a run on a CPU without SMEP."""
    if stops or panics:
        return ['the kernel stopped on a CPU without SMEP']
    if not ran:
        return ['the function did not run, and nothing says why']
    problems = []
    if len(ran) != 1 or ran[0][0] < call[0] or ran[0][3][1] != call[3][1]:
        problems.append('the line about the function does not fit the call')
    if not any(position > ran[0][0] for position, *_ in passed):
        problems.append('the driver did not log its PASS line after the call')
    return problems


def check_log(text, smep):
    """Checks a serial log. smep is "on" or "off". Returns the problems found and a summary."""
    lines = x86_io_map_boot.parse(text)
    states = [match[1] for *_, match in find(lines, SMEP)]
    calls = find(lines, CALL)
    stops, ran = find(lines, STOPPED), find(lines, RAN)
    panics, passed = find(lines, re.compile(re.escape(PANIC))), find(lines, re.compile(re.escape(PASS)))
    failures = FAILED.findall(text)
    summary = {'smep_of_the_kernel': states, 'function': calls[0][3][1] if calls else None,
               'kernel_stopped': [match[0] for *_, match in stops], 'function_ran': bool(ran), 'failures': failures}

    problems = [f'the driver reported: {failure}' for failure in failures]
    if states != [smep]:
        problems.append(f'the kernel reported SMEP {" and ".join(states) or "not at all"}, and the CPU should have it {smep}')
    if len(calls) != 1:
        if not calls and panics:
            problems.append('the kernel stopped before the call')
        elif not calls:
            problems.append('the log ends before the driver announced the call')
        else:
            problems.append(f'the driver announced {len(calls)} calls')
        return problems, summary
    if not failures:
        problems += (check_stop(calls[0], stops, ran, panics) if smep == 'on'
                     else check_ran(calls[0], stops, ran, panics, passed))
    return problems, summary


def qemu_command(args, esp, variables, serial):
    """One core, as the interrupt must come while the driver runs."""
    return [str(args.qemu), '-machine', 'q35', '-accel', 'tcg', *(['-cpu', args.cpu] if args.cpu else []),
            '-smp', '1', '-m', '1024', '-display', 'none', '-monitor', 'none', '-net', 'none', '-no-reboot',
            '-serial', f'file:{serial.as_posix()}',
            '-drive', f'if=pflash,format=raw,readonly=on,file={args.firmware.resolve().as_posix()}',
            '-drive', f'if=pflash,format=raw,file={variables.as_posix()}',
            '-drive', f'if=none,id=esp,format=raw,snapshot=on,file=fat:ro:{esp.as_posix()}',
            '-device', 'virtio-blk-pci,drive=esp,bootindex=1', '-device', 'edu']


def watch(serial, process, timeout, output):
    """Follows the log until the run is over or its time is up. Returns the log."""
    deadline = time.monotonic() + timeout
    announced = False
    while time.monotonic() < deadline:
        text = serial.read_text(errors='replace')
        if is_finished(text):
            # Give the kernel a moment to print lines that follow.
            time.sleep(2)
            break
        if process.poll() is not None:
            raise RuntimeError(f'QEMU exited ({process.returncode}); see {output}')
        if not announced and 'EDU program access: the handler calls' in text:
            announced = True
            deadline = time.monotonic() + CALL_TIMEOUT
        time.sleep(1)
    return serial.read_text(errors='replace')


def boot(args):
    output = args.output.resolve()
    output.mkdir(parents=True)
    esp, variables, serial = output / 'esp', output / 'vars.fd', output / 'serial.log'
    x86_io_map_boot.stage(args.build.resolve(), esp)
    shutil.copyfile(args.firmware_vars, variables)
    serial.write_text('')
    command = qemu_command(args, esp, variables, serial)
    (output / 'command.txt').write_text(subprocess.list2cmdline(command))
    with (output / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        try:
            return watch(serial, process, args.timeout, output)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--smep', choices=('on', 'off'), required=True, help='Whether the CPU model has SMEP')
    parser.add_argument('--cpu', metavar='MODEL', help='The CPU model of QEMU (default: its own, which has no SMEP)')
    parser.add_argument('--build', type=Path, help='AMD64 build directory with VALI_X86_SMEP_SELFTEST=ON')
    parser.add_argument('--firmware', type=Path, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, help='UEFI variables template, copied')
    parser.add_argument('--output', type=Path, help='New directory for the EFI tree, logs and results')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-x86_64'))
    parser.add_argument('--timeout', type=int, default=300, help='Seconds until the driver must have announced the call')
    parser.add_argument('--check-log', type=Path, help='Check a saved serial log instead of booting')
    args = parser.parse_args()
    if args.check_log:
        text = args.check_log.read_text(errors='replace')
    elif args.build and args.firmware and args.firmware_vars and args.output:
        text = boot(args)
    else:
        parser.error('a boot needs --build, --firmware, --firmware-vars and --output')

    problems, summary = check_log(text, args.smep)
    result = {'pass': not problems, 'problems': problems, 'cpu': args.cpu, 'smep': args.smep, **summary}
    if not args.check_log:
        (args.output / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if problems:
        print('x86 SMEP self-test: FAILED', flush=True)
        sys.exit(1)
    print('x86 SMEP self-test: PASS', flush=True)


if __name__ == '__main__':
    main()
