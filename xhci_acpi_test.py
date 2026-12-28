#!/usr/bin/env python3
"""Run testing/xhci_acpi_test.c and testing/dwc3_test.c, the host tests of
the xHCI driver on a controller that ACPI describes (stage B4 of
docs/acpi-device-bus-design.md, decision D25) and of its RP1 DWC3 profile.

xhci_acpi_test.c runs the real controller.c, dwc3.c and interrupt.c of
modules/serial/usb/xhci against a register model of the laptop's DWC_usb31
core. dwc3_test.c checks the RP1 profile alone.

With --mutation-check, each mutation of the driver sources must make one of
the two tests fail with a check line. The working tree is never changed: the
mutated copies are written to a temporary directory and included from there.

Set CC to the compiler (default clang). Needs Python 3, Clang with the
address and undefined behaviour sanitizers.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'modules/serial/usb/xhci'
SOURCES = ('controller.c', 'dwc3.c', 'interrupt.c')

# (file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    ('controller.c', '        __AcpiAnnounce(controller, acpi);\n', '',
     'no line names the device before the first register read'),
    ('controller.c', '    if (strcmp(acpi->Ids, XHCI_ACPI_HID_QUALCOMM_DWC3) != 0) {',
     '    if (!AcpiDeviceHasId(acpi, XHCI_ACPI_HID_QUALCOMM_DWC3)) {',
     'a QCOM0FEE _CID also reads the DWC3 registers'),
    ('controller.c', '    if (strcmp(acpi->Ids, XHCI_ACPI_HID_QUALCOMM_DWC3) != 0) {', '    if (0) {',
     'every ACPI controller reads the DWC3 registers'),
    ('controller.c', '    if (Dwc3IsDevice(device)) {', '    if (Dwc3IsDevice(device) || acpi != NULL) {',
     'the RP1 DWC3 profile runs for an ACPI controller'),
    ('controller.c', '    capability = READ_VOLATILE(*(volatile reg32_t*)base);',
     '    capability = READ_VOLATILE(controller->CapRegisters->CapLength);',
     'CAPLENGTH is read with an 8-bit access'),
    ('controller.c', '(controller->HccParams1 & XHCI_HCCPARAMS1_CSZ) ? 64 : 32;',
     '(controller->HccParams1 & XHCI_HCCPARAMS1_CSZ) ? 32 : 32;', '64-byte contexts are ignored'),
    ('controller.c', '            WRITE_VOLATILE(*capability, value | XHCI_LEGSUP_OS_OWNED);\n', '',
     'the firmware handoff does not ask for the controller'),
    ('controller.c', '    if (controller->Base.PortCount > USB_MAX_PORTS) {',
     '    if (controller->Base.PortCount > 16) {', 'root ports above 16 are not used'),
    ('controller.c', '        controller->Base.PortCount = USB_MAX_PORTS;\n', '',
     'a controller with more ports than usbd can hold is not limited'),
    ('dwc3.c', '    DEBUG("XHCI %u: DWC3 core GSNPSID',
     '    DeviceIoWrite(registers, DWC3_GLOBAL_BASE + DWC3_GCTL_OFFSET, control, 4);\n'
     '    DEBUG("XHCI %u: DWC3 core GSNPSID', 'the identity log writes GCTL'),
    ('dwc3.c', '    *length = DWC3_XHCI_LENGTH;\n', '', 'the RP1 profile no longer limits the xHCI window'),
    ('interrupt.c', '        XhciDevicesFailDetaches(controller);\n', '',
     'a host error leaves a detach waiting'),
    ('interrupt.c', '                portEvent = 1;\n', '', 'a port event does not scan the ports'),
]


def generate_protocols(directory):
    for protocol in ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem',
                     'contracts/usbhost'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'), '--service',
                        str(ROOT / 'protocols' / (protocol + '.gr')), '--out', str(directory), '--lang-c',
                        '--client', '--server'], check=True, stdout=subprocess.DEVNULL)


def flags(directory):
    result = ['-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
              '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DTESTING', '-DMOLLENOS', '-DVALI',
              '-Wno-macro-redefined', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
              '-I' + str(directory)]
    for include in ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include', 'services/deviced',
                    'services/deviced/include', 'librt/libusb/include'):
        result.append('-I' + str(ROOT / include))
    return result


def build(directory, test, output, source_directory=None):
    """Build one test. With source_directory, the driver files are taken
    from there: the test is copied next to a mutated driver tree, so its
    relative includes reach the mutated files."""
    compiler = os.environ.get('CC', 'clang')
    source = ROOT / 'testing' / test
    if source_directory is not None:
        tree = Path(source_directory)
        (tree / 'testing').mkdir(parents=True, exist_ok=True)
        copy = tree / 'testing' / test
        copy.write_text(source.read_text())
        source = copy
    # Only the controller test uses the lists of libds.
    extra = [str(ROOT / 'librt/libds/list.c')] if test == 'xhci_acpi_test.c' else []
    command = [compiler] + flags(directory) + [str(source)] + extra + ['-o', str(output)]
    subprocess.run(command, check=True)
    return output


def mutated_tree(directory, name, before, after):
    """A copy of the driver directory, at the same relative place, with one
    file changed."""
    tree = Path(directory) / 'tree'
    driver = tree / 'modules/serial/usb/xhci'
    driver.mkdir(parents=True, exist_ok=True)
    for path in DRIVER.iterdir():
        if path.is_file():
            (driver / path.name).write_text(path.read_text())
    common = tree / 'modules/serial/usb/common'
    if not common.exists():
        common.symlink_to(ROOT / 'modules/serial/usb/common')
    text = (DRIVER / name).read_text()
    if text.count(before) != 1:
        raise SystemExit(f'mutation anchor missing or repeated in {name}: {before!r}')
    (driver / name).write_text(text.replace(before, after))
    return tree


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-xhci-acpi-') as directory:
        generate_protocols(directory)
        for test in ('xhci_acpi_test.c', 'dwc3_test.c'):
            binary = build(directory, test, Path(directory) / test.replace('.c', ''))
            result = run(binary)
            print(result.stdout, end='')
            if result.returncode != 0:
                print(result.stderr, end='')
                raise SystemExit(f'{test} failed with {result.returncode}')
        if not args.mutation_check:
            return
        for name, before, after, reason in MUTATIONS:
            tree = mutated_tree(directory, name, before, after)
            caught = False
            for test in ('xhci_acpi_test.c', 'dwc3_test.c'):
                binary = build(directory, test, Path(directory) / 'mutant', tree)
                result = run(binary)
                if result.returncode != 0:
                    if 'line ' not in result.stdout:
                        raise SystemExit(f'Mutation "{reason}" failed without a check line:\n'
                                         f'{result.stdout}{result.stderr}')
                    caught = True
                    break
            if not caught:
                raise SystemExit(f'Mutation survived: {reason}')
            print(f'Rejected mutation: {reason}')


if __name__ == '__main__':
    main()
