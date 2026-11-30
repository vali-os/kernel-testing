"""Build the TESTING form of librt/libos/include/os/tls.h with warnings as errors.

Host tests compile os/tls.h with TESTING defined. There, TLS_READ returns the
slot offset and TLS_WRITE drops the value. The test builds a small program with
every host compiler it finds (gcc and clang) using -Wall -Wextra -Werror, and
runs it.

With --mutation-check it puts back the old TLS_WRITE, which assigned to the
value argument. GCC 16 rejects that with -Wunused-but-set-parameter. Older
compilers accept it, so the mutation is only checked with GCC 16 or newer.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'librt/libos/include/os/tls.h'
SOURCE = ROOT / 'testing/tls_host_header_test.c'
FIXED_WRITE = '#define TLS_WRITE(offset, value) ((void)(offset), (void)(value))'
OLD_WRITE = '#define TLS_WRITE(offset, value) (value = offset)'

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()


def build(compiler, include, binary):
    command = [compiler, '-std=gnu11', '-DTESTING', '-DVALI', '-DSERVICEAPI=static inline',
               '-DSERVICEABI=', '-Wall', '-Wextra', '-Werror', '-I' + str(include),
               '-I' + str(ROOT / 'librt/libc/include'), str(SOURCE), '-o', str(binary)]
    return subprocess.run(command, capture_output=True, text=True)


def gcc_major(compiler):
    result = subprocess.run([compiler, '-dumpversion'], capture_output=True, text=True, check=True)
    return int(result.stdout.strip().split('.')[0])


compilers = [name for name in ('gcc', 'clang') if shutil.which(name)]
if not compilers:
    raise RuntimeError('No host compiler found (gcc or clang)')

with tempfile.TemporaryDirectory(prefix='vali-tls-header-') as directory:
    output = Path(directory)
    for compiler in compilers:
        binary = output / ('tls-' + compiler)
        result = build(compiler, ROOT / 'librt/libos/include', binary)
        if result.returncode != 0:
            raise RuntimeError(f'{compiler} failed to build os/tls.h:\n{result.stderr}')
        subprocess.run([str(binary)], check=True)
        print(f'os/tls.h TESTING form: built and ran with {compiler}')

    if args.mutation_check:
        header = HEADER.read_text()
        assert header.count(FIXED_WRITE) == 1
        mutant = output / 'include'
        shutil.copytree(ROOT / 'librt/libos/include', mutant)
        (mutant / 'os/tls.h').write_text(header.replace(FIXED_WRITE, OLD_WRITE))
        if 'gcc' in compilers and gcc_major('gcc') >= 16:
            result = build('gcc', mutant, output / 'tls-mutant')
            if result.returncode == 0:
                raise RuntimeError('Undetected TLS_WRITE mutation: gcc accepted the old macro')
            print('Rejected TLS_WRITE mutation: gcc refuses the old macro')
        else:
            print('TLS_WRITE mutation not checked: it needs gcc 16 or newer')
