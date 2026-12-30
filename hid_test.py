"""Test the USB HID driver's setup, report handling and log lines on a POSIX host.

Builds testing/hid_setup_test.c, which includes the driver's hid.c and
functions.c (modules/input/hid-usb) and the HID common library's hid.c,
report_parser.c and report_handler.c (modules/input/hid-common), with ASan
and UBSan. The library alone is tested by hid_core_test.py.
testing/hid_removal_test.c adds the driver's main.c: the life of a device from its
registration to its removal, and the unload.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DIRECTORIES = ('modules/input/hid-usb', 'librt/libddk/hid')
TESTS = ('hid_setup_test.c', 'hid_removal_test.c')
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

# The device build keeps the per-event trace lines off. They are only
# compiled in when __TRACE is defined at the top of report_handler.c.
handler = (ROOT / 'librt/libddk/hid/report_handler.c').read_text()
if '\n//#define __TRACE\n' not in handler:
    raise RuntimeError('report_handler.c must keep __TRACE off in normal builds')

with tempfile.TemporaryDirectory(prefix='vali-hid-') as directory:
    for contract, side in (('contracts/input.gr', '--server'), ('contracts/usbhost.gr', '--client'),
                           ('contracts/driver.gr', '--server'), ('contracts/filesystem.gr', '--client'),
                           ('file.gr', '--client'), ('process.gr', '--client'), ('device.gr', '--client')):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / contract),
                        '--out', directory, '--lang-c', side],
                       check=True, stdout=subprocess.DEVNULL)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING', '-DNDEBUG',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-fms-extensions',
             '-Wno-macro-redefined', '-fsanitize=address,undefined',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fno-sanitize-recover=all', '-g', '-I' + directory]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libddk/hid/include', 'librt/libgracht/include', 'librt/libusb/include')]
    binary = str(Path(directory) / 'hid_setup_test')

    def build_and_run(sources, test):
        """Builds a test against a copy of the driver and library
        directories, with the given sources (path below modules/input to
        text) in place of the real ones, and runs it. The tests include the
        sources by the paths ../modules/input/..., so the copy keeps that
        layout. Returns the result, or None on a timeout."""
        for name in DIRECTORIES:
            copy = Path(directory) / name
            if copy.exists():
                shutil.rmtree(copy)
            shutil.copytree(ROOT / name, copy)
            for path in copy.glob('*.c'):
                key = path.parent.name + '/' + path.name
                if key in sources:
                    path.write_text(sources[key])
        mirror = Path(directory) / 'testing'
        mirror.mkdir(exist_ok=True)
        for name in TESTS:
            (mirror / name).write_text((ROOT / 'testing' / name).read_text())
        subprocess.run(flags + ['-I' + str(Path(directory) / DIRECTORIES[0]),
                                str(mirror / test), str(ROOT / 'librt/libds/list.c'), '-o', binary], check=True)
        try:
            return subprocess.run([binary], capture_output=True, text=True, timeout=30)
        except subprocess.TimeoutExpired:
            return None

    for test in TESTS:
        result = build_and_run({}, test)
        if result is None:
            raise RuntimeError(test + ' did not end')
        print(result.stdout, end='')
        if result.returncode != 0:
            print(result.stderr)
            raise RuntimeError(test + ' failed')

    if args.mutation_check:
        sources = {path.parent.name + '/' + path.name: path.read_text()
                   for name in DIRECTORIES for path in (ROOT / name).glob('*.c')}

        def change(name, before, after):
            assert sources[name].count(before) == 1, before
            return {name: sources[name].replace(before, after)}

        mutations = {
            # The first-report line comes with every report.
            'first-report line repeats': change(
                'hid/report_handler.c', '        state->InputState = HID_INPUT_STARTED;\n', ''),
            # The start line is missing.
            'no start line': change('hid-usb/hid.c', '    __LogDeviceStart(hidDevice);\n', ''),
            # The line of a keyboard names no key.
            'first key not recorded': change(
                'hid/report_handler.c', '        state->FirstKeyUsage = keyUsage;', '        (void)0;'),
            # A second top-level collection replaces the first, as before N1.
            'only one top-level collection': change(
                'hid/report_parser.c',
                '        if (context->CurrentCollection->Parent == context->RootCollection) {',
                '        if (context->CurrentCollection->Parent == context->RootCollection) {\n'
                '            context->RootCollection->Childs = NULL;'),
            # The consumer control is described as other.
            'consumer control not named': change(
                'hid/hid.c', '        return __COLLECTION_CONSUMER_CONTROL;',
                '        return __COLLECTION_OTHER;'),
            # The input reports are not counted.
            'reports not counted': change(
                'hid/report_parser.c', '            state->InputReportCount++;', ''),
            # The events of the library go nowhere.
            'button events not sent': change(
                'hid-usb/functions.c', '    ctt_input_event_button_event_all(\n', '    if (0) ctt_input_event_button_event_all(\n'),
            # The events lose the wheel on the way to the contract.
            'wheel not sent': change('hid-usb/functions.c', '        y,\n        z\n', '        y,\n        0\n'),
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
            # The end of the transfer of a pulled device is a failure.
            'cancelled transfer counted': change(
                'hid-usb/hid.c', '    if (transferStatus == USBTRANSFERCODE_CANCELLED) {', '    if (0) {'),
            # The steps of a stall recovery.
            'halt not cleared on the device': change(
                'hid-usb/hid.c', '    status = UsbClearFeature(\n', '    status = USBTRANSFERCODE_SUCCESS; if (0) UsbClearFeature(\n'),
            'endpoint not reset': change(
                'hid-usb/hid.c', '    oserr = UsbEndpointReset(&hidDevice->Base->DeviceContext, endpoint);', '    oserr = OS_EOK;'),
            'transfer not started again': change(
                'hid-usb/hid.c', '    oserr = UsbTransferResetPeriodic(\n', '    oserr = OS_EOK; if (0) UsbTransferResetPeriodic(\n'),
            'recovery goes on after a failed step': change(
                'hid-usb/hid.c', '        ERROR("HID %u: resetting the interrupt endpoint failed: %u", hidDevice->Base->Base.Id, oserr);\n'
                '        return;\n',
                '        ERROR("HID %u: resetting the interrupt endpoint failed: %u", hidDevice->Base->Base.Id, oserr);\n'),
            'restart by the controller driver is an error': change(
                'hid-usb/hid.c', '    if (oserr != OS_EOK && oserr != OS_EBUSY) {', '    if (oserr != OS_EOK) {'),
            'endpoint that runs is an error': change(
                'hid-usb/hid.c', '    if (oserr == OS_EINPROGRESS) {', '    if (0) {'),
            'transfer that runs is started again': change(
                'hid-usb/hid.c', '    if (oserr == OS_EINPROGRESS) {', '    if (oserr == OS_EINPROGRESS) oserr = OS_EOK; if (0) {'),
            'failed restart not logged': change(
                'hid-usb/hid.c', '    if (oserr != OS_EOK && oserr != OS_EBUSY) {', '    if (0) {'),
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
                'hid/report_handler.c',
                '                        TRACE("HID %u: key 0x%x %s, usage 0x%x, modifiers 0x%x",',
                '                        if (0) TRACE("HID %u: key 0x%x %s, usage 0x%x, modifiers 0x%x",'),
        }
        removal_mutations = {
            'device listed after its setup': change(
                'hid-usb/main.c', '    list_append(&g_devices, &hidDevice->Header);\n    usched_mtx_unlock(&g_lock);\n\n'
                '    oserr = HIDDeviceSetup(hidDevice);\n',
                '    usched_mtx_unlock(&g_lock);\n    oserr = HIDDeviceSetup(hidDevice);\n'
                '    list_append(&g_devices, &hidDevice->Header);\n'),
            'second registration accepted': change(
                'hid-usb/main.c', '    if (HIDDeviceGet(hidDevice->Base->Base.Id) != NULL) {', '    if (0) {'),
            'removal during the setup not seen by the setup': change(
                'hid-usb/main.c', '    if (oserr == OS_EOK && hidDevice->RunState == HID_DEVICE_STARTING) {',
                '    if (oserr == OS_EOK) {'),
            'removal frees a device that is set up': change(
                'hid-usb/main.c', '!= NULL && hidDevice->RunState != HID_DEVICE_READY) {',
                '!= NULL && hidDevice->RunState == HID_DEVICE_LEAVING) {'),
            'device that leaves torn down twice': change(
                'hid-usb/main.c', '!= NULL && hidDevice->RunState != HID_DEVICE_READY) {',
                '!= NULL && hidDevice->RunState == HID_DEVICE_STARTING) {'),
            'removal during the setup not marked': change(
                'hid-usb/main.c', '            hidDevice->RunState = HID_DEVICE_LEAVING;\n            hidDevice->RemoveReason',
                '            hidDevice->RemoveReason'),
            'reason of a removal during the setup lost': change(
                'hid-usb/main.c', '            hidDevice->RemoveReason = reason;\n', ''),
            'reason not used by the setup': change(
                'hid-usb/main.c', '        reason = hidDevice->RemoveReason;\n', ''),
            'waiting removal not woken': change(
                'hid-usb/main.c', '    list_remove(&g_devices, &hidDevice->Header);\n    usched_cnd_notify_all(&g_changed);\n',
                '    list_remove(&g_devices, &hidDevice->Header);\n'),
            'removal during the setup answers that there is no device': change(
                'hid-usb/main.c', '        oserr = OS_EOK;\n', ''),
            'ready device not marked as leaving': change(
                'hid-usb/main.c', '    hidDevice->RunState = HID_DEVICE_LEAVING;\n    usched_mtx_unlock(&g_lock);\n\n'
                '    __TearDownDevice(hidDevice, reason);',
                '    usched_mtx_unlock(&g_lock);\n\n    __TearDownDevice(hidDevice, reason);'),
            'device off the list before it is stopped': change(
                'hid-usb/main.c', '    HIDDeviceStop(hidDevice, reason);\n\n    usched_mtx_lock(&g_lock);\n'
                '    list_remove(&g_devices, &hidDevice->Header);\n',
                '    usched_mtx_lock(&g_lock);\n    list_remove(&g_devices, &hidDevice->Header);\n'
                '    usched_mtx_unlock(&g_lock);\n    HIDDeviceStop(hidDevice, reason);\n    usched_mtx_lock(&g_lock);\n'),
            'unload does not take the devices away': change(
                'hid-usb/main.c', '        (void)__RemoveDevice(deviceId, DeviceRemoveLeaving);\n', '        break;\n'),
            'teardown does not wait for the recovery': change(
                'hid-usb/main.c', '    while (hidDevice->Recovery != HID_RECOVERY_IDLE) {', '    while (0) {'),
            'teardown waits only for a running recovery': change(
                'hid-usb/main.c', '    while (hidDevice->Recovery != HID_RECOVERY_IDLE) {',
                '    while (hidDevice->Recovery == HID_RECOVERY_RUNNING) {'),
            'teardown waits only for a queued recovery': change(
                'hid-usb/main.c', '    while (hidDevice->Recovery != HID_RECOVERY_IDLE) {',
                '    while (hidDevice->Recovery == HID_RECOVERY_QUEUED) {'),
            'callback recovers itself': change(
                'hid-usb/main.c', '            __QueueRecovery(hidDevice);\n', '            HIDDeviceRecoverStall(hidDevice);\n'),
            'stall not recovered': change(
                'hid-usb/main.c', '            __QueueRecovery(hidDevice);\n', ''),
            'second stall queues a second job': change(
                'hid-usb/main.c', '    if (hidDevice->Recovery != HID_RECOVERY_IDLE) {\n        if (', '    if (0) {\n        if ('),
            'stall during a running recovery queues a second job': change(
                'hid-usb/main.c', '    if (hidDevice->Recovery != HID_RECOVERY_IDLE) {\n        if (',
                '    if (hidDevice->Recovery == HID_RECOVERY_QUEUED) {\n        if ('),
            'stall during a running recovery not marked': change(
                'hid-usb/main.c', '            hidDevice->Recovery = HID_RECOVERY_STALLED_AGAIN;\n', ''),
            'stall while queued marked': change(
                'hid-usb/main.c', '        if (hidDevice->Recovery == HID_RECOVERY_RUNNING) {\n', '        if (1) {\n'),
            'mark ignored by the job': change(
                'hid-usb/main.c', ' && hidDevice->Recovery != HID_RECOVERY_RUNNING) {', ' && hidDevice->Recovery == HID_RECOVERY_QUEUED) {'),
            'job goes on for a device that leaves': change(
                'hid-usb/main.c', '    while (hidDevice->RunState == HID_DEVICE_READY && hidDevice->Recovery != HID_RECOVERY_RUNNING) {',
                '    while (hidDevice->Recovery == HID_RECOVERY_STALLED_AGAIN ||\n'
                '           (hidDevice->RunState == HID_DEVICE_READY && hidDevice->Recovery == HID_RECOVERY_QUEUED)) {'),
            'mark kept for the next run': change(
                'hid-usb/main.c', '        hidDevice->Recovery = HID_RECOVERY_RUNNING;\n        usched_mtx_unlock(&g_lock);\n',
                '        if (hidDevice->Recovery == HID_RECOVERY_QUEUED) hidDevice->Recovery = HID_RECOVERY_RUNNING;\n'
                '        usched_mtx_unlock(&g_lock);\n'),
            'stall of a device that is not ready recovered': change(
                'hid-usb/main.c', '    if (hidDevice->RunState != HID_DEVICE_READY) {\n        usched_mtx_unlock(&g_lock);\n        return;\n    }\n'
                '    if (hidDevice->Recovery', '    if (hidDevice->Recovery'),
            'recovery not marked as queued': change(
                'hid-usb/main.c', '    hidDevice->Recovery = HID_RECOVERY_QUEUED;\n', ''),
            'mark kept when the job could not be queued': change(
                'hid-usb/main.c', '              hidDevice->Base->Base.Id);\n        hidDevice->Recovery = HID_RECOVERY_IDLE;\n',
                '              hidDevice->Base->Base.Id);\n'),
            'job that could not be queued not logged': change(
                'hid-usb/main.c', '        ERROR("HID %u: the job that clears', '        TRACE("HID %u: the job that clears'),
            'recovery of a device that left': change(
                'hid-usb/main.c', '    while (hidDevice->RunState == HID_DEVICE_READY && hidDevice->Recovery != HID_RECOVERY_RUNNING) {',
                '    while (hidDevice->Recovery != HID_RECOVERY_RUNNING) {'),
            'recovery never ends': change(
                'hid-usb/main.c', '    hidDevice->Recovery = HID_RECOVERY_IDLE;\n    usched_cnd_notify_all(&g_changed);\n',
                '    usched_cnd_notify_all(&g_changed);\n'),
            'teardown not woken by the end of the recovery': change(
                'hid-usb/main.c', '    hidDevice->Recovery = HID_RECOVERY_IDLE;\n    usched_cnd_notify_all(&g_changed);\n',
                '    hidDevice->Recovery = HID_RECOVERY_IDLE;\n'),
            'device not looked at after the halt is cleared': change(
                'hid-usb/hid.c', '    if (hidDevice->RunState != HID_DEVICE_READY) {\n        return;\n    }\n'
                '    if (status != USBTRANSFERCODE_SUCCESS) {', '    if (status != USBTRANSFERCODE_SUCCESS) {'),
            'device not looked at after the endpoint reset': change(
                'hid-usb/hid.c', '    if (hidDevice->RunState != HID_DEVICE_READY) {\n        return;\n    }\n'
                '    if (oserr == OS_EINPROGRESS) {', '    if (oserr == OS_EINPROGRESS) {'),
            'device not looked at after the restart': change(
                'hid-usb/hid.c', '    if (hidDevice->RunState != HID_DEVICE_READY) {\n        return;\n    }\n\n'
                '    // The xHCI driver', '    // The xHCI driver'),
            'removal not logged': change(
                'hid-usb/main.c', '        DEBUG("HID %u: the device is gone', '        TRACE("the device is gone'),
            'reports of a leaving device read': change(
                'hid-usb/hid.c', '    if (hidDevice->RunState != HID_DEVICE_READY) {\n        TRACE(',
                '    if (0) {\n        TRACE('),
            'transfer started for a device that is gone': change(
                'hid-usb/hid.c', '    if (hidDevice->RunState != HID_DEVICE_STARTING) {', '    if (0) {'),
            'dequeue sent for a device that is gone': change(
                'hid-usb/hid.c', '        case DeviceRemoveGone:\n            return true;\n',
                '        case DeviceRemoveGone:\n            break;\n'),
            'buffer freed that the bus may write': change(
                'hid-usb/hid.c', '            return false;\n', '            return true;\n'),
            'no dequeue for a device that is present': change(
                'hid-usb/hid.c', '        case DeviceRemoveLeaving:\n            break;\n',
                '        case DeviceRemoveLeaving:\n            return true;\n'),
            'dequeue of a transfer that was not started': change(
                'hid-usb/hid.c', '    if (hidDevice->TransferId == UUID_INVALID) {', '    if (0) {'),
            'buffer lost with each pull': change(
                'hid-usb/hid.c', '        BufferPoolFree(UsbRetrievePool(), hidDevice->Buffer);\n', ''),
            'subscription dropped that was never made': change(
                'hid-usb/hid.c', '    if (hidDevice->Buffer == NULL) {\n        return;\n    }\n',
                '    if (hidDevice->Buffer == NULL) {\n'
                '        __UnsubscribeToController(hidDevice->Base->DeviceContext.ControllerDriverId);\n'
                '        return;\n    }\n'),
            'description leaked': change(
                'hid-usb/hid.c', '    __FreeDescription(hidDevice->Base);\n', ''),
            'failed dequeue not logged': change(
                'hid-usb/hid.c', '        WARNING("HID %u: ending the report transfer failed (%u)',
                '        TRACE("HID %u: ending the report transfer failed (%u)'),
            # The old behaviour: a failed dequeue counted as an ended transfer.
            'buffer freed after a failed dequeue': change(
                'hid-usb/hid.c', '                hidDevice->Base->Base.Id, oserr);\n        return false;\n',
                '                hidDevice->Base->Base.Id, oserr);\n'),
            'buffer freed when the controller does not find the transfer': change(
                'hid-usb/hid.c', '                hidDevice->Base->Base.Id, oserr);\n        return false;\n',
                '                hidDevice->Base->Base.Id, oserr);\n        return oserr == OS_ENOENT;\n'),
        }
        for test, group in ((TESTS[0], mutations), (TESTS[1], removal_mutations)):
            for name, changed in group.items():
                result = build_and_run(changed, test)
                if result is not None and result.returncode == 0:
                    raise RuntimeError('Undetected mutation: ' + name)
                print('Rejected mutation: ' + name, flush=True)
