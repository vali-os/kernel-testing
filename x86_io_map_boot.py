#!/usr/bin/env python3
"""Boot the x86 I/O map self-test on QEMU and check that the fault path ran.

The image comes from an AMD64 build directory configured with
-DVALI_X86_IO_MAP_SELFTEST=ON and VALI_ENABLE_KERNEL_TRACE=ON (the default),
after `make` and `make install_prepare`. The runner stages BOOTX64.EFI and
kernel.mos, initrd.mos and phoenix.mos of deploy/hdd/boot in an EFI tree under
--output, as testing/interrupt_qemu_test.py expects them, and boots it with
an rtl8139 that has a known MAC address.

The driver (testing/modules/io-map) starts one spinning thread per core,
acquires the rtl8139's I/O ports on its own thread, and lets the spinning
threads read the six MAC ports. A thread on another core still has the old
I/O map in its core's TSS, so its first read takes a general protection
fault, and the kernel copies the map and runs the read again
(TssUpdateOnFault in kernel/arch/x86/interrupts/tss.c). The run passes when:
- the driver logs its PASS line and no FAILED line,
- every spinning thread read the MAC address the runner gave QEMU,
- at least one "TssUpdateOnFault: copied the I/O map" line comes from a
  spinning thread, on that thread's core, and that core is not the one that
  acquired the ports,
- no copy line comes before the acquire line, and
- the kernel reported no general protection fault (": FAULT: ").

Every serial line starts with "<ms> [<level>-<core>-<thread>]", where thread
is the kernel's handle of the thread that logged it, so the runner can tell
which thread and core each line comes from.

--check-log checks a saved serial log instead of booting. --mutation-check
changes a passing log in ways the checks must catch.
"""
import argparse
import json
import re
from pathlib import Path
import shutil
import subprocess
import sys
import time

DEFAULT_MAC = '52:54:00:49:4f:4d'

LINE = re.compile(r'^(\d{9}) \[(\w+)-(\d+)-(\d+)\] (.*)$')
SPINNING = re.compile(r'IO map self-test: thread (\d+) spinning$')
ACQUIRED = re.compile(r'IO map self-test: acquired ports 0x([0-9a-f]+)\+(\d+) on this core, '
                      r'(\d+) threads read them now$')
READ = re.compile(r'IO map self-test: thread (\d+) read ([0-9a-f]{2}(?::[0-9a-f]{2}){5})$')
PASS = re.compile(r'IO map self-test: PASS \((\d+) threads read the ports\)')
FAILED = 'IO map self-test: FAILED'
COPIED = 'TssUpdateOnFault: copied the I/O map into the TSS'
# The kernel's line for a general protection fault it hands to the process
# (__HandleGeneralProtectionFault in kernel/arch/x86/interrupts/exceptions.c).
FAULT = ': FAULT: 0x'


def parse(text):
    """Returns the serial lines as (position, core, thread, message) tuples."""
    lines = []
    for position, raw in enumerate(text.splitlines()):
        match = LINE.match(raw)
        if match:
            lines.append((position, int(match[3]), int(match[4]), match[5]))
    return lines


