"""Test the use count of libc's descriptor handles on a POSIX host.

The test runs twice: under ASan/UBSan with leak checks, and under TSan when the
compiler supports it. --mutation-check also builds copies of the libc sources
with one known mistake each. Every copy must fail at a check of the test, at a
use after free or at a leak. libc_descriptor_table_test.py looks for a missing lock.
"""
import argparse
from pathlib import Path
import tempfile

from libc_descriptor_runner import (CHECK, CORE, FREED, LEAK, LIBC, build, reject,
                                    run_sanitizers)

PASSED = 'descriptor uses: close alone, with users, twice and failed, creators and threads passed'
# Built next to the test. core.c is included by the test itself.
SOURCES = ('io/close.c', 'io/open.c', 'io/pipe.c', 'io/dup.c', 'compat/event.c',
           'compat/ioset.c', 'os/ipc.c', 'inet/socket.c', 'inet/accept.c',
           'stdio/fmem.c', 'stdio/memstream.c', 'stdio/core/utils.c')

ACQUIRE = '    spinlock_acquire(&g_stdioObjectsLock);\n'
RELEASE = '    spinlock_release(&g_stdioObjectsLock);\n'
TAKE = '        atomic_fetch_add(&handle->Uses, 1);\n'
REMOVE = ('    entry = hashtable_get(&g_stdioObjects, &key);\n'
          '    if (entry != NULL && (expected == NULL || entry->handle == expected)) {\n'
          '        handle = entry->handle;\n'
          '        hashtable_remove(&g_stdioObjects, &key);\n    }\n')
OTHERS = ('    if (atomic_fetch_sub(&handle->Uses, uses) != uses) {\n'
          '        stdio_bitmap_free(iod);\n        return 0;\n    }\n')
PUT_BACK = ('            if (__descriptor_store(handle) == 0) {\n'
            '                return OsErrToErrNo(oserr);\n            }\n')


def creator(path, variable):
    """Returns the mutation of a creator that keeps its use."""
    return ('%s keeps the use of the creator' % path, path, CHECK,
            '    stdio_handle_release(%s);\n' % variable, '')


# Name, source, failure, anchor and replacement.
MUTATIONS = (
    ('lookup without a use', CORE, FREED, TAKE, ''),
    ('use taken after the lock is released', CORE, FREED,
     TAKE + '    }\n' + RELEASE,
     '    }\n' + RELEASE + '    if (handle != NULL) {\n' + TAKE + '    }\n'),
    ('release that gives nothing back', CORE, CHECK,
     'handle == NULL || atomic_fetch_sub(&handle->Uses, 1) != 1',
     'handle == NULL || atomic_load(&handle->Uses) != 0'),
    ('close cleans up while others use the handle', CORE, FREED, OTHERS,
     '    (void)atomic_fetch_sub(&handle->Uses, uses);\n'),
    ('close keeps the number while others use the handle', CORE, CHECK, OTHERS,
     OTHERS.replace('        stdio_bitmap_free(iod);\n', '')),
    ('number freed before the entry is removed', CORE, CHECK, ACQUIRE + REMOVE,
     '    stdio_bitmap_free(iod);\n' + ACQUIRE + REMOVE),
    ('number freed before the clean up', CORE, CHECK, OTHERS,
     OTHERS + '    stdio_bitmap_free(iod);\n'),
    ('both closers win', CORE, FREED,
     '        hashtable_remove(&g_stdioObjects, &key);\n', ''),
    ('close by handle closes a reused number', CORE, CHECK,
     '(expected == NULL || entry->handle == expected)', '(expected == NULL || expected != NULL)'),
    ('close by handle keeps the use of the caller', CORE, CHECK,
     '    return __descriptor_close(handle, 2);\n', '    return __descriptor_close(handle, 1);\n'),
    ('failed close by handle keeps the use of the caller', CORE, CHECK,
     '        stdio_handle_release(handle);\n        _set_errno(EBADFD);\n',
     '        _set_errno(EBADFD);\n'),
    ('failed release not put back', CORE, CHECK, PUT_BACK, ''),
    ('entry put back without a use', CORE, CHECK,
     '            atomic_store(&handle->Uses, 1);\n', ''),
    ('failed put back reported as success', CORE, CHECK,
     '    return oserr == OS_EOK ? 0 : OsErrToErrNo(oserr);\n', '    return 0;\n'),
    ('errno lost at the last use', CORE, CHECK, '    _set_errno(error);\n', '    (void)error;\n'),
    ('creator without a use', CORE, FREED,
     '    atomic_init(&handle->Uses, 2);\n', '    atomic_init(&handle->Uses, 1);\n'),
    ('stdin keeps the use of the creator', CORE, CHECK,
     '        stdio_handle_release(stdinHandle);\n', ''),
    ('stdout keeps the use of the creator', CORE, CHECK,
     '        stdio_handle_release(stdoutHandle);\n', ''),
    ('stderr keeps the use of the creator', CORE, CHECK,
     '        stdio_handle_release(stderrHandle);\n', ''),
    creator('io/open.c', 'object'),
    creator('io/pipe.c', 'object'),
    creator('io/dup.c', 'duplicatedObject'),
    creator('compat/event.c', 'object'),
    creator('compat/ioset.c', 'object'),
    creator('os/ipc.c', 'object'),
    creator('inet/socket.c', 'handle'),
    creator('inet/accept.c', 'handle'),
    creator('stdio/fmem.c', 'object'),
    creator('stdio/memstream.c', 'object'),
    ('ipcontext leaks its context', 'os/ipc.c', LEAK,
     '        __ipccontext_delete(handle->OpsContext);\n', ''),
)


def build_test(directory, name, sanitizer, path=None, mutant=None):
    return build(directory, name, 'libc_descriptor_use_test.c', SOURCES, sanitizer, path, mutant)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-descriptor-use-') as directory:
        run_sanitizers(directory, build_test, PASSED)
        if not args.mutation_check:
            return
        for name, path, expected, anchor, replacement in MUTATIONS:
            source = (LIBC / path).read_text()
            assert source.count(anchor) == 1, name
            mutant = Path(directory) / ('mutant-' + Path(path).name)
            mutant.write_text(source.replace(anchor, replacement))
            reject(name, build_test(directory, 'mutant', 'address', path, mutant), (expected,))


if __name__ == '__main__':
    main()
