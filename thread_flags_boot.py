"""Boot Vali on QEMU with the thread flags test (testing/target/threadflags).

A program passes a configuration when it creates a thread, and the kernel adds it to
the flags of the thread. Most of those flags are for the kernel only, so the kernel
must refuse them. The test passes each of them, all together, a bit without a name and
the run mode, and expects OS_EINVALPARAMS each time. Then it creates a thread without
any flag, which must run.

The runner builds its own system image from a build directory after
make install_prepare: the normal GPT model with threadflags added to the initial
ramdisk as a service.

The run passes when threadflags logs a PASS line for every case and its last line, and
the log has no FAIL line of it and no kernel panic. It fails on a kernel from before
the check. The first case passes the flag for a kernel entry, and the test stops
there. "kernel_entry" in the result says what happened:

  refused      the kernel refused the flag
  kernel mode  the entry function of the program ran in kernel mode. AMD64 does this.
  panic        the kernel stopped during the case. This is expected on AArch64, as the
               kernel cannot run the pages of a program there and faults on the first
               instruction.
  other        none of these, see the log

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
PROGRAM = sdtransfer_image.Program('threadflags', ('threadflags.c',), 'THREADFLAGS_ARGUMENTS')

# Seconds threadflags waits before the first case, so the boot can finish first.
DELAY_SECONDS = 5

# The cases of threadflags.c in their order. The last one creates a thread.
KERNEL_ENTRY = 'kernel-entry'
CASES = (KERNEL_ENTRY, 'idle', 'inherit', 'forked', 'transition', 'kernel-flags', 'user-mode', 'unknown-bit',
         'every-bit', 'no-flags')

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PASS_LINE = re.compile(r'threadflags: PASS (\S+) (?:was refused|the thread was created and ran)')
FAIL_LINE = re.compile(r'threadflags: FAIL[^\n]*')
TRYING = re.compile(r'threadflags: trying (\S+) (0x[0-9a-fA-F]+)')
LAST_PASS = re.compile(r'threadflags: PASS all (\d+) cases')
LAST_FAIL = re.compile(r'threadflags: FAIL after \d+ of \d+ cases')
KERNEL_MODE = re.compile(rf'threadflags: FAIL {KERNEL_ENTRY} [^\n]* ran in kernel mode')


def is_finished(text):
    """Whether the log holds the last line of threadflags, or a line that ends the run early."""
    return (LAST_PASS.search(text) is not None or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def kernel_entry_result(text, passes, fatal_lines):
    """What happened to the case with the flag for a kernel entry, see the top of this file."""
    if KERNEL_ENTRY in passes:
        return 'refused'
    if KERNEL_MODE.search(text):
        return 'kernel mode'
    tried = [name for name, _ in TRYING.findall(text)]
    if tried and tried[-1] == KERNEL_ENTRY and fatal_lines:
        return 'panic'
    return 'other'


def check(text):
    """The checks of a serial log, and the lines that prove them."""
    last = LAST_PASS.search(text)
    passes = PASS_LINE.findall(text)
    fatal_lines = [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]
    evidence = {
        'passes': passes,
        'tried': TRYING.findall(text),
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': fatal_lines,
        'last_line': last.group(0) if last else None,
        'kernel_entry': kernel_entry_result(text, passes, fatal_lines),
    }
    checks = {
        'program_started': 'threadflags: arguments' in text,
        'kernel_entry_refused': evidence['kernel_entry'] == 'refused',
        'every_case_passed': passes == list(CASES),
        'last_line_passed': last is not None and int(last.group(1)) == len(CASES),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not fatal_lines,
    }
    return checks, evidence


def build_system_image(build, work, logs, output, mkcdk):
    """The normal GPT system image with threadflags in the ramdisk. Returns the architecture."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = sdtransfer_image.build_program(build, work, str(DELAY_SECONDS), logs / 'program.log', PROGRAM)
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


def watch(process, out, timeout):
    """Follows the serial log until threadflags is finished, QEMU ends or the time
    runs out. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    started = time.monotonic()
    while time.monotonic() - started < timeout:
        if process.poll() is not None:
            seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode, timed_out=False)
            break
        if is_finished(thread_end_boot.read_log(out)):
            seen['timed_out'] = False
            # Give a panic and its register dump time to reach the log.
            time.sleep(2)
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, thread_end_boot.read_log(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a run without a last line fails')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-thread-flags-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, mkcdk)

        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(executable, arch, out, system, args.firmware, args.smp)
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

    checks, evidence = check(text)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'mkcdk': mkcdk, 'seen': seen, 'evidence': evidence, 'checks': checks,
              'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'arch': arch, 'smp': args.smp, 'seen': seen, 'checks': checks, 'evidence': evidence}, indent=2),
          flush=True)
    if not result['pass']:
        raise SystemExit('thread flags boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