def check_log(text, mac, cpus):
    """Checks a serial log. Returns the problems found and a summary."""
    problems = []
    lines = parse(text)
    spinning = {}
    reads = {}
    acquired = None
    copies = []
    passed = None
    for position, core, thread, message in lines:
        match = SPINNING.search(message)
        if match:
            spinning[int(match[1])] = (core, thread)
            continue
        match = ACQUIRED.search(message)
        if match:
            if acquired is not None:
                problems.append('more than one acquire line')
            acquired = (position, core, thread, int(match[3]))
            continue
        match = READ.search(message)
        if match:
            reads[int(match[1])] = (core, thread, match[2])
            continue
        match = PASS.search(message)
        if match:
            passed = int(match[1])
            continue
        if COPIED in message:
            copies.append((position, core, thread))

    if FAILED in text:
        problems.append('the driver logged a FAILED line')
    if FAULT in text:
        problems.append('the kernel reported a general protection fault to a process')
    if passed is None:
        problems.append('no PASS line from the driver')
    if acquired is None:
        problems.append('no acquire line from the driver')
        return problems, {}

    _, grant_core, _, count = acquired
    if count != cpus or len(spinning) != cpus:
        problems.append(f'expected {cpus} spinning threads, the driver started {count} '
                        f'and {len(spinning)} logged that they spin')
    if passed is not None and passed != count:
        problems.append(f'the PASS line names {passed} threads, the acquire line {count}')

    for index, (core, thread) in sorted(spinning.items()):
        if index not in reads:
            problems.append(f'thread {index} logged no read')
            continue
        read_core, read_thread, value = reads[index]
        if (read_core, read_thread) != (core, thread):
            problems.append(f'thread {index} read on core {read_core} thread {read_thread}, '
                            f'but it spun on core {core} thread {thread}')
        if value != mac:
            problems.append(f'thread {index} read {value}, the device has {mac}')

    spinner_of = {thread: (index, core) for index, (core, thread) in spinning.items()}
    other_core = []
    for position, core, thread in copies:
        if position < acquired[0]:
            problems.append(f'a copy line (core {core} thread {thread}) comes before the acquire line')
        if thread in spinner_of and spinner_of[thread][1] == core and core != grant_core:
            other_core.append(spinner_of[thread][0])
    if not other_core:
        problems.append(f'no spinning thread on a core other than {grant_core} took the fault path')

    summary = {
        'grant_core': grant_core,
        'threads': {index: {'core': core, 'thread': thread} for index, (core, thread) in spinning.items()},
        'copies': [{'core': core, 'thread': thread} for _, core, thread in copies],
        'threads_on_other_cores': sorted({index for index, (core, _) in spinning.items() if core != grant_core}),
        'threads_that_took_the_fault_path': sorted(other_core),
    }
    return problems, summary


def __replace_lines(text, pattern, change):
    out = []
    for raw in text.splitlines():
        out.append(change(raw) if pattern in raw else raw)
    return '\n'.join(out) + '\n'


def __drop_lines(text, pattern):
    return '\n'.join(raw for raw in text.splitlines() if pattern not in raw) + '\n'


def __move_copies_to_grant_core(text):
    lines = parse(text)
    grant = next(core for _, core, _, message in lines if ACQUIRED.search(message))
    return re.sub(r'\[(\w+)-\d+-(\d+)\] (' + re.escape(COPIED) + ')',
                  lambda match: f'[{match[1]}-{grant}-{match[2]}] {match[3]}', text)


def __copies_from_other_thread(text):
    return re.sub(r'\[(\w+)-(\d+)-\d+\] (' + re.escape(COPIED) + ')',
                  lambda match: f'[{match[1]}-{match[2]}-999999] {match[3]}', text)


def __copy_before_acquire(text):
    copy = next(raw for raw in text.splitlines() if COPIED in raw)
    lines = text.splitlines()
    index = next(i for i, raw in enumerate(lines) if ACQUIRED.search(raw))
    lines.insert(index, copy)
    return '\n'.join(lines) + '\n'


def __wrong_byte(text):
    return re.sub(r'(IO map self-test: thread 0 read [0-9a-f:]{15})[0-9a-f]{2}',
                  lambda match: match[1] + 'ff', text, count=1)


MUTATIONS = (
    ('no copy line', lambda text: __drop_lines(text, COPIED)),
    ('every copy on the core that acquired the ports', __move_copies_to_grant_core),
    ('copies from a thread that is not a spinning thread', __copies_from_other_thread),
    ('a copy before the acquire', __copy_before_acquire),
    ('a wrong MAC byte', __wrong_byte),
    ('a thread without a read line', lambda text: __drop_lines(text, 'IO map self-test: thread 0 read')),
    ('a general protection fault reported to the process',
     lambda text: text + '000099999 [error-1-77] io-map.dll: FAULT: 0x0, 0x8000001000, 0x8000002000\n'),
    ('no PASS line', lambda text: __drop_lines(text, 'IO map self-test: PASS')),
    ('a FAILED line', lambda text: text + '000099999 [error-0-12] IO map self-test: FAILED status=1 cleanup=0\n'),
    ('one thread too few', lambda text: __drop_lines(text, 'IO map self-test: thread 1 spinning')),
)


