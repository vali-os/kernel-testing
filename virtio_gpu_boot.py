"""Boot Vali on QEMU with virtio-gpu-pci and testing/target/displaytest (--arguments virtio-gpu).

Checks:
- virtio-gpu binds and advertises the display protocol, and BootFramebufferEnumerate
  skips the legacy boot framebuffer (fb-display does not start).
- displaytest verifies DISPLAY_FEATURE_CURSOR (set_cursor, move_cursor, hide),
  switches to mode 1 and back to mode 0 when multiple modes are reported, shows
  pixel-exact color bars, and exits without close so syslogd returns to the screen.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess

import console_picture
import fb_display_boot
import power_boot
import sdtransfer_image
import thread_end_boot
import usb_disk_boot

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
ARGUMENTS = 'virtio-gpu'

VIRTIO_GPU_READY = re.compile(r'virtio-gpu \d+: ready \(\d+/\d+ scanouts')
BOOT_FB_SKIPPED = re.compile(r'BootFramebufferEnumerate: a bus display driver is present, skipping')
FB_DISPLAY_SERVING = console_picture.SERVING
STARTED = re.compile(r'displaytest: starting, arguments "virtio-gpu"')
FOUND = re.compile(r'displaytest: found device \d+ on driver \d+')
MODE = re.compile(r'displaytest: output 0 mode 0 is (\d+)x(\d+) @ \d+ mHz')
DEVICE_LINE = re.compile(r'displaytest: device backend=(\d+) features=0x([0-9a-f]+) modes=(\d+)')
CURSOR_PASS = re.compile(r'displaytest: PASS virtio-gpu cursor plane')
BARS_SHOWN = re.compile(r'displaytest: PASS color bars active on HDMI0')
ENDING = re.compile(r'displaytest: virtio-gpu: ending without close, the log should come back to the screen')
FAILED = re.compile(r'(?:displaytest: FAIL|display-client:)[^\n]*')
SESSION_ENDS = fb_display_boot.SESSION_ENDS


def qemu_command(executable, arch, machine, out, disk, firmware, smp):
    command = thread_end_boot.qemu_command(executable, arch, out, disk, firmware, smp)
    if arch == 'aarch64':
        command += ['-device', 'virtio-gpu-pci']
    else:
        command[command.index('-machine') + 1] = machine
        command += ['-vga', 'none', '-device', 'virtio-gpu-pci']
    return command + ['-qmp', 'stdio']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, required=True)
    parser.add_argument('--firmware-vars', type=Path, required=True)
    parser.add_argument('--machine', choices=['q35', 'pc'], default='q35')
    parser.add_argument('--qemu', type=Path)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--timeout', type=int, default=600)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    disk = args.disk.resolve()
    image = json.loads(disk.with_suffix('.json').read_text())
    if (image['program'], image['arguments']) != ('displaytest', ARGUMENTS):
        parser.error(f'{disk} is not a displaytest --arguments {ARGUMENTS} image')
    arch = image['arch']
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = qemu_command(executable, arch, args.machine, out, disk, args.firmware, args.smp)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    with (out / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log,
                                   text=True, bufsize=1, cwd=out, env={**os.environ, 'TMPDIR': str(out)})
        try:
            guest = fb_display_boot.Guest(process, usb_disk_boot.Qmp(process), out, args.timeout)
            pictures = {}
            if fb_display_boot.wait_for(guest, BARS_SHOWN, failed=FAILED):
                picture, snap_log = guest.picture('during')
                guest.resume()
                mode = MODE.search(snap_log)
                if ENDING.search(snap_log):
                    pictures['during'] = ['the picture came after the hold']
                elif mode is None:
                    pictures['during'] = ['mode line missing']
                else:
                    pictures['during'] = fb_display_boot.compare_bars(
                        picture, (int(mode.group(1)), int(mode.group(2))))
            if fb_display_boot.wait_for(guest, ENDING, failed=FAILED):
                fb_display_boot.wait_for(guest, SESSION_ENDS, failed=FAILED)
                while True:
                    picture, snap_log = guest.picture('after')
                    guest.resume()
                    after_problems = []
                    ending_match = ENDING.search(snap_log)
                    if fb_display_boot.shows_bars(picture):
                        after_problems.append('still shows color bars')
                    if not picture.pixels.strip(b'\x00'):
                        after_problems.append('screen is all black')
                    if ending_match is None or fb_display_boot.IMAGE_SHOWN.search(snap_log, ending_match.end()) is None:
                        after_problems.append('syslogd did not report console image after ending')
                    pictures['after'] = after_problems
                    if not after_problems or not guest.goes_on():
                        break
            exit_code = process.poll()
        finally:
            power_boot.stop(process)

    text = thread_end_boot.read_log(out)
    problems = []
    for line in text.splitlines():
        if any(marker in line for marker in FATAL_MARKERS):
            problems.append('guest crashed: ' + line)
    if exit_code is not None:
        problems.append(f'QEMU exited early with {exit_code}')
    if guest.timed_out:
        problems.append('run timed out')
    if VIRTIO_GPU_READY.search(text) is None:
        problems.append('virtio-gpu did not report ready')
    if FB_DISPLAY_SERVING.search(text) is not None:
        problems.append('fb-display also started alongside virtio-gpu')
    if STARTED.search(text) is None:
        problems.append('displaytest did not start')
    if FOUND.search(text) is None:
        problems.append('displaytest did not find virtio-gpu')
    dev = DEVICE_LINE.search(text)
    if dev is None:
        problems.append('displaytest did not log device info')
    elif dev.group(1) != '5':
        problems.append(f'expected backend 5 (VIRTIO_GPU), got {dev.group(1)}')
    if CURSOR_PASS.search(text) is None:
        problems.append('cursor plane check did not pass')
    refused = FAILED.findall(text)
    if refused:
        problems.append('displaytest failure: ' + refused[0])
    if BARS_SHOWN.search(text) is None:
        problems.append('color bars were not presented')
    ending_match = ENDING.search(text)
    if ending_match is None:
        problems.append('displaytest did not reach exit')
    elif fb_display_boot.IMAGE_SHOWN.search(text, ending_match.end()) is None:
        problems.append('syslogd got no console image on the screen after displaytest exited')
    if SESSION_ENDS.search(text) is None:
        problems.append('display session did not end after client exit')
    for name in ('during', 'after'):
        problems.extend(f'{name}: {p}' for p in pictures.get(name, [f'missing picture {name}']))

    result = {
        'arch': arch,
        'machine': args.machine if arch != 'aarch64' else 'virt',
        'image_sha256': sdtransfer_image.sha256(disk),
        'build': image['build'],
        'device_line': None if dev is None else dev.group(0),
        'boot_fb_skipped': BOOT_FB_SKIPPED.search(text) is not None,
        'problems': problems,
        'pass': not problems,
    }
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2), flush=True)
    if problems:
        raise SystemExit('virtio-gpu boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
