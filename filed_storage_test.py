"""Run filed's actual partition detection on a POSIX host with ASan/UBSan, on
disks with 512-byte and 4096-byte sectors."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LAYOUTS = 'services/filed/storage/layouts/'
SOURCES = [LAYOUTS + 'detect.c', LAYOUTS + 'gpt.c', LAYOUTS + 'mbr.c']

# Each mutation puts a bug back and must make the test fail:
# (source, text, replacement, reason).
MUTATIONS = (
    (LAYOUTS + 'mbr.c',
     'VFSStorageDetectFileSystem(storage, bufferHandle, buffer, &sector)',
     'VFSStorageDetectFileSystem(storage, bufferHandle, buffer, (0 ? &sector : NULL))',
     'null whole-disk sector'),
    (LAYOUTS + 'gpt.c',
     '        tableSector++;\n',
     '',
     'every sector of the GPT table is read from PartitionTableLBA'),
    (LAYOUTS + 'gpt.c',
     '    size_t   sectorSize = storage->Stats.SectorSize;',
     '    size_t   sectorSize = 512;',
     'the GPT table is read in 512-byte sectors'),
    (LAYOUTS + 'gpt.c',
     'i < sectorSize && entriesLeft;',
     'i < sectorSize;',
     'GPT entries past PartitionCount are read'),
    (LAYOUTS + 'gpt.c',
     '(GptPartitionEntry_t*)((uint8_t*)buffer + i);',
     '(GptPartitionEntry_t*)buffer + (i / entrySize);',
     'GPT entries are stepped by 128 bytes whatever their size'),
    (LAYOUTS + 'gpt.c',
     '    if (entrySize < sizeof(GptPartitionEntry_t) || (entrySize & (entrySize - 1)) != 0 ||\n'
     '        entrySize > sectorSize) {',
     '    if (entrySize == 0) {',
     'GPT entries of any size are read'),
    (LAYOUTS + 'gpt.c',
     ' ||\n        entrySize > sectorSize) {',
     ') {',
     'GPT entries larger than a sector are read'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='filed-storage-') as directory:
    includes = ['testing/netadapter/include', 'testing/include', 'services/filed/include',
                'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
                'librt/libgracht/include', 'build/windows/protocols']
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-D_POSIX_C_SOURCE=200809L',
               '-DVALI', '-DTESTING', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
               '-Wno-unused-parameter', '-Wno-sign-compare', '-g',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    command += ['-I' + str(ROOT / path) for path in includes]
    command += [str(ROOT / 'testing/filed_storage_test.c'), str(ROOT / 'librt/libds/guid.c')]
    output = ['-o', directory + '/test']

    def build(replacements=None):
        sources = [(replacements or {}).get(path, str(ROOT / path)) for path in SOURCES]
        subprocess.run(command + sources + output, check=True)

    build()
    subprocess.run([directory + '/test'], check=True, timeout=60)
    if args.mutation_check:
        for path, before, after, reason in MUTATIONS:
            source = (ROOT / path).read_text()
            assert source.count(before) == 1, before
            mutant = Path(directory) / ('mutant_' + Path(path).name)
            mutant.write_text(source.replace(before, after))
            build({path: str(mutant)})
            try:
                result = subprocess.run([directory + '/test'], capture_output=True, text=True, timeout=60)
            except subprocess.TimeoutExpired:
                print('Rejected mutation: %s (the test did not finish)' % reason, flush=True)
                continue
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            failure = next((line for line in (result.stdout + result.stderr).splitlines()
                            if 'Assertion' in line or 'expected' in line or 'Sanitizer' in line),
                           'exit code %d' % result.returncode)
            print('Rejected mutation: %s (%s)' % (reason, failure.strip()), flush=True)