def mutation_check(text, mac, cpus):
    problems, _ = check_log(text, mac, cpus)
    if problems:
        raise RuntimeError(f'The log for the mutation check does not pass: {problems}')
    for reason, change in MUTATIONS:
        mutant = change(text)
        if mutant == text:
            raise RuntimeError(f'The mutation changed nothing: {reason}')
        problems, _ = check_log(mutant, mac, cpus)
        if not problems:
            raise RuntimeError(f'Undetected regression: {reason}')
        print(f'Rejected mutation: {reason} ({problems[0]})', flush=True)
    print(f'{len(MUTATIONS)} mutations rejected', flush=True)


def stage(build, esp):
    boot = build / 'deploy' / 'hdd' / 'boot'
    (esp / 'EFI' / 'BOOT').mkdir(parents=True)
    (esp / 'EFI' / 'vali').mkdir(parents=True)
    shutil.copy2(build / 'boot-assets' / 'boot' / 'EFI' / 'BOOT' / 'BOOTX64.EFI', esp / 'EFI' / 'BOOT')
    for name in ('kernel.mos', 'initrd.mos', 'phoenix.mos'):
        shutil.copy2(boot / name, esp / 'EFI' / 'vali')


def boot(args):
    args.output.mkdir(parents=True)
    esp = args.output / 'esp'
    stage(args.build, esp)
    variables = args.output / 'vars.fd'
    serial = args.output / 'serial.log'
    shutil.copyfile(args.vars, variables)
    serial.write_text('')
    command = [str(args.qemu), '-machine', 'pc', '-accel', 'tcg', '-smp', str(args.smp),
               '-m', '1024', '-display', 'none', '-monitor', 'none', '-net', 'none',
               '-no-reboot', '-serial', f'file:{serial.resolve().as_posix()}',
               '-drive', f'if=pflash,format=raw,readonly=on,file={args.code.resolve().as_posix()}',
               '-drive', f'if=pflash,format=raw,file={variables.resolve().as_posix()}',
               '-drive', f'if=none,id=esp,format=raw,snapshot=on,file=fat:ro:{esp.resolve().as_posix()}',
               '-device', 'ide-hd,drive=esp,bootindex=1',
               '-device', f'rtl8139,mac={args.mac}']
    (args.output / 'command.txt').write_text(subprocess.list2cmdline(command))
    with (args.output / 'qemu.log').open('w') as output:
        process = subprocess.Popen(command, stdout=output, stderr=output)
        try:
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                text = serial.read_text(errors='replace')
                if PASS.search(text) or FAILED in text or FAULT in text or 'DebugPanic(' in text:
                    # Give the kernel a moment to print lines that follow.
                    time.sleep(2)
                    return serial.read_text(errors='replace')
                if process.poll() is not None:
                    raise RuntimeError(f'QEMU exited ({process.returncode}); see {args.output}')
                time.sleep(1)
            return serial.read_text(errors='replace')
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
    parser.add_argument('--build', type=Path, help='AMD64 build directory with VALI_X86_IO_MAP_SELFTEST=ON')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-x86_64'))
    parser.add_argument('--code', type=Path)
    parser.add_argument('--vars', type=Path)
    parser.add_argument('--output', type=Path, help='New directory for the EFI tree, logs and results')
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--timeout', type=int, default=300)
    parser.add_argument('--mac', default=DEFAULT_MAC)
    parser.add_argument('--check-log', type=Path, help='Check a saved serial log instead of booting')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    args.mac = args.mac.lower()

    if args.check_log:
        text = args.check_log.read_text(errors='replace')
    else:
        if not (args.build and args.code and args.vars and args.output):
            parser.error('a boot needs --build, --code, --vars and --output')
        text = boot(args)

    problems, summary = check_log(text, args.mac, args.smp)
    result = {'pass': not problems, 'problems': problems, 'mac': args.mac, 'cpus': args.smp, **summary}
    if args.output and not args.check_log:
        (args.output / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if problems:
        print('x86 I/O map self-test: FAILED', flush=True)
        sys.exit(1)
    print('x86 I/O map self-test: PASS', flush=True)
    if args.mutation_check:
        mutation_check(text, args.mac, args.smp)


if __name__ == '__main__':
    main()
