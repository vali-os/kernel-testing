"""Pull a USB disk on QEMU while a program in the guest uses it.

testing/virtio_boot.py --usb-disk-replug pulls a disk that is mounted and idle. This
runner has requests under way and open files at the moment of the pull, which is what the
use count of the mass storage driver is for (modules/storage/msd).

The runner builds its own system image from a build directory after make
install_prepare: the normal GPT model with the service diskpull
(testing/target/diskpull) added to the initial ramdisk. It also builds the two USB disks of
virtio_boot.py. The program writes and reads a file on the disk that is plugged in. When
it logs that it does, the runner waits a moment and pulls the disk through QMP, checks the
removal, and plugs the other disk into the same port. The moment differs from round to round.

A round passes when these all hold:

- msd, deviced and usbd let the disk go in turn, each with OS_EOK, and filed unmounts it
  as a disk that is gone.
- A request of the program fails within ERROR_SECONDS, its other open file refuses a read,
  and the mount directory goes away.
- deviced has the same number of devices left after every pull.
- The log has no warning or error but the ones of filed, MFS and the program for requests
  that failed (ALLOWED_LINES). A line of msd, usbd, deviced or the xHCI driver fails the run.

The system image is deleted after the run unless --keep-images is given. results.json in
--output holds the rounds, the checks and the lines that prove them.
"""
import argparse
import json
import os
from pathlib import Path
import queue
import re
import shutil
import signal
import subprocess
import tempfile
import threading
import time

import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot
import virtio_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('diskpull', ('diskpull.c',), 'DISKPULL_ARGUMENTS')
PORT = '2'

# Seconds between the program's line and the pull, one for each round.
PULL_DELAYS = (0.5, 1.1, 0.23, 1.7, 0.77, 2.3)

# The longest time from the pull to the error of the program, on the host's clock. A
# request that nobody answers would never end.
ERROR_SECONDS = 5

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
FAILED_LINE = re.compile(r'diskpull: FAILED [^\n]*')
USES_LINE = r'diskpull: round %d uses '
ERROR_LINE = r'diskpull: round %d (write|read) failed with (\d+) after (\d+) requests'
PASS_LINE = r'diskpull: PASS round %d\b'

# What a request that failed may log above NOTICE: MFS for the step it was in, filed for a
# file whose record MFS could not write any more, and netd's report about slow passes.
ALLOWED_LINES = re.compile(r'\] (?:Failed to (?:read|write) sector|MfsUpdateEntry Failed to (?:read|update) bucket \d+$|'
                           r'VFSNodeClose failed to close filesystem state: 3$)|worker latency')


def unexpected_lines(text):
    """The warnings and errors of a stretch of the log that no failed request explains."""
    return [line for line in text.splitlines()
            if re.search(r'\[(?:warn|error)-', line) and not ALLOWED_LINES.search(line)]


def build_system_image(build, work, logs, output, mkcdk):
    """The normal GPT system image with diskpull in the ramdisk. Returns the architecture."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    directories = ' '.join(f'/storage/{serial}/{virtio_boot.USB_DISK_LABEL}'
                           for _, serial, _ in virtio_boot.USB_DISKS)
    dll = sdtransfer_image.build_program(build, work, f'{len(PULL_DELAYS)} {directories}', logs / 'program.log',
                                         PROGRAM)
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


class Qmp:
    """QEMU's machine protocol on the standard input and output of the process."""

    def __init__(self, process):
        self.process = process
        self.replies = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self._receive()
        self('qmp_capabilities')

    def _read(self):
        for line in self.process.stdout:
            self.replies.put(line)
        self.replies.put(None)

    def _receive(self):
        line = self.replies.get(timeout=10)
        if line is None:
            raise RuntimeError('QMP connection closed')
        return json.loads(line)

    def __call__(self, execute, arguments=None):
        request = {'execute': execute}
        if arguments is not None:
            request['arguments'] = arguments
        self.process.stdin.write(json.dumps(request) + '\n')
        self.process.stdin.flush()
        while True:
            reply = self._receive()
            if 'error' in reply:
                raise RuntimeError(str(reply['error']))
            if 'return' in reply:
                return reply['return']


