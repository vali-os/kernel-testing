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
log, and stops QEMU at the end of the run, at an unexpected fatal line or
at the timeout.

QEMU's raspi4b machine models no scaler and no pixel valve. QEMU 11.1.4
maps nothing at their addresses, so the machine refuses a read there and
the CPU takes a synchronous external abort. The probe can't tell that
before the read. So on QEMU the probe reads no register: it crashes at its
first register read, and that is the expected end of a probe-mode run. The
run proves that the image boots, that deviced binds the probe to the
scaler node, and that a faulting probe is contained. It proves nothing
about the registers. Only a board run reads them.

Pass, probe mode:
- all four cores online and the service paths of the normal boot,
- deviced binds the scaler node (`Platform: hvs@7e400000 has every
  dependency owner, binding its driver`) and starts hvsprobe.dll, and the
  probe logs its start line,
- exactly one abort, `ARM64 crash: ESR=0x92000010` (a synchronous external
  abort on a data read), followed by `hvsprobe.dll: Crashed in module
  hvsprobe.dll`, and the probe's own `Received signal` line from the thread
  that wrote its start line,
- no other fatal line in the PLAIN_SETTLE_SECONDS after it.
The run fails when the abort is missing (QEMU may have started to model the
block, and the expectation needs a new look), when the abort is in another
module, or when anything else crashes.

Pass, plain mode: all four cores online, the service paths, no fatal line
and no probe line.

results.json in --output holds the checks and every line of the probe.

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
# A log line starts with its time and a tag of level, CPU and thread:
# "000001366 [trace-0-136] ...".
THREAD_TAG = re.compile(r'^\d+ \[[a-z]+-\d+-(\d+)\] ')
START_LINE = 'hvsprobe: started, reads registers and writes none'
SCALER_BINDING = 'Platform: hvs@7e400000 has every dependency owner, binding its driver'
PROBE_PROCESS = 'PmCreateProcess(path=/initfs/modules/hvsprobe.dll'
# The kernel's line for a user abort, and the value it must have on QEMU:
# exception class 0x24 (data abort from a lower level), fault status 0x10
# (synchronous external abort).
ABORT_LINE = re.compile(r'ARM64 crash: ESR=(0x[0-9a-f]+)')
EXPECTED_ESR = '0x92000010'
PROBE_CRASH = 'hvsprobe.dll: Crashed in module hvsprobe.dll'
SIGNAL_LINE = 'Received signal'
CORE_ONLINE = re.compile(r'CpuCoreStart \d+ is online')
SERVICE_PATH = re.compile(r'RegisterHandlePath\(id=\d+, path=(/service/[a-z]+)\)')
# The service paths every boot of a Pi 4 build registers.
SERVICE_PATHS = ('/service/process', '/service/device', '/service/file', '/service/net', '/service/usb',
                 '/service/serve')
FATAL_MARKERS = v3dtest_boot.FATAL_MARKERS
SECONDARY_CORES = v3dtest_boot.SECONDARY_CORES
# How long a run goes on once its end is seen, so a late fatal line still
# shows: after every service path (plain) or after the probe's abort (probe).
PLAIN_SETTLE_SECONDS = 20


def build_probe_boot(build, work, logs, out):
    """The boot payload with the probe in the ramdisk, and the overlays that
    make the PL011 serial0 and enable the scaler and pixel valves."""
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


def thread_of(line):
    """The thread number in a log line's tag, or None."""
    match = THREAD_TAG.match(line)
    return match.group(1) if match else None


def probe_thread(lines):
    """The thread that wrote the probe's start line, or None."""
    for line in lines:
        if line.endswith(START_LINE):
            return thread_of(line)
    return None


def unexpected_failures(lines):
    """The fatal lines a probe-mode run does not expect: every one except the
    probe's crash line and the probe's own signal line."""
    thread = probe_thread(lines)
    unexpected = []
    for line in lines:
        if not any(marker in line for marker in FATAL_MARKERS):
            continue
        if PROBE_CRASH in line:
            continue
        if SIGNAL_LINE in line and thread is not None and thread_of(line) == thread:
            continue
        unexpected.append(line)
    return unexpected


def watch(process, out, timeout, plain):
    """Follows the serial log until the run's end and a settle time, an
    unexpected fatal line, QEMU's exit or the timeout. Then stops QEMU."""
    seen = {'qemu_exited_by_itself': False, 'qemu_exit_code': None, 'seconds': 0, 'failures': []}
    started = time.monotonic()
    complete_at = None
    text = ''
    while time.monotonic() - started < timeout:
        serial_log = out / 'serial.log'
        text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
        lines = text.splitlines()
        if plain:
            seen['failures'] = [line for line in lines if any(marker in line for marker in FATAL_MARKERS)]
        else:
            seen['failures'] = unexpected_failures(lines)
        if process.poll() is not None:
            seen['qemu_exited_by_itself'] = True
            seen['qemu_exit_code'] = process.returncode
            break
        if seen['failures']:
            break
        if plain:
            complete = set(SERVICE_PATHS) <= set(SERVICE_PATH.findall(text))
        else:
            complete = PROBE_CRASH in text and set(SERVICE_PATHS) <= set(SERVICE_PATH.findall(text))
        if complete:
            complete_at = complete_at or time.monotonic()
            if time.monotonic() - complete_at >= PLAIN_SETTLE_SECONDS:
                break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    v3dtest_boot.stop(process)
    return seen, text


def probe_checks(text, evidence):
    """The checks of probe mode, as the module docstring lists them."""
    lines = text.splitlines()
    thread = probe_thread(lines)
    aborts = ABORT_LINE.findall(text)
    crashes = [line for line in lines if 'Crashed in module' in line]
    signals = [line for line in lines if SIGNAL_LINE in line]
    abort_index = next((i for i, line in enumerate(lines) if ABORT_LINE.search(line)), None)
    crash_index = next((i for i, line in enumerate(lines) if PROBE_CRASH in line), None)
    evidence['abort_lines'] = [line for line in lines if ABORT_LINE.search(line)]
    evidence['crash_lines'] = crashes
    evidence['signal_lines'] = signals
    evidence['probe_thread'] = thread
    return {
        'scaler_bound': SCALER_BINDING in text,
        'probe_started': PROBE_PROCESS in text and thread is not None,
        'one_abort_of_the_expected_kind': aborts == [EXPECTED_ESR],
        'abort_is_in_the_probe': len(crashes) == 1 and PROBE_CRASH in crashes[0] and abort_index is not None
        and crash_index is not None and abort_index < crash_index,
        'probe_signal_line': len(signals) == 1 and thread_of(signals[0]) == thread,
    }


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
    evidence = {
        'probe_lines': probe_lines,
        'cores_online': CORE_ONLINE.findall(text),
        'service_paths': sorted(set(SERVICE_PATH.findall(text))),
    }
    checks = {
        'no_unexpected_failures': not seen['failures'],
        'cores_online': len(evidence['cores_online']) >= SECONDARY_CORES,
        'service_paths': set(SERVICE_PATHS) <= set(evidence['service_paths']),
    }
    if args.plain:
        checks['no_probe_line'] = not probe_lines
    else:
        checks.update(probe_checks(text, evidence))
    result = {'build': str(build), 'mode': 'plain' if args.plain else 'probe',
              'overlays': [str(overlay) for overlay in overlays], 'seen': seen, 'evidence': evidence,
              'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'checks': checks, 'seen': seen, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('hvsprobe boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    sys.exit(main())
