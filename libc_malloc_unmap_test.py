"""Check that malloc of the C library gives its memory back one mapping at a time.

testing/libc_malloc_unmap_test.c includes librt/libc/stdlib/malloc.c and runs it
on a POSIX host against a fake kernel. It is built twice, as in the OS and with
the checks that malloc has for its own lists (DEBUG).
With --mutation-check, mutated copies of malloc.c must stop the test at a check
or at an access to a freed page. A mutation that survives, or fails in another
way, fails the run.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'librt/libc/stdlib/malloc.c'
TEST_FILES = ('testing/libc_malloc_unmap_test.c', 'testing/libc_malloc_unmap_host.c')

FIRST_PAGE = '\tif (MemoryQueryAllocation(Ptr, &first) != OS_EOK || first.AllocationSize == 0)\n'
FREED = ' || first.AllocationSize == 0)'
MAPPING_END = '\tpart = first.StartAddress + first.AllocationSize - (uintptr_t)Ptr;\n'
RANGE_END = '\tif (part > Size)\n\t\tpart = Size;\n'
LAST_PAGE = '\tif (MemoryQueryAllocation((char*)Ptr + part - malloc_getpagesize, &last) != OS_EOK)\n\t\treturn 0;\n'
SAME_MAPPING = ('\tif (last.StartAddress != first.StartAddress || last.AllocationSize != first.AllocationSize)\n'
                '\t\treturn 0;\n')
LAST_CHECK = LAST_PAGE + '\t/* A page that is already freed has an AllocationSize of 0. */\n' + SAME_MAPPING
LOOP = '\tfor (offset = 0; offset < Size; offset += part) {\n'
CHECK_BODY = '\t\tpart = mosmap_part(cptr + offset, Size - offset);\n\t\tif (part == 0)\n\t\t\treturn -1;\n'
WALK = LOOP + '\t\toserr_t status;\n'
FREE = '\t\tstatus = MemoryFree(cptr + offset, part);\n'
STATUS = '\t\tif (status != OS_EOK && status != OS_EINCOMPLETE)\n\t\t\tbreak;\n'
RESULT = '\treturn offset == 0 ? -1 : 0;\n'

# What the mutation breaks, the text and its replacement. Every text occurs
# exactly once in malloc.c.
MUTATIONS = (
    # The old behaviour.
    ('the whole range freed with one call', WALK,
     '\treturn MemoryFree(Ptr, Size) == OS_EOK ? 0 : -1;\n' + WALK),
    ('a partial free counted as a failure', STATUS, STATUS.replace(' && status != OS_EINCOMPLETE', '')),
    ('no check of the range', LOOP + CHECK_BODY + '\t}\n', ''),
    ('the result of the check ignored', CHECK_BODY, CHECK_BODY.replace('return -1', 'break')),
    ('only the first mapping checked', CHECK_BODY, CHECK_BODY + '\t\tbreak;\n'),
    ('the status of the first query ignored', FIRST_PAGE,
     '\t(void)MemoryQueryAllocation(Ptr, &first);\n\tif (first.AllocationSize == 0)\n'),
    ('the status of the last query ignored', LAST_PAGE,
     '\t(void)MemoryQueryAllocation((char*)Ptr + part - malloc_getpagesize, &last);\n'),
    ('the last page not checked', LAST_CHECK, ''),
    ('a freed last page accepted', SAME_MAPPING,
     SAME_MAPPING.replace(' || last.AllocationSize != first.AllocationSize', '')),
    ('a freed first page accepted', FREED, ')'),
    ('the first and the last page in different mappings', MAPPING_END + RANGE_END + LAST_CHECK,
     '\tpart = Size;\n' + LAST_PAGE + '\tif (last.AllocationSize == 0)\n\t\treturn 0;\n'
     '\tpart = first.StartAddress + first.AllocationSize - (uintptr_t)Ptr;\n' + RANGE_END),
    ('every page checked', CHECK_BODY, CHECK_BODY + '\t\tpart = malloc_getpagesize;\n'),
    ('the walk stays at the first mapping', WALK, WALK.replace('offset += part', '')),
    ('only the first mapping freed', STATUS, STATUS + '\t\treturn 0;\n'),
    ('a part goes past the end of its mapping', MAPPING_END, '\tpart = Size;\n'),
    ('a part goes past the end of the range', RANGE_END, ''),
    ('a part has the size of its whole mapping', MAPPING_END, '\tpart = first.AllocationSize;\n'),
    ('one page freed per call', FREE, '\t\tpart = malloc_getpagesize;\n' + FREE),
    ('a refusal of the first part reported as success', RESULT, '\treturn 0;\n'),
    ('a refusal behind the first part reported as a failure', RESULT, '\treturn offset < Size ? -1 : 0;\n'),
    ('the walk goes on after a refusal', STATUS, '\t\t(void)status;\n'),
    ('the walk goes on after a refusal behind the first part', STATUS,
     STATUS.replace('break;', '{ if (offset == 0) break; }')),
)


def run(output, source, flags=()):
    """Builds the test with the given malloc.c and returns the finished process."""
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DVALI', '-DTESTING',
               '-DMOLLENOS', '-DUSE_DL_PREFIX', '-DNDEBUG', '-D__time64_t=int64_t', '-w',
               '-ffunction-sections', '-fdata-sections', '-g', '-O1',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *flags]
    includes = ['-I' + str(ROOT / path) for path in
                ('librt/libc/stdlib', 'librt/libc/include', 'librt/libos/include', 'librt/libds/include')]
    test, host = (str(ROOT / path) for path in TEST_FILES)
    subprocess.run(command + includes + ['-DMALLOC_SOURCE="%s"' % source, '-c', test,
                                         '-o', str(output / 'test.o')], check=True)
    # The host file needs the headers of the host.
    subprocess.run([command[0], '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-c', host,
                    '-o', str(output / 'host.o')], check=True)
    subprocess.run([command[0], '-fsanitize=address,undefined', '-Wl,--gc-sections',
                    str(output / 'test.o'), str(output / 'host.o'), '-o', str(output / 'test')], check=True)
    environment = dict(os.environ)
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    return subprocess.run([str(output / 'test')], env=environment, capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-libc-malloc-unmap-') as directory:
        output = Path(directory)
        for flags in ((), ('-DDEBUG=1',)):
            result = run(output, SOURCE, flags)
            print(' '.join(flags) or 'as in the OS', '-', result.stdout, end='')
            if result.returncode != 0:
                raise SystemExit(result.stderr or 'the test failed')
        if not args.mutation_check:
            return

        text = SOURCE.read_text()
        for reason, before, after in MUTATIONS:
            assert text.count(before) == 1, reason
            mutant = output / 'malloc.c'
            mutant.write_text(text.replace(before, after))
            result = run(output, mutant)
            stopped = 'line ' in result.stdout or 'access to a page' in result.stdout
            if result.returncode != -signal.SIGABRT or not stopped:
                raise RuntimeError('Mutation did not fail at a check: %s, exit status %d\n%s%s' %
                                   (reason, result.returncode, result.stdout, result.stderr))
            print('Rejected mutation: %s (%s)' % (reason, result.stdout.strip()), flush=True)
        print('Rejected %d libc malloc unmap mutations' % len(MUTATIONS))


if __name__ == '__main__':
    main()
