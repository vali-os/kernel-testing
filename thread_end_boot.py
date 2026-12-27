"""Boot Vali on QEMU with the thread end test (testing/target/threadend).

The runner builds its own system image from a build directory after
make install_prepare: the normal GPT model with threadend added to the
initial ramdisk as a service. threadend waits until the boot is done. Then it
lets parent threads exit, which ends their child threads as well, while those
children sleep, wait, join, make system calls, run in user code or wake a
futex. It joins every child and checks that no other thread was left waiting
(docs/thread-end-design.md).

The run passes when threadend logs a PASS line for every case and its last
line, and the log has no FAIL line of it and no kernel panic. A run without
the last line fails at --timeout.

The runner also counts two kinds of lines and reports them without failing:
"was in invalid state" from the kernel's scheduler and "wake failed". They came
from a futex wake that met a timeout or a broken wait. Stage 3 of the design is
built, and the futex no longer gives these lines for it. The kernel mutex can
still give the first one. SchedulerQueueObject warns when the wait of the thread
it wakes was just broken, by a signal or because the thread is being ended, or
has just timed out. The kernel drops log messages when they come faster than it
prints them. The runner reports how many, as the two counts are too low then.
threadend logs its result lines when its busy threads have ended.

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

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('threadend', ('threadend.c',), 'THREADEND_ARGUMENTS')

# Seconds threadend waits before the first case, so the boot can finish first.
DELAY_SECONDS = 5

# The cases of threadend.c. The mixed case runs all others at the same time and
# logs one line for each of them, as mixed/<case>.
MIXED = 'mixed'
CASES = ('sleep', 'futex', 'join', 'calls', 'spin', 'wake', MIXED)

# Lines that end a run as failed: a kernel panic, a crashed program, and the
# result of assert and FATAL in the kernel.
# The kernel prints "Crash at address" right after its panic line. Lines of two
# cores can run into each other in the log, so the second line is a marker too.
FATAL_MARKERS = power_boot.FATAL_MARKERS + ('Crash at address',)

# The lines of threadend. "all" and a number follow in the last line.
PASS_LINE = re.compile(r'threadend: PASS (\S+) rounds=(\d+)([^\n]*)')
FAIL_LINE = re.compile(r'threadend: FAIL[^\n]*')
LAST_PASS = re.compile(r'threadend: PASS all (\d+) cases')
LAST_FAIL = re.compile(r'threadend: FAIL (\d+) of (\d+) cases')
RUNNING = re.compile(r'threadend: running (\S+) with (\d+) rounds')
CORE_ONLINE = re.compile(r'CpuCoreStart (\d+) is online')

# Lines of a wake that meets a timeout or a broken wait, which are only counted.
KNOWN_FAULTS = {'invalid_state': 'was in invalid state', 'wake_failed': 'wake failed'}
DROPPED = re.compile(r'\[log\] (\d+) messages were dropped')


def parse_cases(words):
    """Splits "<case>[:<rounds>]" words into (case, rounds or None) pairs."""
    cases = []
    for word in words:
        name, separator, rounds = word.partition(':')
        if name not in CASES or (separator and not (rounds.isdecimal() and int(rounds) > 0)):
            raise ValueError(f'{word} is not <case> or <case>:<rounds>, the cases are {", ".join(CASES)}')
        cases.append((name, int(rounds) if separator else None))
    return cases


def expected_passes(cases):
    """The names of the PASS lines a run of these cases must log, sorted."""
    names = []
    for name, _ in cases:
        names.append(name)
        if name == MIXED:
            names += [f'{MIXED}/{part}' for part in CASES if part != MIXED]
    return sorted(names)


def is_finished(text):
    """Whether the log holds the last line of threadend, or a line that ends
    the run early."""
    return (LAST_PASS.search(text) is not None or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def check(text, cases, smp):
    """The checks of a serial log, each with the lines that prove it."""
    last = LAST_PASS.search(text)
    passes = [(match.group(1), int(match.group(2)), match.group(3).strip()) for match in PASS_LINE.finditer(text)]
    running = RUNNING.findall(text)
    evidence = {
        'passes': [f'{name} rounds={rounds} {numbers}'.strip() for name, rounds, numbers in passes],
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
        'last_line': last.group(0) if last else None,
        'last_case_started': running[-1][0] if running else None,
        'cores_online': 1 + len(set(CORE_ONLINE.findall(text))),
        'known_faults': {name: text.count(marker) for name, marker in KNOWN_FAULTS.items()},
        'log_messages_dropped': sum(int(count) for count in DROPPED.findall(text)),
    }
    checks = {
        'program_started': 'threadend: arguments' in text,
        'every_core_online': evidence['cores_online'] == smp,
        'every_case_passed': sorted(name for name, _, _ in passes) == expected_passes(cases),
        'last_line_passed': last is not None and int(last.group(1)) == len(cases),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with threadend in the ramdisk."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = sdtransfer_image.build_program(build, work, arguments, logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', PROGRAM)
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')
    return arch


def qemu_command(executable, arch, out, system, firmware, smp):
    """The QEMU command line. The disk is a snapshot, so the run changes nothing."""
    machine = 'virt,gic-version=3' if arch == 'aarch64' else 'q35'
    command = [str(executable), '-machine', machine, '-accel', 'tcg,thread=multi',
               '-smp', str(smp), '-m', '4096', '-display', 'none', '-monitor', 'none',
               '-net', 'none', '-no-reboot', '-serial', f'file:{out.as_posix()}/serial.log',
               '-drive', f'if=pflash,format=raw,readonly=on,file={firmware.resolve()}',
               '-drive', f'if=pflash,format=raw,file={out.as_posix()}/vars.fd',
               '-drive', f'if=none,id=storage,format=raw,snapshot=on,file={system.as_posix()}',
               '-device', 'virtio-blk-pci,drive=storage,bootindex=1']
    if arch == 'aarch64':
        command += ['-cpu', 'cortex-a57']
    return command


def read_log(out):
    serial_log = out / 'serial.log'
    return serial_log.read_text(errors='replace') if serial_log.exists() else ''


def watch(process, out, timeout):
    """Follows the serial log until threadend is finished, QEMU ends or the time
    runs out. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    started = time.monotonic()
    while time.monotonic() - started < timeout:
        if process.poll() is not None:
            seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode, timed_out=False)
            break
        if is_finished(read_log(out)):
            seen['timed_out'] = False
            # Give a panic that follows the last line time to reach the log.
            time.sleep(2)
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, read_log(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=1200, help='Seconds until a run without a last line fails')
    parser.add_argument('--cases', nargs='+', default=list(CASES), metavar='CASE[:ROUNDS]',
                        help=f'The cases to run, in order (default: {" ".join(CASES)})')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    try:
        cases = parse_cases(args.cases)
    except ValueError as error:
        parser.error(str(error))

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    arguments = ' '.join([str(DELAY_SECONDS)] + args.cases)
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-thread-end-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, arguments, mkcdk)

        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = qemu_command(executable, arch, out, system, args.firmware, args.smp)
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

    checks, evidence = check(text, cases, args.smp)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'program_arguments': arguments, 'mkcdk': mkcdk,
              'seen': seen, 'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'arch': arch, 'smp': args.smp, 'seen': seen, 'checks': checks, 'evidence': evidence}, indent=2),
          flush=True)
    if not result['pass']:
        raise SystemExit('thread end boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
