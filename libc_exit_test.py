"""Test that exit, quick_exit and _Exit log an exit code that processd did not take.

testing/libc_exit_test.c includes librt/libc/stdlib/exit.c and runs on a POSIX host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'librt/libc/stdlib/exit.c'

# Text, replacement and what the mutation breaks.
MUTATIONS = (
    # The old behaviour.
    ('    if (oserr != OS_EOK) {\n        ERROR("exit: ', '    if (0) {\n        ERROR("exit: ',
     'a failed report is not logged'),
    ('    if (oserr != OS_EOK) {\n        ERROR("exit: ', '    if (1) {\n        ERROR("exit: ',
     'every exit writes a line'),
    ('    __report_exit_code(exitCode);\n    ThreadsFastExit(ec);', '    ThreadsFastExit(ec);',
     '_Exit does not report its code'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-libc-exit-') as directory:
    output = Path(directory)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-DNDEBUG', '-D__time64_t=int64_t', '-w', '-ffunction-sections',
             '-fdata-sections', '-Wl,--gc-sections', '-fsanitize=undefined', '-fno-sanitize-recover=all', '-g']
    flags += ['-D%s=vali_%s' % (name, name) for name in
              ('exit', 'quick_exit', '_Exit', 'atexit', 'at_quick_exit')]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/stdlib', 'librt/libc/include', 'librt/libos/include', 'librt/libds/include')]

    def run(source):
        subprocess.run(flags + ['-DEXIT_SOURCE="%s"' % source, str(ROOT / 'testing/libc_exit_test.c'),
                                str(ROOT / 'librt/libds/hashtable.c'), str(ROOT / 'librt/libds/list.c'),
                                '-o', str(output / 'test')], check=True)
        return subprocess.run([str(output / 'test')], capture_output=True, text=True, timeout=60)

    result = run(SOURCE)
    print(result.stdout, end='')
    if result.returncode != 0:
        raise SystemExit(result.stderr or 'the test failed')
    if args.mutation_check:
        for before, after, reason in MUTATIONS:
            text = SOURCE.read_text()
            assert text.count(before) == 1, reason
            mutant = output / 'exit.c'
            mutant.write_text(text.replace(before, after))
            if run(mutant).returncode == 0:
                raise RuntimeError('Undetected mutation: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
