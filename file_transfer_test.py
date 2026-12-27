"""Exercise real file transfer clients and filed forwarding on the host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-file-transfer-') as directory:
    output = Path(directory)
    for service in ('process', 'file', 'device', 'storage', 'usb', 'net', 'contracts/filesystem',
                    'contracts/storage', 'contracts/usbhost', 'contracts/usbhub'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (service + '.gr')),
                        '--out', directory, '--lang-c', '--client', '--server'], check=True)
    (output / 'internal').mkdir()
    (output / 'internal/_utils.h').write_text(
        (ROOT / 'librt/libc/include/internal/_utils.h').read_text())
    # The host C library defines TIME_MONOTONIC only for C23. Use Vali's value.
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L', '-DTIME_MONOTONIC=3',
             '-DVALI', '-DMOLLENOS', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
             '-Wno-unused-parameter', '-Wno-sign-compare', '-ffunction-sections',
             '-fdata-sections', '-Wl,--gc-sections', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-mllvm', '-asan-globals=0', '-g', '-I' + directory]
    flags += ['-I' + str(ROOT / path) for path in
              ('testing/include', 'services/filed/include', 'librt/libos/include',
               'librt/libddk/include', 'librt/libds/include', 'librt/libgracht/include',
               'librt/libusb/include', 'modules/filesystems/common/include')]
    binary = str(output / 'test')
    command = flags + [str(ROOT / 'testing/file_transfer_test.c'), '-o', binary]
    environment = dict(os.environ)
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, env=environment)
    storage_binary = str(output / 'storage')
    storage_command = flags + [str(ROOT / 'testing/storage_transfer_test.c'), '-o', storage_binary]
    subprocess.run(storage_command, check=True)
    subprocess.run([storage_binary], check=True, env=environment)
    usb_binary = str(output / 'usb')
    usb_command = flags + [str(ROOT / 'testing/usb_transfer_client_test.c'), '-o', usb_binary]
    subprocess.run(usb_command, check=True)
    subprocess.run([usb_binary], check=True, env=environment)
    view_flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
                  '-DMOLLENOS', '-D__time64_t=int64_t', '-DNDEBUG', '-fms-extensions',
                  '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections',
                  '-Wl,--gc-sections', '-fsanitize=address,undefined',
                  '-fno-sanitize-recover=all', '-g', '-I' + directory]
    view_flags += ['-I' + str(ROOT / path) for path in
                   ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
                    'librt/libddk/include', 'librt/libusb/include', 'librt/libgracht/include')]
    view_binary = str(output / 'view')
    view_command = view_flags + [str(ROOT / 'testing/fileview_transfer_test.c'),
                                 str(ROOT / 'librt/libds/list.c'),
                                 '-o', view_binary]
    subprocess.run(view_command, check=True)
    subprocess.run([view_binary], check=True, env=environment)
    socket_binary = str(output / 'socket')
    subprocess.run(view_flags + ['-mllvm', '-asan-globals=0',
                                str(ROOT / 'testing/socket_transfer_test.c'),
                                '-o', socket_binary], check=True)
    subprocess.run([socket_binary], check=True, env=environment)
    reference_binary = str(output / 'socket-reference')
    reference_command = view_flags + ['-mllvm', '-asan-globals=0',
                                     '-I' + str(ROOT / 'services/netd/sockets'),
                                     str(ROOT / 'testing/socket_reference_test.c'),
                                     str(ROOT / 'librt/libds/rbtree.c'),
                                     '-o', reference_binary]
    subprocess.run(reference_command, check=True)
    subprocess.run([reference_binary], check=True, env=environment)
    if args.mutation_check:
        source = (ROOT / 'librt/libos/services/file_transfer.c').read_text()
        mutant = output / 'file-transfer-mutant.c'
        mutant.write_text(source.replace('completed > length', 'completed < length'))
        subprocess.run(command + [f'-DFILE_TRANSFER_SOURCE="{mutant}"'], check=True)
        result = subprocess.run([binary], env=environment, capture_output=True)
        if result.returncode == 0:
            raise RuntimeError('Undetected result-bound mutation')
        print('Rejected file result-bound mutation')
        storage_source = (ROOT / 'modules/filesystems/common/storage.c').read_text()
        for name, before, after in (
            ('file storage not flushed through filed',
             '            return OSFlushFile(storageParameters->Storage.File.HandleID);',
             '            return OS_EOK;'),
            ('disk not flushed through its storage driver',
             '            return StorageFlush(\n', '            return OS_EOK;\n            StorageFlush(\n'),
        ):
            assert storage_source.count(before) == 1, name
            mutant = output / 'fs-storage-mutant.c'
            mutant.write_text(storage_source.replace(before, after))
            subprocess.run(storage_command + [f'-DFS_STORAGE_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([storage_binary], env=environment, capture_output=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected storage flush mutation: ' + name)
            print('Rejected storage flush mutation: ' + name)
        view_source = (ROOT / 'librt/libos/services/fileview.c').read_text()
        view_mutations = {
            'a page that another thread attached is an error': (
                '    if (status == OS_EEXISTS) {\n        return OS_EOK;\n    }\n    return status;',
                '    return status;'),
            'every error of the commit is ignored': (
                '    if (status == OS_EEXISTS) {\n        return OS_EOK;\n    }\n    return status;',
                '    return OS_EOK;'),
            'the page is attached before it is filled': (
                '    status = __TransferView(fileView, (size_t)offset, length, false);',
                '    SHMCommit(&fileView->SHM, (vaddr_t)SHMBuffer(&fileView->SHM) + (size_t)offset, length);\n'
                '    status = __TransferView(fileView, (size_t)offset, length, false);'),
            'a shared view is filled without memory (the code from the first repair of 2026-12-27)': (
                '    if (!write) {\n        status = __AllocateViewMemory(fileView, offset, length, &local);\n'
                '        if (status != OS_EOK) {\n            return status;\n        }\n    }\n',
                '    (void)__AllocateViewMemory;\n    local = (OSHandle_t){ .ID = 11 };\n'),
            'the second mapping of a shared view gets no memory': (
                '        SHM_ACCESS_READ | SHM_ACCESS_WRITE | SHM_ACCESS_COMMIT\n    );',
                '        SHM_ACCESS_READ | SHM_ACCESS_WRITE\n    );'),
            'the memory is allocated by attaching the pages of the view': (
                '    status = SHMAttach(fileView->SHM.ID, localOut);\n    if (status != OS_EOK) {\n'
                '        return status;\n    }\n',
                '    status = SHMAttach(fileView->SHM.ID, localOut);\n    if (status != OS_EOK) {\n'
                '        return status;\n    }\n'
                '    SHMCommit(&fileView->SHM, (vaddr_t)SHMBuffer(&fileView->SHM) + offset, length);\n'),
            'a private view is filled through a mapping without its pages': (
                'length, SHM_ACCESS_READ | SHM_ACCESS_COMMIT |', 'length, SHM_ACCESS_READ |'),
            'a page is written to the file from a mapping without its pages': (
                'length, SHM_ACCESS_READ | SHM_ACCESS_COMMIT |\n                    (write ? 0 : SHM_ACCESS_WRITE));',
                'length, write ? SHM_ACCESS_READ :\n'
                '                    SHM_ACCESS_READ | SHM_ACCESS_WRITE | SHM_ACCESS_COMMIT);'),
            'the second mapping is kept': (
                '    if (!write) {\n        OSHandleDestroy(&local);\n    }\n', ''),
            'the page is filled from the address that was touched': (
                '    address &= ~(pageSize - 1);', '    (void)0;'),
        }
        for name, (before, after) in view_mutations.items():
            assert view_source.count(before) == 1, name
            mutant = output / 'fileview-mutant.c'
            mutant.write_text(view_source.replace(before, after))
            subprocess.run(view_command + [f'-DFILE_VIEW_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([view_binary], env=environment, capture_output=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected file view mutation: ' + name)
            print('Rejected file view mutation: ' + name)
        usb_mutations = {
            'trust SUCCESS with an OS error': (
                'transferStatus = USBTRANSFERCODE_INVALID;\n    }',
                '(void)0;\n    }'),
            'copy the requested length': (
                'memcpy(buffer, ((char*)dmaStorage + sizeof(usb_packet_t)), bytesReceived);\n'
                '        memset((char*)buffer + bytesReceived, 0, length - bytesReceived);',
                'memcpy(buffer, ((char*)dmaStorage + sizeof(usb_packet_t)), length);'),
            'terminate at bLength': (
                'descBytes[offsetof(usb_unicode_string_descriptor_t, string) + stringBytes] = 0;\n'
                '    descBytes[offsetof(usb_unicode_string_descriptor_t, string) + stringBytes + 1] = 0;',
                '(void)descBytes;\n'
                '    desc->string[desc->length - 2] = 0;\n'
                '    desc->string[desc->length - 1] = 0;'),
            'keep half a character': (
                'stringBytes &= ~(size_t)1;',
                '(void)0;'),
            'control request without a time limit': (
                '            USB_CONTROL_TIMEOUT_MS,\n',
                '            0,\n'),
            'free a buffer the controller may still use': (
                'if (bufferState == TRANSFER_BUFFER_IN_USE) {',
                'if (0) {'),
            'timed transfer reported free while the controller may still write': (
                '    return bufferState == TRANSFER_BUFFER_RELEASED ? OS_ETIMEOUT : OS_EINPROGRESS;',
                '    return OS_ETIMEOUT;'),
            'endpoint reset without a time limit': (
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    if (ctt_usbhost_reset_endpoint_result(',
                '    status = __AwaitAnswerOrForget(&msg.base, 0);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    if (ctt_usbhost_reset_endpoint_result('),
            'dequeue of a periodic transfer without a time limit': (
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CANCEL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_dequeue_result(',
                '    status = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_dequeue_result('),
            'restart of a periodic transfer without a time limit': (
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_reset_periodic_result(',
                '    status = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_reset_periodic_result('),
            'restart without an answer taken as done': (
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_reset_periodic_result(',
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return OS_EOK;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_reset_periodic_result('),
            'dequeue without an answer taken as done': (
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CANCEL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_dequeue_result(',
                '    status = __AwaitAnswerOrForget(&msg.base, USB_CANCEL_TIMEOUT_MS);\n'
                '    if (status != OS_EOK) {\n        return OS_EOK;\n    }\n\n'
                '    rpcStatus = ctt_usbhost_dequeue_result('),
            'loop on a zero descriptor length': (
                'if (length < 2 || length > bytesLeft) {',
                'if (length > bytesLeft) {'),
        }
        usb_source = (ROOT / 'librt/libusb/functions.c').read_text()
        for name, (before, after) in usb_mutations.items():
            assert usb_source.count(before) == 1, name
            mutant = output / 'usb-functions-mutant.c'
            mutant.write_text(usb_source.replace(before, after))
            subprocess.run(usb_command + [f'-DUSB_FUNCTIONS_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([usb_binary], env=environment, capture_output=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected USB mutation: ' + name)
            print('Rejected USB mutation: ' + name)
        mutations = {
            'keep initial socket reference': (
                'manager.c', 'SOCKET_MANAGER_SOURCE',
                'status = OSHandleRelease(&socket->References.Initial);',
                'status = OS_EOK;'),
            'allow client destruction': (
                'manager.c', 'SOCKET_MANAGER_SOURCE',
                'options == SYS_CLOSE_OPTIONS_DESTROY ? OS_EINVALPARAMS :',
                'options != SYS_CLOSE_OPTIONS_DESTROY ? OS_EINVALPARAMS :'),
            'ignore final-reference record': (
                'manager.c', 'SOCKET_MANAGER_SOURCE',
                'status = NetworkManagerSocketShutdownLocked(\n'
                '                resources[i],\n'
                '                SYS_CLOSE_OPTIONS_DESTROY\n'
                '            );',
                'status = OS_EOK;'),
            'leave receive ring open': (
                'socket.c', 'SOCKET_IMPLEMENTATION_SOURCE',
                '__SocketPipeDestroy(&Socket->Receive);',
                '(void)Socket->Receive;'),
        }
        for name, (filename, define, before, after) in mutations.items():
            source = (ROOT / 'services/netd/sockets' / filename).read_text()
            assert source.count(before) == 1, name
            mutant = output / ('socket-mutant-' + filename)
            mutant.write_text(source.replace(before, after))
            subprocess.run(reference_command + [f'-D{define}="{mutant}"'], check=True)
            result = subprocess.run([reference_binary], env=environment, capture_output=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected socket mutation: ' + name)
            print('Rejected socket mutation: ' + name)
