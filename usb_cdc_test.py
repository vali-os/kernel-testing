#!/usr/bin/env python3
"""Run the host tests of the USB CDC Ethernet driver, and with
--mutation-check make sure they catch the regressions listed below.

Three programs are built:

  usb_cdc   testing/usb_cdc_test.c with the cases of usb_cdc_cases.inc. It
            runs the driver's own files (modules/eth/usb-cdc) against a fake
            USB host controller driver and a fake of the shared Ethernet
            code. The libusb calls of the driver are replaced at link time
            (--wrap). The descriptor walker of libusb is the real one.
  removal   testing/usb_cdc_removal_test.c, which has the same fakes. It
            asks for the removal of an adapter in every wait of the other
            jobs of the driver.
  session   testing/ethernet/session_test.c with the shared Ethernet code
            (librt/libddk/eth), which testing/ethernet/test.sh builds as
            well. It covers what this driver added there: the BatchEnd
            callback and the pool and packet accessors.

With --mutation-check, each mutation must make its program fail with a check
line, an assertion or a sanitizer report. The working tree is never changed:
the driver, the shared Ethernet code and the test sources are copied to a
temporary directory, one file there is changed, and the program is built
from that copy. A mutation text that is missing from its file, or found more
than once, stops the runner with an error before anything is built.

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
PROTOCOLS = ('contracts/netadapter', 'contracts/driver', 'device', 'file', 'process', 'storage',
             'contracts/filesystem', 'contracts/usbhost', 'contracts/usbhub', 'contracts/storage')
INCLUDES = ('testing/ethernet/include', 'testing/netadapter/include', 'testing/include', 'librt/libos/include',
            'librt/libgracht/include', 'librt/libddk/system/include', 'librt/libddk/eth/include', 'librt/libds/include', 'librt/libusb/include')
FLAGS = ['-std=c11', '-fms-extensions', '-DVALI', '-DMOLLENOS', '-D_POSIX_C_SOURCE=200809L',
         '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-ignored-attributes',
         '-DTIME_MONOTONIC=3',
         '-ffunction-sections', '-fdata-sections', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']

DRIVER = 'modules/eth/usb-cdc'
COMMON = 'librt/libddk/eth'
# The libusb calls the driver makes. The test has a fake for each of them.
WRAPPED = ('UsbInitialize', 'UsbCleanup', 'UsbRetrievePool', 'UsbTransferQueuePeriodic', 'UsbTransferResetPeriodic',
           'UsbTransferDequeuePeriodic', 'UsbPipeOpen', 'UsbPipeSubmit', 'UsbPipeFlush', 'UsbPipeClose',
           'UsbEndpointReset', 'UsbExecutePacket', 'UsbGetConfigDescriptorBytes', 'UsbSetInterface',
           'UsbGetStringDescriptor', 'UsbClearFeature')
DRIVER_FILES = [f'{DRIVER}/{name}.c' for name in ('main', 'device', 'pipes', 'notify', 'ecm', 'descriptors')]
LIBRARY_FILES = ['librt/libusb/functions.c', 'librt/libds/list.c']
PROGRAMS = {
    'usb_cdc': {
        'sources': ['testing/usb_cdc_test.c'] + DRIVER_FILES + LIBRARY_FILES,
        'link': [f'-Wl,--wrap={name}' for name in WRAPPED],
    },
    'removal': {
        'sources': ['testing/usb_cdc_removal_test.c'] + DRIVER_FILES + LIBRARY_FILES,
        'link': [f'-Wl,--wrap={name}' for name in WRAPPED],
    },
    'session': {
        'sources': ['testing/ethernet/session_test.c', 'testing/ethernet/logging.c'] +
                   [f'{COMMON}/{name}.c' for name in ('netadapter', 'session', 'pools', 'requests', 'events')] +
                   ['librt/libds/list.c'],
        'link': ['-Wl,--wrap=calloc', '-Wl,--wrap=free'],
    },
}

DESCRIPTORS = f'{DRIVER}/descriptors.c'
ECM = f'{DRIVER}/ecm.c'
PIPES = f'{DRIVER}/pipes.c'
NOTIFY = f'{DRIVER}/notify.c'
DEVICE = f'{DRIVER}/device.c'
MAIN = f'{DRIVER}/main.c'

# (program, file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    # Descriptors: every length and index comes from the device.
    ('usb_cdc', DESCRIPTORS, '    if (descriptor[0] < __INTERFACE_SIZE) {', '    if (false) {',
     'a short interface descriptor is read past its end'),
    ('usb_cdc', DESCRIPTORS, '    if (descriptor[0] < __ENDPOINT_SIZE) {', '    if (false) {',
     'a short endpoint descriptor is read past its end'),
    ('usb_cdc', DESCRIPTORS, '!unionFound && descriptor[0] >= __UNION_SIZE) {', '!unionFound) {',
     'a short union descriptor is read'),
    ('usb_cdc', DESCRIPTORS, '                   descriptor[0] >= __ETHERNET_SIZE) {', '                   true) {',
     'a short Ethernet descriptor is read'),
    ('usb_cdc', DESCRIPTORS, 'if (!unionFound || description->DataInterface == description->ControlInterface) {',
     'if (!unionFound) {', 'the control interface is taken for its own data interface'),
    ('usb_cdc', DESCRIPTORS, 'if (!ethernetFound || description->MacString == 0) {', 'if (!ethernetFound) {',
     'an adapter without a MAC string is taken'),
    ('usb_cdc', DESCRIPTORS, '    if (description->MaxSegmentSize < ETHERNET_FRAME_SIZE) {', '    if (false) {',
     'an adapter that cannot take a full frame is taken'),
    ('usb_cdc', DESCRIPTORS, '            __ENDPOINT_TYPE(endpoint.Attributes) != USB_ENDPOINT_BULK) {', '            false) {',
     'an endpoint of another type is taken for a bulk endpoint'),
    ('usb_cdc', DESCRIPTORS, '                     interface.Class == USBCDC_CLASS_DATA;', '                     true;',
     'an interface of another class is taken for the data interface'),
    ('usb_cdc', DESCRIPTORS, '        endpoint->MaxBurst = descriptor[2];', '        endpoint->MaxBurst = 0;',
     'the burst size of the companion descriptor is not read'),
    ('usb_cdc', DESCRIPTORS, 'if (USB_ENDPOINT_ADDRESS(endpoint->Address) == 0 || endpoint->MaxPacketSize == 0) {',
     'if (USB_ENDPOINT_ADDRESS(endpoint->Address) == 0) {', 'an endpoint without a packet size is taken'),
    ('usb_cdc', DESCRIPTORS, 'if (USB_ENDPOINT_ADDRESS(endpoint->Address) == 0 || endpoint->MaxPacketSize == 0) {',
     'if (endpoint->MaxPacketSize == 0) {', 'endpoint number 0 is taken for a data endpoint'),
    ('usb_cdc', DESCRIPTORS, '__ENDPOINT_TYPE(endpoint.Attributes) == USB_ENDPOINT_INTERRUPT && __IsIn(&endpoint)) {',
     '__ENDPOINT_TYPE(endpoint.Attributes) == USB_ENDPOINT_INTERRUPT) {',
     'an interrupt OUT endpoint is taken for the link reports'),
    ('usb_cdc', DESCRIPTORS, "if (text[12] != '\\0' || any == 0 || (bytes[0] & 0x01)) {",
     "if (any == 0 || (bytes[0] & 0x01)) {", 'a MAC string with more than 12 digits is taken'),
    ('usb_cdc', DESCRIPTORS, '        any |= bytes[i];', '        any |= 1;', 'the MAC address zero is taken'),
    ('usb_cdc', DESCRIPTORS, "if (text[12] != '\\0' || any == 0 || (bytes[0] & 0x01)) {",
     "if (text[12] != '\\0' || any == 0) {", 'a group address is taken as the MAC address'),

    # ECM framing.
    ('usb_cdc', ECM, '    if (length % maxPacketSize == 0) {\n        length++;\n    }', '',
     'a frame of a multiple of the packet size gets no extra byte'),
    ('usb_cdc', ECM, 'frameLength < ETHERNET_MIN_FRAME_SIZE ? ETHERNET_MIN_FRAME_SIZE : frameLength;', 'frameLength;',
     'a short frame is not filled up to 60 bytes'),
    ('usb_cdc', ECM, '        memset((uint8_t*)EthernetPacketBytes(slot) + frameLength, 0, length - frameLength);', '',
     'the padding is sent as it was in the slot'),
    ('usb_cdc', ECM, '    if (length > EthernetPacketSpace(slot)) {', '    if (false) {',
     'the padding is written past the end of the slot'),
    ('usb_cdc', ECM, '    return EthernetPacketLength(slot);', '    return EthernetPacketLength(slot) + 1;',
     'the client is told a wrong length of its sent frame'),
    ('usb_cdc', ECM, '    if (transferred == 0) {\n        return USBCDC_RECEIVE_NOTHING;\n    }', '',
     'an empty packet is counted as a receive error'),
    ('usb_cdc', ECM, 'if (transferred < ETHERNET_HEADER_SIZE || transferred > ETHERNET_FRAME_SIZE) {',
     'if (transferred > ETHERNET_FRAME_SIZE) {', 'a transfer below a header is given to the client'),
    ('usb_cdc', ECM, 'if (transferred < ETHERNET_HEADER_SIZE || transferred > ETHERNET_FRAME_SIZE) {',
     'if (transferred < ETHERNET_HEADER_SIZE) {', 'a transfer above a frame is given to the client'),
    ('usb_cdc', ECM, '.length = space < USBCDC_ECM_RECEIVE_LENGTH ? space : USBCDC_ECM_RECEIVE_LENGTH',
     '.length = space', 'a receive transfer covers the whole slot'),

    # Pipes: what is expected, what arrived, and the rounds.
    ('usb_cdc', PIPES, '    if (pipe->State != USBCDC_PIPE_OPEN || round != pipe->Round) {',
     '    if (pipe->State != USBCDC_PIPE_OPEN) {', 'a result of another round is taken'),
    ('usb_cdc', PIPES, '        if (slotIndex >= pipe->SlotCount) {', '        if (false) {',
     'a result for a slot outside the pool is taken'),
    ('usb_cdc', PIPES, '        if (!(pipe->Expected[slotIndex / 32] & bit)) {', '        if (false) {',
     'a result for a slot that was not sent is taken'),
    ('usb_cdc', PIPES, '        pipe->Expected[slotIndex / 32] &= ~bit;\n        pipe->Slots[slotIndex].Result = results[i];',
     '        pipe->Slots[slotIndex].Result = results[i];', 'a second result for a slot is taken'),
    ('usb_cdc', PIPES, '    __ForgetResults(pipe);\n    pipe->Round = round;', '    pipe->Round = round;',
     'a result that arrived before a flush is handled after it'),
    ('usb_cdc', PIPES, '    __ForgetResults(pipe);\n    pipe->Round = round;', '    __ForgetResults(pipe);',
     'the round of a flush is not taken over'),
    ('usb_cdc', PIPES, '    pipe->BatchCount   = 0;\n    pipe->InFlight     = 0;', '    pipe->BatchCount   = 0;',
     'slots a flush took back still count as in flight'),
    ('usb_cdc', PIPES, '    status = __Flush(pipe);\n    if (status != OS_EOK && status != OS_ENOENT) {',
     '    status = __Flush(pipe);\n    if (status != OS_EOK) {',
     'a pipe the controller driver no longer has cannot be closed'),
    ('usb_cdc', PIPES, '        status = UsbPipeClose(&pipe->Pipe);\n        if (status != OS_EOK && status != OS_ENOENT) {',
     '        status = UsbPipeClose(&pipe->Pipe);\n        if (status != OS_EOK) {',
     'a close that finds no pipe counts as failed'),
    ('usb_cdc', PIPES, '        // close the pipe with. This can never report success.\n        return OS_ETIMEOUT;',
     '        // close the pipe with. This can never report success.\n        return OS_EOK;',
     'a pipe whose open got no answer counts as closed'),
    ('usb_cdc', PIPES, '        pipe->State = USBCDC_PIPE_UNKNOWN;\n', '',
     'an open without an answer leaves the pipe closed'),
    ('usb_cdc', PIPES, '           pipe->InFlight < pipe->InFlightLimit;', '           true;',
     'no limit on the slots in flight'),
    ('usb_cdc', PIPES, 'inFlightMax < opened.SlotLimit ? inFlightMax : opened.SlotLimit;', 'inFlightMax;',
     'the slot limit of the controller driver is passed over'),
    ('usb_cdc', PIPES, '        __FailBatch(pipe, count, status);\n', '',
     'the slots of a message that could not be sent never come back'),
    ('usb_cdc', PIPES, '        __FailBatch(pipe, count, status);\n    }\n    pipe->BatchCount = 0;',
     '        __FailBatch(pipe, count, status);\n    }', 'a sent batch is sent again'),
    ('usb_cdc', PIPES, '    if (dropped != 0 && !(pipe->Reports & USBCDC_PIPE_REPORT_DROPPED)) {', '    if (dropped != 0) {',
     'the line for dropped results is printed with every pass'),
    ('usb_cdc', PIPES, '        if (!(pipe->Reports & USBCDC_PIPE_REPORT_SEND)) {', '        if (true) {',
     'the line for a message that was not sent is printed every time'),
    ('usb_cdc', PIPES, '    slot->State = USBCDC_SLOT_IDLE;\n    pipe->InFlight--;', '    slot->State = USBCDC_SLOT_IDLE;',
     'a finished slot still counts as in flight'),

    # Link reports.
    ('usb_cdc', NOTIFY, '        if (__StorePacket(notify, offset)) {', '        if (false) {',
     'a report that arrived before the transfer ID was known is lost'),
    ('usb_cdc', NOTIFY, '    if (ctt_usbhost_subscribe(GetGrachtClient(), &message.base) != 0) {',
     '    (void)message;\n    if (false) {',
     'the driver does not subscribe to the events of the controller driver'),
    ('usb_cdc', NOTIFY, '    memset(buffer, 0, notify->TransferLength);\n', '',
     'the report buffer is not cleared before the transfer starts'),
    ('usb_cdc', NOTIFY, '    if (notify->State != USBCDC_NOTIFY_RUNNING && notify->State != USBCDC_NOTIFY_RECOVERING) {\n        return false;\n    }', '',
     'a report is read while the endpoint is stalled'),
    ('usb_cdc', NOTIFY, '    if (dataIndex >= notify->TransferLength) {\n        return false;\n    }', '',
     'a report outside the buffer is read'),
    ('usb_cdc', NOTIFY, '            notify->State = USBCDC_NOTIFY_STALLED;\n', '',
     'a stall of the interrupt endpoint is not noticed'),
    ('usb_cdc', NOTIFY, '    status = UsbEndpointReset(deviceContext, endpoint->Address);', '    status = OS_EOK;',
     'the interrupt endpoint is not reset at the controller after a stall'),
    ('usb_cdc', NOTIFY, '    if (status != OS_EOK && status != OS_EINPROGRESS) {', '    if (status != OS_EOK) {',
     'an endpoint that runs with its transfer pending counts as a failed reset'),
    ('usb_cdc', NOTIFY, '    if (status != OS_EOK && status != OS_EINPROGRESS) {', '    if (false) {',
     'the recovery goes on after an endpoint reset that failed'),
    ('usb_cdc', NOTIFY, '    code = UsbClearFeature(deviceContext, USBPACKET_DIRECTION_ENDPOINT, endpoint->Address, USB_FEATURE_HALT);',
     '    code = UsbClearFeature(deviceContext, USBPACKET_DIRECTION_ENDPOINT, endpoint->Address & 0x0F, USB_FEATURE_HALT);',
     'the halt is cleared on the OUT endpoint of the same number'),
    ('usb_cdc', NOTIFY, '    if (status != OS_EOK && status != OS_EBUSY) {', '    if (status != OS_EOK) {',
     'a transfer that the endpoint reset has queued again counts as a failed restart'),
    ('usb_cdc', NOTIFY, '    if (status != OS_EOK && status != OS_EBUSY) {', '    if (false) {',
     'a failed restart of the transfer for the link reports counts as running'),
    ('usb_cdc', NOTIFY, '    notify->State = USBCDC_NOTIFY_RECOVERING;\n', '',
     'the state does not say that the endpoint is being recovered'),
    ('usb_cdc', NOTIFY, 'if (notify->State != USBCDC_NOTIFY_RUNNING && notify->State != USBCDC_NOTIFY_RECOVERING) {',
     'if (notify->State != USBCDC_NOTIFY_RUNNING) {', 'a report during the recovery is not read'),
    ('usb_cdc', NOTIFY, '    if (notify->State == USBCDC_NOTIFY_RECOVERING) {\n        notify->State = state;\n    }',
     '    notify->State = state;', 'a stall during the recovery is lost'),
    ('usb_cdc', NOTIFY, 'failed with code %u", code);\n        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);\n',
     'failed with code %u", code);\n', 'a halt that could not be cleared is never tried again'),
    ('usb_cdc', NOTIFY,
     'resetting the interrupt endpoint failed: %u", status);\n        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);\n',
     'resetting the interrupt endpoint failed: %u", status);\n',
     'an endpoint reset that failed is never tried again'),
    ('usb_cdc', NOTIFY,
     'restarting the transfer for the link reports failed: %u", status);\n        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);\n',
     'restarting the transfer for the link reports failed: %u", status);\n',
     'a restart that failed is never tried again'),
    ('usb_cdc', NOTIFY, '    __EndRecovery(notify, USBCDC_NOTIFY_RUNNING);\n', '',
     'a recovery that worked never ends'),
    ('usb_cdc', NOTIFY, ' ||\n        notify->State == USBCDC_NOTIFY_RECOVERING) {', ') {',
     'a stop during the recovery leaves the transfer queued'),
    ('usb_cdc', NOTIFY, '        notify->Buffer = NULL;\n        return;\n', '',
     'the buffer of a transfer that could not be taken back is freed'),
    ('usb_cdc', NOTIFY, 'if (length < USBCDC_NOTIFICATION_HEADER_SIZE || bytes[0] != USBCDC_NOTIFICATION_TYPE) {',
     'if (length < USBCDC_NOTIFICATION_HEADER_SIZE) {', 'a packet that is no class notification is read as one'),
    ('usb_cdc', NOTIFY, 'if (length < USBCDC_NOTIFICATION_HEADER_SIZE || bytes[0] != USBCDC_NOTIFICATION_TYPE) {',
     'if (bytes[0] != USBCDC_NOTIFICATION_TYPE) {', 'a packet below a notification header is read'),
    ('usb_cdc', NOTIFY, 'dataLength >= 8 &&\n        length >= USBCDC_NOTIFICATION_SPEED_SIZE) {', 'dataLength >= 8) {',
     'the bit rates are read from a packet that does not hold them'),
    ('usb_cdc', NOTIFY, 'connected = notify->State == USBCDC_NOTIFY_ABSENT || notify->Connected;',
     'connected = notify->Connected;', 'an adapter without an interrupt endpoint never has a link'),
    ('usb_cdc', NOTIFY, 'link->Speed      = connected ? bitRate / 1000000U : 0;', 'link->Speed      = bitRate / 1000000U;',
     'a link that is down reports a speed'),

    # The adapter.
    ('usb_cdc', DEVICE, '    if (result->status == OS_ENOENT) {\n        return __RESULT_GONE;\n    }', '',
     'a pulled adapter is not noticed'),
    ('usb_cdc', DEVICE, '    EthernetFault(&adapter->Ethernet, OS_ENOENT);\n', '',
     'the session is not told that the adapter is gone'),
    ('usb_cdc', DEVICE, '#define USBCDC_GONE_FAULT_DELAY_US (5000U', '#define USBCDC_GONE_FAULT_DELAY_US (1000U',
     'the fault of a pulled adapter comes after one second'),
    ('usb_cdc', DEVICE, '        adapter->GoneFault = USBCDC_GONE_FAULT_DUE;\n', '        __SendGoneFault(adapter);\n',
     'the fault of a pulled adapter comes at once'),
    ('usb_cdc', DEVICE, '        __SendGoneFault(adapter);\n    }\n    __WakeWorker();', '    }\n    __WakeWorker();',
     'a pull without a clock is never told'),
    ('usb_cdc', DEVICE, 'if (timespec_get(&now, TIME_MONOTONIC) == TIME_MONOTONIC &&\n        (now',
     'if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC ||\n        (now',
     'a due fault waits for a clock that cannot be read'),
    ('usb_cdc', DEVICE, '    if (adapter->GoneFault != USBCDC_GONE_FAULT_DUE) {\n        return;\n    }\n',
     '    if (adapter->GoneFault == USBCDC_GONE_FAULT_SENT) {\n        return;\n    }\n',
     'the clock is read while no fault is due'),
    ('usb_cdc', DEVICE, '    adapter->GoneFault = USBCDC_GONE_FAULT_SENT;\n', '', 'the fault is sent with every pass'),
    ('usb_cdc', DEVICE, '         (now.tv_sec == adapter->GoneFaultTime.tv_sec && now.tv_nsec < adapter->GoneFaultTime.tv_nsec))',
     '         false)', 'the fault comes up to a second early'),
    ('usb_cdc', DEVICE, '    __CheckGoneFault(adapter);\n', '', 'a pull that nobody removes is never told'),
    ('usb_cdc', DEVICE, '    if (adapter->State != USBCDC_RUNNING) {\n        return;\n    }\n\n    // A recovery can',
     '    // A recovery can', 'the pipes of an adapter that is gone are recovered'),
    ('usb_cdc', DEVICE, '    __RecoverPipe(adapter, &adapter->Receive);\n    if (adapter->State != USBCDC_RUNNING) {\n'
                        '        return;\n    }\n', '    __RecoverPipe(adapter, &adapter->Receive);\n',
     'receive slots are submitted after a recovery that found the pull'),
    ('usb_cdc', DEVICE, '    status = UsbCdcPipeFlush(pipe);\n    if (status == OS_ENOENT) {',
     '    status = UsbCdcPipeFlush(pipe);\n    if (false) {', 'a pull that the flush of a recovery finds is an error'),
    ('usb_cdc', DEVICE, 'pipe->Endpoint.Address);\n    if (status == OS_ENOENT) {',
     'pipe->Endpoint.Address);\n    if (false) {', 'a pull that an endpoint reset finds is an error'),
    ('usb_cdc', DEVICE, '    if (status == OS_ENOENT) {\n        // The controller driver refuses',
     '    if (false) {\n        // The controller driver refuses', 'a refused pipe does not tell of the pull'),

    # The removal of one adapter.
    ('usb_cdc', DEVICE, '    if (reason != DeviceRemoveLeaving) {', '    if (false) {',
     'a pulled adapter is stopped like one that is there'),
    ('usb_cdc', DEVICE, '    if (reason != DeviceRemoveLeaving) {', '    if (true) {',
     'an adapter that is there is given up like a pulled one'),
    ('usb_cdc', DEVICE, '        } else if (adapter->GoneFault != USBCDC_GONE_FAULT_SENT) {', '        } else if (false) {',
     'the session is not told of a removal without proof'),
    ('usb_cdc', DEVICE, '        } else if (adapter->GoneFault != USBCDC_GONE_FAULT_SENT) {', '        } else {',
     'the session is told twice of a removal without proof'),
    ('usb_cdc', DEVICE, '        if (reason == DeviceRemoveGone) {\n            adapter->GoneFault', 
     '        if (false) {\n            adapter->GoneFault', 'the session gets a fault for a proven removal'),
    ('usb_cdc', DEVICE, '            adapter->GoneFault = USBCDC_GONE_FAULT_NOT_DUE;\n', '',
     'a due fault outlives a proven removal'),
    ('usb_cdc', DEVICE, '    if (reason == DeviceRemoveGone && pipe->State == USBCDC_PIPE_OPEN) {',
     '    if (pipe->State == USBCDC_PIPE_OPEN) {', 'a pipe is flushed although the bus could not be stopped'),
    ('usb_cdc', DEVICE, '    if (reason == DeviceRemoveGone && pipe->State == USBCDC_PIPE_OPEN) {',
     '    if (false) {', 'the record of a pipe stays in the controller driver'),
    ('usb_cdc', DEVICE, '    }\n    UsbCdcPipeForget(pipe);', '    }',
     'a pipe that cannot be flushed stays open on our side'),
    ('usb_cdc', DEVICE, '        UsbCdcNotifyStop(&adapter->Notify, __Context(adapter), reason);\n    }',
     '    }', 'the link reports of a removed adapter end only when its pools could be released'),
    ('usb_cdc', NOTIFY, '        case DeviceRemoveGone:\n            return true;',
     '        case DeviceRemoveGone:\n            break;', 'the transfer of a pulled device is taken back'),
    ('usb_cdc', NOTIFY, 'the USB controller may still write it");\n            return false;',
     'the USB controller may still write it");\n            return true;',
     'a buffer that the controller may still write is freed'),
    ('usb_cdc', MAIN, '    if (adapter == NULL) {\n        EthernetUnlock();\n        return OS_ENOENT;',
     '    if (adapter == NULL) {\n        EthernetUnlock();\n        return OS_EOK;', 'an unknown device is let go'),
    ('usb_cdc', MAIN, '        EthernetUnlock();\n        return status;\n    }\n\n    // From here on',
     '    }\n\n    // From here on', 'an adapter that could not be let go is freed'),
    ('usb_cdc', MAIN, 'so the pool of the buffers must stay.\n        return;', 'so the pool of the buffers must stay.',
     'the pool of the buffers goes while an adapter is left'),
    ('removal', MAIN, '    status = UsbCdcAdapterStart(adapter);',
     '    EthernetUnlock();\n    status = UsbCdcAdapterStart(adapter);\n    EthernetLock();',
     'the setup gives the lock back before its last wait'),
    ('removal', MAIN, '            UsbCdcAdapterProcess(element->value);',
     '            EthernetUnlock();\n            UsbCdcAdapterProcess(element->value);\n            EthernetLock();',
     'the worker gives the lock back while it uses an adapter'),
    ('usb_cdc', DEVICE, '            EthernetReportReceiveDrop(&adapter->Ethernet, EthernetReceiveError);\n', '',
     'a receive error is not counted'),
    ('usb_cdc', DEVICE, 'EthernetComplete(&adapter->Ethernet, packet, OS_EOK, adapter->Framing->CompleteTx(packet));',
     'EthernetComplete(&adapter->Ethernet, packet, OS_EOK, result.length);',
     'the client is told the padded length of its frame'),
    ('usb_cdc', DEVICE, '    if (!isReceive) {\n        while ((packet = UsbCdcPipeNextWaiting(pipe)) != NULL) {',
     '    if (false) {\n        while ((packet = UsbCdcPipeNextWaiting(pipe)) != NULL) {',
     'frames behind a failed transfer never go back to the client'),
    ('usb_cdc', DEVICE, 'USBPACKET_DIRECTION_ENDPOINT, pipe->Endpoint.Address,\n        USB_FEATURE_HALT);',
     'USBPACKET_DIRECTION_ENDPOINT, pipe->Endpoint.Address & 0x0F,\n        USB_FEATURE_HALT);',
     'the halt of bulk IN is cleared on the OUT endpoint of the same number'),
    ('usb_cdc', DEVICE, '    status = UsbEndpointReset(__Context(adapter), pipe->Endpoint.Address);',
     '    status = UsbEndpointReset(__Context(adapter), pipe->Endpoint.Address & 0x0F);',
     'the reset of bulk IN names no direction'),
    ('usb_cdc', DEVICE, '    if (pipe->FailureStreak >= USBCDC_FAILURE_LIMIT) {', '    if (false) {',
     'failing transfers never stop the session'),
    ('usb_cdc', DEVICE, '            case __RESULT_DONE:\n                pipe->FailureStreak = 0;',
     '            case __RESULT_DONE:', 'a good transfer does not start the failure count again'),
    ('usb_cdc', DEVICE, '            case __RESULT_ENDPOINT_ERROR:\n                pipe->Health = USBCDC_PIPE_FAILED;',
     '            case __RESULT_ENDPOINT_ERROR:', 'an endpoint is not reset after a failed transfer'),
    ('usb_cdc', DEVICE, '        adapter->DataInterface = USBCDC_DATA_SELECTED;\n    }\n\n    // A pipe that is open',
     '    }\n\n    // A pipe that is open', 'the data setting is selected again before every run'),
    ('usb_cdc', DEVICE, '        inFlightMax = USBCDC_IN_FLIGHT_FULL_SPEED_MAX;\n', '',
     'a full-speed adapter gets 32 receive transfers'),
    ('usb_cdc', DEVICE, 'uint16_t             filter = USBCDC_PACKET_TYPE_DIRECTED | USBCDC_PACKET_TYPE_BROADCAST;',
     'uint16_t             filter = USBCDC_PACKET_TYPE_DIRECTED;', 'broadcast frames are not asked for'),
    ('usb_cdc', DEVICE, '    if (adapter->State != USBCDC_GONE) {\n        adapter->State = USBCDC_CREATED;',
     '    if (true) {\n        adapter->State = USBCDC_CREATED;', 'a stop puts a pulled adapter back in use'),
    ('usb_cdc', DEVICE, '    if (adapter->State == USBCDC_GONE) {\n        return OS_ENOENT;\n    }\n    if (EthernetPacketIsReceive(slot)) {',
     '    if (EthernetPacketIsReceive(slot)) {', 'a pulled adapter takes slots'),
    ('usb_cdc', DEVICE, 'if (adapter->State != USBCDC_RUNNING || !UsbCdcPipeHasRoom(&adapter->Transmit)) {',
     'if (!UsbCdcPipeHasRoom(&adapter->Transmit)) {', 'frames are taken before the start'),
    ('usb_cdc', DEVICE, '    if (adapter->State == USBCDC_RUNNING) {\n        __FillReceive(adapter);\n    }\n    return OS_EOK;',
     '    __FillReceive(adapter);\n    return OS_EOK;', 'receive slots are batched before the start'),
    ('usb_cdc', DEVICE, '    UsbCdcPipeSend(&adapter->Receive);\n    UsbCdcPipeSend(&adapter->Transmit);\n}',
     '    UsbCdcPipeSend(&adapter->Receive);\n}', 'the frames of a client batch are not sent at its end'),
    ('usb_cdc', DEVICE, '        status = __SelectDataSetting(adapter, 0);', '        status = OS_EOK;',
     'the data interface is not put in its idle setting'),
    ('usb_cdc', DEVICE, '    config.Tailroom = adapter->Framing->Tailroom;\n', '',
     'no room for a whole receive transfer is asked for'),
    ('usb_cdc', DEVICE, '    if (adapter->State == USBCDC_GONE) {\n        link->Carrier = 0;\n        link->Speed   = 0;\n    }', '',
     'a pulled adapter keeps its link'),
    ('usb_cdc', DEVICE, '    adapter->LinkReport          = USBCDC_LINK_REPORT_DONE;\n', '',
     'the link is reported with every pass'),
    ('usb_cdc', DEVICE, 'adapter->Receive.State == USBCDC_PIPE_OPEN && adapter->Receive.Pipe.ID == pipeId) {',
     'adapter->Receive.State == USBCDC_PIPE_OPEN) {', 'the results of another pipe are taken for bulk IN'),
    ('usb_cdc', DEVICE, '    if (adapter->Notify.TransferId != transferId) {\n        return false;\n    }', '',
     'the events of another transfer are read as link reports'),
    # The line that sets Notify.TransferId to UUID_INVALID at creation has no
    # mutation: UUID_INVALID is 0, which the zeroed adapter has already.

    # The module: the lock rule, the list of adapters and the unload.
    ('usb_cdc', MAIN, '    (void)client;\n    (void)context;\n\n    UsbCdcEventsLock();\n    foreach (element, &g_adapters) {\n'
                      '        if (UsbCdcAdapterStoreResults(',
     '    (void)client;\n    (void)context;\n\n    EthernetLock();\n    EthernetUnlock();\n    UsbCdcEventsLock();\n'
     '    foreach (element, &g_adapters) {\n        if (UsbCdcAdapterStoreResults(',
     'the handler of pipe results takes the adapter lock'),
    ('usb_cdc', MAIN, '    (void)client;\n    (void)context;\n\n    UsbCdcEventsLock();\n    foreach (element, &g_adapters) {\n'
                      '        if (UsbCdcAdapterStoreTransfer(',
     '    (void)client;\n    (void)context;\n\n    EthernetLock();\n    EthernetUnlock();\n    UsbCdcEventsLock();\n'
     '    foreach (element, &g_adapters) {\n        if (UsbCdcAdapterStoreTransfer(',
     'the handler of link reports takes the adapter lock'),
    ('usb_cdc', MAIN, 'if (UsbCdcAdapterStoreResults(element->value, pipeId, round, results, results_count)) {\n'
                      '            UsbCdcEventsWakeWorker();',
     'if (UsbCdcAdapterStoreResults(element->value, pipeId, round, results, results_count)) {',
     'results do not wake the worker'),
    ('usb_cdc', MAIN, '    if (description->content_type != SYS_DEVICE_CONTENT_USB) {\n        return;\n    }', '',
     'a device that is no USB device is read as one'),
    ('usb_cdc', MAIN, '#define USBCDC_UNLOAD_ATTEMPTS    3U', '#define USBCDC_UNLOAD_ATTEMPTS    1U',
     'the unload gives up after one try'),
    ('usb_cdc', MAIN, '        if (status == OS_EOK) {\n            __ReleaseAdapter(element->value);\n        }\n        element = next;',
     '        (void)status;\n        __ReleaseAdapter(element->value);\n        element = next;',
     'an adapter that could not be stopped is freed'),
    ('usb_cdc', MAIN, '    if (g_work == __WORKER_IDLE) {', '    if (g_work == __WORKER_IDLE || true) {',
     'the worker waits although work is pending'),

    # The shared Ethernet code.
    ('session', f'{COMMON}/session.c', '    EthernetQueueBatchEnd(device);\n', '',
     'the MAC is not told that a batch has ended'),
    ('session', f'{COMMON}/session.c',
     '    EthernetQueueBatchEnd(device);\n    session->Progress.consumed_batch_id = batchId;',
     '    EthernetQueueBatchEnd(device);\n    EthernetQueueBatchEnd(device);\n    session->Progress.consumed_batch_id = batchId;',
     'a batch ends twice'),
    ('session', f'{COMMON}/netadapter.c', '    if (device->Operations->BatchEnd != NULL) {', '    if (true) {',
     'a MAC without the BatchEnd callback is called through a null pointer'),
    ('session', f'{COMMON}/pools.c', '    if (!pool->Mapped) {\n        return OS_ENOENT;', '    if (false) {\n        return OS_ENOENT;',
     'a pool that is not mapped is handed out'),
    ('session', f'{COMMON}/pools.c', '.Pools[receive ? ETHERNET_RX : ETHERNET_TX];', '.Pools[receive ? ETHERNET_TX : ETHERNET_RX];',
     'the pool of the other direction is handed out'),
    ('session', f'{COMMON}/pools.c', '        .Offset = pool->BufferOffset,', '        .Offset = 0,',
     'the offset of the pool in its memory is lost'),
    ('session', f'{COMMON}/pools.c', '        .Handle = pool->Memory.ID,', '        .Handle = UUID_INVALID,',
     'the memory handle of the pool is lost'),
    ('session', f'{COMMON}/pools.c', '    *offsetOut = slot->Packet.data_offset;', '    *offsetOut = 0;',
     'the offset of the frame in its slot is lost'),
    ('session', f'{COMMON}/pools.c', '    *slotIndexOut = slot->Packet.id.slot_id;', '    *slotIndexOut = 0;',
     'the slot index of a packet is lost'),
    ('session', f'{COMMON}/pools.c', '    *memoryOut = (struct EthernetPoolMemory) { 0 };\n    if (!pool->Mapped) {',
     '    if (!pool->Mapped) {', 'a failed pool query leaves its output as it was'),
    ('session', f'{COMMON}/requests.c', '        &device->Common->Link,\n        session->Fault,\n',
     '        &(struct ctt_netadapter_link){ .sequence = 1 },\n        session->Fault,\n',
     'the end of a drain does not carry the link'),
    ('session', f'{COMMON}/requests.c', '        &device->Common->Link,\n        session->Fault,\n',
     '        ({ static struct ctt_netadapter_link first; if (first.sequence == 0) { first = device->Common->Link; }\n'
     '           &first; }),\n        session->Fault,\n',
     'the end of a drain carries an old copy of the link'),
    ('session', f'{COMMON}/requests.c', '        &device->Common->Link,\n        session->Fault,\n',
     '        &device->Common->Link,\n        OS_EOK,\n',
     'the end of a drain does not carry the fault'),
    ('session', f'{COMMON}/session.c', '    EthernetPoll(device);\n\n    result->Status = EthernetAcknowledge(device, ack);',
     '    result->Status = EthernetAcknowledge(device, ack);', 'a drain does not poll the MAC'),
    ('session', f'{COMMON}/session.c',
     '    if (device->Common->Session.State == ETHERNET_CLOSED || device->Common->Session.Fault != OS_EOK) {',
     '    if (device->Common->Session.State == ETHERNET_CLOSED) {', 'a later fault replaces the first one'),
    # What an open sets up, and what is left after one that failed.
    ('session', f'{COMMON}/session.c', '    if (request->Mtu != ETHERNET_MTU ||\n', '    if (\n',
     'an open with another MTU succeeds'),
    ('session', f'{COMMON}/session.c',
     '    if (request->Mtu != ETHERNET_MTU ||\n        request->Filter != (CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST)) {',
     '    if (request->Mtu != ETHERNET_MTU) {', 'an open with another filter succeeds'),
    ('session', f'{COMMON}/session.c', '        releaseStatus = __ReleaseSession(device);\n', '        releaseStatus = OS_EOK;\n',
     'an open that failed keeps what it had set up'),
    ('session', f'{COMMON}/session.c',
     '        status = EthernetQueuesReset(device);\n        if (status != OS_EOK) {\n            return status;\n        }\n',
     '        (void)EthernetQueuesReset(device);\n', 'the pools go while the MAC has not stopped'),
    ('session', f'{COMMON}/session.c', '    if (session->State == ETHERNET_OPENING) {\n        status = __ReleaseSession(device);',
     '    if (false) {\n        status = __ReleaseSession(device);', 'an open runs over the pools of one that failed'),
    ('session', f'{COMMON}/session.c', '            session->Fault = status;\n            WARNING(', '            WARNING(',
     'the MAC is polled after an open that failed'),
    ('session', f'{COMMON}/session.c', '    return status == OS_EOK ? session->Fault : status;\n', '    return status;\n',
     'a session opens with a fault'),
    ('session', f'{COMMON}/session.c', '    if (device->Common->Session.State != ETHERNET_OPENING) {\n        EthernetSendFault',
     '    if (true) {\n        EthernetSendFault', 'a client without a session gets a fault event'),
    ('session', f'{COMMON}/netadapter.c',
     '        if (device->Common->Session.State != ETHERNET_CLOSED &&\n            device->Common->Session.State != ETHERNET_OPENING) {',
     '        if (device->Common->Session.State != ETHERNET_CLOSED) {', 'a client without a session gets a link event'),
    ('session', f'{COMMON}/session.c', '        if (!EthernetPoolMatches(device, i, request->Pools[i])) {', '        if (false) {',
     'a repeated open changes the pools'),
    ('session', f'{COMMON}/pools.c', '    if (other->Mapped && other->Description', '    if (false && other->Description',
     'both directions share one buffer'),
    ('session', f'{COMMON}/session.c', '        session->Outstanding[ETHERNET_RX] < device->Common->Info.min_rx_slots) {', '        false) {',
     'a session starts without its receive slots'),
    ('session', f'{COMMON}/session.c', '    if (session->State == ETHERNET_RUNNING) {\n        return OS_EOK;\n    }\n', '',
     'a repeated start fails'),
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
    """A copy of the driver, the shared Ethernet code and the test sources at
    the same relative places. Everything else is linked from the working tree."""
    tree = Path(directory) / 'tree'
    if tree.exists():
        shutil.rmtree(tree)
    for part in (DRIVER, COMMON):
        shutil.copytree(ROOT / part, tree / part)
    (tree / 'librt/libddk').mkdir(parents=True, exist_ok=True)
    for part in (ROOT / 'librt').iterdir():
        if part.name != 'libddk':
            (tree / 'librt' / part.name).symlink_to(part)
    for part in (ROOT / 'librt/libddk').iterdir():
        if part.name != 'eth':
            (tree / 'librt/libddk' / part.name).symlink_to(part)
    testing = tree / 'testing'
    (testing / 'ethernet').mkdir(parents=True)
    for name in ('usb_cdc_test.c', 'usb_cdc_removal_test.c', 'usb_cdc_cases.inc', 'ethernet/session_test.c', 'ethernet/logging.c'):
        shutil.copy(ROOT / 'testing' / name, testing / name)
    for name in ('include', 'netadapter', 'ethernet/include'):
        (testing / name).symlink_to(ROOT / 'testing' / name)
    return tree


def build(tree, protocols, name, output):
    """Build one program from the sources under tree. Returns the compiler result."""
    program = PROGRAMS[name]
    command = [os.environ.get('CC', 'clang')] + FLAGS
    for include in INCLUDES:
        command += ['-I', str(tree / include)]
    command += ['-isystem', str(protocols), '-idirafter', str(tree / 'librt/libc/include')]
    command += [str(tree / source) for source in program['sources']]
    command += ['-Wl,--gc-sections'] + program['link'] + ['-o', str(output)]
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

    with tempfile.TemporaryDirectory(prefix='vali-usb-cdc-') as directory:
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
            result = run(binary)
            if result.returncode == 0:
                survivors.append(reason)
                print(f'NOT caught: {reason}', flush=True)
            else:
                # The first line names the check that failed.
                failed = result.stderr.strip().splitlines()
                print(f'Rejected: {reason} ({failed[0].split("/")[-1] if failed else "no check failed"})', flush=True)
        if survivors:
            raise SystemExit(f'{len(survivors)} of {len(MUTATIONS)} mutations were not caught')
        print(f'usb_cdc_test: all {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
