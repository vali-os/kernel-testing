#!/usr/bin/env python3
"""Test the choice of a USB configuration in usbd on a POSIX host.

Builds testing/usbd_enumeration_steps_test.c, which includes the real
services/usbd/devices.c and configuration.c, and runs it under the address
and undefined behavior sanitizers. With --mutation-check each change below is
made to a copy of the usbd sources, and the test must fail for every one.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROTOCOLS = ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem',
             'contracts/usbhost')
INCLUDES = ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
            'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
            'librt/libgracht/include', 'librt/libacpi/source/include', 'services/deviced',
            'services/deviced/include', 'librt/libusb/include')
FLAGS = ['-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
         '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DTESTING', '-DMOLLENOS', '-DVALI',
         '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']

# Each entry: a name, the file under services/usbd, the text to find once and
# its replacement.
MUTATIONS = [
    ('RNDIS first is not passed over', 'configuration.c',
     'if (summary->Index == 0 && hasInterface && __IsWindowsNetworkProtocol(summary)) {',
     'if (false) {'),
    ('RNDIS is passed over at every position', 'configuration.c',
     'if (summary->Index == 0 && hasInterface && __IsWindowsNetworkProtocol(summary)) {',
     'if (hasInterface && __IsWindowsNetworkProtocol(summary)) {'),
    ('every CDC abstract control interface counts as RNDIS', 'configuration.c',
     'summary->Protocol == RNDIS_PROTOCOL) {',
     'true) {'),
    ('ActiveSync first is not passed over', 'configuration.c',
     'return summary->Class == USB_CLASS_MISC &&',
     'return false &&'),
    ('a vendor specific interface counts as a class interface', 'configuration.c',
     '            summary->Class != USB_CLASS_VENDOR_SPEC) {',
     '            true) {'),
    ('a vendor specific device class is ignored', 'configuration.c',
     'if (deviceClass != USB_CLASS_VENDOR_SPEC && hasInterface &&',
     'if (hasInterface &&'),
    ('a configuration without interfaces counts as a class configuration', 'configuration.c',
     'if (deviceClass != USB_CLASS_VENDOR_SPEC && hasInterface &&',
     'if (deviceClass != USB_CLASS_VENDOR_SPEC &&'),
    ('the last vendor specific configuration wins', 'configuration.c',
     'if (fallback == NULL) {',
     'if (true) {'),
    ('the position in the list is returned', 'configuration.c',
     '            return summary->Index;',
     '            return (uint8_t)i;'),
    ('no answer when only a passed over configuration could be read', 'configuration.c',
     'return summaryCount > 0 ? summaries[0].Index : 0;',
     'return 1;'),
    ('the chosen position is not stored', 'devices.c',
     'device->Base.configuration_index = __ChooseConfiguration(device);',
     '(void)__ChooseConfiguration(device);'),
    ('a device with one configuration is read by position', 'devices.c',
     'if (device->ConfigurationCount > 1) {',
     'if (device->ConfigurationCount > 0) {'),
    ('the stored length of position 0 is used for the picked configuration', 'devices.c',
     '    device->Base.configuration_length = 0;\n\n'
     '    transferStatus = UsbGetActiveConfigDescriptor(',
     '    transferStatus = UsbGetActiveConfigDescriptor('),
    ('more configurations are read than the list holds', 'devices.c',
     'i < device->ConfigurationCount && summaryCount < USB_CONFIGURATION_CHOICE_MAX; i++) {',
     'i < device->ConfigurationCount; i++) {'),
    ('a configuration that could not be read is used', 'devices.c',
     '                    i, device->ConfigurationCount, __TransferCodeName(transferStatus));\n'
     '            continue;',
     '                    i, device->ConfigurationCount, __TransferCodeName(transferStatus));'),
    ('the first interface of a configuration without interfaces is read', 'devices.c',
     '        if (configuration.base.NumInterfaces != 0) {\n            summary->Class',
     '        if (true) {\n            summary->Class'),
    ('the class is taken from a selected configuration without interfaces', 'devices.c',
     'if (device->Class == USB_CLASS_INTERFACE && configuration.base.NumInterfaces != 0) {',
     'if (device->Class == USB_CLASS_INTERFACE) {'),
    ('the configuration count of the device is not kept', 'devices.c',
     '    device->ConfigurationCount = deviceDescriptor.ConfigurationCount;\n',
     ''),
    ('the value of the first configuration is selected', 'devices.c',
     'device->DefaultConfiguration = configuration.base.ConfigurationValue;',
     'device->DefaultConfiguration = 1;'),
]


def build_and_run(directory, generated):
    """Build the test from the usbd sources in directory. Returns True when it passes."""
    binary = str(directory / 'test')
    command = [os.environ.get('CC', 'clang')] + FLAGS + ['-I' + str(generated)]
    command += ['-I' + str(ROOT / path) for path in INCLUDES]
    command += [str(directory / 'testing/usbd_enumeration_steps_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    try:
        return subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=120)
    except subprocess.TimeoutExpired:
        return None


def mirror(directory):
    """Copy the test and the usbd sources, keeping the relative paths the test includes."""
    shutil.copytree(ROOT / 'services/usbd', directory / 'services/usbd',
                    ignore=shutil.ignore_patterns('docs'))
    (directory / 'testing').mkdir()
    shutil.copy(ROOT / 'testing/usbd_enumeration_steps_test.c', directory / 'testing')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='usbd-configuration-') as temporary:
        temporary = Path(temporary)
        generated = temporary / 'generated'
        generated.mkdir()
        for protocol in PROTOCOLS:
            subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                            '--service', str(ROOT / 'protocols' / (protocol + '.gr')),
                            '--out', str(generated), '--lang-c', '--client', '--server'],
                           check=True, stdout=subprocess.DEVNULL)

        clean = temporary / 'clean'
        mirror(clean)
        result = build_and_run(clean, generated)
        if result is None or result.returncode != 0:
            print(result.stdout.decode() if result else 'timeout')
            raise RuntimeError('usbd configuration test failed')
        print(result.stdout.decode(), end='', flush=True)
        if not args.mutation_check:
            return

        for number, (name, file, old, new) in enumerate(MUTATIONS):
            directory = temporary / f'mutant-{number}'
            mirror(directory)
            source = directory / 'services/usbd' / file
            text = source.read_text()
            if text.count(old) != 1:
                raise RuntimeError(f'mutation "{name}": text found {text.count(old)} times in {file}')
            source.write_text(text.replace(old, new))
            result = build_and_run(directory, generated)
            if result is not None and result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)
        print(f'usbd configuration choice: {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
