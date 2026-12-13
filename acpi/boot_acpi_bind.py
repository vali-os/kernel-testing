#!/usr/bin/env python3
"""Boot QEMU with testing/virtio_boot.py and check how drivers bind to the
devices of the ACPI device bus (stage B3 of docs/acpi-device-bus-design.md).

--expect acpi (AMD64): the PS/2 driver binds to the keyboard (PNP0303) and
    mouse (PNP0F13) devices of the namespace, takes its ports from the
    keyboard device and the interrupt of each port from its device, and
    fixed.c registers no controller (D27). q35 and pc both list these
    devices, so no QEMU machine reaches the controller of fixed.c. Its rule
    is checked on the host (testing/firmware/legacy_fixed_test.c).
--expect pl011 (generic AArch64): QEMU gets a second serial port, so QEMU
    virt lists a second PL011 (COM1, ARMH0011). The console COM0 stays kernel
    managed and unbound, and the PL011 driver binds to COM1.

The boot itself must pass virtio_boot.py's own checks. With --expect pl011
the second port comes from virtio_boot.py's --second-serial, so those checks
expect COM1. Options after --
are passed to virtio_boot.py, for example --ps2-input or --machine q35.
Run each guest inside a memory-capped scope (AGENTS.md).
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
VIRTIO_BOOT = ROOT / 'testing/virtio_boot.py'


# The code of stage B3 logs one line per device at trace level and one
# summary at debug level. A warning or error from it on QEMU, where every
# device is described correctly, means a per-device warning came back or
# something failed. syslogd shows warnings and errors on the screen, so a
# line per device would push the boot log off it on a machine with about a
# hundred ACPI devices.
B3_SOURCES = ('DmDeviceDescribeDma', 'DmDmaRegisterDevice', 'DmPublication', 'DmDriverFind',
              'acpi: ', 'LegacyEnumerate', 'PS2', 'PL011')
WARNING_LINE = re.compile(r'\[(?:warn|error)-\d+-\d+\] (.*)')


def check_warnings(text):
    """Warnings and errors that the code of B3 printed."""
    lines = [match.group(1) for match in WARNING_LINE.finditer(text)]
    found = [line for line in lines if any(line.startswith(source) for source in B3_SOURCES)]
    if found:
        return [f'{len(found)} warning or error lines from the ACPI bus, its drivers or the DMA '
                f'description, first: {found[0]}']
    return []


def check_acpi(text):
    """PS/2 through the ACPI device bus on AMD64."""
    problems = []
    found = re.findall(r'DmDriverFind: ACPI device \d+ \((\S+)\) goes to ([^,\s]+)', text)
    taken = sorted(hid for hid, driver in found if driver.endswith('ps2.dll'))
    if taken != ['PNP0303', 'PNP0F13']:
        problems.append(f'the PS/2 driver took the ACPI devices {taken}, not PNP0303 and PNP0F13')
    if not re.search(r'PS2: controller of \\_SB_\.\S*KBD_ at ports 0x60 and 0x64', text):
        problems.append('the PS/2 driver did not take its ports from the keyboard device')
    if not re.search(r'PS2: the second port uses the interrupt of \\_SB_\.\S*MOU_', text):
        problems.append('the PS/2 driver did not take the mouse device')
    if 'LegacyEnumerate: the ACPI namespace lists the PS/2 controller' not in text:
        problems.append('fixed.c did not leave the controller to the ACPI device bus')
    if re.search(r'PS2: (a second controller|the resources of|.* does not list the ports)', text):
        problems.append('the PS/2 driver refused an ACPI device')
    return problems


def check_pl011(text, second):
    """The second PL011 of QEMU virt on generic AArch64."""
    problems = []
    if not re.search(r'acpi: dev P \\_SB_\.COM1 ids=ARMH0011 uid=1 ', text):
        problems.append('QEMU virt did not list COM1 as a published ARMH0011 device')
    if not re.search(r'acpi: kernel managed: COM0:ARMH0011 console', text):
        problems.append('the console COM0 is not kernel managed')
    found = re.findall(r'DmDriverFind: ACPI device \d+ \((\S+)\) goes to ([^,\s]+)', text)
    pl011 = [driver for hid, driver in found if hid == 'ARMH0011']
    if len(pl011) != 1 or not pl011[0].endswith('pl011.dll'):
        problems.append(f'ARMH0011 devices went to {pl011}, expected one to pl011.dll')
    if not re.search(r'PL011 \d+: port of \\_SB_\.COM1 started at a fixed rate of 115200', text):
        problems.append('the PL011 driver did not start the port of COM1')
    if 'PL011' in text and re.search(r'PL011 \d+: .*COM0', text):
        problems.append('the PL011 driver touched the console COM0')
    if second is None:
        problems.append('the second serial port was not captured')
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--expect', choices=['acpi', 'pl011'], required=True)
    parser.add_argument('--arch', choices=['amd64', 'arm64'], required=True)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--qemu', required=True)
    parser.add_argument('--firmware', required=True)
    parser.add_argument('--firmware-vars', required=True)
    parser.add_argument('rest', nargs=argparse.REMAINDER,
                        help='-- followed by more options for virtio_boot.py')
    args = parser.parse_args()
    if (args.expect == 'pl011') != (args.arch == 'arm64'):
        parser.error('--expect pl011 is the AArch64 check, acpi the AMD64 check')

    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    second = None
    rest = args.rest[1:] if args.rest[:1] == ['--'] else args.rest
    if args.expect == 'pl011':
        second = output / 'serial2.log'
        rest = ['--second-serial', str(second)] + rest
    command = [sys.executable, str(VIRTIO_BOOT), '--arch', args.arch, '--disk', str(args.disk.resolve()),
               '--output', str(output / 'boot'), '--qemu', args.qemu, '--firmware', args.firmware,
               '--firmware-vars', args.firmware_vars] + rest
    boot = subprocess.run(command, capture_output=True, text=True)
    (output / 'virtio_boot.out').write_text(boot.stdout + boot.stderr)
    serial = output / 'boot/serial.log'
    text = serial.read_text(errors='replace') if serial.exists() else ''

    if args.expect == 'acpi':
        problems = check_acpi(text)
    else:
        problems = check_pl011(text, second if second is not None and second.exists() else None)
    problems += check_warnings(text)
    if boot.returncode != 0:
        problems.append(f'virtio_boot.py failed ({boot.returncode}), see virtio_boot.out')

    result = {'expect': args.expect, 'arch': args.arch, 'virtio_boot': boot.returncode,
              'problems': problems, 'pass': not problems}
    (output / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    return 0 if result['pass'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
