#!/usr/bin/env python3
"""Boot Vali on QEMU with a program that crashes, and check its crash report.

The program (testing/target/crashreport) ends with a write through a null pointer (fault) or
with abort(). processd must write the whole report: the module of the crash, a stack trace
with the return addresses of the program, and the last line of the trace. The run fails when
processd or the kernel refuses a part of it, or when any other program crashes.

The runner builds its own system image from a build directory after make install_prepare: the
normal GPT model of that architecture with crashreport added to the initial ramdisk as a
service. It changes nothing in the build directory. AMD64 runs on q35 and AArch64 on virt.
Run it in a scope with a memory limit.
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
PROGRAM = sdtransfer_image.Program('crashreport', ('crashreport.c',), 'CRASHREPORT_ARGUMENTS')

# Seconds the program waits first, so the boot can finish.
DELAY_SECONDS = 5

# Each way to end, with the number of its signal (librt/libc/include/signal.h) and the module of the crash.
SIGNALS = {'fault': (8, 'crashreport.dll'), 'abort': (5, 'c.dll')}

# The program makes three calls of its own before it ends.
OWN_CALLS = 3

STARTED = re.compile(r'crashreport: ending with (\w+)')
FAILED = re.compile(r'crashreport: FAIL[^\n]*')
CRASHED = re.compile(r'(\S+): Crashed in module (\S+), at offset 0x[0-9a-f]+ \(0x[0-9a-f]+\) with reason (-?\d+)')
CRASHED_OUTSIDE = re.compile(r'[^\n]*Crashed at address[^\n]*')
TRACE_LINE = re.compile(r'\] \d+: (?:At offset 0x[0-9a-f]+|\S+\+[0-9a-f]+) in module (\S+)')
TRACE_END = '__DoStackTrace end of stack trace'
LAST_LINE = re.compile(r'Received signal \d+ \([^\n]*\)\. Terminating application')

# What the C library, processd and the kernel say about a report that is not whole.
REFUSED = re.compile(r'[^\n]*(?:__CrashHandler: |__DoStackTrace failed|HandleProcessCrashReport failed'
                     r'|failed to write the crash report|ScMapThreadMemoryRegion: |__GetAndVerifyPhysicalMapping )[^\n]*')
# The markers of the other runners. A crash is expected here, and it is checked by itself.
FATAL_MARKERS = tuple(marker for marker in thread_end_boot.FATAL_MARKERS
                      if marker not in ('Crashed in module', 'Received signal'))


def is_finished(text):
    """Whether the program has ended, or a line that ends the run early is there."""
    return (LAST_LINE.search(text) is not None or FAILED.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def check(text, ending, smp):
    """The checks of a serial log, and the lines that prove them."""
    number, module = SIGNALS[ending]
    crashes = CRASHED.findall(text)
    trace = TRACE_LINE.findall(text)
    evidence = {
        'crashes': crashes,
        'trace_modules': trace,
        'cores_online': 1 + len(set(thread_end_boot.CORE_ONLINE.findall(text))),
        'refused': REFUSED.findall(text),
        'failures': FAILED.findall(text) + CRASHED_OUTSIDE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
    }
    checks = {
        'program_ended_as_asked': STARTED.findall(text) == [ending],
        'every_core_online': evidence['cores_online'] == smp,
        'one_crash_in_the_right_module': crashes == [('crashreport.dll', module, str(number))],
        'trace_has_the_calls': trace.count('crashreport.dll') >= OWN_CALLS,
        'trace_is_complete': text.count(TRACE_END) == 1,
        'nothing_refused': not evidence['refused'],
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with the program in the ramdisk. Returns the architecture."""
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


def watch(process, out, timeout):
    """Follows the serial log until the program has ended, QEMU ends or the time runs out."""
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
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--ending', choices=list(SIGNALS), required=True, help='How the program ends')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=600, help='Seconds until a run without a last line fails')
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
        with tempfile.TemporaryDirectory(prefix='vali-crashreport-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, f'{DELAY_SECONDS} {args.ending}', mkcdk)

        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(executable, arch, out, system, args.firmware, args.smp)
        (out / 'command.json').write_text(json.dumps(command, indent=2))
        with (out / 'qemu.log').open('w') as log:
            # QEMU's temporary disk snapshot must be writable even when the
            # host's default /var/tmp is not.
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                       env={**os.environ, 'TMPDIR': str(out)})
            # The finally block also ends QEMU on an exception in watch, Ctrl-C or SIGTERM.
            try:
                seen, text = watch(process, out, args.timeout)
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            system.unlink(missing_ok=True)

    checks, evidence = check(text, args.ending, args.smp)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'ending': args.ending, 'seen': seen, 'evidence': evidence,
              'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('crash report boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
