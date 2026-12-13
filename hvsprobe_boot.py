"""Boot a Raspberry Pi 4 build on QEMU raspi4b with the read-only display check (testing/target/hvsprobe).

Two modes:

- probe (the default): the runner builds the probe module from a Raspberry
  Pi 4 build directory, adds it to a copy of the build's initial ramdisk
  (testing/sdtransfer_image.py), packs the boot payload again, and merges
  the disable-bt and vali-display-pi4 overlays into the board's device tree.
  deviced then hands the probe the scaler and the HDMI pixel valves.
- --plain: the build's own boot payload and only the disable-bt overlay,
  to show that a normal image boots as before.

disable-bt makes the PL011 serial0, so the kernel has a serial log. The
runner boots QEMU's raspi4b machine without an SD card, follows the serial
log until the probe's closing line (probe mode), a fatal line or the
timeout, and stops QEMU.

QEMU's raspi4b machine models no scaler and no pixel valve. QEMU 11.1.4
maps nothing at their addresses, so a read there is refused by the machine
and the CPU takes an abort. The probe has no way to see that before the
read (testing/target/hvsprobe/README.md, "QEMU").

Pass, probe mode: all four cores online, the probe's start line, the
service paths of the normal boot, no fatal line, and the closing line
"hvsprobe: done, ...". Pass, plain mode: all four cores online, the service
paths, no fatal line. results.json in --output holds the checks and every
line of the probe.

The build directory is only read. It needs make and the targets rpi-image
and rpi-firmware-overlays (or install_prepare).

Examples:

    python3 testing/hvsprobe_boot.py --build build/hvsprobe-rpi4 \\
        --output build/v3d-work/stage1/qemu-probe
    python3 testing/hvsprobe_boot.py --plain --build build/hvsprobe-rpi4 \\
        --output build/v3d-work/stage1/qemu-plain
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
import v3dtest_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.PROGRAMS['hvsprobe']

PROBE_LINE = re.compile(r'[^\n]*hvsprobe: [^\n]*')
START_LINE = 'hvsprobe: started, reads registers and writes none'
CLOSING = re.compile(r'hvsprobe: done, [^\n]*')
CORE_ONLINE = re.compile(r'CpuCoreStart \d+ is online')
SERVICE_PATH = re.compile(r'RegisterHandlePath\(id=\d+, path=(/service/[a-z]+)\)')
# The service paths every boot of a Pi 4 build registers.
SERVICE_PATHS = ('/service/process', '/service/device', '/service/file', '/service/net', '/service/usb',
                 '/service/serve')
FATAL_MARKERS = v3dtest_boot.FATAL_MARKERS
SECONDARY_CORES = v3dtest_boot.SECONDARY_CORES
# How long a plain boot runs once every service path is there, so a late
# fatal line still shows.
PLAIN_SETTLE_SECONDS = 20


def build_probe_boot(build, work, logs, out):
    """The boot payload with the probe in the ramdisk, and the board's device
    tree with the PL011 as serial0 and the scaler and pixel valves enabled."""
    dll = sdtransfer_image.build_program(build, work, '', logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'arm64', logs / 'mkvafs.log', PROGRAM)
    payload = out / 'boot-payload.bin'
    with (logs / 'bundle.log').open('w') as log:
        subprocess.run(['python3', str(ROOT / 'tools/rpi/bundle.py'), '--phoenix', str(build / 'bin/phoenix.mos'),
                        '--ramdisk', str(initrd), '--output', str(payload)],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=300)
    overlays = [v3dtest_boot.find_overlay(build, 'disable-bt'), v3dtest_boot.find_overlay(build, 'vali-display-pi4')]
    return payload, overlays


def merge_tree(build, out, overlays, logs):
    board = out / 'board.dtb'
    with (logs / 'fdtoverlay.log').open('w') as log:
        subprocess.run(['fdtoverlay', '-i', str(build / 'boot-assets/bcm2711-rpi-4-b.dtb'), '-o', str(board)]
                       + [str(overlay) for overlay in overlays],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    return board


def watch(process, out, timeout, plain):
    """Follows the serial log until the closing line (probe mode), every
    service path and a settle time (plain mode), a fatal line, QEMU's exit
    or the timeout. Then stops QEMU."""
    seen = {'qemu_exited_by_itself': False, 'qemu_exit_code': None, 'seconds': 0, 'failures': []}
    started = time.monotonic()
    complete_at = None
    text = ''
    while time.monotonic() - started < timeout:
        serial_log = out / 'serial.log'
        text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
        seen['failures'] = [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]
        if process.poll() is not None:
            seen['qemu_exited_by_itself'] = True
            seen['qemu_exit_code'] = process.returncode
            break
        if seen['failures']:
            break
        if not plain and CLOSING.search(text):
            break
        if plain and set(SERVICE_PATHS) <= set(SERVICE_PATH.findall(text)):
            complete_at = complete_at or time.monotonic()
            if time.monotonic() - complete_at >= PLAIN_SETTLE_SECONDS:
                break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    v3dtest_boot.stop(process)
    return seen, text


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Raspberry Pi 4 build directory')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the run artifacts')
    parser.add_argument('--plain', action='store_true', help='Boot the build\'s own payload without the probe')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-aarch64'), help='QEMU executable')
    parser.add_argument('--timeout', type=int, default=300, help='Seconds to wait for the end of the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, v3dtest_boot.exit_on_sigterm)

    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    if cache['VALI_PLATFORM'] != 'rpi' or cache.get('VALI_PLATFORM_VARIANT') != '4':
        raise SystemExit(f'{build} is not a Raspberry Pi 4 build')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()

    if args.plain:
        payload = build / 'boot-assets/boot-payload.bin'
        overlays = [v3dtest_boot.find_overlay(build, 'disable-bt')]
    else:
        with tempfile.TemporaryDirectory(prefix='vali-hvsprobe-boot-', dir=out) as directory:
            payload, overlays = build_probe_boot(build, Path(directory), logs, out)
    board = merge_tree(build, out, overlays, logs)
    kernel = build / 'boot-assets/kernel8.img'

    version = subprocess.run([str(args.qemu), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    command = v3dtest_boot.qemu_command(args.qemu, out, kernel, payload, board)
    (out / 'command.json').write_text(json.dumps(command, indent=2))
    with (out / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                   env={**os.environ, 'TMPDIR': str(out)})
        # watch stops QEMU at its normal end and at its timeout. The finally
        # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
        try:
            seen, text = watch(process, out, args.timeout, args.plain)
        finally:
            v3dtest_boot.stop(process)

    probe_lines = PROBE_LINE.findall(text)
    closing = CLOSING.search(text)
    evidence = {
        'probe_lines': probe_lines,
        'cores_online': CORE_ONLINE.findall(text),
        'service_paths': sorted(set(SERVICE_PATH.findall(text))),
        'closing': closing.group(0) if closing else None,
    }
    checks = {
        'no_failures': not seen['failures'],
        'cores_online': len(evidence['cores_online']) >= SECONDARY_CORES,
        'service_paths': set(SERVICE_PATHS) <= set(evidence['service_paths']),
    }
    if args.plain:
        checks['no_probe_line'] = not probe_lines
    else:
        checks['started'] = any(line.endswith(START_LINE) for line in probe_lines)
        checks['closing_line'] = closing is not None
    result = {'build': str(build), 'mode': 'plain' if args.plain else 'probe',
              'overlays': [str(overlay) for overlay in overlays], 'seen': seen, 'evidence': evidence,
              'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'checks': checks, 'seen': seen, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('hvsprobe boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    sys.exit(main())
