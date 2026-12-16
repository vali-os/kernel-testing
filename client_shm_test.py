"""Test ordinary USB client storage on a POSIX host."""
import argparse
import os
import shlex
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='client-shm-') as directory:
    # Generate the headers used by the real client code in this test's directory.
    for service in ('device', 'file', 'process', 'storage', 'contracts/filesystem',
                    'contracts/usbhost', 'contracts/usbhub', 'contracts/storage'):
        subprocess.run([
            'python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
            '--service', str(ROOT / 'protocols' / (service + '.gr')),
            '--out', directory, '--lang-c', '--client', '--server',
        ], check=True)
    # Keep host standard headers while using the actual target declarations.
    (Path(directory) / 'internal').mkdir()
    (Path(directory) / 'internal/_utils.h').write_text(
        (ROOT / 'librt/libc/include/internal/_utils.h').read_text())
    includes = ['testing/netadapter/include', 'testing/include', 'modules/storage/sata',
                'librt/libos/include', 'librt/libgracht/include',
                'librt/libddk/include', 'librt/libds/include', 'librt/libusb/include']
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
               '-DVALI', '-DTESTING', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
               '-Wno-unused-parameter', '-Wno-sign-compare', '-ffunction-sections', '-fdata-sections']
    command += ['-I' + directory] + ['-I' + str(ROOT / path) for path in includes]
    command += [str(ROOT / 'testing/client_shm_test.c'), str(ROOT / 'librt/libds/list.c'),
                '-Wl,--gc-sections', '-o', directory + '/test']
    command += shlex.split(os.environ.get('CLIENT_SHM_TEST_CFLAGS', ''))
    subprocess.run(command, check=True)
    subprocess.run([directory + '/test'], check=True)
    if args.mutation_check:
        # The IDE driver was removed, so the USB pool cleanup is the mutation target.
        source = (ROOT / 'librt/libusb/functions.c').read_text()
        anchor = 'if (oserr != OS_EOK) {\n        OSHandleDestroy(&g_shmHandle);'
        assert anchor in source
        mutant = Path(directory) / 'usb-mutant.c'
        mutant.write_text(source.replace(anchor, anchor.replace('!=', '==')))
        subprocess.run(command + [f'-DUSB_SOURCE="{mutant}"'], check=True)
        if subprocess.run([directory + '/test']).returncode == 0:
            raise RuntimeError('Undetected regression: inverted pool cleanup')
        print('Rejected inverted pool-cleanup mutation', flush=True)
        # A second alternate setting must grow the settings of its own interface.
        anchor = '                currentInterface->settings_count = newCount;\n'
        assert anchor in source
        mutant.write_text(source.replace(anchor, ''))
        subprocess.run(command + [f'-DUSB_SOURCE="{mutant}"'], check=True)
        if subprocess.run([directory + '/test']).returncode == 0:
            raise RuntimeError('Undetected regression: alternate setting not counted')
        print('Rejected uncounted alternate-setting mutation', flush=True)
