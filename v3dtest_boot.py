"""Boot a Raspberry Pi 4 build on QEMU raspi4b with the V3D board test (testing/target/v3dtest).

The runner builds the program from a Raspberry Pi build directory after
make install_prepare, adds it to a copy of the build's initial ramdisk as a
service (testing/sdtransfer_image.py), packs the boot payload again, and
merges the disable-bt and vali-v3d overlays into the board's device tree.
It boots that on QEMU's raspi4b machine without an SD card, the way
testing/power_boot.py boots a Pi build, and follows the serial log until the
program's last line, a fatal line or the timeout. Then it stops QEMU.

QEMU's raspi4b machine has no V3D. The V3D module stops when DevicePrepare
fails, so no graphics device appears. All eleven tests of the program then
fail at their first step, and the expected summary lines are

    v3d-clear: FAIL at find-device: no graphics device appeared within 10 s
    v3d-triangle: FAIL at find-device: no graphics device appeared within 10 s
    v3d-reset: FAIL at find-device: no graphics device appeared within 10 s
    v3d-triangle-after-reset: FAIL at find-device: no graphics device appeared within 10 s
    v3d-view-cache: FAIL at find-device: no graphics device appeared within 10 s
    v3d-stale-handover: FAIL at find-device: no graphics device appeared within 10 s
    v3d-stale-gpu-write: FAIL at find-device: no graphics device appeared within 10 s
    v3d-session-clear: FAIL at find-device: no graphics device appeared within 10 s
    v3d-session-triangle: FAIL at find-device: no graphics device appeared within 10 s
    v3d-session-write-while-busy: FAIL at find-device: no graphics device appeared within 10 s
    v3d-session-many-buffers: FAIL at find-device: no graphics device appeared within 10 s
    v3d-test: FAIL (clear, triangle, reset, triangle-after-reset, view-cache, stale-handover, stale-gpu-write,
                    session-clear, session-triangle, session-write-while-busy, session-many-buffers)

The last line is split in two here. In the log it is one line.

The run passes when those lines come in that order, the last one is the
program's last line, no fatal line comes, and all four cores came online.
results.json in --output holds every line of the program, the lines of the
V3D module, and the checks.

The build directory is only read. On a board, use the card image that
testing/sdtransfer_image.py --program v3dtest builds instead (see
testing/target/v3dtest/README.md).

Example:

    python3 testing/v3dtest_boot.py --build build/sdk-aarch64 \\
        --output build/boot-tests/v3dtest/rpi4
"""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time

import sdtransfer_image

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.PROGRAMS['v3dtest']

# The summary line of each test, and the program's last line, without a
# device.
TESTS = ('clear', 'triangle', 'reset', 'triangle-after-reset', 'view-cache', 'stale-handover', 'stale-gpu-write',
         'session-clear', 'session-triangle', 'session-write-while-busy', 'session-many-buffers')
EXPECTED_SUMMARIES = [f'v3d-{test}: FAIL at find-device: no graphics device appeared within 10 s' for test in TESTS]
EXPECTED_VERDICT = 'v3d-test: FAIL (' + ', '.join(TESTS) + ')'
TEST_PREFIXES = '|'.join(re.escape(test) for test in TESTS)
SUMMARY = re.compile(rf'v3d-(?:{TEST_PREFIXES}): (?:PASS|FAIL at [^\n]*)')
VERDICT = re.compile(r'v3d-test: (?:PASS|FAIL \([^\n]*\))')
PROGRAM_LINE = re.compile(rf'[^\n]*v3d-(?:test|{TEST_PREFIXES}): [^\n]*')
V3D_MODULE_LINE = re.compile(r'[^\n]*V3D[ :][^\n]*')
CORE_ONLINE = re.compile(r'CpuCoreStart \d+ is online')
FATAL_MARKERS = ('DebugPanic(', 'Crashed in module', 'FATAL EXCEPTION OCCURRED', 'Received signal',
                 'did not complete startup')
# Cores that come online after the boot core on raspi4b.
SECONDARY_CORES = 3


def find_overlay(build, name):
    """An overlay of the build: the installed copy in boot-assets, or the one
    the build compiled, which install_prepare has not copied yet."""
    for candidate in (build / 'boot-assets/overlays' / f'{name}.dtbo',
                      build / 'boot/rpi/firmware/overlays' / f'{name}.dtbo'):
        if candidate.exists():
            return candidate
    raise SystemExit(f'{build} has no {name}.dtbo, build the target rpi-firmware-overlays first')


