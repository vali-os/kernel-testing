"""Find code that reads the wall clock where a wait deadline is built.

Every sleep and wait deadline in Vali is a time on the monotonic clock
(TIME_MONOTONIC, OSTimeSource_MONOTONIC). A wall clock time passed as a
deadline is about 8.5e8 seconds ahead of the monotonic clock on AMD64, so the
wait never ends there. On AArch64 both clocks give the same value, so such a
mistake is not seen there at all.

This test lists every read of the wall clock (TIME_UTC, TIME_TAI,
OSTimeSource_UTC and the kernel's SystemTimerGetWallClockTime) in the code
that waits, comments left out. Each read must be in a file of ALLOWED, which
says why that file may read the wall clock. A file of ALLOWED that no longer
reads it is reported too, so the list stays short.

--mutation-check adds a wall clock deadline to the usched delay helper and
removes one entry of ALLOWED, and requires that the test catches both.
"""
import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

# Directories and files that are searched. Third-party code is left out,
# except for the Vali files in Mesa. Host tests under testing/ are left out,
# as they stand in for the clocks themselves.
SEARCHED = (
    'kernel', 'apps', 'modules', 'services',
    'librt/libc', 'librt/libos', 'librt/libddk', 'librt/libds', 'librt/libcrt',
    'librt/libusb', 'librt/libgracht/runtime', 'librt/libgracht/include',
    'librt/libacpi/source/os_specific',
    'librt/mesa/src/broadcom/vali', 'librt/mesa/src/gallium/winsys/v3d/vali',
    'librt/mesa/src/vali',
    'librt/mesa/src/util/vali', 'librt/mesa/src/util/cnd_monotonic_vali.c',
    'testing/target', 'testing/modules',
)

# Each file that may read the wall clock, and why.
ALLOWED = {
    'kernel/components/timer.c': 'defines the wall clock',
    'kernel/include/component/timer.h': 'declares the wall clock',
    'kernel/api/time.c': 'answers OSGetTime(OSTimeSource_UTC), the date',
    'librt/libos/include/os/types/time.h': 'defines OSTimeSource_UTC',
    'librt/libc/include/time.h': 'defines TIME_UTC and TIME_TAI',
    'librt/libc/time/time.c': 'time() returns the date',
    'librt/libc/time/timespec_get.c': 'maps TIME_UTC and TIME_TAI to the wall clock',
    'librt/libc/threads/timed.c': 'turns the TIME_UTC deadline of the C11 timed waits into a monotonic one',
    'librt/libddk/system/utils/time.c': 'sizes its table with the last OSTimeSource value',
    'librt/libgracht/include/thread_api.h': 'gracht deadlines are TIME_UTC on platforms other than Vali',
    'services/filed/vfs/vfs.c': 'file times are dates',
    'services/filed/vfs/memfs.c': 'file times are dates',
    'services/netd/runtime/random.c': 'mixes the date into a random seed',
}

WALL_CLOCK = re.compile(r'\b(TIME_UTC|TIME_TAI|OSTimeSource_UTC|SystemTimerGetWallClockTime)\b')
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/', re.S)
SUFFIXES = {'.c', '.h', '.cpp', '.hpp'}


def read_sources():
    """Return the text of every searched source file, keyed by its path from ROOT."""
    sources = {}
    for entry in SEARCHED:
        path = ROOT / entry
        files = [path] if path.is_file() else sorted(p for p in path.rglob('*') if p.suffix in SUFFIXES)
        for file in files:
            sources[file.relative_to(ROOT).as_posix()] = file.read_text(errors='replace')
    return sources


def check(sources, allowed):
    """Return a list of problems: reads outside allowed, and allowed files without a read."""
    problems = []
    reading = set()
    for path, text in sources.items():
        code = COMMENT.sub(lambda match: '\n' * match.group(0).count('\n'), text)
        for number, line in enumerate(code.splitlines(), 1):
            match = WALL_CLOCK.search(line)
            if match is None:
                continue
            reading.add(path)
            if path not in allowed:
                problems.append(f'{path}:{number}: reads the wall clock ({match[1]}): {line.strip()}')
    for path in sorted(set(allowed) - reading):
        problems.append(f'{path}: listed in ALLOWED but no longer reads the wall clock')
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    sources = read_sources()
    problems = check(sources, ALLOWED)
    for problem in problems:
        print(problem)
    if problems:
        sys.exit(1)
    print(f'Deadline clock: {len(sources)} files searched, the wall clock is read in '
          f'{len(ALLOWED)} allowed files only')
    if not args.mutation_check:
        return

    rejected = 0
    helper = 'librt/libos/uthreads/deadline.c'
    mutant = dict(sources)
    mutant[helper] = sources[helper].replace('TIME_MONOTONIC', 'TIME_UTC')
    assert mutant[helper] != sources[helper]
    if not check(mutant, ALLOWED):
        raise RuntimeError('Undetected regression: the usched delay helper builds a wall clock deadline')
    rejected += 1
    print('Rejected mutation: the usched delay helper builds a wall clock deadline')

    reduced = dict(ALLOWED)
    del reduced['librt/libc/time/timespec_get.c']
    if not check(sources, reduced):
        raise RuntimeError('Undetected regression: a wall clock read outside ALLOWED')
    rejected += 1
    print('Rejected mutation: a wall clock read outside ALLOWED')

    extended = dict(ALLOWED)
    extended['librt/libos/uthreads/deadline.c'] = 'no reason'
    if not check(sources, extended):
        raise RuntimeError('Undetected regression: an entry of ALLOWED without a wall clock read')
    rejected += 1
    print('Rejected mutation: an entry of ALLOWED without a wall clock read')
    print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
