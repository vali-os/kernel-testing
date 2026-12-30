#!/usr/bin/env python3
"""Run the host tests of the port handling of the USB hub driver, and with
--mutation-check make sure they catch the regressions listed below.

These programs are built:

  hub_port          testing/hub_port_test.c. It runs the hub driver's own
                    files (modules/serial/usb/hub) against a model of a hub
                    port: the status words of USB 2 and SuperSpeed hubs, the
                    reset with its warm reset, the change bits, an
                    over-current, the disable of a port, what the USB stack
                    is told and the end of a hub.
  hub_events        testing/hub_events_test.c with the driver's events.c: the
                    job that handles status changes, and the recovery of a
                    stalled status endpoint.
  hub_removal       testing/hub_removal_test.c with all files of the driver: the
                    life of a hub with the jobs of the driver, and a removal
                    in each of their waits.
  usbd_port_error   testing/usbd_port_error_test.c with usbd's port_event.c:
                    a port that its hub gave up counts as empty.
  usbd_hub          testing/usbd_hub_configuration_test.c with usbd's hubs.c,
                    which testing/usb_controller_cleanup_test.sh builds as
                    well: the registration of a hub, the limit of the wait
                    for the controller driver and the depth usbd tells a
                    SuperSpeed hub.
  usb_registration  testing/usb_registration_test.c with libusb's
                    service.c, which
                    testing/usb_controller_cleanup_test.sh builds as well: the
                    limit of the hub driver's wait for usbd, and when the hub
                    is unregistered after a failure.

With --mutation-check, each mutation must make its program fail with a check
line or a sanitizer report. The working tree is never changed: the hub
driver, usbd, libddk and the test sources are copied to a temporary directory, one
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
INCLUDES = ('librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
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
    'hub_events': ('testing/hub_events_test.c', []),
    'hub_removal': ('testing/hub_removal_test.c', ['librt/libds/list.c']),
    'usbd_port_error': ('testing/usbd_port_error_test.c', []),
    'usbd_hub': ('testing/usbd_hub_configuration_test.c', []),
    'usb_registration': ('testing/usb_registration_test.c', []),
}

STATUS = f'{HUB}/port-status.c'
FUNCTIONS = f'{HUB}/functions.c'
HUBC = f'{HUB}/hub.c'
MAIN = f'{HUB}/main.c'
EVENTS = f'{HUB}/events.c'

HEADER = f'{HUB}/hub.h'
PORT_EVENT = f'{USBD}/port_event.c'
HUBS = f'{USBD}/hubs.c'
LIBDDK = 'librt/libddk'
LIBUSB = 'librt/libusb'
REGISTER = f'{LIBUSB}/service.c'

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
    ('hub_port', MAIN, '        if (status == OS_EOK && hub->Kind != HUB_KIND_SUPERSPEED && !HubIsLeaving(hub)) {', '        if (status == OS_EOK && !HubIsLeaving(hub)) {',
     'a suspended SuperSpeed port is reported as still enabled'),
    ('hub_port', MAIN, '                if (descriptor.Enabled) {\n                    status = OS_EBUSY;', '                if (false) {\n                    status = OS_EBUSY;',
     'a USB 2 port that stayed enabled is reported as disabled'),
    ('hub_port', MAIN, '    HubPortStateDecode(hubDevice->Kind, portStatus->Status, &state);',
     '    HubPortStateDecode(HUB_KIND_USB2, portStatus->Status, &state);',
     'the port description of a SuperSpeed hub is read in the USB 2 layout'),

    # The hub itself and its changes while it runs.
    ('hub_port', HUBC, 'usbDevice->DeviceContext.Speed >= USBSPEED_SUPER ?', 'usbDevice->DeviceContext.Speed > USBSPEED_SUPER ?',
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
    ('hub_port', HUBC, '    oserr = HubResetPort(hubDevice, portIndex);\n',
     '    oserr = OS_EOK;\n', 'a failed link is reported again without a reset'),

    # Over-current, and the changes of the hub itself. Several of these are the
    # old behaviour.
    ('hub_port', HUBC, '    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_OVER_CURRENT);\n',
     '    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_PORT_CHANGE_OVERCURRENT);\n',
     'the over-current change of a port is cleared as PORT_POWER, which turns the port off'),
    ('hub_port', HUBC, '    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_OVER_CURRENT);\n',
     '    osStatus = OS_EOK;\n',
     'the over-current change of a port is never cleared'),
    ('hub_port', STATUS, '    if (change & HUB_PORT_CHANGE_RESET) {\n        features[count++] = HUB_FEATURE_C_PORT_RESET;\n    }\n',
     '    if (change & HUB_PORT_CHANGE_RESET) {\n        features[count++] = HUB_FEATURE_C_PORT_RESET;\n    }\n    if (change & HUB_PORT_CHANGE_OVERCURRENT) {\n        features[count++] = HUB_FEATURE_C_PORT_OVER_CURRENT;\n    }\n',
     'the over-current change of a port is cleared twice'),
    ('hub_port', HUBC, '    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    __EnumerateSinglePort(hubDevice, portIndex);\n',
     '    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     'a port gets no power after an over-current'),
    ('hub_port', HUBC, '    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n',
     '',
     'a port gets power at once after an over-current'),
    ('hub_port', HUBC, '#define __PORT_COOL_DOWN_MS 100',
     '#define __PORT_COOL_DOWN_MS 20',
     'a port cools down for 20 ms'),
    ('hub_port', HUBC, '    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading',
     '    do {\n        osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    } while (osStatus == OS_EOK && (portStatus.Status & HUB_PORT_STATUS_OVERCURRENT));\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading',
     'the port handler polls until the over-current ends'),
    ('hub_port', HUBC, '    if (portState.OverCurrent) {',
     '    if (portStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE) {',
     'the over-current of a port is read from its enable bit'),
    ('hub_port', HUBC, '        osStatus = UsbPortError(hubDevice->Base->Base.Id, portIndex);\n',
     '        osStatus = OS_EOK;\n',
     'the device on a port with an over-current is not reported as gone'),
    ('hub_port', HUBC, '                __HandlePortOverCurrentEvent(hubDevice, i);\n',
     '                if (!__IsHubOverCurrentGlobal(hubDevice)) {\n                    __HandlePortOverCurrentEvent(hubDevice, i);\n                }\n',
     'the over-current change of a port is not cleared on a hub in global mode'),
    ('hub_port', HUBC, '    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n',
     '    osStatus = HubClearChange(hubDevice, HUB_CHANGE_OVERCURRENT);\n',
     'the over-current change of the hub is cleared with the bit of the change word'),
    ('hub_port', HUBC, '    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n',
     '    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n',
     'the over-current change of the hub is cleared twice'),
    ('hub_port', HUBC, '                __HandleHubOverCurrentEvent(hubDevice);\n',
     '                if (__IsHubOverCurrentGlobal(hubDevice)) {\n                    __HandleHubOverCurrentEvent(hubDevice);\n                }\n',
     'the over-current change of a hub is only cleared in global mode'),
    ('hub_port', HUBC, '    thrd_sleep(&(struct timespec) { .tv_nsec = __HUB_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    HubEnumeratePorts(hubDevice);\n',
     '    thrd_sleep(&(struct timespec) { .tv_nsec = __HUB_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     'the ports get no power after an over-current of the hub'),
    ('hub_port', HUBC, '#define __HUB_COOL_DOWN_MS  500',
     '#define __HUB_COOL_DOWN_MS  100',
     'a hub cools down for 100 ms'),
    ('hub_port', HUBC, '    osStatus = HubGetStatus(hubDevice, &hubStatus);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading',
     '    do {\n        osStatus = HubGetStatus(hubDevice, &hubStatus);\n    } while (osStatus == OS_EOK && (hubStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE));\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading',
     'the hub handler polls until the over-current ends'),
    ('hub_port', HUBC, '    if (hubStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE) {',
     '    if (false) {',
     'an over-current of the hub that stays is not logged'),
    ('hub_port', HUBC, '            osStatus = UsbPortError(hubDevice->Base->Base.Id, (uint8_t)i);',
     '            osStatus = OS_EOK;',
     'the devices behind a hub with an over-current are not reported as gone'),
    ('hub_port', HUBC, 'osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_LOCAL_POWER);',
     'osStatus = OS_EOK;',
     'the local power change is never cleared'),
    ('hub_port', HUBC, 'osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_LOCAL_POWER);',
     'osStatus = HubClearChange(hubDevice, HUB_CHANGE_LOCAL_POWER);',
     'the local power change is cleared with the bit of the change word'),

    # The end of a hub. The first one is the old behaviour.
    ('hub_port', HUBC, 'its buffer is not freed",\n                hubDevice->Base->Base.Id, oserr);\n        return false;',
     'its buffer is not freed",\n                hubDevice->Base->Base.Id, oserr);\n        return true;',
     'the buffer is freed although the controller may still write it'),
    ('hub_port', HUBC, '    if (oserr != OS_EOK) {\n        WARNING("USB hub %u: ending',
     '    if (oserr != OS_EOK && oserr != OS_ENOENT) {\n        WARNING("USB hub %u: ending',
     'the buffer is freed when the controller does not find the transfer'),
    ('hub_port', HUBC, '        WARNING("USB hub %u: ending', '        TRACE("USB hub %u: ending',
     'a transfer that could not be ended is not logged'),

    # The recovery of the status endpoint. The first one is the old behaviour.
    ('hub_events', EVENTS, '    if (oserr != OS_EOK && oserr != OS_EBUSY) {', '    if (false) {',
     'a status transfer that did not start again is not logged'),
    ('hub_events', EVENTS, '    if (oserr != OS_EOK && oserr != OS_EBUSY) {', '    if (oserr != OS_EOK) {',
     'a transfer that the controller driver started again itself is an error'),
    ('hub_events', EVENTS, '    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {', '    if (oserr != OS_EOK) {',
     'an endpoint that is not halted at the controller is a failure'),
    ('hub_events', EVENTS, '    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {', '    if (false) {',
     'a failed endpoint reset is not logged'),
    ('hub_events', EVENTS, '    if (code != USBTRANSFERCODE_SUCCESS) {', '    if (false) {',
     'a halt that the hub did not clear is not logged'),

    # The life of a hub: a removal in every wait of the driver, and what it leaves.
    ('hub_removal', HUBC, '        osStatus = HubPowerOnPort(hubDevice, i);\n        if (HubIsLeaving(hubDevice)) {\n            return;\n        }\n',
     '        osStatus = HubPowerOnPort(hubDevice, i);\n', 'the scan powers the next port of a hub that leaves'),
    ('hub_removal', HUBC, '        osStatus = HubGetPortStatus(hubDevice, i, &portStatus);\n        if (HubIsLeaving(hubDevice)) {\n            return;\n        }\n',
     '        osStatus = HubGetPortStatus(hubDevice, i, &portStatus);\n', 'the scan logs a port of a hub that leaves'),
    ('hub_removal', HUBC, '                HubPortClearChange(hubDevice, i, HUB_FEATURE_C_PORT_CONNECTION);\n                if (HubIsLeaving(hubDevice)) {\n                    return;\n                }\n',
     '                HubPortClearChange(hubDevice, i, HUB_FEATURE_C_PORT_CONNECTION);\n', 'the scan reports a port of a hub that leaves'),
    ('hub_removal', HUBC, '            UsbEventPort(hubDevice->Base->Base.Id, i);\n            if (HubIsLeaving(hubDevice)) {\n                return;\n            }\n',
     '            UsbEventPort(hubDevice->Base->Base.Id, i);\n', 'the scan goes on after a report that waited'),
    ('hub_removal', HUBC, '    HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);\n', 'a changed port of a hub that leaves is reported'),
    ('hub_removal', HUBC, '    oserr_t   osStatus = HubPowerOnPort(hubDevice, portIndex);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    oserr_t   osStatus = HubPowerOnPort(hubDevice, portIndex);\n', 'a single port of a hub that leaves is logged'),
    ('hub_removal', HUBC, '    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("__EnumerateSinglePort',
     '    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    if (osStatus != OS_EOK) {\n        ERROR("__EnumerateSinglePort', 'the status of a single port of a hub that leaves is logged'),
    ('hub_removal', HUBC, '    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading the status of port',
     '    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);\n    if (osStatus != OS_EOK) {\n        ERROR("USB hub %u: reading the status of port', 'the last status of a port of a hub that leaves is logged'),
    ('hub_removal', HUBC, '        oserr = HubPortClearChange(hubDevice, portIndex, features[i]);\n        if (HubIsLeaving(hubDevice)) {\n            return;\n        }\n',
     '        oserr = HubPortClearChange(hubDevice, portIndex, features[i]);\n', 'the next change of a hub that leaves is cleared'),
    ('hub_removal', HUBC, '    oserr = UsbPortError(hubDevice->Base->Base.Id, portIndex);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    oserr = UsbPortError(hubDevice->Base->Base.Id, portIndex);\n', 'the link of a hub that leaves is recovered'),
    ('hub_removal', HUBC, '    oserr = HubResetPort(hubDevice, portIndex);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    oserr = HubResetPort(hubDevice, portIndex);\n', 'the failed reset of a hub that leaves is logged'),
    ('hub_removal', HUBC, '            oserr_t osStatus = HubGetPortStatus(hubDevice, i, &portStatus);\n            if (HubIsLeaving(hubDevice)) {\n                return;\n            }\n',
     '            oserr_t osStatus = HubGetPortStatus(hubDevice, i, &portStatus);\n', 'a changed port of a hub that leaves is logged'),
    ('hub_removal', HUBC, '                __HandleConnectionChange(hubDevice, i);\n                if (HubIsLeaving(hubDevice)) {\n                    return;\n                }\n',
     '                __HandleConnectionChange(hubDevice, i);\n', 'the changes of a hub that leaves are cleared after a report'),
    ('hub_removal', HUBC, '            __ClearPortChanges(hubDevice, i, portStatus.Change);\n            if (HubIsLeaving(hubDevice)) {\n                return;\n            }\n',
     '            __ClearPortChanges(hubDevice, i, portStatus.Change);\n', 'the next port of a hub that leaves is asked'),
    ('hub_removal', FUNCTIONS, 'attempt++) {\n        if (HubIsLeaving(hubDevice)) {\n            return OS_ECANCELLED;\n        }\n',
     'attempt++) {\n', 'a reset goes on for a hub that leaves'),
    ('hub_removal', FUNCTIONS, '                if (HubIsLeaving(hubDevice)) {\n                    return OS_ECANCELLED;\n                }\n',
     '', 'a reset clears the changes of a hub that leaves'),
    ('hub_removal', FUNCTIONS, '    if (HubIsLeaving(hubDevice)) {\n        return OS_ECANCELLED;\n    }\n\n    // An empty',
     '\n    // An empty', 'a hub that leaves gets a second reset or a line about it'),
    ('hub_removal', EVENTS, '        endpoint, USB_FEATURE_HALT);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '        endpoint, USB_FEATURE_HALT);\n', 'the stall recovery resets the endpoint of a hub that leaves'),
    ('hub_removal', EVENTS, '    oserr = UsbEndpointReset(&hubDevice->Base->DeviceContext, endpoint);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    oserr = UsbEndpointReset(&hubDevice->Base->DeviceContext, endpoint);\n', 'the stall recovery restarts the transfer of a hub that leaves'),
    ('hub_removal', EVENTS, '    oserr = UsbTransferResetPeriodic(&hubDevice->Base->DeviceContext, hubDevice->TransferId);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    oserr = UsbTransferResetPeriodic(&hubDevice->Base->DeviceContext, hubDevice->TransferId);\n', 'the failed recovery of a hub that leaves is logged'),
    ('hub_removal', EVENTS, '            __RecoverStall(hubDevice);\n            if (HubIsLeaving(hubDevice)) {\n                break;\n            }\n',
     '            __RecoverStall(hubDevice);\n', 'the port work follows the stall recovery of a hub that leaves'),
    ('hub_removal', HUBC, '    oserr = __GetDeviceConfiguration(hubDevice);\n    if (HubIsLeaving(hubDevice)) {\n        return OS_ECANCELLED;\n    }\n',
     '    oserr = __GetDeviceConfiguration(hubDevice);\n', 'the setup goes on after the configuration of a hub that leaves'),
    ('hub_removal', HUBC, '    oserr = __GetHubDescriptor(hubDevice);\n    if (HubIsLeaving(hubDevice)) {\n        return OS_ECANCELLED;\n    }\n',
     '    oserr = __GetHubDescriptor(hubDevice);\n', 'the setup goes on after the descriptor of a hub that leaves'),
    ('hub_removal', HUBC, '                             USB_ENDPOINT_ADDRESS(hubDevice->Interrupt->Address));\n    if (HubIsLeaving(hubDevice)) {\n        return OS_ECANCELLED;\n    }\n',
     '                             USB_ENDPOINT_ADDRESS(hubDevice->Interrupt->Address));\n', 'the setup goes on after the endpoint reset of a hub that leaves'),
    ('hub_removal', HUBC, '    oserr = UsbTransferQueuePeriodic(&hubDevice->Base->DeviceContext, &hubDevice->Transfer, &hubDevice->TransferId);\n    if (HubIsLeaving(hubDevice)) {\n        return OS_ECANCELLED;\n    }\n',
     '    oserr = UsbTransferQueuePeriodic(&hubDevice->Base->DeviceContext, &hubDevice->Transfer, &hubDevice->TransferId);\n', 'the setup goes on after the transfer of a hub that leaves'),
    ('hub_removal', EVENTS, '    if (hubDevice->Events.Job != UUID_INVALID) {\n        int exitCode;',
     '    if (false) {\n        int exitCode;', 'the hub is freed under its event job'),
    ('hub_removal', EVENTS, '    if (transferStatus != USBTRANSFERCODE_SUCCESS && transferStatus != USBTRANSFERCODE_STALL) {',
     '    if (false) {', 'a cancelled transfer is read as a report'),
    ('hub_removal', HUBC, '        case DeviceRemoveGone:\n            return true;\n',
     '        case DeviceRemoveGone:\n', 'the buffer of a pulled hub is kept'),
    ('hub_removal', HUBC, '                  hubDevice->Base->Base.Id);\n            return false;\n',
     '                  hubDevice->Base->Base.Id);\n            return true;\n', 'the buffer is freed although the bus has not stopped'),
    ('hub_removal', HUBC, '                  hubDevice->Base->Base.Id);\n            return false;\n',
     '                  hubDevice->Base->Base.Id);\n            break;\n', 'a pulled hub gets a dequeue'),
    ('hub_removal', HUBC, '    if (reason == DeviceRemoveLeaving && hubDevice->Registration == HUB_REGISTERED) {\n        UsbHub',
     '    if (true) {\n        UsbHub', 'usbd is told about a hub it has removed'),
    ('hub_removal', HUBC, '    if (reason == DeviceRemoveLeaving && hubDevice->Registration == HUB_REGISTERED) {\n        UsbHub',
     '    if (false) {\n        UsbHub', 'usbd is not told about a hub that is given up'),
    ('hub_removal', HUBC, '            g_Subscriptions[i].references++;\n',
     '', 'the second hub of a controller driver is not counted'),
    ('hub_removal', HUBC, '    if (driverId == UUID_INVALID) {\n        return;\n    }\n',
     '    driverId = hubDevice->Base->DeviceContext.ControllerDriverId;\n', 'a hub that never subscribed takes a count away'),
    ('hub_removal', HUBC, '    if (foundIndex == -1) {\n        ERROR',
     '    if (false) {\n        ERROR', 'a full table is written in front of its start'),
    ('hub_removal', HUBC, '    free(hubDevice->Interrupt);\n    __FreeDescription(hubDevice->Base);\n',
     '    __FreeDescription(hubDevice->Base);\n', 'the endpoint copy leaks'),
    ('hub_removal', HUBC, '    free(hubDevice->Interrupt);\n    __FreeDescription(hubDevice->Base);\n',
     '    free(hubDevice->Interrupt);\n    free(hubDevice->Base);\n', 'the strings of the description leak'),
    ('hub_removal', MAIN, '        if (hubDevice->RunState == HUB_DEVICE_REGISTERING) {',
     '        if (false) {', 'a removal does not wait for the hub in the registration'),
    ('hub_removal', MAIN, '    hubDevice->RunState = HUB_DEVICE_REGISTERING;\n',
     '', 'a removal waits for the answer of usbd'),
    ('hub_removal', MAIN, '        usched_mtx_unlock(&g_lock);\n        return false;\n    }\n',
     '        usched_mtx_unlock(&g_lock);\n        *statusOut = OS_ECANCELLED;\n        return true;\n    }\n', 'a hub that is off the list is torn down again'),
    ('hub_removal', MAIN, '        oserr = OS_EOK;\n        usched_cnd_wait(&g_changed, &g_lock);\n',
     '        usched_mtx_unlock(&g_lock);\n        return OS_EOK;\n', 'a removal does not wait for the setup'),
    ('hub_removal', MAIN, '            if (reason == DeviceRemoveLeaving) {\n                UsbHub',
     '            if (false) {\n                UsbHub', 'an unload during the registration leaves the hub in usbd'),
    ('hub_removal', MAIN, '        reason = hubDevice->RemoveReason;\n',
     '', 'the setup forgets why the hub goes'),
    ('hub_removal', MAIN, '    if (hubDevice && hubDevice->RunState == HUB_DEVICE_READY) {\n        HubEvents',
     '    if (hubDevice) {\n        HubEvents', 'a report of a hub that is still set up starts the port work'),
    ('hub_removal', MAIN, '    list_remove(&g_devices, &hubDevice->Header);\n    usched_cnd_notify_all(&g_changed);\n',
     '    list_remove(&g_devices, &hubDevice->Header);\n', 'the job that waits for the end of a hub is not woken'),
    ('hub_port', MAIN, '    if (hubDevice == NULL || hubDevice->RunState != HUB_DEVICE_READY) {', '    if (hubDevice == NULL) {',
     'a hub that leaves still serves its ports'),
    ('hub_events', EVENTS, '    if (transferStatus != USBTRANSFERCODE_SUCCESS && transferStatus != USBTRANSFERCODE_STALL) {', '    if (false) {',
     'a failed transfer is read as a report'),

    ('hub_removal', HUBC, 'if (reason == DeviceRemoveLeaving && hubDevice->Registration == HUB_REGISTERED) {',
     'if (reason == DeviceRemoveLeaving) {', 'a failed registration is taken back a second time'),
    ('hub_removal', MAIN, '        hubDevice->Registration = HUB_REGISTERED;\n', '',
     'the registration of a hub whose setup fails later stays in usbd'),
    # The two over-current handlers and the local power change.
    ('hub_removal', HUBC, '            osStatus = UsbPortError(hubDevice->Base->Base.Id, (uint8_t)i);\n            if (HubIsLeaving(hubDevice)) {\n                return;\n            }\n',
     '            osStatus = UsbPortError(hubDevice->Base->Base.Id, (uint8_t)i);\n', 'the over-current code reports ports of a hub that leaves'),
    ('hub_removal', HUBC, '    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);\n', 'the clear of the over-current of a hub that leaves is logged, or its ports cool down'),
    ('hub_removal', HUBC, '    thrd_sleep(&(struct timespec) { .tv_nsec = __HUB_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    thrd_sleep(&(struct timespec) { .tv_nsec = __HUB_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n', 'the ports of a hub that leaves get power after the cool down'),
    ('hub_removal', HUBC, '    HubEnumeratePorts(hubDevice);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    HubEnumeratePorts(hubDevice);\n', 'the status of a hub that leaves is read after the scan'),
    ('hub_removal', HUBC, '    osStatus = HubGetStatus(hubDevice, &hubStatus);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    osStatus = HubGetStatus(hubDevice, &hubStatus);\n', 'the last status of a hub that leaves is logged'),
    ('hub_removal', HUBC, '        osStatus = UsbPortError(hubDevice->Base->Base.Id, portIndex);\n        if (HubIsLeaving(hubDevice)) {\n            return;\n        }\n',
     '        osStatus = UsbPortError(hubDevice->Base->Base.Id, portIndex);\n', 'the over-current of a port is cleared on a hub that leaves'),
    ('hub_removal', HUBC, '    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_OVER_CURRENT);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_OVER_CURRENT);\n', 'the clear of the over-current of a port of a hub that leaves is logged, or the port cools down'),
    ('hub_removal', HUBC, '    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);\n', 'a port of a hub that leaves gets power after the cool down'),
    ('hub_removal', HUBC, '    __EnumerateSinglePort(hubDevice, portIndex);\n    if (HubIsLeaving(hubDevice)) {\n        return;\n    }\n',
     '    __EnumerateSinglePort(hubDevice, portIndex);\n', 'the status of a port of a hub that leaves is read after the scan'),
    ('hub_removal', HUBC, '                osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_LOCAL_POWER);\n                if (HubIsLeaving(hubDevice)) {\n                    return;\n                }\n',
     '                osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_LOCAL_POWER);\n', 'the failed clear of the local power change of a hub that leaves is logged'),
    ('hub_removal', HUBC, '                __HandleHubOverCurrentEvent(hubDevice);\n                if (HubIsLeaving(hubDevice)) {\n                    return;\n                }\n',
     '                __HandleHubOverCurrentEvent(hubDevice);\n', 'the ports of a hub that leaves are looked at after its over-current'),
    ('hub_removal', HUBC, '                __HandlePortOverCurrentEvent(hubDevice, i);\n                if (HubIsLeaving(hubDevice)) {\n                    return;\n                }\n',
     '                __HandlePortOverCurrentEvent(hubDevice, i);\n', 'the changes of a port of a hub that leaves are cleared after its over-current'),
    # The port calls of usbd that still run when a hub is removed.
    ('hub_removal', MAIN, '    while (hubDevice->PortCalls != 0) {', '    while (false) {',
     'a removal does not wait for a port call'),
    ('hub_removal', MAIN, '        hubDevice->PortCalls++;\n', '        hubDevice->PortCalls = 1;\n',
     'a second port call is not counted'),
    ('hub_removal', MAIN, '    if (hubDevice->PortCalls == 0) {\n        usched_cnd_notify_all(&g_changed);\n    }\n', '',
     'the end of the last port call does not wake the removal'),
    ('hub_removal', MAIN, '    __EndPortCall(hubDevice);\nrespond:\n    ctt_usbhub_query_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));\n',
     'respond:\n    ctt_usbhub_query_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));\n    if (hubDevice) {\n        __EndPortCall(hubDevice);\n    }\n',
     'a query gives its count back after the answer'),
    ('hub_removal', MAIN, '    if (osStatus == OS_EOK && !HubIsLeaving(hubDevice)) {', '    if (osStatus == OS_EOK) {',
     'a reset reads the port of a hub that leaves'),
    ('hub_removal', MAIN, 'hub->Kind != HUB_KIND_SUPERSPEED && !HubIsLeaving(hub)) {', 'hub->Kind != HUB_KIND_SUPERSPEED) {',
     'a disable reads the port of a hub that leaves'),

    # usbd: the depth of a SuperSpeed hub.
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.Speed >= USBSPEED_SUPER;',
     'isSuperSpeed = false;', 'a SuperSpeed hub is not told its depth'),
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.Speed >= USBSPEED_SUPER;',
     'isSuperSpeed = hubDevice != NULL;', 'a USB 2 hub is sent a depth'),
    ('usbd_hub', HUBS, 'isSuperSpeed = hubDevice != NULL && hubDevice->Base.Speed >= USBSPEED_SUPER;',
     'isSuperSpeed = hubDevice != NULL && hubDevice->Base.Speed == USBSPEED_SUPER;',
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

    # usbd: the wait for the controller driver.
    ('usbd_hub', HUBS, '            USB_HUB_CONFIGURE_TIMEOUT_MS) != 0) {',
     '            0) != 0) {',
     'usbd waits for the controller driver without a limit'),
    ('usbd_hub', HUBS, '            osStatus = OS_ETIMEOUT;\n',
     '',
     'a controller driver that did not answer is reported as another error'),
    ('usbd_hub', HUBS, '    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {',
     '    if (false) {',
     'a hub request without an answer is not given up'),
    ('usbd_hub', HUBS, '    osStatus = __AwaitHubConfiguration(deviceId, &msg.base);\n    if (osStatus != OS_EOK) {\n        goto error;',
     '    osStatus = __AwaitHubConfiguration(deviceId, &msg.base);\n    if (osStatus != OS_EOK) {\n        return osStatus;',
     'a hub without an answer of the controller driver stays registered'),
    ('usbd_hub', HUBS, '    } else if (gracht_client_get_status(GetGrachtClient(), context) == GRACHT_MESSAGE_COMPLETED) {',
     '    } else if (true) {',
     'a request that failed is read as an answer'),

    # libddk: the hub driver's wait for usbd.
    ('usb_registration', REGISTER, '        USB_HUB_REGISTER_TIMEOUT_MS\n    );', '        0\n    );',
     'the hub driver waits for usbd without a limit'),
    ('usb_registration', REGISTER, '#define USB_HUB_REGISTER_TIMEOUT_MS 30000', '#define USB_HUB_REGISTER_TIMEOUT_MS 5000',
     'the hub driver waits no longer than usbd itself'),
    ('usb_registration', REGISTER, '            oserr = OS_ETIMEOUT;\n', '',
     'a registration without an answer is reported as another error'),
    ('usb_registration', REGISTER, '    status = gracht_client_abandon(GetGrachtClient(), context);\n', '    status = 0;\n',
     'a registration without an answer is not given up'),
    ('usb_registration', REGISTER, 'gracht_client_get_status(GetGrachtClient(), context) == GRACHT_MESSAGE_COMPLETED', 'true',
     'a registration that failed is read as an answer'),
    ('usb_registration', REGISTER, '    if (oserr != OS_EOK) {\n        goto unregister;', '    if (oserr != OS_EOK) {\n        return oserr;',
     'a hub without an answer is not unregistered'),
    ('usb_registration', REGISTER, '        oserr = OS_EUNKNOWN;\n        goto unregister;', '        return OS_EUNKNOWN;',
     'a hub whose answer cannot be read is not unregistered'),
    ('usb_registration', REGISTER, '        ERROR("UsbHubRegister: hub %u send failed: %i", usbDevice->Base.Id, status);\n',
     '        ERROR("UsbHubRegister: hub %u send failed: %i", usbDevice->Base.Id, status);\n        UsbHubUnregister(usbDevice->Base.Id);\n',
     'a hub whose registration was never sent is unregistered'),
    ('usb_registration', REGISTER, 'registration rejected: %u", usbDevice->Base.Id, hubStatus);\n',
     'registration rejected: %u", usbDevice->Base.Id, hubStatus);\n        UsbHubUnregister(usbDevice->Base.Id);\n',
     'a hub that usbd refused is unregistered'),
    ('usb_registration', REGISTER, '        ERROR("UsbHubRegister: hub %u may stay registered without a driver", usbDevice->Base.Id);\n', '',
     'a hub that may stay registered is not logged'),

    # usbd: a device that was replaced before its port event.
    ('usbd_port_error', PORT_EVENT, '        UsbCoreDevicesIsReplaced(port, &portDescriptor)) {', '        false) {',
     'a device that was replaced is not removed'),
    ('usbd_port_error', PORT_EVENT, '        UsbCoreDevicesIsReplaced(port, &portDescriptor)) {', '        true) {',
     'every port event of a connected port sets its device up again'),
    ('usbd_port_error', PORT_EVENT, '        port->Enabled   = 0;\n        port->Connected = 0;\n\n        // The old',
     '\n        // The old', 'the new device on the port is not set up'),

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
    relative places. libddk is copied too, and the rest of librt is linked from
    the working tree."""
    tree = Path(directory) / 'tree'
    if tree.exists():
        shutil.rmtree(tree)
    for part in (HUB, USBD, LIBDDK, LIBUSB):
        shutil.copytree(ROOT / part, tree / part)
    for part in (ROOT / 'librt').iterdir():
        if part not in (ROOT / LIBDDK, ROOT / LIBUSB):
            (tree / 'librt' / part.name).symlink_to(part)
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