def pull_round(qmp, serial, number, qdev, steps):
    """One round: wait for the program, pull the disk, check its removal, plug the other
    disk in. Returns the problems and the ID of the new device."""
    problems = []
    step = {'round': number}
    steps.append(step)
    limit = 300 if number == 1 else 120
    if virtio_boot.wait_for_line(serial, rf'{USES_LINE % number}|{FAILED_LINE.pattern}', limit) is None:
        return [f'round {number}: the program does not use the disk'], qdev
    text = serial.read_text(errors='replace')
    if FAILED_LINE.search(text):
        return [f'round {number}: ' + FAILED_LINE.search(text)[0]], qdev
    disk = virtio_boot.find_usb_disk(text)
    if disk is None:
        return [f'round {number}: usbd logged no disk'], qdev
    step['disk'] = disk

    time.sleep(PULL_DELAYS[number - 1])
    start = len(serial.read_text(errors='replace'))
    pulled = time.monotonic()
    qmp('device_del', {'id': qdev})
    error = virtio_boot.wait_for_line(serial, ERROR_LINE % number, ERROR_SECONDS)
    if error is None:
        problems.append(f'round {number}: no request of the program failed within {ERROR_SECONDS} seconds')
    else:
        step.update(error_after_seconds=round(time.monotonic() - pulled, 1), failed=error[1],
                    status=int(error[2]), requests=int(error[3]))

    where, address, device = disk
    if virtio_boot.wait_for_line(serial, virtio_boot.USB_REMOVED_LINE % (where, device, address), 60) is None:
        problems.append(f'round {number}: usbd logged no removal of disk {device}')
        return problems, qdev
    problems += [f'round {number}: {problem}'
                 for problem in virtio_boot.check_usb_disk_removal(serial, start, disk, step)]
    if step.get('devices_left') != steps[0].get('devices_left'):
        problems.append(f"round {number}: deviced has {step.get('devices_left')} devices left, "
                        f"after the first pull it had {steps[0].get('devices_left')}")
    if virtio_boot.wait_for_line(serial, rf'{PASS_LINE % number}|{FAILED_LINE.pattern}', 30) is None:
        problems.append(f'round {number}: the program did not end the round')

    text = serial.read_text(errors='replace')[start:]
    step['warnings'] = [line for line in text.splitlines() if re.search(r'\[(?:warn|error)-', line)]
    bad = unexpected_lines(text)
    if bad:
        problems.append(f'round {number}: ' + '; '.join(bad[:5]))

    node, serial_number, _ = virtio_boot.USB_DISKS[number % 2]
    qdev = f'usbstick{number}'
    qmp('device_add', {'driver': 'usb-storage', 'id': qdev, 'bus': 'usbxhci.0', 'port': PORT,
                       'drive': f'usbdisk-{node}', 'serial': serial_number})
    return problems, qdev


def run_rounds(qmp, serial):
    """All rounds. Stops after the first one with a problem."""
    problems = []
    steps = []
    qdev = 'usbstick'
    for number in range(1, len(PULL_DELAYS) + 1):
        problems, qdev = pull_round(qmp, serial, number, qdev, steps)
        if problems:
            break
    if not problems:
        # The disk that was plugged in last must be mounted too.
        serial_number = virtio_boot.USB_DISKS[len(PULL_DELAYS) % 2][1]
        plugs = [number % 2 for number in range(len(PULL_DELAYS) + 1)].count(len(PULL_DELAYS) % 2)
        mounted = re.compile(virtio_boot.USB_DISK_MOUNTED_LINE % re.escape(serial_number))
        deadline = time.monotonic() + 60
        while (len(mounted.findall(serial.read_text(errors='replace'))) < plugs
               and time.monotonic() < deadline):
            time.sleep(0.5)
        if len(mounted.findall(serial.read_text(errors='replace'))) < plugs:
            problems.append('the disk of the last plug was not mounted')
        if 'diskpull: PASS all' not in serial.read_text(errors='replace'):
            problems.append('the program did not pass')
    return {'problems': problems, 'rounds': steps}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the images and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--keep-images', action='store_true', help='Keep the images after the run')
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
    images = {}
    try:
        with tempfile.TemporaryDirectory(prefix='vali-usb-disk-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, mkcdk)
        images = virtio_boot.build_usb_disks(out, mkcdk)

        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(executable, arch, out, system, args.firmware, args.smp)
        command += ['-qmp', 'stdio', '-device', 'qemu-xhci,id=usbxhci']
        for name, image in images.items():
            command += ['-blockdev', f'driver=raw,node-name=usbdisk-{name},file.driver=file,'
                        f'file.filename={image.as_posix()}']
        name, serial_number, _ = virtio_boot.USB_DISKS[0]
        command += ['-device', f'usb-storage,id=usbstick,bus=usbxhci.0,port={PORT},drive=usbdisk-{name},'
                    f'serial={serial_number}']
        (out / 'command.json').write_text(json.dumps(command, indent=2))

        with (out / 'qemu.log').open('w') as log:
            # QEMU's temporary disk snapshot must be writable even when the
            # host's default /var/tmp is not.
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
                                       bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
            try:
                seen = run_rounds(Qmp(process), out / 'serial.log')
                exited = process.poll() is not None
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            system.unlink(missing_ok=True)
            for image in images.values():
                image.unlink(missing_ok=True)
                image.with_name('sdcard.orig').unlink(missing_ok=True)

    text = thread_end_boot.read_log(out)
    fatal = [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]
    checks = {'rounds': not seen['problems'], 'no_fatal_line': not fatal, 'qemu_did_not_exit': not exited}
    result = {'arch': arch, 'smp': args.smp, 'checks': checks, 'fatal_lines': fatal, **seen,
              'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('USB disk boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
