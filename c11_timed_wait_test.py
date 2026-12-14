"""Run the C11 timed wait host test (c11_timed_wait_test.c) with host Clang.

The test builds librt/libc/threads/timed.c with the Vali C library headers
and fake clocks and usched waits. Set CC to the compiler. --mutation-check
changes timed.c in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'librt/libc/threads/timed.c'

MUTATIONS = (
    ('    return __to_thrd_error(usched_cnd_timedwait(cond, mutex, &deadline));',
     '    return __to_thrd_error(usched_cnd_timedwait(cond, mutex, time_point));',
     'the TIME_UTC deadline passed to usched as it is'),
    ('    if (utcDeadline->tv_sec < utcNow.tv_sec ||', '    if (0 &&',
     'a deadline in the past wraps around'),
    ('    if (seconds > (time_t)INT64_MAX - monotonicNow.tv_sec - carry) {', '    if (0) {',
     'a far deadline overflows'),
    ('    if (timespec_get(&utcNow, TIME_UTC) != TIME_UTC) {\n        return -1;\n    }\n',
     '    (void)timespec_get(&utcNow, TIME_UTC);\n',
     'a failed clock read is ignored'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
             '-D__time64_t=int64_t', '-Wno-macro-redefined', '-Wall', '-Wextra', '-Werror',
             '-I', str(ROOT / 'librt/libc/include'), '-I', str(ROOT / 'librt/libos/include')]
    if os.name != 'nt':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    test = str(ROOT / 'testing/c11_timed_wait_test.c')
    with tempfile.TemporaryDirectory(prefix='vali-c11-timed-wait-') as directory:
        output = Path(directory)
        subprocess.run(flags + [test, '-o', str(output / 'test')], check=True)
        subprocess.run([str(output / 'test')], check=True)
        if not args.mutation_check:
            return
        rejected = 0
        for before, after, reason in MUTATIONS:
            text = SOURCE.read_text()
            assert text.count(before) == 1, reason
            mutant = output / 'timed.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(flags + ['-Wno-unused-variable', '-Wno-unused-but-set-variable',
                                    f'-DTIMED_SOURCE="{mutant.as_posix()}"', test, '-o', str(output / 'mutant')],
                           check=True)
            if subprocess.run([str(output / 'mutant')], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            rejected += 1
            print('Rejected mutation: ' + reason, flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
