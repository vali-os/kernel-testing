"""Test the USB HID driver's setup, report handling and log lines on a POSIX host.

Builds testing/hid_setup_test.c, which includes the driver's hid.c and
functions.c (modules/input/hid-usb) and the HID common library's hid.c,
report_parser.c and report_handler.c (modules/input/hid-common), with ASan
and UBSan. The library alone is tested by hid_core_test.py.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DIRECTORIES = ('modules/input/hid-usb', 'modules/input/hid-common')
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

# The device build keeps the per-event trace lines off. They are only
# compiled in when __TRACE is defined at the top of report_handler.c.
handler = (ROOT / 'modules/input/hid-common/report_handler.c').read_text()
if '\n//#define __TRACE\n' not in handler:
    raise RuntimeError('report_handler.c must keep __TRACE off in normal builds')

with tempfile.TemporaryDirectory(prefix='vali-hid-') as directory:
    for contract, side in (('input.gr', '--server'), ('usbhost.gr', '--client')):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols/contracts' / contract),
                        '--out', directory, '--lang-c', side],
                       check=True, stdout=subprocess.DEVNULL)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-fms-extensions',
             '-Wno-macro-redefined', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-g', '-I' + directory]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/include', 'librt/libgracht/include', 'librt/libusb/include')]
    binary = str(Path(directory) / 'hid_setup_test')

    def build_and_run(sources):
        """Builds the setup test against a copy of the driver and library
        directories, with the given sources (path below modules/input to
        text) in place of the real ones, and runs it. The test includes the
        sources by the paths ../modules/input/..., so the copy keeps that
        layout. Returns the result, or None on a timeout."""
        for name in DIRECTORIES:
            copy = Path(directory) / name
            copy.mkdir(parents=True, exist_ok=True)
            for path in (ROOT / name).iterdir():
                if path.is_file():
                    key = path.parent.name + '/' + path.name
                    (copy / path.name).write_text(sources.get(key, path.read_text()))
        mirror = Path(directory) / 'testing'
        mirror.mkdir(exist_ok=True)
        (mirror / 'hid_setup_test.c').write_text((ROOT / 'testing/hid_setup_test.c').read_text())
        subprocess.run(flags + ['-I' + str(Path(directory) / DIRECTORIES[0]),
                                str(mirror / 'hid_setup_test.c'), '-o', binary], check=True)
        try:
            return subprocess.run([binary], capture_output=True, text=True, timeout=30)
        except subprocess.TimeoutExpired:
            return None

    result = build_and_run({})
    print(result.stdout, end='')
    if result.returncode != 0:
        print(result.stderr)
        raise RuntimeError('hid_setup_test failed')

    if args.mutation_check:
        sources = {path.parent.name + '/' + path.name: path.read_text()
                   for name in DIRECTORIES for path in (ROOT / name).glob('*.c')}

        def change(name, before, after):
            assert sources[name].count(before) == 1, before
            return {name: sources[name].replace(before, after)}

        mutations = {
            # The first-report line comes with every report.
            'first-report line repeats': change(
                'hid-common/report_handler.c', '        state->InputState = HID_INPUT_STARTED;\n', ''),
            # The start line is missing.
            'no start line': change('hid-usb/hid.c', '    __LogDeviceStart(hidDevice);\n', ''),
            # The line of a keyboard names no key.
            'first key not recorded': change(
                'hid-common/report_handler.c', '        state->FirstKeyUsage = keyUsage;', '        (void)0;'),
            # A second top-level collection replaces the first, as before N1.
            'only one top-level collection': change(
                'hid-common/report_parser.c',
                '        if (context->CurrentCollection->Parent == context->RootCollection) {',
                '        if (context->CurrentCollection->Parent == context->RootCollection) {\n'
                '            context->RootCollection->Childs = NULL;'),
            # The consumer control is described as other.
            'consumer control not named': change(
                'hid-common/hid.c', '        return __COLLECTION_CONSUMER_CONTROL;',
                '        return __COLLECTION_OTHER;'),
            # The input reports are not counted.
            'reports not counted': change(
                'hid-common/report_parser.c', '            state->InputReportCount++;', ''),
            # The events of the library go nowhere.
            'button events not sent': change(
                'hid-usb/functions.c', '    ctt_input_event_button_event_all(\n', '    if (0) ctt_input_event_button_event_all(\n'),
            # The transfer ends inside a packet slot.
            'transfer not a whole number of packets': change(
                'hid-usb/hid.c', '    hidDevice->TransferLength = HID_INTERRUPT_BUFFER_SIZE -\n'
                '            (HID_INTERRUPT_BUFFER_SIZE % hidDevice->PacketSize);',
                '    hidDevice->TransferLength = HID_INTERRUPT_BUFFER_SIZE;'),
            # No warning for reports that are longer than a packet.
            'long reports not warned': change(
                'hid-usb/hid.c', '    if (hidDevice->State.ReportLength > hidDevice->PacketSize) {',
                '    if (0) {'),
            # Every failed transfer gives a warning.
            'failed transfers warned each time': change(
                'hid-usb/hid.c', '    if (hidDevice->FailedTransfers == 1) {', '    if (1) {'),
            # A stall is not cleared.
            'stall not cleared': change(
                'hid-usb/hid.c', '            __RecoverStall(hidDevice);\n', ''),
            # A refused SET_IDLE gives a warning, as before N1.
            'SET_IDLE refusal warned': change(
                'hid-usb/functions.c', '        TRACE("HidSetupGeneric SET_IDLE was refused: %u", osStatus);',
                '        WARNING("HidSetupGeneric SET_IDLE was refused: %u", osStatus);'),
            # A refused SET_PROTOCOL stops the device, as before N1.
            'SET_PROTOCOL refusal fatal': change(
                'hid-usb/functions.c', '                        hidDevice->Base->Base.Id);\n            }',
                '                        hidDevice->Base->Base.Id);\n                return osStatus;\n'
                '            }'),
            # A refused GET_PROTOCOL stops the device, as before N1.
            'GET_PROTOCOL refusal fatal': change(
                'hid-usb/functions.c', '            currentProtocol = HID_DEVICE_PROTOCOL_BOOT;\n        }',
                '            return osStatus;\n        }'),
            # The key trace line is missing.
            'no key trace line': change(
                'hid-common/report_handler.c',
                '                        TRACE("HID %u: key 0x%x %s, usage 0x%x, modifiers 0x%x",',
                '                        if (0) TRACE("HID %u: key 0x%x %s, usage 0x%x, modifiers 0x%x",'),
        }
        for name, changed in mutations.items():
            result = build_and_run(changed)
            if result is not None and result.returncode == 0:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: ' + name)
