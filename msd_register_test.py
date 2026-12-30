"""Check the MSD disk registration order, the cache flush and the removal of a disk on a
POSIX host with ASan/UBSan.

msd_register_test.c and msd_flush_test.c replace parts of the driver.
msd_removal_test.c runs all of it but the UFI transport, with jobs that wait, and ends the
disk in each of these waits.
"""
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
    # directory still finds msd.h, and a mutated bulk.c finds "../msd.h" through protocols.
    for include in ('modules/storage/msd', 'modules/storage/msd/protocols', 'kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/system/include', 'librt/libddk/storage/include',
                    'librt/libds/include', 'librt/libgracht/include', 'librt/libusb/include'):
        command += ['-I', str(ROOT / include)]
    command += ['-I', directory]
    binary = str(output / 'test')
    flush_binary = str(output / 'flush-test')
    flush_command = command + [str(ROOT / 'testing/msd_flush_test.c'), '-o', flush_binary]
    removal_binary = str(output / 'removal-test')
    removal_command = command + [str(ROOT / 'testing/msd_removal_test.c'), '-o', removal_binary]
    # The jobs of the test switch stacks, which the check for a use after return does not know.
    removal_environment = {**os.environ, 'ASAN_OPTIONS': 'detect_stack_use_after_return=0'}
    command += [str(ROOT / 'testing/msd_register_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True)
    subprocess.run(flush_command, check=True)
    subprocess.run([flush_binary], check=True)
    subprocess.run(removal_command, check=True)
    subprocess.run([removal_binary], check=True, env=removal_environment)
    if args.mutation_check:
        source = ROOT / 'modules/storage/msd/functions.c'
        for before, after, reason in (
            ('        device->SyncCache = MsdSyncCacheRejected;\n', '',
             'rejected flush command not remembered'),
            ('    if (senseKey == __SENSE_KEY_ILLEGAL_REQUEST) {', '    if (true) {',
             'every rejected flush taken as nothing to flush'),
            ('    memset(device->StatusBlock, 0, sizeof(MsdCommandStatus_t));\n', '',
             'status block of an earlier command read for the flush'),
            ('    if (device->Protocol == ProtocolBulk && device->SyncCache != MsdSyncCacheRejected) {',
             '    if (device->SyncCache != MsdSyncCacheRejected) {',
             'SYNCHRONIZE CACHE sent over a UFI transport'),
            ('           status->Status == MSD_CSW_FAIL;', '           status->Status != MSD_CSW_OK;',
             'phase error taken as a rejected command'),
            ('           status->Signature == MSD_CSW_OK_SIGNATURE &&\n', '',
             'CSW with a wrong signature taken as a rejected command'),
            ('           status->Tag == device->CommandBlock->Tag &&\n', '',
             'CSW with a wrong tag taken as a rejected command'),
            ('            device->TransferTimeoutMs = MSD_FLUSH_TRANSFER_TIMEOUT_MS;\n', '',
             'flush with the time limit of a read'),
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
            ('    if (usbDevice == NULL) {\n', '    if (0) {\n',
             'unreadable device description not rejected'),
            ('    oserr = MSDDeviceSetup(msdDevice);\n',
             '    oserr = MSDDeviceSetup(msdDevice);\n    if (oserr != OS_EOK) {\n'
             '        ERROR("failed to set up MSD device");\n    }\n',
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
            ('    return MSDDeviceStart(msdDevice);\n',
             '    oserr = MSDDeviceStart(msdDevice);\n    if (oserr != OS_EOK) {\n'
             '        ERROR("start failed");\n    }\n    return oserr;\n',
             'a disk that did not start logged a second time'),
            ('    free(msdDevice->In);\n', '', 'endpoint copy leaked'),
            ('GRACHT_AWAIT_ASYNC, __REGISTER_TIMEOUT_MS);', 'GRACHT_AWAIT_ASYNC, 0);',
             'register request waited for without a time limit'),
            ('        if (error == ETIMEDOUT) {\n', '        if (0) {\n',
             'register request without an answer not named as such'),
            ('    oserr = __GetDeviceConfiguration(msdDevice);\n    if (oserr != OS_EOK) {\n',
             '    oserr = __GetDeviceConfiguration(msdDevice);\n    if (0) {\n',
             'unreadable configuration descriptor not ending the setup'),
        ):
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / 'msd.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-DMSD_DEVICE_SOURCE="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)

        # The life of a disk. Each entry names the source and one rule that it breaks.
        sources = {'main.c': 'MSD_MAIN_SOURCE', 'msd.c': 'MSD_DEVICE_SOURCE',
                   'functions.c': 'MSD_FUNCTIONS_SOURCE', 'protocols/bulk.c': 'MSD_BULK_SOURCE'}
        for name, before, after, reason in (
            ('main.c', '        msdDevice->Users++;\n        *msdDeviceOut = msdDevice;\n',
             '        *msdDeviceOut = msdDevice;\n', 'no use counted for a request'),
            ('main.c', '    while (msdDevice->Users != 0) {', '    while (0) {', 'removal does not wait for the requests'),
            ('main.c', '    if (msdDevice->Users == 0) {\n        usched_cnd_notify_all(&g_changed);\n    }\n', '',
             'removal not woken by the last request'),
            ('main.c', '    while (msdDevice->Registration == MSD_REGISTERING) {', '    while (0) {',
             'removal does not wait for the registration'),
            ('main.c', '    failed = msdDevice->State == MSD_DEVICE_FAILED;\n    usched_cnd_notify_all(&g_changed);\n',
             '    failed = msdDevice->State == MSD_DEVICE_FAILED;\n', 'removal not woken by the end of the registration'),
            ('main.c', '    if (registration == MSD_REGISTERED) {\n        MSDDevice', '    if (0) {\n        MSDDevice',
             'filed not told about a pull'),
            ('main.c', '    if (registration == MSD_REGISTERED) {\n        MSDDevice', '    if (1) {\n        MSDDevice',
             'filed told about a disk it does not have'),
            ('main.c', '        msdDevice->Registration = MSD_NOT_REGISTERED;\n', '',
             'filed told twice about a disk'),
            ('main.c', '    msdDevice->State = MSD_DEVICE_FAILED;\n', '', 'disk that is given up not marked'),
            ('main.c', '    if (msdDevice->State != MSD_DEVICE_READY) {\n        usched_mtx_unlock(&g_lock);\n'
             '        return;\n    }\n', '', 'disk that leaves given up'),
            ('main.c', '    if (failed) {\n', '    if (0) {\n', 'filed not told about a disk given up while it was registered'),
            ('main.c', '    __TellFiled(msdDevice, DeviceRemoveGone);\n}\n', '}\n',
             'filed not told about a disk that is given up'),
            ('main.c', '    } else if (msdDevice != NULL && msdDevice->State == MSD_DEVICE_FAILED) {\n'
             '        oserr = OS_EDEVFAULT;\n', '',
             'request for a disk that is given up answered as for an unknown one'),
            ('functions.c', '    usched_mtx_lock(&device->CommandLock);\n    if (MsdDeviceIsLeaving(device)) {',
             '    usched_mtx_lock(&device->CommandLock);\n    usched_mtx_unlock(&device->CommandLock);\n'
             '    usched_mtx_lock(&device->CommandLock);\n    if (0) {', 'command started on a disk that leaves'),
            ('functions.c', '    } else if (device->State == MSD_DEVICE_FAILED) {', '    } else if (0) {',
             'command started on a disk that is given up'),
            ('functions.c', '            status = __SynchronizeCache(device);\n'
             '            device->TransferTimeoutMs = MSD_TRANSFER_TIMEOUT_MS;\n',
             '            status = __SynchronizeCache(device);\n', 'time limit of a flush kept for later commands'),
            ('functions.c', '    if (device->Transport != MSD_TRANSPORT_WORKS) {\n'
             '        status = __RecoverFromTimeout(device);\n        device->Transport = MSD_TRANSPORT_WORKS;\n    }\n'
             '    usched_mtx_unlock(&device->CommandLock);\n',
             '    usched_mtx_unlock(&device->CommandLock);\n    if (device->Transport != MSD_TRANSPORT_WORKS) {\n'
             '        status = __RecoverFromTimeout(device);\n        device->Transport = MSD_TRANSPORT_WORKS;\n    }\n',
             'command lock given back before the recovery'),
            ('main.c', '    msdDevice->State = MSD_DEVICE_LEAVING;\n    msdDevice->RemoveReason = reason;\n'
             '    usched_mtx_unlock(&g_lock);\n\n',
             '    msdDevice->RemoveReason = reason;\n    usched_mtx_unlock(&g_lock);\n\n',
             'ready disk not marked by a removal'),
            ('main.c', '            msdDevice->State = MSD_DEVICE_LEAVING;\n', '',
             'removal during the setup not marked'),
            ('main.c', '            msdDevice->RemoveReason = reason;\n        }\n', '        }\n',
             'reason of a removal during the setup lost'),
            ('main.c', '    if (oserr == OS_EOK && msdDevice->State == MSD_DEVICE_STARTING) {', '    if (oserr == OS_EOK) {',
             'removal during the setup not seen by the setup'),
            ('main.c', '    if (msdDevice != NULL && msdDevice->State == MSD_DEVICE_READY) {', '    if (msdDevice != NULL) {',
             'request taken for a disk that starts or leaves'),
            ('main.c', '    list_remove(&g_devices, &msdDevice->Header);\n    usched_cnd_notify_all(&g_changed);\n',
             '    list_remove(&g_devices, &msdDevice->Header);\n', 'waiting removal not woken'),
            ('main.c', '        oserr = OS_EOK;\n        usched_cnd_wait', '        usched_cnd_wait',
             'removal of a disk that leaves answers that there is none'),
            ('main.c', '        descriptor = device->Descriptor;\n        MsdDeviceEndUse(device);\n',
             '        descriptor = device->Descriptor;\n', 'use of a stat query not given back'),
            ('main.c', '        to_sys_disk_descriptor_ddk(&descriptor, &gdescriptor);',
             '        to_sys_disk_descriptor_ddk(&device->Descriptor, &gdescriptor);',
             'stat answer read from a disk that was freed'),
            ('main.c', '    if (__FindDevice(msdDevice->Device->Base.Id) != NULL) {', '    if (0) {',
             'device that comes twice taken'),
            ('main.c', '        DEBUG("MSD device %u: the device is gone', '        TRACE("MSD device %u: the device is gone',
             'removal not logged'),
            ('msd.c', '            reason == DeviceRemoveLeaving ?\n', '            reason != DeviceRemoveLeaving ?\n',
             'filed told the wrong reason'),
            ('msd.c', '    if (MsdDeviceIsLeaving(msdDevice)) {\n        return MSD_NOT_REGISTERED;\n    }\n', '',
             'disk registered that is gone'),
            ('msd.c', '        return MSD_REGISTERED;\n    }\n\n    status = sys_storage_register_result(',
             '        return MSD_NOT_REGISTERED;\n    }\n\n    status = sys_storage_register_result(',
             'register request without an answer taken as refused'),
            ('msd.c', '    if (MsdDeviceIsLeaving(msdDevice)) {\n        return OS_ECANCELLED;\n    }\n', '',
             'disk not looked at after the configuration'),
            ('msd.c', '    if (status == USBTRANSFERCODE_CANCELLED || (status != USBTRANSFERCODE_SUCCESS && '
             'MsdDeviceIsLeaving(device))) {\n        return OS_ECANCELLED;\n    }\n', '',
             'configuration that a pull ended logged as an error'),
            ('msd.c', '    __FreeDescription(msdDevice->Device);\n', '    free(msdDevice->Device);\n',
             'texts of the description leaked'),
            ('functions.c', '        (oserr != OS_EOK || *transferCodeOut != USBTRANSFERCODE_SUCCESS)) {\n'
             '        return OS_ECANCELLED;\n', '        (oserr != OS_EOK || *transferCodeOut != USBTRANSFERCODE_SUCCESS)) {\n'
             '        return oserr;\n', 'transfer error of a disk that is gone logged'),
            ('functions.c', '    MsdDeviceEndUse(device);\n    ctt_storage_transfer_response(message, status, sectorsTransferred);\n',
             '    ctt_storage_transfer_response(message, status, sectorsTransferred);\n    MsdDeviceEndUse(device);\n',
             'use given back after the answer'),
            ('main.c', '    oserr_t      oserr = OS_ENOENT;\n\n    usched_mtx_lock(&g_lock);\n    msdDevice = __FindDevice',
             '    oserr_t      oserr = OS_EBUSY;\n\n    usched_mtx_lock(&g_lock);\n    msdDevice = __FindDevice',
             'request for a disk that leaves sent again'),
            ('protocols/bulk.c', '    if (oserr == OS_ECANCELLED || MsdDeviceIsLeaving(device)) {',
             '    if (oserr == OS_ECANCELLED) {', 'disk not looked at after the bulk-only reset'),
            ('protocols/bulk.c', '        (uint8_t)(device->In->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))\n    );\n'
             '    if (oserr == OS_ENOENT || MsdDeviceIsLeaving(device)) {',
             '        (uint8_t)(device->In->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))\n    );\n'
             '    if (oserr == OS_ENOENT) {', 'disk not looked at after the reset of bulk-in'),
            ('protocols/bulk.c', '        (uint8_t)(device->Out->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))\n    );\n'
             '    if (oserr == OS_ENOENT || MsdDeviceIsLeaving(device)) {',
             '        (uint8_t)(device->Out->Address & (USB_ENDPOINT_ADDRESS_IN | 0x0F))\n    );\n'
             '    if (0) {', 'disk not looked at after the reset of bulk-out'),
        ):
            source = ROOT / 'modules/storage/msd' / name
            text = source.read_text()
            assert text.count(before) == 1, (name, before)
            mutant = output / source.name
            mutant.write_text(text.replace(before, after))
            subprocess.run(removal_command + [f'-D{sources[name]}="{mutant}"'], check=True)
            try:
                result = subprocess.run([removal_binary], capture_output=True, env=removal_environment, timeout=120)
            except subprocess.TimeoutExpired:
                raise RuntimeError('Hanging mutation: ' + reason)
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