def build_boot(build, work, logs, out):
    """The boot payload with the program in the ramdisk, and the board's
    device tree with the PL011 as serial0 and the V3D enabled."""
    dll = sdtransfer_image.build_program(build, work, '', logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'arm64', logs / 'mkvafs.log', PROGRAM)
    payload = out / 'boot-payload.bin'
    board = out / 'board.dtb'
    assets = build / 'boot-assets'
    overlays = [find_overlay(build, 'disable-bt'), find_overlay(build, 'vali-v3d')]
    with (logs / 'bundle.log').open('w') as log:
        subprocess.run(['python3', str(ROOT / 'tools/rpi/bundle.py'), '--phoenix', str(build / 'bin/phoenix.mos'),
                        '--ramdisk', str(initrd), '--output', str(payload)],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=300)
        subprocess.run(['fdtoverlay', '-i', str(assets / 'bcm2711-rpi-4-b.dtb'), '-o', str(board)]
                       + [str(overlay) for overlay in overlays],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    return assets / 'kernel8.img', payload, board, overlays


def qemu_command(executable, out, kernel, payload, board):
    """QEMU raspi4b, as in docs/arm64-rpi-boot.md, without an SD card."""
    return [str(executable), '-machine', 'raspi4b', '-accel', 'tcg', '-m', '2G', '-smp', '4',
            '-kernel', str(kernel), '-initrd', str(payload), '-dtb', str(board),
            '-display', 'none', '-monitor', 'none', '-net', 'none', '-no-reboot',
            '-serial', f'file:{out.as_posix()}/serial.log']


def stop(process):
    """Ends QEMU if it still runs, and reaps it. QEMU gets SIGTERM and 10
    seconds to exit, then SIGKILL. The process is not reaped before the kill,
    so its ID can't have been reused by another process. SIGINT and SIGTERM
    are held back until QEMU is reaped, so a second Ctrl-C can't cut this
    short.
    """
    held = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
    try:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, held)


def exit_on_sigterm(number, frame):
    """Turns SIGTERM into a normal exit. Python skips finally blocks when SIGTERM
    ends the runner, and those blocks end QEMU. Later SIGTERMs are ignored, so
    they can't cut that cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + number)


def watch(process, out, timeout):
    """Follows the serial log until the program's last line, a fatal line,
    QEMU's exit or the timeout, then stops QEMU. Returns what was seen and the
    log."""
    seen = {'qemu_exited_by_itself': False, 'qemu_exit_code': None, 'seconds': 0, 'failures': []}
    started = time.monotonic()
    text = ''
    while time.monotonic() - started < timeout:
        serial_log = out / 'serial.log'
        text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
        seen['failures'] = [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]
        if process.poll() is not None:
            seen['qemu_exited_by_itself'] = True
            seen['qemu_exit_code'] = process.returncode
            break
        if seen['failures'] or VERDICT.search(text):
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    stop(process)
    return seen, text


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Raspberry Pi 4 build directory')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the run artifacts')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-aarch64'), help='QEMU executable')
    parser.add_argument('--timeout', type=int, default=300, help='Seconds to wait for the program\'s last line')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, exit_on_sigterm)

    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    if cache['VALI_PLATFORM'] != 'rpi' or cache.get('VALI_PLATFORM_VARIANT') != '4':
        raise SystemExit(f'{build} is not a Raspberry Pi 4 build')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()

    with tempfile.TemporaryDirectory(prefix='vali-v3dtest-boot-', dir=out) as directory:
        kernel, payload, board, overlays = build_boot(build, Path(directory), logs, out)

    version = subprocess.run([str(args.qemu), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    command = qemu_command(args.qemu, out, kernel, payload, board)
    (out / 'command.json').write_text(json.dumps(command, indent=2))
    with (out / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                   env={**os.environ, 'TMPDIR': str(out)})
        # watch stops QEMU at its normal end and at its timeout. The finally
        # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
        try:
            seen, text = watch(process, out, args.timeout)
        finally:
            stop(process)

    program_lines = PROGRAM_LINE.findall(text)
    verdict = VERDICT.search(text)
    evidence = {
        'program_lines': program_lines,
        'v3d_module_lines': V3D_MODULE_LINE.findall(text),
        'cores_online': CORE_ONLINE.findall(text),
        'summaries': [match.group(0) for match in SUMMARY.finditer(text)],
        'verdict': verdict.group(0) if verdict else None,
    }
    checks = {
        'no_failures': not seen['failures'],
        'cores_online': len(evidence['cores_online']) >= SECONDARY_CORES,
        'summaries_are_no_device': evidence['summaries'] == EXPECTED_SUMMARIES,
        'verdict_is_no_device': evidence['verdict'] == EXPECTED_VERDICT,
        'verdict_is_last_line': bool(program_lines) and program_lines[-1].endswith(EXPECTED_VERDICT),
    }
    result = {'build': str(build), 'overlays': [str(overlay) for overlay in overlays], 'seen': seen,
              'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'checks': checks, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('v3dtest boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
