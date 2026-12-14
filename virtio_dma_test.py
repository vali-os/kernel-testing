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
    includes = ['testing/netadapter/include', 'testing/include', 'testing', 'modules/virtio/common/include',
                'librt/libos/include', 'librt/libgracht/include', 'librt/libddk/include', 'librt/libds/include', 'librt/libusb/include',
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
