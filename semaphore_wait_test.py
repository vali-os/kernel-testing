"""Run the SemaphoreWait host test (semaphore_wait_test.c) with host Clang.

Set CC to the compiler. --mutation-check changes kernel/sync/semaphore.c in
ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kernel/sync/semaphore.c'

MUTATIONS = (
    ('            if (status == OS_ETIMEOUT) {\n                return OS_ETIMEOUT;\n            }\n', '',
     'a timeout waits again'),
    ('                return OS_ETIMEOUT;', '                break;',
     'a timeout takes a unit that is not free'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
             '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
             '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined']
    if os.name != 'nt':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include'):
        flags += ['-I', str(ROOT / include)]
    test = str(ROOT / 'testing/semaphore_wait_test.c')
    with tempfile.TemporaryDirectory(prefix='vali-semaphore-wait-') as directory:
        output = Path(directory)
        subprocess.run(flags + [test, '-o', str(output / 'test')], check=True)
        subprocess.run([str(output / 'test')], check=True)
        if not args.mutation_check:
            return
        rejected = 0
        for before, after, reason in MUTATIONS:
            text = SOURCE.read_text()
            assert text.count(before) == 1, reason
            mutant = output / 'semaphore.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(flags + [f'-DSEMAPHORE_SOURCE="{mutant.as_posix()}"', test, '-o', str(output / 'mutant')],
                           check=True)
            try:
                result = subprocess.run([str(output / 'mutant')], capture_output=True, timeout=10)
                caught = result.returncode != 0
            except subprocess.TimeoutExpired:
                caught = True
            if not caught:
                raise RuntimeError('Undetected regression: ' + reason)
            rejected += 1
            print('Rejected mutation: ' + reason, flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
