"""Register, unregister and register again device storage in filed, with unregister
requests arriving during registration, on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-filed-storage-lifecycle-') as directory:
    output = Path(directory)
    for service in ('process', 'file', 'device', 'storage', 'usb', 'contracts/filesystem',
                    'contracts/usbhost'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (service + '.gr')),
                        '--out', directory, '--lang-c', '--client', '--server'], check=True)
    # MOLLENOS selects the Vali security context in gracht/types.h, which
    # the shutdown's caller check reads.
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L',
               '-DVALI', '-DMOLLENOS', '-DTESTING', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
               '-Wno-unused-parameter', '-Wno-unused-but-set-parameter', '-Wno-sign-compare',
               '-Wno-unknown-warning-option', '-ffunction-sections', '-fdata-sections',
               '-Wl,--gc-sections', '-g',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I' + directory]
    command += ['-I' + str(ROOT / path) for path in
                ('testing/include', 'services/filed/include', 'librt/libos/include',
                 'librt/libusb/include', 'librt/libddk/system/include', 'librt/libds/include',
                 'librt/libgracht/include')]
    binary = str(output / 'test')
    command += [str(ROOT / path) for path in
                ('testing/filed_storage_lifecycle_test.c', 'librt/libds/list.c',
                 'librt/libds/guid.c')]
    command += ['-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True)
    if args.mutation_check:
        storage = 'services/filed/storage/storage.c'
        filesystem = 'services/filed/filesystem.c'
        shutdown = 'services/filed/shutdown.c'
        file_mounts = 'services/filed/storage/file_mounts.c'
        for path, define, before, after, reason in (
            (storage, 'FILED_STORAGE_SOURCE',
             '    __ChooseStorageName(storage);\n', '',
             'storage without a usable serial mounted at /storage/'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        if (c == \'/\' || c < 0x20 || c == 0x7F) {', '        if (c < 0x20 || c == 0x7F) {',
             'serial with a slash used as a directory name'),
            (storage, 'FILED_STORAGE_SOURCE',
             '                reason = "another storage has the same serial";\n                break;',
             '                break;',
             'two storages with one serial share a directory'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    while (start < length && serial[start] == \' \') {', '    while (0) {',
             'padding spaces kept in the directory name'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    __StorageRemoveDirectory(storage);\n', '',
             'device directory left after unregister'),
            (filesystem, 'FILED_FILESYSTEM_SOURCE',
             '    oserr = VFSNodeUnlink(fsScope, cpath);', '    oserr = OS_EOK;',
             'filesystem mount directory left after unmount'),
            (filesystem, 'FILED_FILESYSTEM_SOURCE',
             '        __RemoveMountDirectory(fsScope, nodeHandle, path);\n', '',
             'mount directory left after a failed mount'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    if (fsStorage->State == VFSSTORAGE_STATE_INITIALIZING) {', '    if (false) {',
             'unregister frees the storage while registration uses it'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    if (storage->UnregisterPending) {', '    if (false) {',
             'unregister during registration is lost'),
            (filesystem, 'FILED_FILESYSTEM_SOURCE',
             '        VFSInterfaceDelete(fileSystem->Interface);\n', '',
             'interface not released on disconnect'),
            (filesystem, 'FILED_FILESYSTEM_SOURCE',
             '    VFSIdentifierFree(fileSystem->Storage, fileSystem->ID);\n', '',
             'filesystem identifier not returned'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        item = list_front(&storage->Filesystems);\n',
             '        list_clear(&storage->Filesystems, (void (*)(element_t*, void*))(void (*)(void))FileSystemDestroy, NULL);\n'
             '        item = list_front(&storage->Filesystems);\n',
             'filesystems destroyed under the list spinlock'),
            (filesystem, 'FILED_FILESYSTEM_SOURCE',
             '            fileSystem->MountScope,\n            fileSystem->MountHandle\n        );',
             '            fileSystem->VFS,\n            fileSystem->MountHandle\n        );',
             'unmount in the filesystem\'s own VFS instead of the mount scope'),
            (storage, 'FILED_STORAGE_SOURCE',
             '            *flags = CTT_FS_DESTROY_FLAGS_STORAGE_GONE;', '            *flags = 0;',
             'a disk that is gone is flushed at the unmount'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        case SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING:\n            *flags = 0;',
             '        case SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING:\n'
             '            *flags = CTT_FS_DESTROY_FLAGS_STORAGE_GONE;',
             'a disk whose driver stops is not flushed at the unmount'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        fsStorage->UnregisterFlags = destroyFlags;', '        fsStorage->UnregisterFlags = 0;',
             'a deferred unregister loses its reason'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        oserr = VFSFileSystemDisconnectInterface(fileSystem, flags);',
             '        oserr = VFSFileSystemDisconnectInterface(fileSystem, 0);',
             'the destroy flags do not reach the filesystem'),
            (shutdown, 'FILED_SHUTDOWN_SOURCE',
             '    if (!ServiceCallerHasCapabilities(caller, CAPABILITY_POWER_CONTROL)) {',
             '    if (!ServiceIsAuthenticatedCaller(caller)) {',
             'a caller without power-control may shut filed down'),
            (shutdown, 'FILED_SHUTDOWN_SOURCE',
             '    firstError = VFSFileMountsShutdown();\n    oserr = VFSStorageShutdown();\n',
             '    oserr = VFSStorageShutdown();\n    firstError = VFSFileMountsShutdown();\n',
             'the disks are unmounted before the file mounts on them'),
            (shutdown, 'FILED_SHUTDOWN_SOURCE',
             '    if (g_shutdownState == VFSShutdownRunning) {\n        usched_mtx_unlock(&g_shutdownLock);\n'
             '        return OS_EBUSY;',
             '    if (g_shutdownState == VFSShutdownRunning) {\n        usched_mtx_unlock(&g_shutdownLock);\n'
             '        return OS_EOK;',
             'a second request during the shutdown is answered as done'),
            (shutdown, 'FILED_SHUTDOWN_SOURCE',
             '    if (g_shutdownState == VFSShutdownDone) {\n        usched_mtx_unlock(&g_shutdownLock);\n'
             '        return OS_EOK;\n    }\n',
             '',
             'a request after the shutdown runs it again'),
            (shutdown, 'FILED_SHUTDOWN_SOURCE',
             '    if (firstError == OS_EOK) {\n        firstError = oserr;\n    }\n',
             '    (void)oserr;\n',
             'an error of a disk is lost'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        oserr = __StorageDestroy(storage, 0);',
             '        oserr = __StorageDestroy(storage, CTT_FS_DESTROY_FLAGS_STORAGE_GONE);',
             'the shutdown unmounts the disks without a flush'),
            (storage, 'FILED_STORAGE_SOURCE',
             '            WARNING("__StorageUnmount failed to disconnect filesystem %u: %u", fileSystem->ID, oserr);\n'
             '            if (firstError == OS_EOK) {',
             '            WARNING("__StorageUnmount failed to disconnect filesystem %u: %u", fileSystem->ID, oserr);\n'
             '            if (false) {',
             'a failed Destroy is not reported'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        if (disk->State == VFSSTORAGE_STATE_INITIALIZING) {\n            disk->UnregisterPending = true;',
             '        if (false) {\n            disk->UnregisterPending = true;',
             'the shutdown unmounts a disk its registration still uses'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    if (VFSShutdownGetState() != VFSShutdownNone) {\n        usched_mtx_unlock(&g_diskLock);\n'
             '        VFSShutdownLogRefusal(VFSShutdownRefusedDisk);',
             '    if (false) {\n        usched_mtx_unlock(&g_diskLock);\n'
             '        VFSShutdownLogRefusal(VFSShutdownRefusedDisk);',
             'a disk is listed after the shutdown'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        if (VFSShutdownGetState() != VFSShutdownNone) {\n            TRACE("sys_storage_unregister_invocation',
             '        if (false) {\n            TRACE("sys_storage_unregister_invocation',
             'a driver that stops after the shutdown gets OS_ENOENT'),
            (file_mounts, 'FILED_FILE_MOUNTS_SOURCE',
             '    if (VFSShutdownGetState() != VFSShutdownNone) {', '    if (false) {',
             'a file mount is recorded after the shutdown'),
            (file_mounts, 'FILED_FILE_MOUNTS_SOURCE',
             '    newest = list_back(&g_fileMounts);', '    newest = list_front(&g_fileMounts);',
             'an older file mount is unmounted before a newer one on it'),
            (file_mounts, 'FILED_FILE_MOUNTS_SOURCE',
             '    oserr = VFSNodeUnmount(mount->Scope, mount->AtHandle);', '    oserr = OS_EOK;',
             'the directory of a file mount still leads into the unmounted filesystem'),
            (file_mounts, 'FILED_FILE_MOUNTS_SOURCE',
             '    oserr = VFSNodeClose(mount->Scope, mount->FileHandle);', '    oserr = OS_EOK;',
             'the image file of a file mount stays open'),
            (file_mounts, 'FILED_FILE_MOUNTS_SOURCE',
             '        if (oserr != OS_EOK && firstError == OS_EOK) {', '        if (false) {',
             'an error of a file mount is lost'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        if (fsType == NULL) {\n            __LogPartitionWithoutModule(',
             '        if (false) {\n            __LogPartitionWithoutModule(',
             'an unknown partition type reaches the module loader as NULL'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        DEBUG("VFSStorageRegisterAndSetupPartition storage %s partition %i at sector %llu: no module',
             '        WARNING("VFSStorageRegisterAndSetupPartition storage %s partition %i at sector %llu: no module',
             'a type without a module is logged as a warning'),
            (storage, 'FILED_STORAGE_SOURCE',
             '__LogPartitionWithoutModule(storage, partitionIndex, sector, NULL, typeGuid);',
             '__LogPartitionWithoutModule(storage, partitionIndex, sector, NULL, guid);',
             'the debug line shows the partition GUID instead of its type GUID'),
            (storage, 'FILED_STORAGE_SOURCE',
             '        if (oserr == OS_ENOENT) {', '        if (oserr != OS_EOK) {',
             'a module that fails to start is logged at debug level'),
            (storage, 'FILED_STORAGE_SOURCE',
             '            __LogPartitionWithoutModule(storage, partitionIndex, sector, fsType, typeGuid);\n'
             '            return OS_EOK;',
             '            __LogPartitionWithoutModule(storage, partitionIndex, sector, fsType, typeGuid);\n'
             '            return OS_ENOENT;',
             'a partition without a module is reported as a failure'),
            (storage, 'FILED_STORAGE_SOURCE',
             '            mountedCount++;\n', '',
             'the summary line counts no mounted partitions'),
            (storage, 'FILED_STORAGE_SOURCE',
             '    __LogPartitionSummary(storage);\n', '',
             'no summary line after the partitions were parsed'),
        ):
            source = ROOT / path
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / source.name
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-D{define}="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
