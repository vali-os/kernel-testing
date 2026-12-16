"""Check the USB mass storage start (TEST UNIT READY, sense data, no medium, time limits) on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-msd-start-') as directory:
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
    # modules/storage/msd comes first so a mutated source in the temporary
    # directory still finds msd.h. protocols comes next so a mutated bulk.c
    # finds "../msd.h" through modules/storage/msd/protocols.
    for include in ('modules/storage/msd', 'modules/storage/msd/protocols', 'kernel/include',
                    'boot/include', 'librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include', 'librt/libgracht/include', 'librt/libusb/include'):
        command += ['-I', str(ROOT / include)]
    command += ['-I', directory]
    binary = str(output / 'test')
    command += [str(ROOT / 'testing/msd_start_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True)
    if args.mutation_check:
        functions = ROOT / 'modules/storage/msd/functions.c'
        bulk = ROOT / 'modules/storage/msd/protocols/bulk.c'
        for source, define, before, after, reason in (
            (bulk, 'MSD_BULK_SOURCE',
             '    if (csw->Status == MSD_CSW_FAIL) {\n        return USBTRANSFERCODE_INVALID;\n    }\n',
             '', 'CSW status 1 logged as an invalid status block'),
            (bulk, 'MSD_BULK_SOURCE',
             '        TRACE("__ReadData: data stage stalled, clearing bulk-in");\n',
             '        ERROR("__ReadData: data stage stalled, clearing bulk-in");\n',
             'stalled data stage logged as an error'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        if (transferCode == USBTRANSFERCODE_STALL && device->Protocol == ProtocolBulk) {\n',
             '        if (0) {\n', 'status block not read after a stalled data stage'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        transferCode = USBTRANSFERCODE_STALL;\n', '',
             'stalled data stage with a passed status taken as valid data'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        if (!__CommandFailedInStatus(device)) {\n            return OS_EDEVFAULT;\n        }\n\n'
             '        oserr = __ReadFailureSense(',
             '        if (1) {\n            return OS_EDEVFAULT;\n        }\n\n'
             '        oserr = __ReadFailureSense(',
             'no REQUEST SENSE after a failed start command'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        if (senseKey == __SENSE_KEY_UNIT_ATTENTION) {\n', '        if (0) {\n',
             'unit attention taken as a failure'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        if (senseKey == __SENSE_KEY_NOT_READY && senseCode == __SENSE_CODE_MEDIUM_NOT_PRESENT) {\n',
             '        if (0) {\n', 'missing medium taken as a failure'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '            senseQualifier == __SENSE_QUALIFIER_BECOMING_READY) {\n',
             '            senseQualifier == 0xFF) {\n', 'unit becoming ready taken as a failure'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '            senseCode == __SENSE_CODE_NOT_READY &&\n', '',
             'every NOT READY qualifier 0x01 waited for'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '#define __START_RETRY_DELAY_MS 100\n', '#define __START_RETRY_DELAY_MS 1\n',
             'no wait between two tries'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    for (tries = 0; tries < __START_TRIES; tries++) {\n',
             '    for (tries = 0; tries < 3; tries++) {\n', 'fewer than 30 tries'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    ERROR("MSD device %u: %s did not pass in %i tries',
             '    TRACE("MSD device %u: %s did not pass in %i tries',
             'unit that never becomes ready not logged'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        ERROR("MSD device %u: %s failed: %s (sense key 0x%x, code 0x%x/0x%x)",\n'
             '              device->Descriptor.DeviceID, MSDCommandName(scsiCommand), g_senseKeys[senseKey],\n'
             '              senseKey, senseCode, senseQualifier);\n        return OS_EDEVFAULT;\n',
             '        return OS_EDEVFAULT;\n', 'failed start command not logged'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    if (oserr == OS_ENOENT) {\n        DEBUG(', '    if (0) {\n        DEBUG(',
             'no debug line for a missing medium'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        DEBUG("MSD device %u: no medium', '        WARNING("MSD device %u: no medium',
             'missing medium logged as a warning'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '            __LogFailedTransfer(device, command);\n', '',
             'failed read not logged'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    if (device->Protocol == ProtocolBulk) {\n        oserr = __SendStartCommand(device, '
             'SCSI_TEST_UNIT_READY, 0, 0, 0);\n',
             '    if (1) {\n        oserr = __SendStartCommand(device, SCSI_TEST_UNIT_READY, 0, 0, 0);\n',
             'TEST UNIT READY sent to a UFI drive'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '        if (device->Protocol == ProtocolBulk) {\n            TRACE("__ExecuteCommand: data stage moved',
             '        if (0) {\n            TRACE("__ExecuteCommand: data stage moved',
             'more data asked for after a short data stage'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    device->TransferTimeoutMs = MSD_START_TRANSFER_TIMEOUT_MS;\n', '',
             'start transfers without a time limit'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    device->TransferTimeoutMs = 0;\n', '', 'time limit kept after the start'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    } else if (oserr == OS_EOK) {\n        DEBUG(', '    } else if (0) {\n        DEBUG(',
             'no debug line for a started device'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    memset(senseBlock, 0, sizeof(ScsiSense_t));\n', '',
             'missing sense bytes read as old pool contents'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    memset(inquiryData, 0, sizeof(ScsiInquiry_t));\n', '',
             'missing INQUIRY bytes read as old pool contents'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    if (commandStatus == OS_EINPROGRESS) {\n', '    if (0) {\n',
             'buffer the controller may still write returned to the pool'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    if (oserr == OS_ETIMEOUT) {\n        snprintf(', '    if (0) {\n        snprintf(',
             'transfer without an answer not named as such'),
            (bulk, 'MSD_BULK_SOURCE',
             '    if (csw->Tag != device->CommandBlock->Tag) {\n', '    if (0) {\n',
             'status block with the tag of another command taken'),
            (bulk, 'MSD_BULK_SOURCE',
             '    if (length != __CSW_LENGTH) {\n', '    if (0) {\n',
             'status block of the wrong length taken'),
            (bulk, 'MSD_BULK_SOURCE',
             '        oserr = __ReceiveStatus(device, &transferCode, &bytesTransferred);\n    }\n', '    }\n',
             'stalled status block not read again'),
            (bulk, 'MSD_BULK_SOURCE',
             '        if (oserr == OS_EINPROGRESS) {\n            device->CommandBlock = NULL;\n',
             '        if (0) {\n            device->CommandBlock = NULL;\n',
             'command block the controller may still read reused'),
            (bulk, 'MSD_BULK_SOURCE',
             '        if (oserr == OS_EINPROGRESS) {\n            device->StatusBlock = NULL;\n',
             '        if (0) {\n            device->StatusBlock = NULL;\n',
             'status block the controller may still write reused'),
            (functions, 'MSD_FUNCTIONS_SOURCE',
             '    device->LastTransfer.Bytes = *bytesTransferredOut;\n', '',
             'bytes of the last answered transfer not recorded'),
            (bulk, 'MSD_BULK_SOURCE',
             '    if ((oserr == OS_ETIMEOUT || oserr == OS_EINPROGRESS) && device->LastTransfer.Stage != NULL) {\n',
             '    if (0) {\n', 'timeout line without the transfer answered before it'),
        ):
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / source.name
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-D{define}="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
