"""Fail the steps in which processd reads a whole file, on a POSIX host with ASan/UBSan.

testing/processd_load_file_test.c is built once with the loader of program images
(pe/cache.c) and once with the loader of symbol maps (debugger/symbol_loader.c).
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IMAGES = 'services/processd/pe/cache.c'
SYMBOLS = 'services/processd/debugger/symbol_loader.c'

# Source, text, replacement and what the mutation breaks.
MUTATIONS = (
    # The old behaviour.
    (IMAGES, '    if (fseek(file, 0, SEEK_END) != 0) {', '    if (fseek(file, 0, SEEK_END) != 0 && false) {',
     'an image whose end cannot be reached is empty'),
    (IMAGES, '    if (fileSize < 0) {', '    if (false) {', 'an image without a size is loaded'),
    (SYMBOLS, '    if (fseek(file, 0, SEEK_END) != 0) {', '    if (fseek(file, 0, SEEK_END) != 0 && false) {',
     'a failed seek in a symbol map counts as an empty map'),
    (SYMBOLS, '    if (fileSize < 0) {', '    if (false) {', 'a symbol map without a size is loaded'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-processd-load-') as directory:
    output = Path(directory)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L',
             '-DVALI', '-DMOLLENOS', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             '-fms-extensions', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
             '-Wno-unused-parameter', '-Wno-sign-compare', '-ffunction-sections', '-fdata-sections',
             '-Wl,--gc-sections', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    flags += ['-I' + str(ROOT / path) for path in
              ('testing/include', 'services/processd/include', 'services/processd/pe',
               'services/processd/debugger', 'librt/libos/include', 'librt/libddk/system/include',
               'librt/libds/include', 'librt/libgracht/include')]
    environment = dict(os.environ)
    # A size of -1 is a request for more memory than there is.
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':allocator_may_return_null=1'

    def run(path, source):
        """Builds the test with source in the place of path. Returns the run."""
        command = flags + [f'-DLOADER_SOURCE="{source}"', str(ROOT / 'testing/processd_load_file_test.c'),
                           '-o', str(output / 'test')]
        if path == IMAGES:
            command.append('-DTEST_IMAGES')
        subprocess.run(command, check=True)
        return subprocess.run([str(output / 'test')], capture_output=True, text=True,
                              env=environment, timeout=60)

    for path in (IMAGES, SYMBOLS):
        result = run(path, ROOT / path)
        print(result.stdout, end='')
        if result.returncode != 0:
            raise SystemExit(result.stderr)
    if args.mutation_check:
        for path, before, after, reason in MUTATIONS:
            text = (ROOT / path).read_text()
            assert text.count(before) == 1, reason
            mutant = output / 'mutant.c'
            mutant.write_text(text.replace(before, after))
            if run(path, mutant).returncode == 0:
                raise RuntimeError('Undetected mutation: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
