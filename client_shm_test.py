"""Test ordinary USB client storage on a POSIX host."""
import argparse
import os
import shlex
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='client-shm-') as directory:
    # Generate the headers used by the real client code in this test's directory.
    for service in ('device', 'file', 'process', 'storage', 'contracts/filesystem',
                    'contracts/usbhost', 'contracts/usbhub', 'contracts/storage'):
        subprocess.run([
            'python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
            '--service', str(ROOT / 'protocols' / (service + '.gr')),
            '--out', directory, '--lang-c', '--client', '--server',
        ], check=True)
    # Keep host standard headers while using the actual target declarations.
    (Path(directory) / 'internal').mkdir()
    (Path(directory) / 'internal/_utils.h').write_text(
        (ROOT / 'librt/libc/include/internal/_utils.h').read_text())
    includes = ['testing/netadapter/include', 'testing/include', 'modules/storage/sata',
                'librt/libos/include', 'librt/libgracht/include',
                'librt/libddk/system/include', 'librt/libds/include', 'librt/libusb/include']
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
               '-DVALI', '-DTESTING', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
               '-Wno-unused-parameter', '-Wno-sign-compare', '-ffunction-sections', '-fdata-sections',
               # The descriptor tests feed the parser bytes a broken device could send. The
               # sanitizers turn a read or write outside those bytes, and a leak, into a failure.
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    command += ['-I' + directory] + ['-I' + str(ROOT / path) for path in includes]
    command += [str(ROOT / 'testing/client_shm_test.c'), str(ROOT / 'librt/libds/list.c'),
                '-Wl,--gc-sections', '-o', directory + '/test']
    command += shlex.split(os.environ.get('CLIENT_SHM_TEST_CFLAGS', ''))
    subprocess.run(command, check=True)
    subprocess.run([directory + '/test'], check=True)
    if args.mutation_check:
        # The IDE driver was removed, so the USB pool cleanup is the mutation target.
        source = (ROOT / 'librt/libusb/functions.c').read_text()
        anchor = 'if (oserr != OS_EOK) {\n        OSHandleDestroy(&g_shmHandle);'
        assert anchor in source
        mutant = Path(directory) / 'usb-mutant.c'
        mutant.write_text(source.replace(anchor, anchor.replace('!=', '==')))
        subprocess.run(command + [f'-DUSB_SOURCE="{mutant}"'], check=True)
        if subprocess.run([directory + '/test']).returncode == 0:
            raise RuntimeError('Undetected regression: inverted pool cleanup')
        print('Rejected inverted pool-cleanup mutation', flush=True)
        # A second alternate setting must grow the settings of its own interface.
        anchor = '        interface->settings_count = newCount;\n'
        assert anchor in source
        mutant.write_text(source.replace(anchor, ''))
        subprocess.run(command + [f'-DUSB_SOURCE="{mutant}"'], check=True)
        if subprocess.run([directory + '/test']).returncode == 0:
            raise RuntimeError('Undetected regression: alternate setting not counted')
        print('Rejected uncounted alternate-setting mutation', flush=True)
        # The configuration descriptor code of libusb. Each entry is a name, the text to
        # find once in functions.c and its replacement.
        mutations = [
            ('header read ignores the configuration position',
             'USBPACKET_TYPE_GET_DESC, configurationIndex, USB_DESCRIPTOR_CONFIG, 0,\n'
             '            sizeof(usb_config_descriptor_t), &header);',
             'USBPACKET_TYPE_GET_DESC, 0, USB_DESCRIPTOR_CONFIG, 0,\n'
             '            sizeof(usb_config_descriptor_t), &header);'),
            ('full read ignores the configuration position',
             'USBPACKET_TYPE_GET_DESC, configurationIndex, USB_DESCRIPTOR_CONFIG, 0,\n'
             '        length, bytes);',
             'USBPACKET_TYPE_GET_DESC, 0, USB_DESCRIPTOR_CONFIG, 0,\n'
             '        length, bytes);'),
            ('configuration position sent in wIndex',
             'USBPACKET_TYPE_GET_DESC, configurationIndex, USB_DESCRIPTOR_CONFIG, 0,\n'
             '        length, bytes);',
             'USBPACKET_TYPE_GET_DESC, 0, USB_DESCRIPTOR_CONFIG, configurationIndex,\n'
             '        length, bytes);'),
            ('stored length used for another configuration',
             'if (isSelected && deviceContext->ConfigurationLength > sizeof(usb_config_descriptor_t)) {',
             'if (deviceContext->ConfigurationLength > sizeof(usb_config_descriptor_t)) {'),
            ('length stored for a configuration that is not selected',
             '    if (isSelected) {\n        deviceContext->ConfigurationLength = length;',
             '    if (true) {\n        deviceContext->ConfigurationLength = length;'),
            ('header total length not checked',
             'header.TotalLength < sizeof(usb_config_descriptor_t)) {\n            TRACE(',
             'false) {\n            TRACE('),
            ('header type not checked',
             'if (header.Type != USB_DESCRIPTOR_CONFIG ||',
             'if (false ||'),
            ('active configuration read from position 0',
             'return UsbGetConfigDescriptor(deviceContext, deviceContext->ConfigurationIndex, configuration);',
             'return UsbGetConfigDescriptor(deviceContext, 0, configuration);'),
            ('position outside one byte accepted',
             'if (configurationIndex < 0 || configurationIndex > UINT8_MAX) {',
             'if (false) {'),
            ('interface number not checked',
             'if (descriptor->NumInterface >= configuration->base.NumInterfaces) {',
             'if (false) {'),
            ('endpoint count not checked',
             'if (currentSetting == NULL || endpointIndex >= (int)currentSetting->base.NumEndpoints) {',
             'if (currentSetting == NULL) {'),
            ('endpoint without an interface accepted',
             'if (currentSetting == NULL || endpointIndex >= (int)currentSetting->base.NumEndpoints) {',
             'if (endpointIndex >= (int)currentSetting->base.NumEndpoints) {'),
            ('repeated setting replaces the first',
             'if (setting->base.Length != 0) {',
             'if (false) {'),
            ('total length does not end the configuration',
             'if (configuration->base.TotalLength < length) {',
             'if (false) {'),
            ('short input accepted',
             '    if (length < sizeof(usb_config_descriptor_t)) {\n        memset(',
             '    if (false) {\n        memset('),
            ('descriptor may run past the end',
             'if (length < 2 || length > bytesLeft) {',
             'if (length < 2) {'),
            ('descriptor length of one accepted',
             'if (length < 2 || length > bytesLeft) {',
             'if (length < 1 || length > bytesLeft) {'),
            ('end of the bytes not checked',
             '    if (bytesLeft < 2) {\n        return NULL;',
             '    if (false) {\n        return NULL;'),
            ('SET_INTERFACE with its two numbers swapped',
             'USBPACKET_TYPE_SET_INTERFACE, alternateSetting, 0, interfaceNumber, 0, NULL);',
             'USBPACKET_TYPE_SET_INTERFACE, interfaceNumber, 0, alternateSetting, 0, NULL);'),
            # The pipe calls.
            ('an IN pipe gives read access and an OUT pipe write access',
             'isIn ? GrantTokenScopeWrite : GrantTokenScopeRead,',
             'isIn ? GrantTokenScopeRead : GrantTokenScopeWrite,'),
            ('a pipe gives the controller read and write access',
             'isIn ? GrantTokenScopeWrite : GrantTokenScopeRead,',
             'GrantTokenScopeWrite | GrantTokenScopeRead,'),
            ('the token of a pipe is never taken away',
             '    OSGrantTokenRevoke(pool.Token.ControlHandleID);\n    return status;\n}\n\noserr_t\nUsbPipeSubmit(',
             '    return status;\n}\n\noserr_t\nUsbPipeSubmit('),
            ('the endpoint of a pipe keeps its direction bit',
             'pipe.endpoint_address = USB_ENDPOINT_ADDRESS(description->EndpointAddress);',
             'pipe.endpoint_address = description->EndpointAddress;'),
            ('the burst size of a pipe is not passed on',
             '    pipe.max_burst        = description->MaxBurst;\n', ''),
            ('a refused pipe looks open',
             '    if (status == OS_EOK) {\n        *pipeOut = (UsbPipe_t) {',
             '    if (true) {\n        *pipeOut = (UsbPipe_t) {'),
            ('more than 32 requests in one message',
             '    if (count == 0 || count > USB_PIPE_REQUESTS_MAX) {',
             '    if (count == 0) {'),
            ('a failed flush leaves a round number behind',
             '    *roundOut = 0;\n    if (ctt_usbhost_flush_pipe(',
             '    if (ctt_usbhost_flush_pipe('),
            ('the answer of a close is not passed on',
             '    if (ctt_usbhost_close_pipe_result(GetGrachtClient(), &msg.base, &status) != 0) {\n'
             '        return OS_EPROTOCOL;\n    }\n    return status;',
             '    if (ctt_usbhost_close_pipe_result(GetGrachtClient(), &msg.base, &status) != 0) {\n'
             '        return OS_EPROTOCOL;\n    }\n    return OS_EOK;'),
            ('free walks a configuration without interfaces',
             'if (!configuration || !configuration->interfaces) {',
             'if (!configuration) {'),
        ]
        for name, old, new in mutations:
            assert source.count(old) == 1, name
            mutant.write_text(source.replace(old, new))
            subprocess.run(command + [f'-DUSB_SOURCE="{mutant}"'], check=True)
            # A mutant may loop forever, which counts as a failure of the test too.
            try:
                survived = subprocess.run([directory + '/test'], stdout=subprocess.DEVNULL,
                                          stderr=subprocess.DEVNULL, timeout=60).returncode == 0
            except subprocess.TimeoutExpired:
                survived = False
            if survived:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)
