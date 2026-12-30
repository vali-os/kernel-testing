"""Shared build and mutation code of the NVMe host test runners.

Each NVMe host test is one C file that includes the production sources of
modules/storage/nvme through defines (NVME_<NAME>_SOURCE). A mutation puts a
plausible mistake into a copy of one source, builds the test against the copy
and must make the test fail. The runners call run() with their test file and
their mutations.

Mutations are tuples (file, define that names the source, reason, text,
replacement). The text must appear exactly once in the source.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
NVME = ROOT / 'modules/storage/nvme'

# Protocols whose generated headers the NVMe sources include, directly or
# through the DDK storage helper.
PROTOCOLS = ('process', 'storage', 'contracts/storage')


def generate_protocols(output):
    """Generate the C client and server code of PROTOCOLS into output/protocols."""
    directory = output / 'protocols'
    directory.mkdir()
    for protocol in PROTOCOLS:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (protocol + '.gr')),
                        '--out', str(directory), '--lang-c', '--client', '--server'],
                       check=True, stdout=subprocess.DEVNULL)
    return directory


def run(prefix, test_source, mutations, mutation_check, extra_sources=(), protocols=False, prepare=None,
        includes=()):
    """Build and run test_source, then each mutation when mutation_check is set.

    extra_sources are more files to compile and link, relative to the
    repository root. includes are directories, relative to the repository
    root, that come first on the include path, for header stand-ins.
    protocols adds the generated protocol headers. prepare,
    when given, is called as prepare(name, source, before) for a mutation and
    returns the mutant source text, for mutations that cannot be a plain text
    replacement. It returns None to use the replacement.
    """
    with tempfile.TemporaryDirectory(prefix=prefix) as directory:
        output = Path(directory)
        command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DMOLLENOS', '-DTESTING',
                   '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-D_POSIX_C_SOURCE=200809L',
                   '-D_ISOC11_SOURCE', '-fms-extensions', '-Wall', '-Wextra', '-Werror',
                   '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-sign-compare', '-g',
                   '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        command += ['-I' + str(ROOT / path) for path in includes] + ['-I' + str(NVME)]
        command += ['-I' + str(ROOT / path) for path in
                    ('testing/include', 'librt/libos/include', 'librt/libddk/system/include',
                     'librt/libddk/storage/include', 'librt/libds/include',
                     'librt/libgracht/include')]
        if protocols:
            command += ['-isystem', str(generate_protocols(output))]
        command += ['-idirafter', str(ROOT / 'librt/libc/include')]
        binary = str(output / 'test')
        command += [str(ROOT / test_source)] + [str(ROOT / path) for path in extra_sources] + ['-o', binary]
        subprocess.run(command, check=True)
        subprocess.run([binary], check=True)
        if not mutation_check:
            return
        for name, define, reason, before, after in mutations:
            source = (NVME / name).read_text()
            mutant_text = prepare(name, source, before) if prepare else None
            if mutant_text is None:
                assert source.count(before) == 1, reason
                mutant_text = source.replace(before, after)
            mutant = output / name
            mutant.write_text(mutant_text)
            subprocess.run(command + [f'-D{define}="{mutant}"'], check=True)
            result = subprocess.run([binary], capture_output=True, text=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
