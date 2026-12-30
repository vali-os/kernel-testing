"""Run split-queue and block DMA failure/teardown regressions on a POSIX host."""
import os
import argparse
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='virtio-dma-') as directory:
    includes = ['testing/netadapter/include', 'testing/include', 'testing', 'librt/libddk/virtio/include',
                'librt/libos/include', 'librt/libgracht/include', 'librt/libddk/system/include', 'librt/libds/include', 'librt/libusb/include',
                ]
    for service in ("device", "storage", "process", "file", "contracts/filesystem", "contracts/usbhost", "contracts/driver", "contracts/storage"):
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols" / (service + ".gr")),
                        "--out", directory, "--lang-c", "--client", "--server"], check=True)
    # The host C library defines TIME_MONOTONIC only for C23. Use Vali's value.
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-D_POSIX_C_SOURCE=200809L', '-DTIME_MONOTONIC=3',
               '-DVALI', '-DTESTING',
               '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-fms-extensions', '-Wall', '-Wextra', '-Werror',
               '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-sign-compare',
               '-ffunction-sections', '-fdata-sections']
    command += ['-I'+directory] + ['-I'+str(ROOT/path) for path in includes]
    # The driver reads the interrupt event counter through <ioctl.h>, which
    # only the Vali C library provides. It goes last, so host headers win.
    command += ['-idirafter', str(ROOT/'librt/libc/include')]
    command += [str(ROOT/'testing/virtio_dma_test.c'), str(ROOT/'testing/net_shm_mock.c'),
                '-Wl,--gc-sections', '-o', directory+'/test']
    subprocess.run(command, check=True)
    subprocess.run([directory+'/test'], check=True)
    if args.mutation_check:
        # The include path has other headers with the name queue.h, so a copy names its own.
        header = '#include "queue.h"'
        queue_source = (ROOT / 'librt/libddk/virtio/queue.c').read_text()
        assert queue_source.count(header) == 1
        queue_source = queue_source.replace(header, f'#include "{ROOT / "librt/libddk/virtio/queue.h"}"')
        barrier = '    dma_mb();\n'
        flag_read = '    ReadVolatileMemory(&queue->Used->Flags, &flags, sizeof(flags));\n'
        event_read = '        ReadVolatileMemory(queue->AvailableEvent, &eventIndex, sizeof(eventIndex));\n'
        # Name, replacements, and the check that must fail. The check belongs to the rule
        # that the mutation breaks.
        queue_mutations = (
            ('a submit does not notify',
             (('    oserr = __NotifyPublished(queue);\n    if (oserr != OS_EOK) {\n        // The chain',
               '    oserr = OS_EOK;\n    if (oserr != OS_EOK) {\n        // The chain'),),
             'g_notifications == notifications + i + 1'),
            ('a publish notifies',
             (('        TRACE("VirtioSplitQueuePublish queue',
               '        (void)__NotifyPublished(queue);\n        TRACE("VirtioSplitQueuePublish queue'),),
             'queue->InFlight == 3 && g_notifications == notifications'),
            ('a notify writes nothing',
             (('    oserr = __NotifyPublished(queue);\n    spinlock_release(&queue->Lock);',
               '    oserr = OS_EOK;\n    spinlock_release(&queue->Lock);'),),
             'VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1'),
            ('chains are reported twice',
             (('    queue->NotifiedIndex = newIndex;\n', ''),),
             'VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1'),
            ('notification before the chains are visible',
             ((barrier, ''),),
             '->RingIndex == g_visibleIndex'),
            ('the flag is read before the barrier',
             ((barrier, flag_read + barrier), ('the used-ring flag disables notifications for all\n'
               '    // newly available buffers.\n' + flag_read, 'the used-ring flag disables notifications for all\n'
               '    // newly available buffers.\n')),
             'VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 3'),
            ('the event index is read before the barrier',
             ((event_read, ''), (barrier, '    if (queue->EventIndex) {\n' + event_read + '    }\n' + barrier)),
             'VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1'),
            ('the event index is compared with the last chain only',
             (('    uint16_t previousIndex = queue->NotifiedIndex;\n    uint16_t newIndex = queue->AvailableIndex;\n'
               '    oserr_t  oserr;\n\n    if (previousIndex == newIndex) {\n        return OS_EOK;\n    }\n',
               '    uint16_t previousIndex = queue->NotifiedIndex;\n    uint16_t newIndex = queue->AvailableIndex;\n'
               '    oserr_t  oserr;\n\n    if (previousIndex == newIndex) {\n        return OS_EOK;\n    }\n'
               '    previousIndex = (uint16_t)(newIndex - 1);\n'),),
             'g_notifications == notifications'),
            ('new chains after a failed notification',
             (('        queue->NotificationFailed = 1;\n', ''),),
             '__Publish(queue) == OS_EDEVFAULT'),
            ('notification after a reset',
             (('    queue->NotifiedIndex = newIndex;\n    if (!__IsUsable(queue)) {',
               '    queue->NotifiedIndex = newIndex;\n    if (0) {'),),
             'VirtioSplitQueueNotify(queue) == OS_EDEVFAULT'),
        )
        mutant = Path(directory) / 'queue-mutant.c'
        for name, replacements, check in queue_mutations:
            body = queue_source
            for before, after in replacements:
                assert body.count(before) == 1, name
                body = body.replace(before, after)
            mutant.write_text(body)
            subprocess.run(command + [f'-DVIRTIO_QUEUE_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([directory+'/test'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            failed = [line for line in result.stdout.splitlines() if line.startswith('DMA model:')]
            if not failed or check not in failed[-1]:
                raise RuntimeError(f'Mutation {name} failed at the wrong check: {result.stdout}')
            print(f'Rejected mutation: {name} ({failed[-1]})', flush=True)

        source = (ROOT / 'modules/virtio/blk/main.c').read_text()
        anchor = 'if (device->CleanupRequests != NULL) {'
        assert anchor in source
        event_guard = ('    if (event == NULL || !(event->events & IOSETSYN)) {\n'
                       '        return OS_ENOENT;\n    }\n\n')
        assert source.count(event_guard) == 1
        event_body = '    // The device may be removed while this event waits for the module lock.'
        assert source.count(event_body) == 1
        assert source.count('} else if (raised > 0) {') == 1
        mutations = {
            'cleanup monitor skipped pending response': source.replace(
                anchor, 'if (device->CleanupRequests == NULL) {'),
            'IPC event waited for device lock': source.replace(event_guard, '').replace(
                event_body, event_guard + event_body),
            'merged interrupt event read an empty counter': source.replace(
                '} else if (raised > 0) {', '} else if (raised >= 0) {'),
        }
        flush_check = ('    if (!(device->Features & VIRTIO_BLK_F_FLUSH)) {\n'
                       '        ctt_storage_flush_response(message, OS_EOK);')
        assert source.count(flush_check) == 1
        mutations['flush sent to a write-through device'] = source.replace(
            flush_check, '    if (false) {\n        ctt_storage_flush_response(message, OS_EOK);')
        mutant = Path(directory) / 'main-mutant.c'
        for name, body in mutations.items():
            mutant.write_text(body)
            subprocess.run(command + ['-I' + str(ROOT / 'modules/virtio/blk'),
                           f'-DVIRTIO_BLK_MAIN_SOURCE="{mutant}"'], check=True)
            if subprocess.run([directory+'/test']).returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)

        device_source = (ROOT / 'modules/virtio/blk/device.c').read_text()
        flush_feature = '    VIRTIO_BLK_F_FLUSH | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET)'
        assert device_source.count(flush_feature) == 1
        mutant = Path(directory) / 'device-mutant.c'
        mutant.write_text(device_source.replace(
            flush_feature, '    VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET)'))
        subprocess.run(command + ['-I' + str(ROOT / 'modules/virtio/blk'),
                       f'-DVIRTIO_BLK_DEVICE_SOURCE="{mutant}"'], check=True)
        if subprocess.run([directory+'/test']).returncode == 0:
            raise RuntimeError('Undetected regression: flush feature not negotiated')
        print('Rejected mutation: flush feature not negotiated', flush=True)

        for name, before, after in (
            ('a failed recovery unregisters the disk as a stopping driver',
             '    VirtioPciSetFailed(&device->Transport);\n'
             '    __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
             '    VirtioPciSetFailed(&device->Transport);\n'
             '    __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);'),
            ('a device that reports FAILED unregisters its disk as a stopping driver',
             '    if (status & VIRTIO_STATUS_FAILED) {\n'
             '        __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
             '    if (status & VIRTIO_STATUS_FAILED) {\n'
             '        __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);'),
            ('the teardown unregisters a working disk as gone',
             '    __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);',
             '    __UnregisterStorage(device, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);'),
            ('the reason is not sent to filed',
             '        device->Descriptor.DeviceID,\n        reason\n    );',
             '        device->Descriptor.DeviceID,\n        ((void)reason, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE)\n    );'),
        ):
            assert device_source.count(before) == 1, name
            mutant.write_text(device_source.replace(before, after))
            subprocess.run(command + ['-I' + str(ROOT / 'modules/virtio/blk'),
                           f'-DVIRTIO_BLK_DEVICE_SOURCE="{mutant}"'], check=True)
            if subprocess.run([directory+'/test'], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)

        request_source = (ROOT / 'modules/virtio/blk/request.c').read_text()
        request_mutations = (
            ('flush answered as a transfer',
             '                ctt_storage_flush_response(&request->DeferredMessage[0], request->Result);',
             '                ctt_storage_transfer_response(&request->DeferredMessage[0], request->Result, 0);'),
            ('flush chain sent as a write',
             '    header->Type = VIRTIO_BLK_T_FLUSH;',
             '    header->Type = VIRTIO_BLK_T_OUT;'),
            ('flush status byte readable by the device',
             '    buffers[1].Flags = VIRTIO_SPLIT_DESC_F_WRITE;\n\n    *buffersOut = buffers;',
             '    buffers[1].Flags = 0;\n\n    *buffersOut = buffers;'),
            ('waiting requests not cleaned up before a flush',
             '    oserr = VirtioBlkRetryRequests(device);\n    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n'
             '    oserr = __AllocateRequest(device, message, VirtioBlkRequestFlush, &request);',
             '    oserr = __AllocateRequest(device, message, VirtioBlkRequestFlush, &request);'),
            ('flush response not deferred',
             '    gracht_server_defer_message(message, &request->DeferredMessage[0]);\n'
             '    request->Deferred = true;\n\n    oserr = __SubmitIteration(request);',
             '    gracht_server_defer_message(message, &request->DeferredMessage[0]);\n\n'
             '    oserr = __SubmitIteration(request);'),
        )
        mutant = Path(directory) / 'request-mutant.c'
        for name, before, after in request_mutations:
            assert request_source.count(before) == 1, name
            mutant.write_text(request_source.replace(before, after))
            subprocess.run(command + ['-I' + str(ROOT / 'modules/virtio/blk'),
                           f'-DVIRTIO_BLK_REQUEST_SOURCE="{mutant}"'], check=True)
            if subprocess.run([directory+'/test']).returncode == 0:
                raise RuntimeError('Undetected regression: ' + name)
            print('Rejected mutation: ' + name, flush=True)
