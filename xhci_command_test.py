#!/usr/bin/env python3
"""Run the host tests of the xHCI command ring and the endpoint resets, and
with --mutation-check make sure they catch the regressions listed below.

The tests are the cases of testing/xhci_command_test.inc, a model of the
command ring and the endpoint contexts that xhci_dma_manager_test.c runs
against the real command.c, endpoint.c and the common USB manager. The
other cases of xhci_dma_test.c run as well, as testing/xhci_mmio_test.sh
runs them.

With --mutation-check, each mutation of the driver sources must make one of
the two test programs fail with a check line or a sanitizer report. The
working tree is never
changed: the driver directory and the test sources are copied to a
temporary directory, one file there is changed, and the tests are built
from that copy. A mutation text that is missing from its file, or found
more than once, stops the runner with an error.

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

# The two test programs: (name, the test sources the build compiles).
PROGRAMS = (
    ('manager', ('xhci_dma_manager_test.c', 'xhci_dma_manager_host.c', 'usb_transfer_bounce_host.c')),
    ('dma', ('xhci_dma_test.c', 'xhci_dma_host.c', 'usb_transfer_work_host.c', 'usb_transfer_bounce_host.c')),
)

# (file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    # Interrupt moderation at controller start (the MMIO case of xhci_dma_test.c).
    ('controller.c',
     '    WRITE_VOLATILE(controller->InterrupterRegisters->Moderation,\n'
     '            XHCI_INTERRUPTER_MODERATION_INTERVAL(XHCI_MODERATION_INTERVAL_250NS));\n',
     '', 'the interrupt moderation is left as the controller started with it'),
    ('xhci.h', '#define XHCI_MODERATION_INTERVAL_250NS          160\n',
     '#define XHCI_MODERATION_INTERVAL_250NS          4000\n', 'the interrupt moderation is 1 ms'),
    ('controller.c',
     '    WRITE_VOLATILE(controller->InterrupterRegisters->Moderation,\n'
     '            XHCI_INTERRUPTER_MODERATION_INTERVAL(XHCI_MODERATION_INTERVAL_250NS));\n',
     '    WRITE_VOLATILE(controller->InterrupterRegisters->Moderation, moderation |\n'
     '            XHCI_INTERRUPTER_MODERATION_INTERVAL(XHCI_MODERATION_INTERVAL_250NS));\n',
     'the old moderation value is kept in the register'),

    # Warm reset of a root port (the port cases of xhci_enumeration_test.inc).
    ('port.c', '    warm = __NeedsWarmReset(status);\n    if (warm) {', '    warm = false;\n    if (warm) {',
     'a failed link gets a reset over the link first'),
    ('port.c', '    warm = __NeedsWarmReset(status);\n    if (warm) {',
     '    warm = (status & XHCI_PORT_STATUS_CONNECTED) != 0;\n    if (warm) {', 'every port gets a warm reset'),
    ('port.c', 'return linkState == XHCI_PORT_LINK_INACTIVE || linkState == XHCI_PORT_LINK_COMPLIANCE;',
     'return linkState == XHCI_PORT_LINK_INACTIVE;', 'a link in Compliance Mode gets no warm reset'),
    ('port.c', 'return linkState == XHCI_PORT_LINK_INACTIVE || linkState == XHCI_PORT_LINK_COMPLIANCE;',
     'return linkState == XHCI_PORT_LINK_COMPLIANCE;', 'an Inactive link gets no warm reset'),
    ('xhci.h', '#define XHCI_PORT_LINK_INACTIVE          6', '#define XHCI_PORT_LINK_INACTIVE          7',
     'a link in Polling is taken for a failed one'),
    ('xhci.h', '#define XHCI_PORT_LINK_COMPLIANCE        10', '#define XHCI_PORT_LINK_COMPLIANCE        11',
     'a link in the test mode is taken for Compliance Mode'),
    ('xhci.h', '#define XHCI_PORT_STATUS_LINK_STATE(n)   (((n) >> 5) & 0xF)',
     '#define XHCI_PORT_STATUS_LINK_STATE(n)   (((n) >> 5) & 0x7)', 'the link state is read from three bits'),
    ('xhci.h', '#define XHCI_PORT_STATUS_WARM_RESET      (1U << 31)', '#define XHCI_PORT_STATUS_WARM_RESET      (1U << 30)',
     'the warm reset is written to the wrong bit'),
    ('port.c', '            (warm ? XHCI_PORT_STATUS_WARM_RESET : XHCI_PORT_STATUS_RESET) |',
     '            (warm ? (XHCI_PORT_STATUS_WARM_RESET | XHCI_PORT_STATUS_RESET) : XHCI_PORT_STATUS_RESET) |',
     'a warm reset starts a reset over the link as well'),
    ('port.c',
     '    if (warm) {\n        thrd_sleep(&(struct timespec) { .tv_nsec = XHCI_PORT_WARM_RESET_FIRST_WAIT_MS * NSEC_PER_MSEC }, NULL);\n    }\n',
     '', 'a warm reset the controller shows late is taken for done'),
    ('xhci.h', '#define XHCI_PORT_WARM_RESET_FIRST_WAIT_MS 50', '#define XHCI_PORT_WARM_RESET_FIRST_WAIT_MS 10',
     'a warm reset gets 10 ms before the first look'),
    ('port.c',
     '            (READ_VOLATILE(controller->Ports[index].StatusControl) & XHCI_PORT_STATUS_RESET) == 0,\n            250,',
     '            (READ_VOLATILE(controller->Ports[index].StatusControl) & XHCI_PORT_STATUS_WARM_RESET_CHANGE) != 0 ||\n'
     '            !warm,\n            250,',
     'the end of a warm reset is taken from the warm reset change, which the port scan clears'),
    ('port.c',
     '            (READ_VOLATILE(controller->Ports[index].StatusControl) & XHCI_PORT_STATUS_RESET) == 0,\n            250,',
     '            true,\n            250,', 'a reset is not waited for'),
    ('port.c', '    if (fault) {\n        ERROR("XHCI::Host controller failed to %sreset port',
     '    if (false) {\n        ERROR("XHCI::Host controller failed to %sreset port', 'a reset that never ends is taken for done'),
    ('port.c', '    if (!warm && __NeedsWarmReset(status)) {', '    if (false) {',
     'a reset that left the link failed is not followed by a warm reset'),
    ('port.c', '    if (!warm && __NeedsWarmReset(status)) {', '    while (__NeedsWarmReset(status)) {',
     'a warm reset that did not help is tried again and again'),
    ('port.c', '    if (!warm && __NeedsWarmReset(status)) {', '    if (!warm) {',
     'every reset over the link is followed by a warm reset'),
    ('port.c', '    XhciPortClearChanges(controller, (size_t)index, status);\n    *statusOut = status;',
     '    *statusOut = status;', 'the changes of a reset stay set'),
    ('xhci.h', '                                          XHCI_PORT_STATUS_WARM_RESET_CHANGE | \\\n', '',
     'the warm reset change is never cleared'),
    ('xhci.h', '#define XHCI_PORT_STATUS_WARM_RESET_CHANGE (1 << 19)', '#define XHCI_PORT_STATUS_WARM_RESET_CHANGE (1 << 20)',
     'the warm reset change is taken from the over-current change bit'),
    ('port.c', '    return (status & XHCI_PORT_STATUS_ENABLED) ? OS_EOK : OS_EUNKNOWN;\n}\n',
     '    return OS_EOK;\n}\n', 'a reset that left the port disabled is taken as good'),

    # Time limit of a command.
    ('command.c',
     '    __CommandCheckTimeout(controller);\n'
     '    if (controller->State != XHCI_CONTROLLER_RUNNING) {\n        return;\n    }\n',
     '', 'no call of __CommandCheckTimeout'),
    ('xhci.h', '#define XHCI_COMMAND_TIMEOUT_TICKS 5\n', '#define XHCI_COMMAND_TIMEOUT_TICKS 4\n',
     'the time limit is 4 ticks'),
    ('xhci.h', '#define XHCI_COMMAND_TIMEOUT_TICKS 5\n', '#define XHCI_COMMAND_TIMEOUT_TICKS 6\n',
     'the time limit is 6 ticks'),
    ('command.c',
     '    if (controller->CommandRing.Used == 0) {\n'
     '        controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;\n    }\n\n'
     '    oserr = XhciRingEnqueue',
     '    oserr = XhciRingEnqueue',
     'the time counted from the queueing (the count is not started again for a command on an empty ring)'),
    ('command.c',
     '        controller->CommandWatchIndex = head;\n        controller->CommandWatchTicks = 0;\n'
     '        return;',
     '        controller->CommandWatchIndex = head;\n        controller->CommandWatchTicks = 0;',
     'the time counted from the queueing (the tick that sees a new command counts)'),

    # Abort of a command.
    ('command.c',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND) |\n'
     '        (control & XHCI_TRB_CONTROL_CYCLE));\n',
     '', 'no No Op in place of an aborted command'),
    ('command.c',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND) |\n'
     '        (control & XHCI_TRB_CONTROL_CYCLE));\n',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND));\n',
     'the No Op loses its cycle bit'),
    ('command.c',
     '    if (fault) {\n        ERROR("XHCI-Failure: command %s',
     '    if (0) {\n        ERROR("XHCI-Failure: command %s',
     'no handling of a failed abort'),
    ('command.c',
     '    if (aborted.Device != NULL) {\n'
     '        __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n    }\n',
     '', 'the waiter of an aborted command is not told'),
    ('command.c',
     '!(command->Device->Reports & XHCI_DEVICE_REPORT_COMMAND_TIMEOUT)', '1',
     'the time limit line printed for every command of a device'),
    ('command.c',
     '    if (command->Type != XHCI_COMMAND_DISABLE_SLOT &&\n        (command->Device == NULL',
     '    if (1 &&\n        (command->Device == NULL',
     'a timed-out Disable Slot prints the time limit line'),

    # Command Ring Stopped and the restart of the ring.
    ('command.c',
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n',
     '', 'no handling of Command Ring Stopped'),
    ('command.c',
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n\n'
     '    // A completion names a command TRB. The Link TRB is none.\n'
     '    commandIndex = __CommandIndex(controller, eventTrb->Parameter);\n'
     '    if (commandIndex == XHCI_COMMAND_INDEX_NONE || commandIndex == controller->CommandRing.TrbCount - 1) {\n'
     '        return;\n    }\n',
     '    commandIndex = __CommandIndex(controller, eventTrb->Parameter);\n'
     '    if (commandIndex == XHCI_COMMAND_INDEX_NONE || commandIndex == controller->CommandRing.TrbCount - 1) {\n'
     '        return;\n    }\n'
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n',
     'Command Ring Stopped checked after the pointer checks of a command'),
    ('command.c',
     '    if (stoppedIndex == controller->CommandRing.TrbCount - 1) {\n        stoppedIndex = 0;\n    }\n',
     '', 'a Command Ring Stopped pointer at the Link TRB not taken as entry 0'),
    ('command.c',
     '    if (controller->CommandRing.Used != 0) {\n        dma_mb();\n'
     '        WRITE_VOLATILE(controller->Doorbells[0], 0);\n    }\n}\n',
     '}\n', 'Command Ring Stopped does not ring the doorbell'),
    ('command.c',
     '        if (controller->CommandWatchTicks == XHCI_COMMAND_RESTART_TICKS) {',
     '        if (0) {', 'no second doorbell after an abort when Command Ring Stopped does not come'),
    ('command.c',
     '        } else if (controller->CommandWatchTicks >= XHCI_COMMAND_TIMEOUT_TICKS) {\n'
     '            __ControllerFailed(',
     '        } else if (0) {\n            __ControllerFailed(',
     'an aborted command that never finishes does not give the controller up'),
    ('command.c',
     '    __CommandReleaseSkipped(controller, commandIndex);\n    command = &controller->Commands[commandIndex];',
     '    command = &controller->Commands[commandIndex];',
     'skipped aborted entries kept when a later command completes'),
    ('command.c', '        if (lostSlot) {', '        if (0) {',
     'the late Success of a timed-out Enable Slot ignored'),

    # A controller that is given up.
    ('command.c',
     '            __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n',
     '', 'a controller given up leaves the queued commands unanswered'),
    ('command.c',
     '        if (endpoint->Pending.head != NULL && __FailAllPending(controller, endpoint) != OS_EOK) {',
     '        if (0) {',
     'a controller given up keeps the transfers queued on its endpoints'),

    # Endpoint resets.
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitSetTRDequeuePointer(controller, endpoint);',
     'Set TR Dequeue Pointer for an endpoint that is not halted'),
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitToggleReset(controller, endpoint, true);',
     'Stop Endpoint sent to a stopped endpoint'),
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitToggleReset(controller, endpoint, false);',
     'a running endpoint gets no Stop Endpoint'),
    ('command.c',
     '    if (endpoint->Pending.head != NULL) {\n        __ReportResetRefused(',
     '    if (0) {\n        __ReportResetRefused(',
     'a reset with transfers pending'),
    ('command.c',
     '    if (endpoint->Reports & XHCI_ENDPOINT_REPORT_RESET_REFUSED) {\n        return;\n    }\n',
     '', 'a refused reset printed every time'),
    ('endpoint.c', '    if (address->EndpointAddress & 0x80) {', '    if (0) {',
     'the direction bit of a reset ignored'),
    ('command.c',
     '    if (__InputContextBusy(controller, endpoint->Device)) {',
     '    if (0) {',
     'a reset changes the input context of a queued command of the device'),
    ('command.c',
     '"transfers are pending on it", 0);\n        return OS_EINPROGRESS;',
     '"transfers are pending on it", 0);\n        return OS_EBUSY;',
     'a reset with transfers pending tells the client to try again'),
    ('command.c',
     '"another command of the device uses its input context", 0);\n        return OS_EBUSY;',
     '"another command of the device uses its input context", 0);\n        return OS_EINPROGRESS;',
     'a reset under a busy input context tells the client that nothing is wrong'),
    ('command.c',
     '            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;\n'
     '            __FinishEndpointRecovery(controller, command->Endpoint);\n        } else if',
     '            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;\n        } else if',
     'a detach that waits for a reset does not go on when the reset completes'),

    # Configuration and detach.
    ('command.c',
     '    if (__InputContextBusy(controller, device)) {\n        return OS_EINCOMPLETE;',
     '    if (0) {\n        return OS_EINCOMPLETE;',
     'a Configure Endpoint changes the input context of a queued command of the device'),
    ('command.c',
     '    if (device->SlotId == 0) {\n        if (!__DeviceHasCommands(controller, device)) {',
     '    if (0) {\n        if (!__DeviceHasCommands(controller, device)) {',
     'a device without a slot gets Disable Slot at its detach'),

    # A detach while Enable Slot is queued, and completions on a detaching device.
    ('command.c',
     '            __DetachComplete(controller, device);\n        }\n        return;\n    }\n',
     '            __DetachComplete(controller, device);\n            return;\n        }\n    }\n',
     'a detach sends Disable Slot for slot 0 while Enable Slot is queued'),
    ('command.c',
     '    device->DefaultEndpoint->SlotId = slotId;\n'
     '    if (device->State == XHCI_DEVICE_DETACHING) {\n'
     '        __DetachMaybeDisable(controller, device);\n        return;\n    }\n',
     '    device->DefaultEndpoint->SlotId = slotId;\n',
     'Address Device sent to a detaching device after its Enable Slot'),
    ('command.c',
     '        controller->Slots[slotId] != NULL) {\n        if (device->State == XHCI_DEVICE_DETACHING) {',
     '        controller->Slots[slotId] != NULL) {\n        if (0) {',
     'a failed Enable Slot takes a detaching device to FAILED instead of releasing it'),
    ('command.c',
     '    if (code != XHCI_TRB_COMPLETION_SUCCESS || slotId == 0',
     '    device->SlotId = slotId;\n    if (code != XHCI_TRB_COMPLETION_SUCCESS || slotId == 0',
     'an unusable slot ID is kept, and its slot disabled at the detach'),
    ('command.c',
     '    completed = *command;\n    __CommandRelease(controller, command);\n'
     '    __CommandApply(controller, &completed, code, slotId);',
     '    completed = *command;\n    __CommandApply(controller, &completed, code, slotId);\n'
     '    __CommandRelease(controller, command);',
     'a completion is applied while its command still counts as queued'),
    ('command.c',
     '    aborted = *command;\n    command->AbortedType = command->Type;\n    command->Type = XHCI_COMMAND_TIMED_OUT;\n'
     '    command->Device = NULL;\n    command->Endpoint = NULL;\n    if (aborted.Device != NULL) {\n'
     '        __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n    }\n',
     '    aborted = *command;\n    if (aborted.Device != NULL) {\n'
     '        __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n    }\n'
     '    command->AbortedType = aborted.Type;\n    command->Type = XHCI_COMMAND_TIMED_OUT;\n'
     '    command->Device = NULL;\n    command->Endpoint = NULL;\n',
     'a timed-out command is applied while it still names its device'),
    ('command.c',
     '        } else if (device->State == XHCI_DEVICE_DEFAULT_PENDING || device->State == XHCI_DEVICE_ADDRESS_PENDING) {',
     '        } else {',
     'a failed Address Device takes a detaching device out of DETACHING'),
    ('command.c',
     '    __AnswerSetupTransfer(controller, &device->InitTransfer);\n'
     '    __AnswerSetupTransfer(controller, &device->AddressTransfer);\n\n',
     '\n', 'a detach leaves the setup transfers unanswered'),
    ('command.c', 'device->RootPort != 0 && device->SlotId != 0', 'device->RootPort != 0',
     'a detach stops the endpoints of a device without a slot'),

    # A Disable Slot that keeps failing.
    ('command.c',
     '    if (command->Type == XHCI_COMMAND_DISABLE_SLOT && code == XHCI_TRB_COMPLETION_SLOT_NOT_ENABLED) {',
     '    if (0) {', 'Slot Not Enabled on Disable Slot counted as a failure'),
    ('xhci.h', '#define XHCI_DISABLE_SLOT_ATTEMPTS 3\n', '#define XHCI_DISABLE_SLOT_ATTEMPTS 2\n',
     'Disable Slot tried 2 times'),
    ('xhci.h', '#define XHCI_DISABLE_SLOT_ATTEMPTS 3\n', '#define XHCI_DISABLE_SLOT_ATTEMPTS 4\n',
     'Disable Slot tried 4 times'),
    ('command.c',
     '        command->Type != XHCI_COMMAND_DISABLE_SLOT &&\n        !(command->Type == XHCI_COMMAND_STOP_ENDPOINT',
     '        !(command->Type == XHCI_COMMAND_STOP_ENDPOINT',
     'each failed Disable Slot prints the generic failure line'),
    ('command.c', '    device->State = XHCI_DEVICE_DETACH_FAILED;\n',
     '    device->State = XHCI_DEVICE_DETACH_FAILED;\n    controller->Slots[device->SlotId] = NULL;\n',
     'the slot of a detach given up is handed out again'),
    ('command.c',
     '            device->UsbAddress == address->DeviceAddress &&\n'
     '            device->State != XHCI_DEVICE_RELEASE_PENDING &&\n'
     '            device->State != XHCI_DEVICE_DETACH_FAILED) {',
     '            device->UsbAddress == address->DeviceAddress &&\n'
     '            device->State != XHCI_DEVICE_RELEASE_PENDING) {',
     'a device whose detach was given up is still found by its address'),
    ('command.c',
     '            device->UsbAddress == address->DeviceAddress &&\n'
     '            device->State != XHCI_DEVICE_RELEASE_PENDING &&\n'
     '            device->State != XHCI_DEVICE_DETACH_FAILED) {',
     '            device->UsbAddress == address->DeviceAddress &&\n'
     '            device->State != XHCI_DEVICE_DETACH_FAILED) {',
     'a device whose slot is off is still found by its address'),
    ('hub.c', ' &&\n            device->State != XHCI_DEVICE_DETACH_FAILED) {', ') {',
     'a device whose detach was given up is found as a hub'),
    ('command.c', 'device->UsbAddress == address && device->State != XHCI_DEVICE_RELEASE_PENDING &&',
     'device->UsbAddress == address &&', 'a device whose slot is off is found as the parent of a new device'),
    ('hub.c', 'device->UsbAddress == hubAddress && device->State != XHCI_DEVICE_RELEASE_PENDING &&',
     'device->UsbAddress == hubAddress &&', 'a device whose slot is off is found as a hub'),
    ('command.c', '        if (child->Parent == device) {', '        if (false) {',
     'a device keeps a pointer to the freed record of its hub'),
    ('command.c', '        if (child->Parent == device) {', '        if (true) {',
     'the end of a hub cuts the devices of another hub off'),
    ('command.c', '                            device->State == XHCI_DEVICE_DETACH_FAILED))) {',
     '                            0))) {', 'commands still reach a slot whose detach was given up'),
    ('command.c', '        if (onHardware) {\n            continue;\n        }',
     '        if (1) {\n            continue;\n        }',
     'a detach given up leaves transfers the controller cannot reach unanswered'),
    ('command.c', '        if (onHardware) {\n            continue;\n        }',
     '        if (0) {\n            continue;\n        }',
     'a detach given up gives back buffers the controller may still write'),

    # The end of a detach, seen by the request that waits for it (the pipe
    # cases, which run in the same program).
    ('command.c', '    __EndDetach(device, OS_EOK);\n', '', 'the end of a detach is not reported'),
    ('command.c', '    device->Detach = detach;\n', '    UsbManagerDetachEnded(detach, OS_EOK);\n',
     'a detach is reported as done when it starts'),
    ('command.c', '    device->State = XHCI_DEVICE_DETACH_FAILED;\n    __EndDetach(device, OS_EDEVFAULT);\n',
     '    device->State = XHCI_DEVICE_DETACH_FAILED;\n    __EndDetach(device, OS_EOK);\n',
     'a detach that was given up is reported as a success'),
    ('command.c', '    device->State = XHCI_DEVICE_DETACH_FAILED;\n    __EndDetach(device, OS_EDEVFAULT);\n',
     '    device->State = XHCI_DEVICE_DETACH_FAILED;\n', 'a detach that was given up is not reported'),
    ('command.c', '    if (controller->State != XHCI_CONTROLLER_RUNNING) {\n        return OS_EDEVFAULT;\n    }\n',
     '', 'a detach is started on a controller that does not run'),
    ('command.c', '    controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;\n    XhciDevicesFailDetaches(controller);\n',
     '    controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;\n',
     'a controller that fails leaves a detach waiting'),

    # Who a request is for (__TestDeviceAddresses).
    ('command.c',
     '            device->UsbAddress == address->DeviceAddress &&\n'
     '            device->State != XHCI_DEVICE_RELEASE_PENDING &&\n'
     '            device->State != XHCI_DEVICE_DETACH_FAILED) {',
     '            device->State != XHCI_DEVICE_RELEASE_PENDING &&\n'
     '            device->State != XHCI_DEVICE_DETACH_FAILED) {', 'a device is found by hub and port alone'),
    ('command.c',
     '                device->UsbAddress = address;\n', '', 'a device never gets its USB address'),
    ('command.c', '    device->AddressTransfer = transfer;\n',
     '    device->AddressTransfer = transfer;\n    device->UsbAddress = transfer->Dma.Setup.ValueLo;\n',
     'a device has its new address before Address Device has completed'),
    ('transfer.c', '    if (!__IsForKnownDevice(controller, transfer)) {\n        return OS_ENOENT;\n    }\n',
     '', 'any request creates a device record'),
    ('transfer.c', ' && transfer->Address.DeviceAddress == 0 &&\n', ' &&\n',
     'a control request to an old address creates a device record'),
    ('transfer.c', '    return transfer->Type == USBTRANSFER_TYPE_CONTROL && ', '    return ',
     'a request that is no control request creates a device record'),
    ('transfer.c', '           (transfer->Address.EndpointAddress & 0x0F) == 0 &&\n', '',
     'a request to another endpoint creates a device record'),
    ('transfer.c', '(transfer->Address.EndpointAddress & 0x0F) == 0 &&\n'
     '           XhciDeviceGetOnPort(controller, &transfer->Address) == NULL;',
     '(transfer->Address.EndpointAddress & 0x0F) == 0;', 'a repeated SET_ADDRESS makes a second device on the port'),
    ('transfer.c', '        return !XhciDeviceIsDetaching(device);\n', '        return true;\n',
     'a detaching device does not refuse a request with OS_ENOENT'),
    ('command.c', '    if (device == NULL && address->DeviceAddress == 0) {', '    if (false) {',
     'a detach with address 0 misses a device whose SET_ADDRESS answer was lost'),
    ('command.c', ' && !XhciDeviceIsDetaching(device)) {', ') {',
     'a device that is detaching counts as the one in use on its port'),
    ('command.c', 'return XhciDeviceGet(controller, address) == NULL ? OS_ENOENT : OS_EOK;', 'return OS_EOK;',
     'the reset of an endpoint of an unknown device succeeds'),
    ('endpoint.c', '        return endpoint->Device == device;\n', '        return true;\n',
     'an endpoint of another device is used'),
]


def generate_protocols(directory):
    for protocol in ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem',
                     'contracts/usbhost'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'), '--service',
                        str(ROOT / 'protocols' / (protocol + '.gr')), '--out', str(directory), '--lang-c',
                        '--client', '--server'], check=True, stdout=subprocess.DEVNULL)


def flags(directory):
    # The same flags as testing/xhci_mmio_test.sh, with every sanitizer
    # report fatal.
    result = ['-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
              '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DTESTING', '-DMOLLENOS', '-DVALI',
              '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-I' + str(directory)]
    for include in ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include', 'services/deviced',
                    'services/deviced/include', 'librt/libusb/include'):
        result.append('-I' + str(ROOT / include))
    return result


def build(directory, sources, output, tree=None):
    """Build one test program. With tree, the test sources are taken from
    tree/testing, where their relative includes reach the mutated driver."""
    base = ROOT if tree is None else tree
    command = [os.environ.get('CC', 'clang')] + flags(directory)
    command += [str(base / 'testing' / source) for source in sources]
    command += ['-o', str(output)]
    subprocess.run(command, check=True)
    return output


def mutated_tree(directory, name, before, after):
    """A copy of the driver directory and of the test sources, at the same
    relative places, with one driver file changed. The common USB code and
    librt are linked from the working tree."""
    tree = Path(directory) / 'tree'
    driver = tree / 'modules/serial/usb/xhci'
    driver.mkdir(parents=True, exist_ok=True)
    for path in DRIVER.iterdir():
        if path.is_file():
            (driver / path.name).write_text(path.read_text())
    common = tree / 'modules/serial/usb/common'
    if not common.exists():
        common.symlink_to(ROOT / 'modules/serial/usb/common')
    librt = tree / 'librt'
    if not librt.exists():
        librt.symlink_to(ROOT / 'librt')
    testing = tree / 'testing'
    testing.mkdir(exist_ok=True)
    for path in (ROOT / 'testing').iterdir():
        if path.is_file() and path.name.startswith(('xhci_', 'usb_')) and path.suffix in ('.c', '.inc', '.h'):
            (testing / path.name).write_text(path.read_text())
    text = (DRIVER / name).read_text()
    if text.count(before) != 1:
        raise SystemExit(f'mutation text missing or repeated in {name}: {before!r}')
    (driver / name).write_text(text.replace(before, after))
    return tree


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=600)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-xhci-command-') as directory:
        generate_protocols(directory)
        for name, sources in PROGRAMS:
            binary = build(directory, sources, Path(directory) / name)
            result = run(binary)
            print(result.stdout, end='')
            if result.returncode != 0:
                print(result.stderr, end='')
                raise SystemExit(f'{sources[0]} failed with {result.returncode}')
        if not args.mutation_check:
            return
        for name, before, after, reason in MUTATIONS:
            tree = mutated_tree(directory, name, before, after)
            caught = False
            for program, sources in PROGRAMS:
                binary = build(directory, sources, Path(directory) / 'mutant', tree)
                result = run(binary)
                if result.returncode != 0:
                    # A check line, or a sanitizer report of the mutant.
                    if 'line ' not in result.stdout and 'Sanitizer' not in result.stderr and \
                            'runtime error' not in result.stderr:
                        raise SystemExit(f'Mutation "{reason}" failed without a check line:\n'
                                         f'{result.stdout}{result.stderr}')
                    caught = True
                    break
            if not caught:
                raise SystemExit(f'Mutation survived: {reason}')
            print(f'Rejected mutation: {reason}', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
