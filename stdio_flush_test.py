"""Test io_buffer_flush_all with the target headers on a POSIX host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-stdio-flush-') as directory:
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-fms-extensions',
             '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections',
             '-Wl,--gc-sections', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-g']
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include')]
    binary = str(Path(directory) / 'test')
    command = flags + [str(ROOT / 'testing/stdio_flush_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, timeout=30)
    if args.mutation_check:
        source = (ROOT / 'librt/libc/stdio/core/file_stream.c').read_text()
        mutations = (
            # The old check read the flags of every descriptor's stream, also
            # when the descriptor had none.
            ('descriptor without a stream flushed',
             'return handle->Stream != NULL && (handle->Stream->Flags & flags) != 0;',
             'return (handle->Stream->Flags & flags) != 0;'),
            ('file stream gets BUFSIZ',
             '        return FILE_STREAM_BUFFER_SIZE;\n',
             '        return BUFSIZ;\n'),
            ('every stream gets the file size',
             '    return BUFSIZ;\n}\n\nvoid io_buffer_allocate',
             '    return FILE_STREAM_BUFFER_SIZE;\n}\n\nvoid io_buffer_allocate'),
        )
        for index, (name, anchor, replacement) in enumerate(mutations):
            assert source.count(anchor) == 1, name
            mutant = Path(directory) / f'file-stream-mutant-{index}.c'
            mutant.write_text(source.replace(anchor, replacement))
            subprocess.run(command + ['-I' + str(ROOT / 'librt/libc/stdio/core'),
                           f'-DFILE_STREAM_SOURCE="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True, timeout=30).returncode == 0:
                raise RuntimeError(f'Undetected mutation: {name}')
            print(f'Rejected mutation: {name}')
