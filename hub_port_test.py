#!/usr/bin/env python3
"""Run the host tests of the port handling of the USB hub driver, and with
--mutation-check make sure they catch the regressions listed below.

Two programs are built:

  hub_port          testing/hub_port_test.c. It runs the hub driver's own
                    files (modules/serial/usb/hub) against a model of a hub
                    port: the status words of USB 2 and SuperSpeed hubs, the
                    reset with its warm reset, the change bits, the disable
                    of a port and what the USB stack is told.
  usbd_port_error   testing/usbd_port_error_test.c with usbd's port_event.c:
                    a port that its hub gave up counts as empty.
  usbd_hub          testing/usbd_hub_configuration_test.c with usbd's hubs.c,
                    which testing/usb_controller_cleanup_test.sh builds as
                    well: the registration of a hub and the depth usbd tells
                    a SuperSpeed hub.

With --mutation-check, each mutation must make its program fail with a check
line or a sanitizer report. The working tree is never changed: the hub
driver, usbd and the test sources are copied to a temporary directory, one
file there is changed, and the program is built from that copy. A mutation
text that is missing from its file, or found more than once, stops the
runner with an error before anything is built.

Set CC to the compiler (default clang). Needs Python 3 and Clang with the
address and undefined behaviour sanitizers.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROTOCOLS = ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem', 'contracts/usbhost',
             'contracts/usbhub')
INCLUDES = ('librt/libc/include', 'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
            'librt/libgracht/include', 'librt/libusb/include')
FLAGS = ['-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
         '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DTESTING', '-DMOLLENOS', '-DVALI',
         '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']

HUB = 'modules/serial/usb/hub'
USBD = 'services/usbd'
# The test source of each program, and what is linked with it.
PROGRAMS = {
    'hub_port': ('testing/hub_port_test.c', ['librt/libds/list.c']),
    'usbd_port_error': ('testing/usbd_port_error_test.c', []),
    'usbd_hub': ('testing/usbd_hub_configuration_test.c', []),
}

STATUS = f'{HUB}/port-status.c'
FUNCTIONS = f'{HUB}/functions.c'
HUBC = f'{HUB}/hub.c'
MAIN = f'{HUB}/main.c'

HEADER = f'{HUB}/hub.h'
PORT_EVENT = f'{USBD}/port_event.c'
HUBS = f'{USBD}/hubs.c'

# (program, file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    # The status and change words by kind of hub.
    ('hub_port', STATUS, '        state->Link    = (enum HubLinkState)HUB_SS_PORT_STATUS_LINK_STATE(status);\n        return;',
     '        state->Link    = (enum HubLinkState)HUB_SS_PORT_STATUS_LINK_STATE(status);',
     'a powered SuperSpeed port is taken for a low-speed device'),
    ('hub_port', STATUS, '        state->Powered = (status & HUB_SS_PORT_STATUS_POWER) != 0;',
     '        state->Powered = (status & HUB_PORT_STATUS_POWER) != 0;',
     'the power of a SuperSpeed port is read from the USB 2 bit'),
    ('hub_port', STATUS, '    state->Powered = (status & HUB_PORT_STATUS_POWER) != 0;',
     '    state->Powered = (status & HUB_SS_PORT_STATUS_POWER) != 0;',
     'the power of a USB 2 port is read from the SuperSpeed bit'),
    ('hub_port', STATUS, '        state->Speed   = USBSPEED_SUPER;', '        state->Speed   = USBSPEED_HIGH;',
     'a device behind a SuperSpeed hub is not a SuperSpeed device'),
    ('hub_port', HEADER, '#define HUB_SS_PORT_STATUS_LINK_STATE(status) (((status) >> 5) & 0xF)',
     '#define HUB_SS_PORT_STATUS_LINK_STATE(status) (((status) >> 4) & 0xF)', 'the link state is read from the wrong bits'),
    ('hub_port', STATUS, 'return state->Link == HUB_LINK_SS_INACTIVE || state->Link == HUB_LINK_COMPLIANCE;',
     'return state->Link == HUB_LINK_SS_INACTIVE;', 'a link in Compliance Mode gets no warm reset'),
    ('hub_port', STATUS, 'return state->Link == HUB_LINK_SS_INACTIVE || state->Link == HUB_LINK_COMPLIANCE;',
     'return state->Link == HUB_LINK_COMPLIANCE;', 'a link in SS.Inactive gets no warm reset'),
    ('hub_port', STATUS, '    if (kind != HUB_KIND_SUPERSPEED) {\n        return false;\n    }\n    return state->Link',
     '    return state->Link', 'a USB 2 port can ask for a warm reset'),
    ('hub_port', STATUS, "        if (change & HUB_SS_PORT_CHANGE_BH_RESET) {\n            features[count++] = HUB_FEATURE_C_BH_PORT_RESET;\n        }\n",
     '', 'the warm reset change is never cleared'),
    ('hub_port', STATUS, "        if (change & HUB_SS_PORT_CHANGE_LINK_STATE) {\n            features[count++] = HUB_FEATURE_C_PORT_LINK_STATE;\n        }\n",
     '', 'the link state change is never cleared'),
    ('hub_port', STATUS, "        if (change & HUB_SS_PORT_CHANGE_CONFIG_ERROR) {\n            features[count++] = HUB_FEATURE_C_PORT_CONFIG_ERROR;\n        }\n",
     '', 'the config error change is never cleared'),
    ('hub_port', STATUS, "            features[count++] = HUB_FEATURE_C_PORT_CONFIG_ERROR;\n        }\n        return count;",
     "            features[count++] = HUB_FEATURE_C_PORT_CONFIG_ERROR;\n        }", 'USB 2 change bits are cleared on a SuperSpeed hub'),
    ('hub_port', STATUS, "    if (change & HUB_PORT_CHANGE_DISABLE) {\n        features[count++] = HUB_FEATURE_C_PORT_ENABLE;\n    }\n",
     '', 'the enable change of a USB 2 port is never cleared'),
    ('hub_port', STATUS, "    if (change & HUB_PORT_CHANGE_RESET) {\n        features[count++] = HUB_FEATURE_C_PORT_RESET;\n    }\n",
     '', 'the reset change is never cleared'),

    # The reset.
    ('hub_port', FUNCTIONS, '        warm = HubPortNeedsWarmReset(hubDevice->Kind, &state);', '        warm = false;',
     'a failed link gets a hot reset first'),
    ('hub_port', FUNCTIONS, 'warm ? HUB_FEATURE_BH_PORT_RESET : HUB_FEATURE_PORT_RESET);', 'HUB_FEATURE_PORT_RESET);',
     'a warm reset is sent as a hot reset'),
    ('hub_port', FUNCTIONS, 'featureCount = HubPortChangesToClear(hubDevice->Kind, portStatus.Change, &features[0]);',
     'featureCount = 0;', 'the changes a reset left are not cleared'),
    ('hub_port', FUNCTIONS, '#define __RESET_POLLS            50', '#define __RESET_POLLS            5',
     'a reset is given up after 50 ms'),
    ('hub_port', FUNCTIONS, 'return state->Connected && state->Enabled && !HubPortNeedsWarmReset(hubDevice->Kind, state);',
     'return state->Connected && !HubPortNeedsWarmReset(hubDevice->Kind, state);',
     'a SuperSpeed port that a reset left disabled is taken as usable'),
    ('hub_port', FUNCTIONS, 'return state->Connected && state->Enabled && !HubPortNeedsWarmReset(hubDevice->Kind, state);',
     'return state->Connected && state->Enabled;', 'a port whose link failed again is taken as usable'),
    ('hub_port', FUNCTIONS, '    return state->Connected;\n}', '    return true;\n}',
     'an empty USB 2 port is taken as reset'),
    ('hub_port', FUNCTIONS, '    if (oserr == OS_EOK && !state.Connected && !HubPortNeedsWarmReset(hubDevice->Kind, &state)) {\n'
                            '        return OS_ENOENT;\n    }\n', '', 'an empty port gets a warm reset'),
    ('hub_port', FUNCTIONS, '    if (hubDevice->Kind != HUB_KIND_SUPERSPEED || warm) {', '    if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {',
     'a failed warm reset is followed by another'),
    ('hub_port', FUNCTIONS, '    if (hubDevice->Kind != HUB_KIND_SUPERSPEED || warm) {', '    if (warm) {',
     'a USB 2 port gets a warm reset'),
    ('hub_port', FUNCTIONS, '    if (oserr == OS_EDEVFAULT) {\n        return oserr;\n    }\n', '',
     'a hub that fails a request gets a warm reset on top'),
    ('hub_port', FUNCTIONS, '    if (!__IsUsableAfterReset(hubDevice, &state)) {\n        return state.Connected ? OS_EDEVFAULT : OS_ENOENT;\n    }\n',
     '', 'a warm reset that did not help is reported as success'),

    # Disabling a port.
    ('hub_port', FUNCTIONS, '(uint16_t)(portIndex | (HUB_LINK_U3 << 8)),', '(uint16_t)portIndex,',
     'a SuperSpeed port is disabled with link state U0'),
    ('hub_port', FUNCTIONS, '    if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {\n        return HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_PORT_ENABLE);\n    }\n',
     '', 'a USB 2 port is disabled with a link state request'),
    ('hub_port', MAIN, '        if (status == OS_EOK && hub->Kind != HUB_KIND_SUPERSPEED) {', '        if (status == OS_EOK) {',
     'a suspended SuperSpeed port is reported as still enabled'),
    ('hub_port', MAIN, '                if (descriptor.Enabled) {\n                    status = OS_EBUSY;', '                if (false) {\n                    status = OS_EBUSY;',
     'a USB 2 port that stayed enabled is reported as disabled'),
    ('hub_port', MAIN, '    HubPortStateDecode(hubDevice->Kind, portStatus->Status, &state);',
     '    HubPortStateDecode(HUB_KIND_USB2, portStatus->Status, &state);',
     'the port description of a SuperSpeed hub is read in the USB 2 layout'),

    # The hub itself and its changes while it runs.
    ('hub_port', HUBC, 'usbDevice->DeviceContext.speed >= USBSPEED_SUPER ?', 'usbDevice->DeviceContext.speed > USBSPEED_SUPER ?',
     'a hub at SuperSpeed is taken for a USB 2 hub'),
    ('hub_port', HUBC, '    if (descriptor.NumberOfPorts > HUB_SS_PORTS_MAX) {', '    if (false) {',
     'a SuperSpeed hub with more than 15 ports is used'),
    ('hub_port', HUBC, '            __ClearPortChanges(hubDevice, i, portStatus.Change);\n', '',
     'the changes of a running port are not cleared'),
    ('hub_port', HUBC, '    if (!(hubDevice->ConfigErrorsLogged & bit)) {', '    if (true) {',
     'a config error is logged every time'),
    ('hub_port', HUBC, '            if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {\n                continue;\n            }\n', '',
     'bits 5 to 7 of a USB 2 change word are read as SuperSpeed changes'),
    ('hub_port', HUBC, '    oserr = UsbPortError(hubDevice->Base->Base.Id, portIndex);', '    oserr = OS_EOK;',
     'the device on a failed link is not reported as gone'),
    ('hub_port', HUBC, '    if (oserr == OS_ENOENT) {\n        // The port is empty now. A new device shows as a connection change.\n        return;\n    }\n',
     '', 'an empty port after a link recovery is logged as an error'),
    ('hub_port', HUBC, 'hubDevice->Base->Base.Id, portIndex, oserr);\n        return;\n    }\n\n    oserr = UsbEventPort(',
     'hubDevice->Base->Base.Id, portIndex, oserr);\n    }\n\n    oserr = UsbEventPort(',
     'a port whose warm reset failed is reported as a new device'),
    ('hub_port', HUBC, '            if (HubPortNeedsWarmReset(hubDevice->Kind, &portState)) {\n                __RecoverLink(hubDevice, i);',
     '            if (false) {\n                __RecoverLink(hubDevice, i);', 'a failed link is left as it is'),
    ('hub_port', HUBC, '    oserr = HubResetPort(hubDevice, portIndex);\n    if (oserr == OS_ENOENT) {',
     '    oserr = OS_EOK;\n    if (oserr == OS_ENOENT) {', 'a failed link is reported again without a reset'),

    # usbd: the depth of a SuperSpeed hub.
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.speed >= USBSPEED_SUPER;',
     'isSuperSpeed = false;', 'a SuperSpeed hub is not told its depth'),
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.speed >= USBSPEED_SUPER;',
     'isSuperSpeed = hubDevice != NULL;', 'a USB 2 hub is sent a depth'),
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.speed >= USBSPEED_SUPER;',
     'isSuperSpeed = hubDevice != NULL && hubDevice->Base.speed == USBSPEED_SUPER;',
     'a hub at 10 Gbit/s is not told its depth'),
    ('usbd_hub', HUBS, '        depth++;\n', '', 'every hub is told depth 0'),
    ('usbd_hub', HUBS, '        if (depth == USB_HUB_DEPTH_MAX) {\n            return OS_ENOTSUPPORTED;\n        }\n', '',
     'a sixth hub in a row is used'),
    ('usbd_hub', HUBS, '#define USB_HUB_DEPTH_MAX            4', '#define USB_HUB_DEPTH_MAX            3',
     'the fifth hub in a row is refused'),
    ('usbd_hub', HUBS, '    if (above == NULL) {\n        return OS_ENOENT;\n    }\n', '',
     'a hub whose parent is not known gets a depth'),
    ('usbd_hub', HUBS, 'USB_HUB_REQUEST_SET_DEPTH, depth, 0, 0, 0, NULL);', 'USB_HUB_REQUEST_SET_DEPTH, 0, 0, 0, 0, NULL);',
     'the depth is not put in the request'),
    ('usbd_hub', HUBS, '#define USB_HUB_REQUEST_SET_DEPTH 12', '#define USB_HUB_REQUEST_SET_DEPTH 11',
     'the depth is sent with the wrong request'),
    ('usbd_hub', HUBS, '    if (transferStatus != USBTRANSFERCODE_SUCCESS) {\n        ERROR("USB: SuperSpeed hub %u did not take its depth',
     '    if (false) {\n        ERROR("USB: SuperSpeed hub %u did not take its depth', 'a hub that refused its depth is used'),
    ('usbd_hub', HUBS, '        osStatus = __SetHubDepth(hub, hubDevice, depth);\n        if (osStatus != OS_EOK) {\n            goto error;\n        }',
     '        osStatus = __SetHubDepth(hub, hubDevice, depth);\n        if (osStatus != OS_EOK) {\n            return osStatus;\n        }',
     'a hub that refused its depth stays registered'),
    ('usbd_hub', HUBS, '    if (isSuperSpeed && portCount > USB_HUB_SUPERSPEED_PORTS_MAX) {', '    if (false) {',
     'a SuperSpeed hub with more than 15 ports is registered'),
    ('usbd_hub', HUBS, '    if (isSuperSpeed && portCount > USB_HUB_SUPERSPEED_PORTS_MAX) {', '    if (portCount > USB_HUB_SUPERSPEED_PORTS_MAX) {',
     'a USB 2 hub with more than 15 ports is refused'),
    ('usbd_hub', HUBS, '    if (controllerStatus != OS_EOK) {\n        osStatus = controllerStatus;\n        goto error;\n    }\n\n    // The hub driver powers',
     '    // The hub driver powers', 'a hub the controller driver refused is told its depth'),

    # usbd: a port its hub gave up.
    ('usbd_port_error', PORT_EVENT, '    port->Enabled   = 0;\n    port->Connected = 0;\n}', '    port->Enabled   = 0;\n}',
     'a port that was given up still counts as connected'),
    ('usbd_port_error', PORT_EVENT, '    port->Enabled   = 0;\n    port->Connected = 0;\n}', '    port->Connected = 0;\n}',
     'a port that was given up still counts as enabled'),
    ('usbd_port_error', PORT_EVENT, '    if (port->Device) {\n        oserr = UsbCoreDevicesDestroy(controller, port);',
     '    if (false) {\n        oserr = UsbCoreDevicesDestroy(controller, port);', 'the device on a failed port is kept'),
]


def generate_protocols(directory):
    """The gracht headers of the contracts the sources include."""
    out = Path(directory) / 'protocols'
    out.mkdir()
    for protocol in PROTOCOLS:
        subprocess.run([sys.executable, str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (protocol + '.gr')),
                        '--out', str(out), '--lang-c', '--client', '--server'],
                       check=True, stdout=subprocess.DEVNULL)
    return out


def copy_tree(directory):
    """A copy of the hub driver, usbd and the test sources at the same
    relative places. librt is linked from the working tree."""
    tree = Path(directory) / 'tree'
    if tree.exists():
        shutil.rmtree(tree)
    for part in (HUB, USBD):
        shutil.copytree(ROOT / part, tree / part)
    (tree / 'librt').symlink_to(ROOT / 'librt')
    (tree / 'testing').mkdir()
    for source, _ in PROGRAMS.values():
        shutil.copy(ROOT / source, tree / source)
    return tree


def build(tree, protocols, name, output):
    """Build one program from the sources under tree. Returns the compiler result."""
    command = [os.environ.get('CC', 'clang')] + FLAGS
    for include in INCLUDES:
        command += ['-I', str(tree / include)]
    source, linked = PROGRAMS[name]
    command += ['-I', str(protocols), str(tree / source)] + [str(tree / path) for path in linked]
    command += ['-o', str(output)]
    return subprocess.run(command, capture_output=True, text=True)


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=600)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    for name, path, before, _, reason in MUTATIONS:
        count = (ROOT / path).read_text().count(before)
        if count != 1:
            raise SystemExit(f'mutation "{reason}": its text is found {count} times in {path}')

    with tempfile.TemporaryDirectory(prefix='vali-hub-port-') as directory:
        protocols = generate_protocols(directory)
        for name in PROGRAMS:
            binary = Path(directory) / name
            compiled = build(ROOT, protocols, name, binary)
            if compiled.returncode != 0:
                print(compiled.stderr[-6000:])
                raise SystemExit(f'{name} does not build')
            result = run(binary)
            print(result.stdout, end='')
            if result.returncode != 0:
                print(result.stderr[-4000:], end='')
                raise SystemExit(f'{name} failed with {result.returncode}')
        if not args.mutation_check:
            return

        survivors = []
        for name, path, before, after, reason in MUTATIONS:
            tree = copy_tree(directory)
            target = tree / path
            target.write_text(target.read_text().replace(before, after))
            binary = Path(directory) / 'mutant'
            compiled = build(tree, protocols, name, binary)
            if compiled.returncode != 0:
                print(compiled.stderr[-3000:])
                raise SystemExit(f'mutation "{reason}" does not build')
            if run(binary).returncode == 0:
                survivors.append(reason)
                print(f'NOT caught: {reason}', flush=True)
            else:
                print(f'Rejected: {reason}', flush=True)
        if survivors:
            raise SystemExit(f'{len(survivors)} of {len(MUTATIONS)} mutations were not caught')
        print(f'hub_port_test: all {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
