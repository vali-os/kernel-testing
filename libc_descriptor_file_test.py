"""Test the uses that the file calls and the short lookups of libc take.

The test runs twice: under ASan/UBSan with leak checks, and under TSan when the
compiler supports it. It also fails when a source outside the start-up code calls
stdio_handle_get, which takes no use. --mutation-check leaves each
stdio_handle_release of the sources out once and doubles it once, takes the use
away from each call, holds the use of each call that needs only an ID over its
wait, and builds the mistakes listed below.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

from libc_descriptor_runner import (CHECK, CORE, FREED, GET_DECLARATION, LIBC, RELEASE, ROOT,
                                    build, reject, release_mutations, run_sanitizers)

PASSED = ('descriptor files: transfers, append, filed requests, refused calls, lookups and '
          'standard streams passed')
FILE = '../libos/services/file.c'
WRITE = 'io/write.c'
MAP = 'compat/mman.c'
CALL_SOURCES = ('io/read.c', WRITE, 'io/ioctl.c', 'io/chsize.c', 'io/isatty.c', 'io/marktty.c',
                'io/dup.c', 'stdio/fseek.c', 'stdio/fgetwc.c', 'stdio/fputwc.c', 'stdio/ungetwc.c',
                'inet/socketatmark.c', FILE, MAP)
SOURCES = CALL_SOURCES + ('io/open.c', 'io/close.c', 'stdio/core/file_stream.c', 'stdio/core/utils.c',
                          'stdio/fopen.c', 'stdio/fclose.c', 'stdio/fflush.c', 'stdio/ftell.c', 'stdio/fgetc.c',
                          'stdio/fwrite.c', 'stdio/ungetc.c', 'stdio/clearerr.c', '../libds/list.c')

# The only files that may name stdio_handle_get. The start-up code runs before the
# process has a second thread.
START_UP = {'librt/libc/stdio/core/' + name for name in ('core.c', 'import.c', 'private.h')}
# Names that are gone.
REMOVED = re.compile(r'\b(stdio_handle_delete|stdio_get_handles|IODescriptors)\b')
LOOKUP = re.compile(r'\bstdio_handle_get\b')
SEARCHED = ('librt/libc', 'librt/libos', 'librt/libcrt', 'librt/libddk', 'librt/libds', 'librt/libgracht',
            'librt/mesa/src/vali', 'librt/mesa/src/broadcom/vali', 'services', 'modules', 'apps',
            'testing/modules', 'testing/target', 'tools')

SEEK = '        oserr = handle->Ops->seek(handle, SEEK_END, 0, &position);\n'

# Name, source, failures, anchor and replacement.
MUTATIONS = (
    ('append seeks through the number', WRITE, (CHECK,), SEEK,
     '        oserr = lseeki64(fd, 0, SEEK_END) == -1 ? OS_EUNKNOWN : OS_EOK;\n'),
    ('append does not seek', WRITE, (CHECK,), SEEK, '        oserr = OS_EOK;\n'),
    ('failed seek of an append is not logged', WRITE, (CHECK,),
     '            WARNING("write: seeking to the end of descriptor %i failed: %u", fd, oserr);\n', ''),
    ('GetNativeHandle without a use', CORE, (FREED,),
     '    stdio_handle_t* handle = stdio_handle_acquire(iod);\n    uuid_t          id;\n',
     '    stdio_handle_t* handle = stdio_handle_get(iod);\n    uuid_t          id;\n'),
    ('GetNativeHandle keeps its use', CORE, (CHECK,),
     '    id = handle->OSHandle.ID;\n    stdio_handle_release(handle);\n', '    id = handle->OSHandle.ID;\n'),
    ('standard stream without a use', CORE, (FREED,),
     'stdio_handle_t* handle = stdio_handle_acquire(n);', 'stdio_handle_t* handle = stdio_handle_get(n);'),
    ('standard stream keeps its use', CORE, (CHECK,),
     '            stdio_handle_release(handle);\n            return stream;\n', '            return stream;\n'),
    ('buffer size without a use', 'stdio/core/file_stream.c', (FREED,),
     '    handle = stdio_handle_acquire(stream->IOD);\n', '    handle = stdio_handle_get(stream->IOD);\n'),
    ('buffer size keeps its use', 'stdio/core/file_stream.c', (CHECK,),
     '    signature = stdio_handle_signature(handle);\n    stdio_handle_release(handle);\n',
     '    signature = stdio_handle_signature(handle);\n'),
)

# A copy of the ID or of the OS handle, and the release that follows it.
COPY = re.compile(r'(    \w+ = handle->OSHandle(?:\.ID)?;\n)(    stdio_handle_release\(handle\);\n)')
HOLD = '''
static void __hold_end(stdio_handle_t** handle) { stdio_handle_release(*handle); }
'''


def check_lookups():
    """Fails on a call of stdio_handle_get outside the start-up code, and on a use of
    a removed name. Returns the number of files that were searched."""
    count = 0
    for directory in SEARCHED:
        for path in sorted((ROOT / directory).rglob('*')):
            if path.suffix not in ('.c', '.h', '.cpp', '.inc') or not path.is_file():
                continue
            count += 1
            name = str(path.relative_to(ROOT))
            text = path.read_text(errors='replace')
            if LOOKUP.search(text) and name not in START_UP:
                raise RuntimeError('%s uses stdio_handle_get, which takes no use on the handle. '
                                   'Use stdio_handle_acquire.' % name)
            removed = REMOVED.search(text)
            if removed:
                raise RuntimeError('%s uses %s, which does not exist any more' % (name, removed.group(1)))
    return count


def mutations():
    """Yields the name, source path, text and allowed failures."""
    yield from release_mutations(CALL_SOURCES)

    # Every lookup of these sources without its use.
    for path in CALL_SOURCES:
        source = (LIBC / path).read_text()
        lookups = list(re.finditer(r'stdio_handle_acquire\(', source))
        assert lookups, path
        for index, match in enumerate(lookups):
            # The function ends at the next line with only a closing brace.
            end = source.index('\n}\n', match.start())
            body = source[match.end():end]
            body = RELEASE.sub('', body)
            text = source[:match.start()] + 'stdio_handle_get(' + body + source[end:]
            yield ('lookup %d of %s without a use' % (index + 1, path), path,
                   GET_DECLARATION + text, (FREED,))

    for path in (FILE, MAP):
        source = (LIBC / path).read_text()
        copies = list(COPY.finditer(source))
        assert len(copies) == (6 if path == FILE else 1), path
        last = [include.end() for include in re.finditer(r'^#include .*\n', source, re.MULTILINE)][-1]
        for index, match in enumerate(copies):
            held = (source[:last] + HOLD + source[last:match.start(2)] +
                    '    __attribute__((cleanup(__hold_end))) stdio_handle_t* held = handle;\n' +
                    source[match.end(2):])
            yield ('use held over the wait, call %d of %s' % (index + 1, path), path, held, (CHECK,))

    for name, path, expected, anchor, replacement in MUTATIONS:
        source = (LIBC / path).read_text()
        assert source.count(anchor) == 1, name
        yield name, path, source.replace(anchor, replacement), expected


def build_test(directory, name, sanitizer, path=None, mutant=None):
    # The test replaces some functions of file.c, and its own object comes first.
    # Without optimization every read of a handle stays in the code. At -O1 clang
    # leaves out the read of the mode in fgetwc, and a missing use is not seen.
    return build(directory, name, 'libc_descriptor_file_test.c', SOURCES, sanitizer, path, mutant,
                 ['-Wl,--allow-multiple-definition', '-O0'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    print('stdio_handle_get: only the start-up code calls it (%d files searched)' % check_lookups())
    with tempfile.TemporaryDirectory(prefix='vali-descriptor-file-') as directory:
        for service in ('file', 'process'):
            subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                            '--service', str(ROOT / 'protocols' / (service + '.gr')), '--out', directory,
                            '--lang-c', '--client'], check=True)
        run_sanitizers(directory, build_test, PASSED)
        if not args.mutation_check:
            return
        for name, path, source, expected in mutations():
            mutant = Path(directory) / ('mutant-' + Path(path).name)
            mutant.write_text(source)
            reject(name, build_test(directory, 'mutant', 'address', path, mutant), expected)


if __name__ == '__main__':
    main()
