#!/usr/bin/env python3
"""Test the enumeration, the choice of a USB configuration and the removal of a
device in usbd on a POSIX host.

Builds testing/usbd_enumeration_steps_test.c, which includes the real
services/usbd/devices.c and configuration.c, and testing/usbd_subtree_test.c,
which adds hubs.c, controllers.c and port_event.c for the removal of a hub with
devices behind it. testing/usbd_driver_ended_test.c includes topology.c and main.c
for the event of deviced about a class driver that ended, with a model of the jobs of
usbd. All run under the address and undefined behavior sanitizers.
With --mutation-check each change below is made to a copy of the usbd sources,
and the test that covers it must fail for every one.

topology.c is also compiled with other values of USB_MAX_PORTS. The build must stop when
the record of a controller no longer fits in one message.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROTOCOLS = ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem',
             'contracts/usbhost')
INCLUDES = ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
            'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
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
     'device->Base.ConfigurationIndex = __ChooseConfiguration(device);',
     '(void)__ChooseConfiguration(device);'),
    ('a device with one configuration is read by position', 'devices.c',
     'if (device->ConfigurationCount > 1) {',
     'if (device->ConfigurationCount > 0) {'),
    ('the stored length of position 0 is used for the picked configuration', 'devices.c',
     '    device->Base.ConfigurationLength = 0;\n\n'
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

    # The removal of a device.
    ('the address is freed whatever deviced answers', 'devices.c',
     '    if (oserr == OS_EOK && detachStatus == OS_EOK) {\n        UsbCoreControllerReleaseAddress(controller, device->Base.DeviceAddress);\n        return;',
     '    if (detachStatus == OS_EOK) {\n        UsbCoreControllerReleaseAddress(controller, device->Base.DeviceAddress);\n        return;'),
    ('the address is freed after a detach that proves nothing', 'devices.c',
     '    if (oserr == OS_EOK && detachStatus == OS_EOK) {', '    if (oserr == OS_EOK) {'),
    ('a detach that proves nothing counts as proof', 'devices.c',
     '    if (detachStatus == OS_EOK) {\n        flags =', '    if (true) {\n        flags ='),
    ('deviced is not told about the proof', 'devices.c',
     '        flags = DEVICE_UNREGISTER_FLAG_DMA_ENDED;\n', ''),
    ('a kept address is not logged', 'devices.c',
     '        DEBUG("[usb] [%u:%u] the detach of device %u proved', '        TRACE("[usb] [%u:%u] the detach of device %u proved'),
    ('the address of a device without a driver is kept', 'devices.c',
     '    } else if (device->Base.DeviceAddress != 0) {', '    } else if (false) {'),
    ('deviced is asked before the detach', 'devices.c',
     '    detachStatus = UsbDetachDevice(controller->Device->Id, &device->Base);\n',
     '    detachStatus = OS_EOK;\n    if (device->DeviceId != UUID_INVALID) {\n'
     '        (void)DeviceUnregister(device->DeviceId, 0);\n    }\n'
     '    detachStatus = UsbDetachDevice(controller->Device->Id, &device->Base);\n'),
    ('the address of a failed SET_ADDRESS is not freed', 'devices.c',
     '    if (reservedAddress != 0) {\n        UsbCoreControllerReleaseAddress(usbController, reservedAddress);',
     '    if (false) {\n        UsbCoreControllerReleaseAddress(usbController, reservedAddress);'),
    ('the address of a failed enumeration is freed twice', 'devices.c',
     '    if (device->Base.DeviceAddress != 0) {\n        reservedAddress = 0;\n    }\n', ''),
    ('every pull is a warning', 'devices.c', '    if (oserr != OS_ENOTSUPPORTED) {', '    if (true) {'),
    ('an address that stays reserved is not logged', 'devices.c', '    if (oserr != OS_ENOTSUPPORTED) {', '    if (false) {'),

    # A device that was replaced before its port event.
    ('a port without its enable still has its device', 'devices.c',
     '    if (!portDescriptor->Enabled) {\n        return true;\n    }\n', ''),
    ('a device that does not answer is still there', 'devices.c',
     '              __TransferCodeName(transferStatus));\n        return true;\n    }\n    return memcmp',
     '              __TransferCodeName(transferStatus));\n        return false;\n    }\n    return memcmp'),
    ('another device descriptor is not seen', 'devices.c',
     '    return memcmp(&descriptor, &port->Device->Descriptor, sizeof(descriptor)) != 0;', '    return false;'),
    ('the device descriptor is not kept', 'devices.c', '    device->Descriptor = deviceDescriptor;\n', ''),
]

# The same for the removal of a hub with devices behind it.
SUBTREE_MUTATIONS = [
    ('a removed hub leaves the devices behind it', 'devices.c',
     '    if (device->DeviceId != UUID_INVALID && UsbCoreHubsGet(device->DeviceId) != NULL) {',
     '    if (false) {'),
    ('the subtree goes after the detach of the hub', 'devices.c',
     '        UsbCoreHubsUnregister(device->DeviceId);\n'
     '    }\n'
     '\n'
     '    // The detach comes first. It ends the transfers of the device, so the\n'
     '    // class driver has nothing to wait for when deviced asks it to let go.\n'
     '    detachStatus = UsbDetachDevice(controller->Device->Id, &device->Base);\n',
     '    }\n'
     '    detachStatus = UsbDetachDevice(controller->Device->Id, &device->Base);\n'
     '    UsbCoreHubsUnregister(device->DeviceId);\n'),
    ('the hub above is not looked up again', 'port_event.c',
     '        hub = UsbCoreHubsGet(hubDeviceId);\n        if (!hub) {\n            ERROR("UsbCorePortEvent hub %u is gone',
     '        if (!hub) {\n            ERROR("UsbCorePortEvent hub %u is gone'),
    ('a late port event is an error', 'port_event.c',
     '        DEBUG("UsbCorePortEvent hub', '        ERROR("UsbCorePortEvent hub'),
    ('a late port error is an error', 'port_event.c',
     '        DEBUG("UsbCorePortError hub', '        ERROR("UsbCorePortError hub'),
    ('a port error keeps the device', 'port_event.c',
     '    if (port->Device) {\n        oserr = UsbCoreDevicesDestroy(controller, port);',
     '    if (false) {\n        oserr = UsbCoreDevicesDestroy(controller, port);'),
    ('the record of a hub stays', 'hubs.c',
     '    hashtable_remove(&g_hubs, &hub);\n', ''),
    ('the devices on the ports of a hub stay', 'hubs.c',
     '        if (hub.Ports[i] && hub.Ports[i]->Device) {\n            oserr', '        if (false) {\n            oserr'),
    ('the port records of a hub stay', 'hubs.c',
     '        free(hub.Ports[i]);\n', ''),
    ('a hub without a controller is torn down', 'hubs.c',
     '    if (controller == NULL) {\n        // The devices', '    if (false) {\n        // The devices'),
    ('a pending port is forgotten with its hub', 'hubs.c',
     '            pending->HubDeviceId = parent->DeviceId;\n', ''),
    ('a hub that is not on a port is registered', 'hubs.c',
     '    if (hub->DeviceAddress == 0) {', '    if (false) {'),
    ('a device whose driver has ended stays', 'port_event.c',
     '    __EmptyPort(controller, port);\n}\n\nvoid\nUsbCoreDriverEnded(', '    __EmptyPort(controller, port);\n}\n\nvoid\n'
     'UsbCoreDriverEnded(uuid_t id) { }\nvoid\n__Unused('),
    ('the port of a device whose driver has ended stays connected', 'port_event.c',
     '    port->Enabled   = 0;\n    port->Connected = 0;\n}\n\nvoid\nUsbCorePortError', '}\n\nvoid\nUsbCorePortError'),
    ('a device that is gone is an error', 'port_event.c',
     '        DEBUG("[usb] the driver of device', '        ERROR("[usb] the driver of device'),
    ('any device is taken for the one of the event', 'hubs.c',
     'hub->Ports[i]->Device->DeviceId == search->DeviceId) {', 'true) {'),
    ('no device is found', 'hubs.c',
     '    if (deviceId != UUID_INVALID) {\n        hashtable_enumerate', '    if (false) {\n        hashtable_enumerate'),
    ('a device without an ID is found', 'hubs.c',
     '    if (deviceId != UUID_INVALID) {\n        hashtable_enumerate', '    if (true) {\n        hashtable_enumerate'),
    ('the port stays on after the driver has ended', 'port_event.c',
     '    UsbCoreDevicesDisablePort(controller, hub, port);\n', ''),
    ('the port is disabled before the removal', 'port_event.c',
     '    speed = port->Device->Base.Speed;\n    __EmptyPort(controller, port);\n',
     '    speed = port->Device->Base.Speed;\n    UsbHubDisablePort(hub->DriverId, hubDeviceId, port->Address);\n'
     '    __EmptyPort(controller, port);\n    return;\n'),
    ('a SuperSpeed port is disabled', 'port_event.c',
     '    if (speed >= USBSPEED_SUPER) {\n        return;\n    }\n', ''),
    ('every way to an empty port disables it', 'port_event.c',
     '    port->Enabled   = 0;\n    port->Connected = 0;\n}\n\nvoid\nUsbCorePortError',
     '    port->Enabled   = 0;\n    port->Connected = 0;\n'
     '    UsbHubDisablePort(controller->DriverId, controller->Device->Id, port->Address);\n}\n\nvoid\nUsbCorePortError'),
    ('a port that cannot be disabled is forgotten', 'devices.c',
     '    *pending = (struct UsbEnumerationRecovery) {', '    (void)(struct UsbEnumerationRecovery) {'),
    ('a port above 15 is refused', 'hubs.c',
     '    if (!hub || portIndex >= USB_MAX_PORTS) {', '    if (!hub || portIndex >= 16) {'),
    ('a port above the last one is used', 'hubs.c',
     '    if (!hub || portIndex >= USB_MAX_PORTS) {\n        return NULL;\n    }\n', ''),
    ('a device on a port above 15 is not found', 'hubs.c',
     '    for (int i = 0; i < USB_MAX_PORTS; i++) {\n        if (hub->Ports[i] && hub->Ports[i]->Device && hub',
     '    for (int i = 0; i < 16; i++) {\n        if (hub->Ports[i] && hub->Ports[i]->Device && hub'),
    ('a device on a port above 15 stays with its hub', 'hubs.c',
     '    for (int i = 0; i < USB_MAX_PORTS; i++) {\n        if (hub.Ports[i] && hub.Ports[i]->Device) {',
     '    for (int i = 0; i < 16; i++) {\n        if (hub.Ports[i] && hub.Ports[i]->Device) {'),
    ('a hub on a port above 15 has no port address', 'hubs.c',
     '           for (i = 0; i < USB_MAX_PORTS; i++) {', '           for (i = 0; i < 16; i++) {'),
    ('a port that cannot be disabled is not logged', 'devices.c',
     '    WARNING("[usb] [%u:%u] the port cannot be disabled (%u), this',
     '    TRACE("[usb] [%u:%u] the port cannot be disabled (%u), this'),
    ('the record of another port is overwritten', 'devices.c',
     '    if (pending->Pending) {\n        WARNING("[usb]', '    if (false) {\n        WARNING("[usb]'),
    ('a second port that cannot be disabled is not logged', 'devices.c',
     '        WARNING("[usb] [%u:%u] the port cannot be disabled (%u) and stays on',
     '        TRACE("[usb] [%u:%u] the port cannot be disabled (%u) and stays on'),
]

# The mutations that usbd_driver_ended_test.c must reject.
EVENT_MUTATIONS = [
    ('the handler of the event waits for the worker', 'topology.c',
     '    if (usched_job_queue(__DriverEndedJob, (void*)(uintptr_t)deviceId) == UUID_INVALID) {',
     '    __DriverEndedJob((void*)(uintptr_t)deviceId, NULL);\n    if (false) {'),
    ('the event is dropped', 'topology.c',
     '            UsbCoreDriverEnded(command->Data.Target.DeviceId);\n', ''),
    ('a job that could not be queued is not logged', 'topology.c',
     '        ERROR("USB: the driver of device', '        TRACE("USB: the driver of device'),
    ('the event has no handler', 'topology.c', '    .driver_ended = __OnDriverEnded\n', '    0\n'),
    ('the events are registered after the service', 'main.c',
     '    if (sys_device_client_register(GetGrachtClient(), &g_usbDeviceEvents) != 0) {',
     '    gracht_server_register_protocol(startupOptions->Server, &sys_usb_server_protocol);\n'
     '    if (sys_device_client_register(GetGrachtClient(), &g_usbDeviceEvents) != 0) {'),
]

# What the compiler says when USB_MAX_PORTS is too large.
PORT_LIMIT_MESSAGE = 'USBControllerDevice_t must fit in one message, USB_MAX_PORTS is too large'

# Changes of the check in topology.c that let a value pass that is too large.
PORT_LIMIT_MUTATIONS = [
    ('the size of the controller record is not checked',
     'sizeof(USBControllerDevice_t) <= GRACHT_DEFAULT_MESSAGE_SIZE - __CONTROLLER_ANSWER_OVERHEAD', '1'),
    ('the overhead of the answer is not counted', ' - __CONTROLLER_ANSWER_OVERHEAD', ''),
]

TESTS = ('usbd_enumeration_steps_test.c', 'usbd_subtree_test.c', 'usbd_driver_ended_test.c')


def build_and_run(directory, generated, test='usbd_enumeration_steps_test.c'):
    """Build a test from the usbd sources in directory. Returns True when it passes."""
    binary = str(directory / 'test')
    command = [os.environ.get('CC', 'clang')] + FLAGS + ['-I' + str(generated)]
    command += ['-I' + str(ROOT / path) for path in INCLUDES]
    command += [str(directory / 'testing' / test), str(ROOT / 'librt/libds/list.c'), '-o', binary]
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
    (directory / 'librt').symlink_to(ROOT / 'librt')
    for test in TESTS:
        shutil.copy(ROOT / 'testing' / test, directory / 'testing')


def compile_topology(directory, generated, ports):
    """Compile usbd's topology.c alone with another USB_MAX_PORTS, from a changed copy of
    the header in directory. Returns the errors of the compiler, empty when it builds."""
    header = 'librt/libusb/include/usb/definitions.h'
    text, count = re.subn(r'(#define USB_MAX_PORTS +)\d+', rf'\g<1>{ports}', (ROOT / header).read_text())
    if count != 1:
        raise RuntimeError(f'USB_MAX_PORTS found {count} times in {header}')
    copy = directory / 'ports/usb/definitions.h'
    copy.parent.mkdir(parents=True, exist_ok=True)
    copy.write_text(text)
    command = [os.environ.get('CC', 'clang')] + FLAGS + ['-fsyntax-only', '-I' + str(directory / 'ports')]
    command += ['-I' + str(generated)] + ['-I' + str(ROOT / path) for path in INCLUDES]
    result = subprocess.run(command + [str(directory / 'services/usbd/topology.c')], capture_output=True, text=True)
    if result.returncode == 0:
        return ''
    return result.stderr or f'exit code {result.returncode}'


def find_port_limit(directory, generated):
    """The largest USB_MAX_PORTS that builds. A larger one must stop the build with the
    message of the check in topology.c, and with no other error."""
    fits, refused = 1, 256
    errors = compile_topology(directory, generated, fits)
    if errors:
        raise RuntimeError('topology.c does not compile:\n' + errors)
    if not compile_topology(directory, generated, refused):
        raise RuntimeError(f'topology.c compiles with {refused} ports')
    while refused - fits > 1:
        ports = (fits + refused) // 2
        errors = compile_topology(directory, generated, ports)
        if not errors:
            fits = ports
            continue
        if errors.count('error:') != 1 or PORT_LIMIT_MESSAGE not in errors:
            raise RuntimeError(f'topology.c fails with {ports} ports for another reason:\n' + errors)
        refused = ports
    return fits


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
        for test in TESTS:
            result = build_and_run(clean, generated, test)
            if result is None or result.returncode != 0:
                print(result.stdout.decode() if result else 'timeout')
                raise RuntimeError(f'{test} failed')
            print(result.stdout.decode(), end='', flush=True)
        limit = find_port_limit(clean, generated)
        print(f'usbd topology: USB_MAX_PORTS can be at most {limit}', flush=True)
        if not args.mutation_check:
            return

        mutations = [('usbd_enumeration_steps_test.c', *mutation) for mutation in MUTATIONS]
        mutations += [('usbd_subtree_test.c', *mutation) for mutation in SUBTREE_MUTATIONS]
        mutations += [('usbd_driver_ended_test.c', *mutation) for mutation in EVENT_MUTATIONS]
        for number, (test, name, file, old, new) in enumerate(mutations):
            directory = temporary / f'mutant-{number}'
            mirror(directory)
            source = directory / 'services/usbd' / file
            text = source.read_text()
            if text.count(old) != 1:
                raise RuntimeError(f'mutation "{name}": text found {text.count(old)} times in {file}')
            source.write_text(text.replace(old, new))
            result = build_and_run(directory, generated, test)
            if result is not None and result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)
        for name, old, new in PORT_LIMIT_MUTATIONS:
            directory = temporary / 'mutant-ports'
            shutil.rmtree(directory, ignore_errors=True)
            mirror(directory)
            source = directory / 'services/usbd/topology.c'
            text = source.read_text()
            if text.count(old) != 1:
                raise RuntimeError(f'mutation "{name}": text found {text.count(old)} times in topology.c')
            source.write_text(text.replace(old, new))
            # The first value above the limit builds now, which find_port_limit would report.
            if compile_topology(directory, generated, limit + 1):
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)
        print(f'usbd enumeration, configuration choice and removal: {len(mutations) + len(PORT_LIMIT_MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
