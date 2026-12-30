"""Test the standard streams of a process without inherited stdio on a POSIX host.

The "fread" scenario tests what fread returns at the end of a file and after a
failed read. "ungetc" tests which character is read after one was pushed back, and
"fwrite" what fwrite returns after a failed write. "update" reads, writes and seeks
on one stream. "rules" tests rules of the C standard for these calls,
and "memory" the streams of fmemopen.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LIBC = ROOT / 'librt/libc'
PASSED = 'null stdio: write, read, seek, close and exit() without a fault passed'

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()


def run(binary, scenario):
    """Returns True when the scenario ran to the end of the exit handlers."""
    try:
        result = subprocess.run([binary] + scenario, capture_output=True, text=True,
                                timeout=30)
    except subprocess.TimeoutExpired as timeout:
        # A scenario that never ends fails, for example an exit handler that
        # tries the same descriptor for ever.
        return False, subprocess.CompletedProcess(
            timeout.cmd, -1, stdout='', stderr='line 0: timed out after 30 seconds')
    return result.returncode == 0 and PASSED in result.stdout, result


def reason(result):
    """Returns the first failed check or sanitizer report of a failed run."""
    for line in (result.stdout + result.stderr).splitlines():
        if line.startswith('line ') or 'Sanitizer' in line or 'runtime error' in line:
            return line.strip()
    return 'exit code %d' % result.returncode


with tempfile.TemporaryDirectory(prefix='vali-null-stdio-') as directory:
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-fms-extensions',
             '-Wno-macro-redefined', '-Wno-incompatible-library-redeclaration',
             # streamout.c passes &va_list to format_float, which only works on
             # targets where va_list is not an array. The test formats no floats.
             '-Wno-incompatible-pointer-types',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libc/stdio/core')]
    sources = ['stdio/core/iod_bitmap.c', 'stdio/core/file_stream.c',
               'io/close.c', 'io/write.c', 'io/read.c', 'io/dup.c', 'io/chsize.c',
               'io/isatty.c', 'io/marktty.c', 'io/ioctl.c', 'stdio/fseek.c', 'stdio/ftell.c', 'stdio/rewind.c', 'stdio/fgetpos.c',
               'stdio/fsetpos.c', 'stdio/setvbuf.c', 'stdio/fmem.c', 'stdio/core/utils.c', 'stdio/putw.c',
               'stdio/fclose.c', 'stdio/fflush.c', 'stdio/fputc.c', 'stdio/fputs.c',
               'stdio/fwrite.c', 'stdio/fread.c', 'stdio/fgetc.c', 'stdio/feof.c', 'stdio/ferror.c',
               'stdio/ungetwc.c', 'stdio/ungetc.c', 'stdio/clearerr.c',
               'stdlib/wide/wctomb.c',
               'stdio/stream/vfprintf.c', 'stdio/stream/streamout.c']
    binary = str(Path(directory) / 'test')
    command = flags + [str(ROOT / 'testing/libc_null_stdio_test.c')]
    command += [str(LIBC / source) for source in sources]
    command += [str(ROOT / 'librt/libds/hashtable.c'),
                str(ROOT / 'librt/libos/error_codes.c'), '-lm', '-o', binary]
    subprocess.run(command, check=True)
    # Every stream operation followed by exit(), and exit() alone. Calls on a
    # descriptor that is not open. Then exit() with more descriptors open: 13
    # or more made the descriptor table shrink while the exit handler still
    # enumerated it.
    scenarios = {'streams and exit': [], 'exit only': ['exit'],
                 'unknown descriptor': ['bad'], 'fread': ['fread'],
                 'ungetc': ['ungetc'], 'fwrite': ['fwrite'], 'update': ['update'],
                 'rules': ['rules'], 'memory': ['memory'],
                 'exit with a full file': ['exit-full']}
    for count in (0, 12, 13, 30, 60):
        scenarios['exit with %d more' % count] = ['exit', str(count)]
        scenarios['close counts with %d more' % count] = ['count', str(count)]
        scenarios['exit with %d more, no memory' % count] = ['exit-nomem', str(count)]
    # A descriptor whose close fails stays open, and is tried once per pass.
    for count in (0, 30):
        scenarios['exit with %d more and one stuck' % count] = ['exit-stuck', str(count)]
        scenarios['exit with %d more and one stuck, no memory' % count] = [
            'exit-nomem-stuck', str(count)]
    for scenario, arguments in scenarios.items():
        passed, result = run(binary, arguments)
        if not passed:
            print(result.stdout + result.stderr)
            raise RuntimeError('%s: failed with code %d' % (scenario, result.returncode))
        print('%s: %s' % (scenario, result.stdout.strip()))

    if args.mutation_check:
        source = (LIBC / 'stdio/core/core.c').read_text()
        table = 'case NULL_SIGNATURE: return &g_stdioNullOps;'
        written = '    *bytesWritten = length;\n'
        endOfFile = '    *bytesRead = 0;\n    return OS_EOK;\n'
        seek = '    .seek = __null_seek,\n'
        mutations = {
            # The old table: NULL_SIGNATURE descriptors had no operations.
            'NULL_SIGNATURE without operations': source.replace(
                table, 'case NULL_SIGNATURE: return NULL;'),
            'null write reports a short write': source.replace(
                written, '    *bytesWritten = 0;\n'),
            'null write fails': source.replace(
                written, written + '    return OS_EDEVFAULT;\n'),
            'null read fails': source.replace(
                endOfFile, '    *bytesRead = 0;\n    return OS_EDEVFAULT;\n'),
            'null seek missing': source.replace(seek, ''),
        }
        # The exit handler from before the fix closed the descriptors from
        # inside hashtable_enumerate and then cleared the entry. The locks of
        # this test do nothing, so the mutant reaches the freed table instead of
        # waiting for the table lock.
        collect = ('    atomic_fetch_add(&entry->handle->Uses, 1);\n'
                   '    context->handles[context->count++] = entry->handle;\n')
        closeCollected = '        __close_handle(context.handles[i]);\n'
        oldCleanup = source.replace(
            collect, '    atomic_fetch_add(&entry->handle->Uses, 1);\n'
                     '    __close_handle(entry->handle);\n    context->count++;\n'
                     '    ((struct stdio_object_entry*)element)->handle = NULL;\n').replace(
            closeCollected, '')
        withoutList = '        return __close_io_descriptors_without_list(excludeFlags);\n'
        after = 'entry->id <= context->after || '
        exclude = '    return !(excludeFlags && (handle->XTFlags & excludeFlags));\n'
        mutations['no memory, nothing is closed'] = source.replace(
            withoutList, '        return 0;\n')
        mutations['no memory, a failed close is tried again'] = source.replace(after, '')
        mutations['priority descriptors close in the first pass'] = source.replace(
            exclude, '    return 1;\n')
        # Each of these must fail in the one scenario named with it.
        exitOnly = {
            'NULL_SIGNATURE without operations, exit only': (
                mutations['NULL_SIGNATURE without operations'], 'exit only'),
            'the old exit cleanup, 13 more descriptors': (oldCleanup, 'exit with 13 more'),
            'the old exit cleanup, 60 more descriptors': (oldCleanup, 'exit with 60 more'),
        }
        for anchor in (table, written, endOfFile, seek, withoutList, after, exclude,
                       collect, closeCollected):
            assert source.count(anchor) == 1, anchor
        mutant = Path(directory) / 'core-mutant.c'
        for name, body in mutations.items():
            mutant.write_text(body)
            subprocess.run(command + [f'-DSTDIO_CORE_SOURCE="{mutant}"'], check=True)
            for scenario, arguments in scenarios.items():
                passed, result = run(binary, arguments)
                if not passed:
                    break
            if passed:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: %s, %s (%s)' % (name, scenario, reason(result)))

        # Mutations of the other sources: those of fread, ungetc and fwrite, and one
        # for each descriptor check that was missing. They are built in place of the real
        # file.
        others = {}
        writeCheck = ('    if (!handle) {\n        errno = EBADFD;\n        return -1;\n    }\n\n'
                      '    if (!handle->Ops->write) {')
        isattyCheck = '        errno = EBADF;\n        return 0;\n'
        ungetwcCheck = ('    if (!handle) {\n        // The stream\'s descriptor is not open. '
                        'fgetwc reports the same.\n        funlockfile(file);\n'
                        '        _set_errno(EBADFD);\n        return WEOF;\n    }\n\n')
        fill = ('\t\t\tbytesRead = read(stream->IOD, stream->Base, stream->BufferSize);\n'
                '            if (bytesRead > 0) {\n                stream->BytesValid = bytesRead;\n')
        fread = 'stdio/fread.c'
        ungetc = 'stdio/ungetc.c'
        fwrite = 'stdio/fwrite.c'
        room = '        if ((file->Flags & _IOMOD) || file->BytesValid >= file->BufferSize) {\n'
        move = '        memmove(file->Base + 1, file->Base, file->BytesValid);\n        file->BytesValid++;\n'
        clear = '    file->Flags &= ~(_IOEOF);\n'
        writeFailed = '        if (bytesWritten <= 0) {\n            stream->Flags |= _IOERR;\n            break;\n'
        flushFailed = '                return (written - bytesLeft) / size;\n'
        flush = 'stdio/fflush.c'
        seek = 'stdio/fseek.c'
        tell = 'stdio/ftell.c'
        streams = 'stdio/core/file_stream.c'
        inBuffer = ('    if (whence == SEEK_CUR && !(file->Flags & _IOUNGET) && !(appending && (file->Flags & _IOMOD)) &&\n'
                    '        offset >= -(long long)__FILE_BufferPosition(file) &&\n'
                    '        offset <= file->BytesValid - __FILE_BufferPosition(file)) {\n')
        memory = 'stdio/fmem.c'
        zeroRoom = '        if (memoryStream->Length < memoryStream->Capacity) {\n'
        goBack = 'lseeki64(file->IOD, position, SEEK_SET) == -1'
        keep = '            memmove(file->Base, file->Base + written, file->BytesValid);\n'
        for path, anchor, replacement, name in (
                (fread, fill,
                 '\t\t\tint ret = read(stream->IOD, stream->Base, stream->BufferSize);\n'
                 '            if (ret > 0) {\n                stream->BytesValid = ret;\n',
                 'the count of the step before is used again at the end of the file'),
                (fread, fill, fill + '            } else if (bytesRead < 0) {\n                bytesRead = 0;\n'
                 '            }\n            if (bytesRead > 0) {\n',
                 'a failed fill of the buffer counts as the end of the file'),
                (fread, fill, fill.replace('if (bytesRead > 0) {', 'if (bytesRead > 0) {\n                pread = 0;'),
                 'the bytes of the steps before are not counted'),
                (fread, '\t\t\tstream->Flags |= _IOEOF;\n', '',
                 'fread does not set the end of file flag'),
                (fread, '\t\t\tstream->Flags |= _IOERR;\n', '', 'fread does not set the error flag'),
                (fread, '\t\t} else if (bytesRead == -1) {\n', '\t\t} else if (false) {\n',
                 'a failed read is counted'),
                (fread, 'return ((cread + pread) / size);', 'return ((cread + pread + size - 1) / size);',
                 'fread counts an incomplete element'),
                (fread, '            return cread / size;\n', '            return -1;\n',
                 'fread returns -1 after a failed flush'),
                (fread, '(int)MIN(rcnt, INT_MAX)', '(int)rcnt',
                 'the size of a large request is cut to an int'),
                (ungetc, move, '        file->Current++;\n        __FILE_UpdateBytesValid(file);\n',
                 'ungetc skips the first byte of the buffer'),
                (ungetc, move, '        file->BytesValid++;\n', 'ungetc overwrites the first byte'),
                (ungetc, '    if (__FILE_BufferPosition(file) == 0) {\n',
                 '    if (file->BufferSize == __FILE_BufferPosition(file)) {\n        errno = ENOBUFS;\n'
                 '        goto eof;\n    }\n    if (__FILE_BufferPosition(file) == 0) {\n',
                 'ungetc fails when a full buffer was read'),
                (ungetc, room, '        if (file->BytesValid >= file->BufferSize) {\n',
                 'ungetc moves bytes that must be written'),
                (ungetc, room, '        if (file->Flags & _IOMOD) {\n', 'ungetc moves the bytes of a full buffer'),
                (ungetc, clear, '', 'ungetc keeps the end of file flag'),
                (ungetc, clear, '    clearerr(file);\n', 'ungetc clears the error flag'),
                (ungetc, ' || character == EOF', '', 'ungetc pushes EOF back'),
                (fwrite, flushFailed, '                return -1;\n',
                 'fwrite returns -1 after a failed flush'),
                (fwrite, flushFailed, '                return written / size;\n',
                 'fwrite counts the bytes of a failed flush'),
                (fwrite, '        errno = EACCES;\n        return 0;\n', '        errno = EACCES;\n        return EOF;\n',
                 'fwrite returns EOF for a stream that cannot be written'),
                (fwrite, '(int)MIN(wrcnt, INT_MAX)', '(int)wrcnt', 'the size of a large write is cut to an int'),
                (fwrite, '\tsize_t      written = 0;\n', '\tint         written = 0;\n',
                 'the count of a large write is an int'),
                (fwrite, ' || (stream->Flags & _IOMOD)', '', 'fwrite drops the data behind the first byte'),
                (fwrite, writeFailed, writeFailed.replace('            stream->Flags |= _IOERR;\n', ''),
                 'fwrite does not set the error flag'),
                (fwrite, 'return written / size;', 'return (written + size - 1) / size;',
                 'fwrite counts an incomplete element'),
                (fwrite, '!(stream->Flags & _IOMOD) && stream->BytesValid > 0', 'false',
                 'fwrite writes into bytes that were read'),
                ('stdio/fputc.c', '!(file->Flags & _IOMOD) && file->BytesValid > 0', 'false',
                 'fputc writes into bytes that were read'),
                ('stdio/putw.c', '!(file->Flags & _IOMOD) && file->BytesValid > 0', 'false',
                 'putw writes into bytes that were read'),
                (fwrite, '        if (fflush(stream)) {\n            stream->Flags |= _IOERR;\n',
                 '        if (fflush(stream)) {\n', 'fwrite hides that the descriptor cannot go back'),
                ('stdio/fputc.c', '            if (fflush(file)) {\n                file->Flags |= _IOERR;\n',
                 '            if (fflush(file)) {\n', 'fputc hides that the descriptor cannot go back'),
                ('stdio/putw.c', '            if (fflush(file)) {\n                file->Flags |= _IOERR;\n',
                 '            if (fflush(file)) {\n', 'putw hides that the descriptor cannot go back'),
                ('stdio/fgetc.c', '(file->Flags & _IOMOD) && fflush(file)', 'false',
                 'fgetc fills a buffer with data that is not written'),
                (flush, goBack, 'false', 'fflush leaves the descriptor behind the unread bytes'),
                (flush, '__FILE_CanWrite(file) && ', '', 'fflush moves the descriptor of a stream that is only read'),
                (flush, goBack + ') {\n            funlockfile(file);\n            return -1;\n',
                 goBack + ') {\n', 'fflush drops the unread bytes when the seek fails'),
                (tell, '    if (stream->Flags & _IOMOD) {\n', '    if (true) {\n',
                 'ftell takes the end of the read bytes for their start'),
                (tell, 'return position < 0 ? 0 : position;', 'return position;', 'ftell returns a negative position'),
                (seek, inBuffer, '    if (false) {\n', 'fseek never stays in the buffer'),
                (seek, 'offset <= file->BytesValid - __FILE_BufferPosition(file)',
                 'offset < file->BufferSize - __FILE_BufferPosition(file) + 1', 'fseek goes behind the valid bytes'),
                (seek, 'offset >= -(long long)__FILE_BufferPosition(file)', 'true', 'fseek goes in front of the buffer'),
                (seek, '        offset += position;\n', '        offset += lseeki64(file->IOD, 0, SEEK_CUR);\n',
                 'fseek starts from the position of the descriptor'),
                (seek, '        ret = fflush(file);\n', '        ret = 0;\n', 'fseek drops data that is not written'),
                (seek, '    if (ret) {\n        funlockfile(file);\n        return ret;\n    }\n    __FILE_ResetBuffer',
                 '    __FILE_ResetBuffer', 'fseek drops the buffer when it fails'),
                (seek, '        return ret;\n    }\n    __FILE_ResetBuffer(file);\n',
                 '        return ret;\n    }\n', 'fseek keeps the old buffer'),
                (streams, '    while (written < file->BytesValid) {\n',
                 '    for (int once = 0; once < 1 && written < file->BytesValid; once++) {\n',
                 'a short write of the buffer counts as complete'),
                (streams, '        if (bytesWritten <= 0) {\n', '        if (bytesWritten < 0) {\n',
                 'a flush never gives up'),
                (streams, keep, '', 'a failed flush keeps the wrong bytes'),
                (streams, '__FILE_BufferPosition(file) - written;', '__FILE_BufferPosition(file);',
                 'a failed flush keeps the old position'),
                (streams, keep, keep + '            __FILE_ResetBuffer(file);\n', 'a failed flush drops the data'),
                (flush, '                funlockfile(file);\n                return OsErrToErrNo(oserr);\n',
                 '                __FILE_ResetBuffer(file);\n                funlockfile(file);\n'
                 '                return OsErrToErrNo(oserr);\n', 'fflush drops the data of a failed write'),
                (fwrite, '                stream->BytesValid -= bytesLeft;\n', '',
                 'fwrite keeps bytes that it did not count'),
                (streams, '            status = -1;\n', '', 'fflush(NULL) hides a failed stream'),
                (flush, 'return io_buffer_flush_all(_IOMOD);', 'io_buffer_flush_all(_IOMOD);\n        return 0;',
                 'fflush(NULL) always returns 0'),
                (streams, '            status = -1;\n', '            status = -1;\n            stdio_handle_release(handle);\n'
                 '            break;\n', 'fflush(NULL) stops at the first failed stream'),
                (streams, '        _set_errno(error);\n', '', 'fflush(NULL) returns the errno of the log'),
                (seek, '        file->Current += offset;\n        file->Flags &= ~(_IOEOF);\n',
                 '        file->Current += offset;\n        clearerr(file);\n',
                 'a seek inside the buffer clears the error flag'),
                (seek, 'rewind do.\n    file->Flags &= ~(_IOEOF);\n', 'rewind do.\n    clearerr(file);\n',
                 'a seek clears the error flag'),
                (seek, 'rewind do.\n    file->Flags &= ~(_IOEOF);\n', 'rewind do.\n',
                 'a seek keeps the end of file flag'),
                ('stdio/rewind.c', '\tfile->Flags &= ~(_IOERR);\n', '', 'rewind keeps the error flag'),
                ('stdio/rewind.c', '~(_IOERR)', '~(_IOERR | _IOEOF)', 'a failed rewind clears the end of file flag'),
                (tell, '__IsAppending(stream->IOD)', 'false', 'ftell forgets append mode'),
                (tell, '__IsAppending(stream->IOD)', '!__FILE_CanSeek(stream)',
                 'ftell takes stdout for a stream in append mode'),
                (tell, '(stream->Flags & _IOMOD) && __Is', '__Is', 'ftell counts read bytes from the end of the file'),
                (tell, '    stdio_handle_release(handle);\n', '', 'ftell keeps its use of the handle'),
                (ungetc, '    file->Flags |= _IOUNGET;\n', '', 'a seek keeps the character that was pushed back'),
                ('stdio/fclose.c', '    if (!(stream->Flags & _IOMOD)) {\n        return 0;\n    }\n', '',
                 'fclose reports a loss when only the seek failed'),
                ('stdio/fclose.c', '        (void)__close_locked_stream(stream, handle);\n',
                 '        funlockfile(stream);\n        stdio_handle_release(handle);\n',
                 'fclose keeps a stream that it cannot write'),
                ('stdio/fclose.c', '        return EOF;\n', '        return 0;\n', 'fclose hides lost data'),
                ('stdio/fclose.c', '    WARNING("fclose: %i bytes of descriptor %i are lost: errno %i",'
                 ' stream->BytesValid, stream->IOD, error);\n', '', 'fclose does not log lost data'),
                (fread, 'size != 0 && count > SIZE_MAX / size', 'false', 'fread takes a size that wraps around'),
                (fwrite, 'size != 0 && count > SIZE_MAX / size', 'false', 'fwrite takes a size that wraps around'),
                (fread, '    if (size != 0 && count > SIZE_MAX / size) {\n        flockfile(stream);\n'
                 '        stream->Flags |= _IOERR;\n', '    if (size != 0 && count > SIZE_MAX / size) {\n'
                 '        flockfile(stream);\n', 'fread hides a size that does not fit'),
                (fwrite, '    if (size != 0 && count > SIZE_MAX / size) {\n        flockfile(stream);\n'
                 '        stream->Flags |= _IOERR;\n', '    if (size != 0 && count > SIZE_MAX / size) {\n'
                 '        flockfile(stream);\n', 'fwrite hides a size that does not fit'),
                (fwrite, writeFailed, writeFailed.replace('<= 0', '< 0'), 'fwrite goes on after a write of 0 bytes'),
                (ungetc, '*(file->Current - 1) != (char)(character & 0xFF)', 'false',
                 'a character that is pushed back reaches the file'),
                (ungetc, '*(file->Current - 1) != (char)(character & 0xFF)', 'true',
                 'ungetc writes the data without a need'),
                (ungetc, 'return (unsigned char)character;', 'return character;', 'ungetc returns a negative character'),
                (tell, 'position = __StreamPosition(stream, position);',
                 'position = __FILE_IsBuffered(stream) ? __StreamPosition(stream, position) : position;',
                 'ftell forgets the character of an unbuffered stream'),
                (seek, '    if (whence == SEEK_CUR) {\n', '    if (whence == SEEK_CUR && __FILE_IsBuffered(file)) {\n',
                 'SEEK_CUR forgets the character of an unbuffered stream'),
                (seek, '            appending = (handle->XTFlags & __IO_APPEND) != 0;\n', '',
                 'fseek refuses append mode'),
                (seek, '            appending = (handle->XTFlags & __IO_APPEND) != 0;\n', '            appending = true;\n',
                 'fseek takes stdout for a stream in append mode'),
                (seek, '            stdio_handle_release(handle);\n', '', 'fseek keeps its use of the handle'),
                (seek, ' && !(appending && (file->Flags & _IOMOD))', '', 'a write in append mode replaces data'),
                (memory, zeroRoom, '        {\n', 'the closing zero is behind the memory'),
                (memory, '    if (length < bytesToWrite) {\n', '    if ((length + 1) < bytesToWrite) {\n',
                 'a write to memory takes a byte too many'),
                (memory, '    if (memoryStream->Position > memoryStream->Length) {\n        memoryStream->Length = ',
                 '    if (memoryStream->Position < memoryStream->Capacity) {\n        memoryStream->Length = ',
                 'the closing zero replaces contents'),
                (memory, '    if (memoryStream->Position >= memoryStream->Length) {\n', '    if (false) {\n',
                 'a read behind the contents of memory'),
                (memory, '    return memoryStream->Length - memoryStream->Position;\n',
                 '    return memoryStream->Capacity - memoryStream->Position;\n', 'a read of memory that was not written'),
                (memory, '(off64_t)memoryStream->Length + offset', '(off64_t)memoryStream->Capacity + offset',
                 'the end of a memory stream is its size'),
                (memory, 'if (position < 0 || position > (off64_t)memoryStream->Capacity) {\n        return OS_EINVALPARAMS;',
                 'if (position < 0 || position > (off64_t)memoryStream->Capacity) {\n'
                 '        position = position < 0 ? 0 : (off64_t)memoryStream->Capacity;',
                 'a seek outside of the memory works'),
                (memory, 'position < 0 || position > (off64_t)memoryStream->Capacity', 'position < 0',
                 'a seek goes behind the memory'),
                (memory, '_fstreamflags(flags), _IOFBF', '_IORW, _IOFBF', 'a memory stream ignores its mode'),
                (memory, 'strnlen(memoryStream->Buffer, memoryStream->Capacity)', 'strlen(memoryStream->Buffer)',
                 'append mode searches behind the memory'),
                (memory, '        memoryStream->Position = memoryStream->Length;\n    } else',
                 '    } else', 'append mode starts at the first byte'),
                (memory, '        ((char*)memoryStream->Buffer)[0] = 0;\n', '', 'write mode keeps the old text'),
                (memory, 'size < 0 || (unsigned long long)size > memoryStream->Capacity', 'size < 0',
                 'the contents grow behind the memory'),
                (memory, '    memset((char*)memoryStream->Buffer + kept, 0, memoryStream->Capacity - kept);\n', '',
                 'the contents grow by old bytes'),
                ('io/write.c', writeCheck, '    if (!handle->Ops->write) {',
                 'write() without the descriptor check'),
                ('io/isatty.c', isattyCheck, '        return EBADF;\n',
                 'isatty() returns EBADF for a descriptor that is not open'),
                ('stdio/ungetwc.c', ungetwcCheck, '',
                 'ungetwc() without the descriptor check')):
            text = (LIBC / path).read_text()
            assert text.count(anchor) == 1, anchor
            others[name] = (path, text.replace(anchor, replacement))
        for name, (path, body) in others.items():
            mutantSource = Path(directory) / ('mutant-' + Path(path).name)
            mutantSource.write_text(body)
            subprocess.run([str(mutantSource) if part == str(LIBC / path) else part
                            for part in command], check=True)
            for scenario, arguments in scenarios.items():
                passed, result = run(binary, arguments)
                if not passed:
                    break
            if passed:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: %s, %s (%s)' % (name, scenario, reason(result)))

        # The served crash at exit: exit() alone must fail on the old table.
        # The old exit cleanup must fail once more descriptors are open.
        for name, (body, scenario) in exitOnly.items():
            mutant.write_text(body)
            subprocess.run(command + [f'-DSTDIO_CORE_SOURCE="{mutant}"'], check=True)
            passed, result = run(binary, scenarios[scenario])
            if passed:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: %s (%s)' % (name, reason(result)))
