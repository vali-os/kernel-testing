"""Test who frees a FILE of libc, and the walks over its descriptor table.

The test runs twice: under ASan/UBSan with leak checks, and under TSan when the
compiler supports it. --mutation-check leaves each stdio_handle_release of the
sources out once and doubles it once, and builds the mistakes listed below.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

from libc_descriptor_runner import (CHECK, CORE, FREED, LEAK, LIBC, ROOT, build, reject,
                                    release_mutations, run_sanitizers)

PASSED = 'descriptor streams: fclose, freopen, memory streams, ungetc, flush, exit and export passed'
CLOSE = 'stdio/fclose.c'
FLUSH = 'stdio/core/file_stream.c'
EXPORT = 'stdio/core/export.c'
REOPEN = 'stdio/freopen.c'
UNGETC = 'stdio/ungetc.c'
RELEASE_SOURCES = (CLOSE, FLUSH, EXPORT, REOPEN, 'stdio/fopen.c')
SOURCES = RELEASE_SOURCES + ('stdio/fflush.c', 'stdio/setvbuf.c', 'stdio/fseek.c', 'stdio/ftell.c', 'stdio/fgetc.c',
                             'stdio/fputc.c', UNGETC, 'stdio/clearerr.c', 'stdio/fileno.c', 'stdio/fmem.c', 'stdio/memstream.c',
                             'stdio/core/utils.c', 'io/open.c', 'io/close.c')

# Name, source, failures, anchor and replacement.
MUTATIONS = (
    ('fclose frees the stream at once', CLOSE, (FREED,),
     '    attached = stdio_handle_stream(handle) == stream;\n', '    attached = false;\n'),
    ('fclose marks nothing', CLOSE, (LEAK, CHECK), '        stream->Flags |= _IOCLOSED;\n', ''),
    ('fclose closes a closed stream again', CLOSE, (FREED, CHECK),
     '    if (stream->Flags & _IOCLOSED) {\n', '    if (false) {\n'),
    ('stream lock released after the use', CLOSE, (FREED,),
     '    funlockfile(stream);\n\n    // A stream without a handle',
     '    if (attached) {\n        int status = stdio_handle_close(handle);\n        funlockfile(stream);\n'
     '        return status;\n    }\n    funlockfile(stream);\n\n    // A stream without a handle'),
    ('clean up leaks a closed stream', CORE, (LEAK,),
     '        stdio_stream_delete(handle->Stream);\n', ''),
    ('clean up frees a stream of the program', CORE, (FREED,),
     '    if (handle->Stream != NULL && (handle->Stream->Flags & _IOCLOSED)) {\n',
     '    if (handle->Stream != NULL) {\n'),
    ('failed close keeps the freed stream', CORE, (FREED, CHECK),
     '            __descriptor_free_stream(handle);\n            atomic_store(&handle->Uses, 1);\n',
     '            FILE* stream = handle->Stream;\n            __descriptor_free_stream(handle);\n'
     '            handle->Stream = stream;\n            atomic_store(&handle->Uses, 1);\n'),
    ('walk of the exit without a use', CORE, (FREED,),
     '    atomic_fetch_add(&entry->handle->Uses, 1);\n', ''),
    ('search without a use', CORE, (FREED,),
     '        atomic_fetch_add(&context.handle->Uses, 1);\n', ''),
    ('exit closes by number', CORE, (CHECK,),
     '        status = stdio_handle_close(handle);\n',
     '        stdio_handle_release(handle);\n        status = close(iod);\n'),
    ('exit closes a stream by number', CLOSE, (CHECK, FREED),
     '    flockfile(stream);\n\n    // Lost data is logged.',
     '    int iod = stream->IOD;\n    stdio_handle_release(handle);\n    flockfile(stream);\n'
     '    handle = stdio_handle_acquire(iod);\n\n    // Lost data is logged.'),
    ('fclose keeps a stream that it cannot write', CLOSE, (CHECK, LEAK),
     '        (void)__close_locked_stream(stream, handle);\n',
     '        funlockfile(stream);\n        stdio_handle_release(handle);\n'),
    ('exit logs lost data as an open descriptor', CLOSE, (CHECK,),
     '    (void)__write_last_data(stream);\n',
     '    if (__write_last_data(stream)) {\n        (void)__close_locked_stream(stream, handle);\n'
     '        return EOF;\n    }\n'),
    ('exit logs a descriptor that is closed already', CORE, (CHECK,),
     '    if (status != 0 && errno != EBADFD) {\n', '    if (status != 0) {\n'),
    ('selection of the export without a use', EXPORT, (FREED,),
     '        atomic_fetch_add(&handle->Uses, 1);\n', ''),
    ('export gives its uses back before it is done', EXPORT, (FREED,),
     '    // Build the complete selection before creating any token.\n',
     '    for (int j = 0; j < INTERNAL_MAXFILES; j++) {\n        stdio_handle_release(selected[j]);\n    }\n'),
    ('freopen loses unwritten data', REOPEN, (CHECK,),
     '\tif ((stream->Flags & _IOMOD) && fflush(stream)) {\n', '\tif (false) {\n'),
    ('freopen leaks the old buffer', REOPEN, (LEAK,),
     '\t\tif (stream->Flags & _IOMYBUF) {\n', '\t\tif (false) {\n'),
    ('freopen frees the buffer of the program', REOPEN, (FREED,),
     '\t\tif (stream->Flags & _IOMYBUF) {\n', '\t\tif (stream->Base != NULL) {\n'),
    ('failed freopen keeps the old number', REOPEN, (CHECK,), '\t\tstream->IOD = -1;\n', ''),
    ('failed freopen keeps the stream open', REOPEN, (CHECK,),
     '\t\tstream->Flags &= ~(_IORW | _IOAPPEND | _IOMOD);\n', ''),
    ('failed freopen keeps unwritten data', REOPEN, (CHECK, LEAK),
     '~(_IORW | _IOAPPEND | _IOMOD)', '~(_IORW | _IOAPPEND)'),
    ('freopen ignores the mode', REOPEN, (CHECK,), '_fstreamflags(flags), _IOFBF', '_IORW, _IOFBF'),
    ('ungetc keeps the stream lock', UNGETC, (CHECK,),
     '    funlockfile(file);\n    return (unsigned char)character;', '    return (unsigned char)character;'),
    ('freopen leaves the stream with the old handle', REOPEN, (FREED, CHECK),
     '\t\t\t\tstdio_handle_set_stream(handle, NULL);\n', '\t\t\t\t(void)handle;\n'),
)


def build_test(directory, name, sanitizer, path=None, mutant=None):
    return build(directory, name, 'libc_descriptor_stream_test.c', SOURCES, sanitizer, path, mutant)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-descriptor-stream-') as directory:
        # The export writes the inheritance block of the process protocol.
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols/process.gr'), '--out', directory,
                        '--lang-c', '--client'], check=True)
        run_sanitizers(directory, build_test, PASSED)
        if not args.mutation_check:
            return

        mutations = list(release_mutations(RELEASE_SOURCES))
        for name, path, expected, anchor, replacement in MUTATIONS:
            source = (LIBC / path).read_text()
            assert source.count(anchor) == 1, name
            mutations.append((name, path, source.replace(anchor, replacement), expected))
        for name, path, source, expected in mutations:
            mutant = Path(directory) / ('mutant-' + Path(path).name)
            mutant.write_text(source)
            reject(name, build_test(directory, 'mutant', 'address', path, mutant), expected)


if __name__ == '__main__':
    main()
