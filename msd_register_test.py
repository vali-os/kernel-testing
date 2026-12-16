"""Check the MSD disk registration order and the cache flush on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-msd-register-') as directory:
    output = Path(directory)
    for service in ('device', 'file', 'process', 'storage', 'contracts/driver', 'contracts/storage',
                    'contracts/filesystem', 'contracts/usbhost'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (service + '.gr')),
                        '--out', directory, '--lang-c', '--client', '--server'], check=True)
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DMOLLENOS', '-DVALI', '-DTESTING',
               '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-DNDEBUG',
               '-D__time64_t=int64_t', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    # modules/storage/msd comes first so a mutated main.c in the temporary
    # directory still finds msd.h.
    for include in ('modules/storage/msd', 'kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libusb/include'):
        command += ['-I', str(ROOT / include)]
    command += ['-I', directory]
    binary = str(output / 'test')
    flush_binary = str(output / 'flush-test')
    flush_command = command + [str(ROOT / 'testing/msd_flush_test.c'), '-o', flush_binary]
    command += [str(ROOT / 'testing/msd_register_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True)
    subprocess.run(flush_command, check=True)
    subprocess.run([flush_binary], check=True)
    if args.mutation_check:
        source = ROOT / 'modules/storage/msd/functions.c'
        for before, after, reason in (
            ('        device->SyncCache = MsdSyncCacheRejected;\n', '',
             'rejected flush command not remembered'),
            ('    if (senseKey == __SENSE_KEY_ILLEGAL_REQUEST) {', '    if (true) {',
             'every rejected flush taken as nothing to flush'),
            ('    memset(device->StatusBlock, 0, sizeof(MsdCommandStatus_t));\n', '',
             'status block of an earlier command read for the flush'),
            ('    if (device->Protocol != ProtocolBulk || device->SyncCache == MsdSyncCacheRejected) {',
             '    if (device->SyncCache == MsdSyncCacheRejected) {',
             'SYNCHRONIZE CACHE sent over a UFI transport'),
            ('           status->Status == MSD_CSW_FAIL;', '           status->Status != MSD_CSW_OK;',
             'phase error taken as a rejected command'),
            ('           status->Signature == MSD_CSW_OK_SIGNATURE &&\n', '',
             'CSW with a wrong signature taken as a rejected command'),
            ('           status->Tag == device->CommandBlock->Tag &&\n', '',
             'CSW with a wrong tag taken as a rejected command'),
        ):
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / 'functions.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(flush_command + [f'-DMSD_FUNCTIONS_SOURCE="{mutant}"'], check=True)
            if subprocess.run([flush_binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
        source = ROOT / 'modules/storage/msd/main.c'
        for before, after, reason in (
            ('    list_append(&g_devices, &msdDevice->Header);\n    MSDDeviceRegisterStorage(msdDevice);\n',
             '    MSDDeviceRegisterStorage(msdDevice);\n    list_append(&g_devices, &msdDevice->Header);\n',
             'disk listed after it is registered with filed'),
            ('    if (usbDevice == NULL) {\n', '    if (0) {\n',
             'unreadable device description not rejected'),
            ('    return MSDDeviceDestroy(MsdDevice, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
             '    return MSDDeviceDestroy(MsdDevice, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);',
             'a detached device unregistered as a stopping driver'),
            ('    MSDDeviceDestroy(Element->value, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);',
             '    MSDDeviceDestroy(Element->value, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
             'an unload unregisters its disks as gone'),
            ('    if (msdDevice == NULL) {\n        return;\n',
             '    if (msdDevice == NULL) {\n        ERROR("failed to create MSD device");\n        return;\n',
             'a disk that did not start logged a second time'),
        ):
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / 'main.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-DMSD_MAIN_SOURCE="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
        source = ROOT / 'modules/storage/msd/msd.c'
        for before, after, reason in (
            ('    __FreeDevice(msdDevice);\n    return NULL;\n',
             '    MSDDeviceDestroy(msdDevice, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n    return NULL;\n',
             'a disk that did not start unregistered with filed'),
            ('    if (MSDDeviceStart(msdDevice) != OS_EOK) {\n        goto Error;\n',
             '    if (MSDDeviceStart(msdDevice) != OS_EOK) {\n        ERROR("start failed");\n        goto Error;\n',
             'a disk that did not start logged a second time'),
            ('    free(msdDevice->In);\n', '', 'endpoint copy leaked'),
            ('GRACHT_AWAIT_ASYNC, __REGISTER_TIMEOUT_MS);', 'GRACHT_AWAIT_ASYNC, 0);',
             'register request waited for without a time limit'),
            ('        if (error == ETIMEDOUT) {\n', '        if (0) {\n',
             'register request without an answer not named as such'),
            ('    if (__GetDeviceConfiguration(msdDevice) != OS_EOK) {\n        goto Error;\n',
             '    if (0) {\n        goto Error;\n',
             'unreadable configuration descriptor not ending the creation'),
        ):
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / 'msd.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-DMSD_DEVICE_SOURCE="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
