"""Boot Vali on QEMU with the extended register test (testing/target/xstate).

A signal handler may use the vector registers, the x87 registers and the CPU
flags. The code that it interrupted must get all of them back
(docs/x86-extended-state-design.md, stage 2). The program checks that for a
signal that a second thread sends during a system call, once with the normal control values of the
floating point units and once with changed ones. The part file checks it for the
page fault that the first touch of a mapped file raises. That one needs a kernel and
a libos from after 2026-12-27. With older ones the touch ends the program.

The part busy sends signals while the sender copies memory in system calls without a
pause. The kernel then often finds its lock taken when it wants to start the handler,
and must try again before the interrupted call returns. "the handler ran 0 times,
sleep returned 7" means that it did not. A kernel from before 2026-12-27 fails like
that with several cores, in about one round of four in busy and in one of a thousand
in the others. With one core the part shows little, as the sender is rarely stopped
inside such a call. --allow-late-handler repeats a late round, so that the registers
can be checked on such a kernel. Such a run is no proof that the handler comes in
time, and results.json says that the option was given.

The part self checks it for a signal that a thread sends to itself. It only
runs when --parts names it, as it stops a kernel from before 2026-12-27.

The part threads is no test of signals. 16 threads fill all registers with patterns of
their own, give their core away by a sleep, a yield or the end of their time slice, and
compare. The part fails on a kernel that loses or mixes up registers at a thread switch.
The scheduler chooses the cores, so the runner only reports how many threads each core had
and which had none (threads_on_core and cores_without_thread). With more than one core it
fails when all threads ran on the same one.

The part cost is no test of signals. Two threads on one core wake each other, and the
part logs the time of a round trip, with and without a vector register in use. The
runner reports the numbers and compares them with nothing. It only runs when --parts
names it, and needs --smp 1. --kvm runs QEMU with KVM and the CPU of the host, as the
times of QEMU's software CPU say little about a real one. The results then depend on this
machine, so --kvm is off by default and no other runner uses it.

The first line of the program says which vector registers it checks: xmm for 16 bytes of
each, or ymm for all 32 when the kernel has turned AVX on. --registers names the ones that
the run must report. A run with a CPU that has AVX must not pass with half of the registers,
so --cpu and --kvm need the option. Without them QEMU's default CPU has no AVX, and the
program must report xmm. The models qemu64 (no XSAVE) and Denverton (XSAVE without AVX) also
give xmm, and SandyBridge and Haswell give ymm. results.json has the line of the kernel that
names the instruction it saves with (save_method).

The runner builds its own system image from an AMD64 build directory after make
install_prepare: the normal GPT model with xstate added to the initial ramdisk as
a service. It changes nothing in the build directory.

The run passes when xstate logs a PASS line for every part and its last line, the
signal counts are complete, and the log has no FAIL line of it and no kernel
panic. A run without the last line fails at --timeout.

The system image is deleted after the run unless --keep-images is given.
results.json in --output holds the checks and the lines that prove them.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time

import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('xstate', ('xstate.c',), 'XSTATE_ARGUMENTS')

# Seconds xstate waits before the first part, so the boot can finish first.
DELAY_SECONDS = 5

# The parts of xstate.c, and how many signals each one takes: __SIGNAL_ROUNDS, and
# 8 mappings of 32 pages for the file. The parts threads and cost take none.
PARTS = {'signal': 256, 'control': 256, 'busy': 2000, 'self': 256, 'file': 256, 'threads': 0, 'cost': 0}
DEFAULT_PARTS = ('signal', 'control', 'busy', 'file', 'threads')

# The threads of the part threads (__THREAD_COUNT).
PATTERN_THREADS = 16

# The vector registers that the program can report, and the ones of QEMU's default CPU.
REGISTERS = ('xmm', 'ymm')
DEFAULT_REGISTERS = 'xmm'

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
FIRST_LINE = re.compile(r'xstate: arguments "[^"\n]*" registers (\w+)')
SAVE_LINE = re.compile(r'X86ExtendedStateInitialize: saving with ([^\r\n]*)')
PASS_LINE = re.compile(r'xstate: PASS (\w+) signals=(\d+)')
LATE_COUNT = re.compile(r'xstate: PASS (\w+) signals=\d+ repeats=\d+ late=(\d+)')
THREAD_LINE = re.compile(r'xstate: thread (\d+) core (\d+) rounds=\d+ switched=\d+')
COST_LINE = re.compile(r'xstate: cost (with|without) registers: round trip ns min=(\d+) median=(\d+) max=(\d+)')
FAIL_LINE = re.compile(r'xstate: FAIL[^\n]*')
LAST_PASS = re.compile(r'xstate: PASS all (\d+) parts')
LAST_FAIL = re.compile(r'xstate: FAIL \d+ of \d+ parts')


def program_arguments(parts, allow_late_handler):
    """The argument line of xstate. The word late comes before the parts it is for."""
    return ' '.join([str(DELAY_SECONDS)] + (['late'] if allow_late_handler else []) + list(parts))


def is_finished(text):
    """Whether the log holds the last line of xstate, or a line that ends the run early."""
    return (LAST_PASS.search(text) is not None or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def count_threads(text):
    """How many threads of the part threads ran on each core."""
    cores = [core for _, core in sorted(set(THREAD_LINE.findall(text)))]
    return {core: cores.count(core) for core in sorted(set(cores), key=int)}


def cores_without_thread(threads_on_core, smp):
    """The cores that ran no thread of the part threads. QEMU numbers its cores from 0."""
    return [core for core in range(smp) if str(core) not in threads_on_core]


def check(text, parts, smp, registers):
    """The checks of a serial log of a run with these parts, this number of cores and these
    vector registers, and the lines that prove them."""
    last = LAST_PASS.search(text)
    passes = [(name, int(count)) for name, count in PASS_LINE.findall(text)]
    evidence = {
        'registers': FIRST_LINE.findall(text),
        'save_method': SAVE_LINE.findall(text),
        'passes': passes,
        'late_handlers': {name: int(count) for name, count in LATE_COUNT.findall(text)},
        'threads_on_core': count_threads(text),
        'cores_without_thread': cores_without_thread(count_threads(text), smp) if 'threads' in parts else [],
        'round_trip_ns': {kind: {'min': int(low), 'median': int(median), 'max': int(high)}
                          for kind, low, median, high in COST_LINE.findall(text)},
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
    }
    checks = {
        'program_started': 'xstate: arguments' in text,
        'wanted_registers_checked': evidence['registers'] == [registers],
        'every_part_passed': [name for name, _ in passes] == list(parts),
        'every_signal_taken': all(PARTS.get(name) == count for name, count in passes),
        'every_thread_reported': 'threads' not in parts
                                 or sum(evidence['threads_on_core'].values()) == PATTERN_THREADS,
        # Which cores the scheduler chooses is no fault, but it must use more than one.
        'threads_on_several_cores': 'threads' not in parts or smp == 1 or len(evidence['threads_on_core']) >= 2,
        # The numbers must be there. Nothing judges them.
        'cost_reported': 'cost' not in parts or set(evidence['round_trip_ns']) == {'with', 'without'},
        'last_line_passed': last is not None and int(last.group(1)) == len(parts),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def use_kvm(command):
    """The QEMU command line with KVM and the CPU of the host in place of the software CPU."""
    command = list(command)
    command[command.index('-accel') + 1] = 'kvm'
    return command + ['-cpu', 'host']


def wanted_registers(registers, cpu, kvm):
    """The vector registers that the program must report. None when --registers is missing
    and the CPU is not the default one."""
    if registers is None and cpu is None and not kvm:
        return DEFAULT_REGISTERS
    return registers


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with xstate in the ramdisk."""
    dll = sdtransfer_image.build_program(build, work, arguments, logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'amd64', logs / 'mkvafs.log', PROGRAM)
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text((ROOT / 'cmake/models/vali-gpt.yaml').read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')


def watch(process, out, timeout):
    """Follows the serial log until xstate is finished, QEMU ends or the time
    runs out. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    started = time.monotonic()
    while time.monotonic() - started < timeout:
        if process.poll() is not None:
            seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode, timed_out=False)
            break
        if is_finished(thread_end_boot.read_log(out)):
            seen['timed_out'] = False
            # Give a panic that follows the last line time to reach the log.
            time.sleep(2)
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, thread_end_boot.read_log(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='AMD64 build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-x86_64'), help='QEMU executable')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a run without a last line fails')
    parser.add_argument('--parts', nargs='+', choices=list(PARTS), default=list(DEFAULT_PARTS),
                        help=f'The parts to run, in order (default: {" ".join(DEFAULT_PARTS)})')
    parser.add_argument('--allow-late-handler', action='store_true',
                        help='Repeat a round in which the handler ran after the system call had returned')
    parser.add_argument('--kvm', action='store_true',
                        help='Run QEMU with KVM and the CPU of the host. For the part cost')
    parser.add_argument('--cpu', metavar='MODEL',
                        help='The CPU model of QEMU, such as qemu64, Denverton or Haswell. Needs --registers')
    parser.add_argument('--registers', choices=REGISTERS,
                        help='The vector registers that the program must report: ymm when the CPU has AVX, '
                             f'xmm otherwise (default without --cpu and --kvm: {DEFAULT_REGISTERS})')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    if 'cost' in args.parts and args.smp != 1:
        parser.error('the part cost needs --smp 1, as both of its threads must run on one core')
    if 'threads' in args.parts and args.smp >= PATTERN_THREADS:
        parser.error(f'the part threads needs more threads than cores, so --smp {PATTERN_THREADS - 1} at most')
    if args.cpu is not None and args.kvm:
        parser.error('--kvm uses the CPU of the host, so leave --cpu out')
    registers = wanted_registers(args.registers, args.cpu, args.kvm)
    if registers is None:
        parser.error('--cpu and --kvm need --registers, as the CPU decides which registers the program checks')
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_ARCH'] != 'amd64':
        parser.error('the test is written for AMD64, use an AMD64 build')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    arguments = program_arguments(args.parts, args.allow_late_handler)
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-xstate-', dir=out) as directory:
            build_system_image(build, Path(directory), logs, system, arguments, mkcdk)

        version = subprocess.run([str(args.qemu), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(args.qemu, 'amd64', out, system, args.firmware, args.smp)
        if args.kvm:
            command = use_kvm(command)
        if args.cpu is not None:
            command += ['-cpu', args.cpu]
        (out / 'command.json').write_text(json.dumps(command, indent=2))

        with (out / 'qemu.log').open('w') as log:
            # QEMU's temporary disk snapshot must be writable even when the
            # host's default /var/tmp is not.
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                       env={**os.environ, 'TMPDIR': str(out)})
            # watch stops QEMU at its normal end and at its timeout. The finally
            # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
            try:
                seen, text = watch(process, out, args.timeout)
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            system.unlink(missing_ok=True)

    checks, evidence = check(text, args.parts, args.smp, registers)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'smp': args.smp, 'kvm': args.kvm, 'cpu': args.cpu, 'registers': registers,
              'late_handler_allowed': args.allow_late_handler,
              'program_arguments': arguments,
              'mkcdk': mkcdk, 'seen': seen, 'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'smp': args.smp, 'kvm': args.kvm, 'cpu': args.cpu, 'registers': registers,
                      'seen': seen, 'checks': checks, 'evidence': evidence},
                     indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('extended register boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
