"""Run the Sleep and Time system call host test (time_sleep_test.c) with host Clang.

Set CC to the compiler. --mutation-check changes kernel/api/time.c in
ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kernel/api/time.c'

MUTATIONS = (
    ('        OSTimestampSubtract(&remaining, &deadlineCopy, &now);',
     '        OSTimestampSubtract(&remaining, &now, &deadlineCopy);',
     'the remaining time computed as now minus the deadline'),
    ('    if (OSTimestampCompare(&now, &deadlineCopy) >= 0) {', '    if (0) {',
     'a negative remaining time after the deadline'),
    ('    oserr = SchedulerSleep(&deadlineCopy);', '    oserr = SchedulerSleep(deadline);',
     'the scheduler reads the deadline from user memory'),
    ('            SystemTimerGetMonotonicTime(time);', '            SystemTimerGetWallClockTime(time);',
     'the monotonic time read from the wall clock'),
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
    test = str(ROOT / 'testing/time_sleep_test.c')
    with tempfile.TemporaryDirectory(prefix='vali-time-sleep-') as directory:
        output = Path(directory)
        subprocess.run(flags + [test, '-o', str(output / 'test')], check=True)
        subprocess.run([str(output / 'test')], check=True)
        if not args.mutation_check:
            return
        rejected = 0
        for before, after, reason in MUTATIONS:
            text = SOURCE.read_text()
            assert text.count(before) == 1, reason
            mutant = output / 'time.c'
            mutant.write_text(text.replace(before, after))
            subprocess.run(flags + [f'-DTIME_SOURCE="{mutant.as_posix()}"', test, '-o', str(output / 'mutant')],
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
