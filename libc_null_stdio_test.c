// Exercise the standard streams of a process that inherits no stdio, which
// includes every service. StdioConfigureStandardHandles gives such a process
// NULL_SIGNATURE descriptors for stdin, stdout and stderr. The test uses the
// real descriptor table, close(), write(), read(), lseeki64(), the stream
// functions and vfprintf with streamout, and ends with a real exit(), which
// runs the __CleanupSTDIO handler that StdioInitialize registered.
//
// Expected results for a stream that goes nowhere: writes succeed and report
// every byte, reads return end of file, seeks report position 0, and close
// succeeds. These descriptors used to have no operations table, so the first
// write through stderr and the close in the exit handler read through a NULL
// pointer and ended the process with signal 8.
//
// More groups of scenarios use the same table:
// - "bad": every call that takes a descriptor number gets one that is not
//   open (77). Each must fail with the errno of its neighbours. write() used
//   to read handle->Ops through the NULL that stdio_handle_get returns.
// - "exit N", "count N" and "exit-nomem N": N more descriptors of mixed kinds
//   are open when the process exits. __close_io_descriptors used to close
//   them from inside hashtable_enumerate. Each close removes its entry, and
//   once the table shrank, the enumeration wrote to freed storage.
// - "fread": reads from a file whose content, size and failures the test
//   controls. fread used to count the bytes of the step before again when it
//   met the end of the file, so 256 bytes from a file of 227 returned 454.
// - "ungetc": characters that are pushed back to the same file. ungetc used to
//   lose the character when the stream buffer was at its first byte.
// - "fwrite": writes to a file that keeps the bytes and can refuse them. fwrite
//   used to return -1, a very large count, when a write had failed.
// - "update": one stream that reads, writes and seeks in a file with a position.
//   The flush after a read used to write the bytes that were read to the end of
//   the file, and fseek and ftell mixed up the two ends of the buffer.
// - "rules": rules of the C standard for fflush(NULL), fseek, rewind, ftell, fclose
//   and for sizes that overflow.
// - "memory": the streams of fmemopen. Their buffers have exactly the size that the
//   stream is told, so ASan reports every byte that is touched outside of them.
#ifndef STDIO_CORE_SOURCE
#define STDIO_CORE_SOURCE "../librt/libc/stdio/core/core.c"
#endif

// Allocations made by core.c go through __TestMalloc, so the "exit-nomem"
// scenario can fail the allocation of the list of descriptors to close.
// stdlib.h is included first, so its declaration of malloc keeps its name.
#include <stdlib.h>
static int   g_failCoreAllocations;
static void* __TestMalloc(size_t size);
#define malloc __TestMalloc
#include STDIO_CORE_SOURCE
#undef malloc

#include <ds/mstring.h>
#include <ioctl.h>
#include <os/spinlock.h>
#include <stdarg.h>
#include <wchar.h>

// Failures are reported with the host dprintf and end the test with _Exit,
// so no exit handler runs on a failed check. The target stdio.h maps _exit to
// exit, and the target stdout is the stream under test.
#define CHECK(x) do { if (!(x)) { __Fail(__LINE__, #x); } } while (0)

extern void StdioInitialize(void);
extern int  dprintf(int iod, const char* format, ...);
extern int  vdprintf(int iod, const char* format, va_list arguments);

_Noreturn static void
__Fail(int line, const char* text)
{
    dprintf(2, "line %d: %s\n", line, text);
    _Exit(1);
}

static int g_errno;

static void*
__TestMalloc(size_t size)
{
    if (g_failCoreAllocations) {
        return NULL;
    }
    return malloc(size);
}

// Operation tables of the other descriptor types. The test creates none of
// those descriptors except FILE_SIGNATURE ones, so the others are never used.
stdio_ops_t g_evtOps;
stdio_ops_t g_iosetOps;
stdio_ops_t g_pipeOps;
stdio_ops_t g_ipcOps;
stdio_ops_t g_netOps;

// FILE_SIGNATURE descriptors of the exit scenarios. They have no OS handle.
// The close operation counts the closes. A descriptor marked __IO_PRIORITY
// must be closed after every other one, which is the order __CleanupSTDIO
// asks for with its two calls to __close_io_descriptors.
static int    g_fileCloses;
static int    g_priorityCloses;
static int    g_expectedFileCloses;
static int    g_expectedPriorityCloses;
static size_t g_fileBytes;
static size_t g_expectedFileBytes;

// What the files of the test were given, one write after the other. One write
// takes at most g_writeLimit bytes, and every write fails once g_writesLeft
// writes have worked. A negative g_writesLeft never fails. With g_countOnly the
// bytes are counted but not looked at.
static char   g_output[300000];
static size_t g_outputSize;
static size_t g_writeLimit = SIZE_MAX;
static int    g_writesLeft = -1;
static int    g_countOnly;

// The file of the fread scenario. Byte i holds __FileByte(i). One read returns
// at most g_readLimit bytes, and every read fails once g_readsLeft reads have
// worked. A negative g_readsLeft never fails.
static size_t g_fileSize;
static size_t g_filePosition;
static size_t g_readLimit;
static int    g_readsLeft;

static char
__FileByte(size_t position)
{
    return (char)((position * 7 + position / 256 + 3) & 0xFF);
}

static oserr_t
__file_read(stdio_handle_t* handle, void* buffer, size_t length, size_t* bytesRead)
{
    size_t count = g_fileSize - g_filePosition;
    size_t i;

    (void)handle;
    if (g_readsLeft == 0) {
        *bytesRead = 0;
        return OS_EDEVFAULT;
    }
    if (g_readsLeft > 0) {
        g_readsLeft--;
    }

    if (count > length) {
        count = length;
    }
    if (count > g_readLimit) {
        count = g_readLimit;
    }
    for (i = 0; i < count; i++) {
        ((char*)buffer)[i] = __FileByte(g_filePosition++);
    }
    *bytesRead = count;
    return OS_EOK;
}

static oserr_t
__file_write(stdio_handle_t* handle, const void* buffer, size_t length, size_t* bytesWritten)
{
    (void)handle;
    if (g_writesLeft == 0) {
        *bytesWritten = 0;
        return OS_EDEVFAULT;
    }
    if (g_writesLeft > 0) {
        g_writesLeft--;
    }

    if (length > g_writeLimit) {
        length = g_writeLimit;
    }
    if (!g_countOnly) {
        CHECK(length <= sizeof(g_output) - g_outputSize);
        memcpy(&g_output[g_outputSize], buffer, length);
        g_outputSize += length;
    }
    g_fileBytes += length;
    *bytesWritten = length;
    return OS_EOK;
}

static void
__file_close(stdio_handle_t* handle, int options)
{
    (void)options;
    if (handle->XTFlags & __IO_PRIORITY) {
        CHECK(g_fileCloses == g_expectedFileCloses);
        g_priorityCloses++;
    } else {
        CHECK(g_priorityCloses == 0);
        g_fileCloses++;
    }
}

stdio_ops_t g_fileOps = {
    .read = __file_read,
    .write = __file_write,
    .close = __file_close
};

// The file of the update scenario. It keeps its bytes, its size and the position of
// its descriptor. One write takes at most g_diskWriteLimit bytes, and a write takes
// none once g_diskRoom bytes were written.
static char   g_disk[40000];
static size_t g_diskSize;
static size_t g_diskPosition;
static size_t g_diskWriteLimit;
static size_t g_diskRoom;
static int    g_diskFailSeeks;
static int    g_diskFails;

static oserr_t
__disk_read(stdio_handle_t* handle, void* buffer, size_t length, size_t* bytesRead)
{
    size_t count = g_diskPosition < g_diskSize ? g_diskSize - g_diskPosition : 0;

    (void)handle;
    if (count > length) {
        count = length;
    }
    memcpy(buffer, &g_disk[g_diskPosition], count);
    g_diskPosition += count;
    *bytesRead = count;
    return OS_EOK;
}

static oserr_t
__disk_write(stdio_handle_t* handle, const void* buffer, size_t length, size_t* bytesWritten)
{
    (void)handle;
    *bytesWritten = 0;
    if (length > g_diskWriteLimit) {
        length = g_diskWriteLimit;
    }
    if (length > g_diskRoom) {
        length = g_diskRoom;
    }

    // A caller that never gives up after a write of 0 bytes ends here.
    if (length == 0) {
        CHECK(++g_diskFails < 100);
        return OS_EOK;
    }
    CHECK(length <= sizeof(g_disk) - g_diskPosition);
    memcpy(&g_disk[g_diskPosition], buffer, length);
    g_diskPosition += length;
    g_diskRoom -= length;
    if (g_diskPosition > g_diskSize) {
        g_diskSize = g_diskPosition;
    }
    *bytesWritten = length;
    return OS_EOK;
}

static oserr_t
__disk_seek(stdio_handle_t* handle, int origin, off64_t offset, long long* position)
{
    long long base = 0;

    (void)handle;
    if (origin == SEEK_CUR) {
        base = (long long)g_diskPosition;
    } else if (origin == SEEK_END) {
        base = (long long)g_diskSize;
    }
    if (base + offset < 0 || (g_diskFailSeeks && !(origin == SEEK_CUR && offset == 0))) {
        return OS_EINVALPARAMS;
    }
    g_diskPosition = (size_t)(base + offset);
    *position = base + offset;
    return OS_EOK;
}

static void
__disk_close(stdio_handle_t* handle, int options)
{
    (void)handle;
    (void)options;
}

stdio_ops_t g_memstreamOps = {
    .read = __disk_read,
    .write = __disk_write,
    .seek = __disk_seek,
    .close = __disk_close
};

int*
__errno(void)
{
    return &g_errno;
}

void
_assert_panic(const char* message)
{
    __Fail(__LINE__, message);
}

void*
dsalloc(size_t size)
{
    return malloc(size);
}

void
dsfree(void* memory)
{
    free(memory);
}

// Log lines from libc. The exit scenarios count them: only a failed
// allocation of the list of descriptors to close may log an error, and only a
// failed close a warning.
static int g_errorLines;
static int g_warningLines;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLines++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warningLines++;
    }
    va_start(arguments, format);
    vdprintf(2, format, arguments);
    va_end(arguments);
    dprintf(2, "\n");

    // The real function sends a message, which can change errno.
    g_errno = 0;
}

// The test runs on one thread, so locks have nothing to do.
void
spinlock_acquire(spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(spinlock_t* lock)
{
    (void)lock;
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    (void)mutex;
    (void)type;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
}

int
usched_mtx_trylock(struct usched_mtx* mutex)
{
    (void)mutex;
    return 0;
}

// NULL_SIGNATURE descriptors carry no OS handle, so none of these may run.
void
OSHandleDestroy(OSHandle_t* handle)
{
    (void)handle;
    __Fail(__LINE__, "OSHandleDestroy called for a descriptor without an OS handle");
}

// The "stuck" scenarios open one shared descriptor whose release always
// fails, so close() keeps it open. No other descriptor is shared.
static int g_stuckIod = -1;
static int g_stuckReleases;

oserr_t
OSHandleRelease(OSHandle_t* handle)
{
    (void)handle;
    if (g_stuckIod < 0) {
        __Fail(__LINE__, "OSHandleRelease called for a descriptor that is not shared");
    }
    g_stuckReleases++;
    return OS_EBUSY;
}

oserr_t
OSHandlesAcquire(OSHandle_t* handle)
{
    (void)handle;
    __Fail(__LINE__, "OSHandlesAcquire called for a descriptor without an OS handle");
}

oserr_t
OSNotificationQueuePost(OSHandle_t* handle, unsigned int flags)
{
    (void)handle;
    (void)flags;
    __Fail(__LINE__, "OSNotificationQueuePost called");
}

// streamout links these for float and mstring formats, which the test does
// not use.
int
__isfinitef(float value)
{
    (void)value;
    __Fail(__LINE__, "unexpected float format");
}

int
__isfinite(double value)
{
    (void)value;
    __Fail(__LINE__, "unexpected float format");
}

int
__isfinitel(long double value)
{
    (void)value;
    __Fail(__LINE__, "unexpected float format");
}

int
mstr_fromchar(mchar_t character, char* u8, size_t* length)
{
    (void)character;
    (void)u8;
    (void)length;
    __Fail(__LINE__, "unexpected mstring format");
}

// Formats through the target vfprintf, which runs streamout and fputc.
static int
__Print(FILE* stream, const char* format, ...)
{
    va_list arguments;
    int     result;

    va_start(arguments, format);
    result = vfprintf(stream, format, arguments);
    va_end(arguments);
    return result;
}

// Runs after __CleanupSTDIO, because atexit handlers run in reverse order of
// registration and this one is registered before StdioInitialize. Every
// descriptor must be gone, and each FILE_SIGNATURE descriptor of the exit
// scenarios closed once, in the right order.
static void
__CheckCleanup(void)
{
    int iod;

    for (iod = 0; iod < INTERNAL_MAXFILES; iod++) {
        if (iod != g_stuckIod) {
            CHECK(stdio_handle_get(iod) == NULL);
        }
    }

    // A descriptor whose close fails stays open. Each of the two passes of
    // __CleanupSTDIO tries it once, also when it closes without a list.
    if (g_diskRoom == 0 && g_diskFails > 0) {
        // The "exit-full" scenario: fflush(NULL) of the exit and the close each
        // logged the data that could not be written, and the close went on.
        CHECK(g_warningLines == 2 && g_stdioObjects.element_count == 0);
    } else if (g_stuckIod >= 0) {
        CHECK(stdio_handle_get(g_stuckIod) != NULL);
        CHECK(g_stdioObjects.element_count == 1);
        CHECK(g_stuckReleases == 2);
        CHECK(g_warningLines == 2);
    } else {
        CHECK(g_warningLines == 0);
        CHECK(g_stdioObjects.element_count == 0);
    }
    CHECK(g_fileCloses == g_expectedFileCloses);
    CHECK(g_priorityCloses == g_expectedPriorityCloses);
    CHECK(g_fileBytes == g_expectedFileBytes);
    // Without memory, each pass that finds descriptors left logs one error.
    // The second pass finds some only when priority descriptors or a stuck
    // descriptor are left.
    if (g_failCoreAllocations) {
        CHECK(g_errorLines == 1 + (g_expectedPriorityCloses > 0 || g_stuckIod >= 0));
    } else {
        CHECK(g_errorLines == 0);
    }
    dprintf(1, "null stdio: write, read, seek, close and exit() without a fault passed\n");
}

// Calls every function that takes a descriptor number with one that is not
// open. Each must fail the way its neighbours report a bad descriptor, and
// none may touch the missing descriptor.
static void
__CheckUnknownDescriptor(void)
{
    const int unknown = 77;
    char      buffer[8] = { 0 };
    FILE      stream;

    CHECK(stdio_handle_get(unknown) == NULL);

    g_errno = 0;
    CHECK(write(unknown, "lost", 4) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(read(unknown, buffer, sizeof(buffer)) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(close(unknown) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(lseek(unknown, 0, SEEK_CUR) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(lseeki64(unknown, 0, SEEK_SET) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(dup(unknown) == -1);
    CHECK(g_errno == EBADFD);

    g_errno = 0;
    CHECK(chsize(unknown, 0) == -1);
    CHECK(g_errno == EBADFD);

    // isatty answers 0 for a descriptor that is not open, like marktty and
    // ioctl it reports EBADF.
    g_errno = 0;
    CHECK(isatty(unknown) == 0);
    CHECK(g_errno == EBADF);

    g_errno = 0;
    CHECK(marktty(unknown) == -1);
    CHECK(g_errno == EBADF);

    g_errno = 0;
    CHECK(ioctl(unknown, FIONREAD, buffer) == -1);
    CHECK(g_errno == EBADF);

    // A stream whose descriptor is gone, for example after a close of its
    // number. fgetwc and fputwc already report EBADFD for it.
    memset(&stream, 0, sizeof(stream));
    stream.IOD = unknown;
    g_errno = 0;
    CHECK(ungetwc(L'a', &stream) == WEOF);
    CHECK(g_errno == EBADFD);

    // Nothing above may have created the descriptor.
    CHECK(stdio_handle_get(unknown) == NULL);
}

// Opens count more descriptors, of five kinds in turn: a raw NULL_SIGNATURE
// descriptor, a raw FILE_SIGNATURE descriptor, a copy of stdout, a buffered
// FILE_SIGNATURE stream with data in its buffer, and a FILE_SIGNATURE
// descriptor marked __IO_PRIORITY. Returns how many are marked __IO_PRIORITY.
static int
__OpenDescriptors(int count)
{
    stdio_handle_t* handle;
    int             priority = 0;
    int             i;

    for (i = 0; i < count; i++) {
        switch (i % 5) {
            case 0:
                CHECK(stdio_handle_create(-1, 0, 0, NULL_SIGNATURE, NULL, &handle) == 0);
                break;
            case 1:
                CHECK(stdio_handle_create(-1, 0, 0, FILE_SIGNATURE, NULL, &handle) == 0);
                g_expectedFileCloses++;
                break;
            case 2:
                CHECK(stdio_handle_clone(stdio_handle_get(STDOUT_FILENO), &handle) == 0);
                break;
            case 3:
                CHECK(stdio_handle_create(-1, O_WRONLY, 0, FILE_SIGNATURE, NULL, &handle) == 0);
                CHECK(stdio_handle_set_buffered(handle, NULL, _IOWR, _IOFBF) == 0);
                CHECK(fputs("flushed at exit", handle->Stream) >= 0);
                g_expectedFileBytes += strlen("flushed at exit");
                g_expectedFileCloses++;
                break;
            default:
                CHECK(stdio_handle_create(-1, 0, __IO_PRIORITY, FILE_SIGNATURE, NULL, &handle) == 0);
                priority++;
                break;
        }
        CHECK(handle != NULL);
        stdio_handle_release(handle);
    }
    g_expectedPriorityCloses = priority;
    return priority;
}

// Opens a stream on the file of the update scenario. The file has size bytes, and
// byte i holds __FileByte(i).
static FILE*
__OpenDisk(size_t size, size_t bufferSize)
{
    static char     buffer[8192];
    stdio_handle_t* handle;
    FILE*           stream;
    size_t          i;

    for (i = 0; i < sizeof(g_disk); i++) {
        g_disk[i] = i < size ? __FileByte(i) : 0;
    }
    g_diskSize = size;
    g_diskPosition = 0;
    g_diskWriteLimit = SIZE_MAX;
    g_diskRoom = SIZE_MAX;
    g_diskFails = 0;
    CHECK(stdio_handle_create(-1, O_RDWR, 0, MEMORYSTREAM_SIGNATURE, NULL, &handle) == 0);
    // _IOAPPEND says that the stream can seek.
    CHECK(stdio_handle_set_buffered(handle, NULL, _IORW | _IOAPPEND, _IOFBF) == 0);
    stream = stdio_handle_stream(handle);
    CHECK(stream != NULL);
    stdio_handle_release(handle);
    CHECK(setvbuf(stream, buffer, _IOFBF, bufferSize) == 0);
    return stream;
}

// Closes the stream and checks the file: the first bytes are __FileByte, except for
// the changed ones at position.
static void
__CloseDisk(FILE* stream, size_t size, size_t position, const char* changed)
{
    size_t length = strlen(changed);
    size_t i;

    CHECK(fclose(stream) == 0);
    CHECK(g_diskSize == size);
    CHECK(memcmp(&g_disk[position], changed, length) == 0);
    for (i = 0; i < size; i++) {
        CHECK((i >= position && i < position + length) || g_disk[i] == __FileByte(i));
    }
}

// Opens the file of the fread, ungetc and fwrite scenarios at its start.
static FILE*
__OpenFile(size_t size, uint16_t bufferMode)
{
    stdio_handle_t* handle;
    FILE*           stream;

    g_fileSize = size;
    g_filePosition = 0;
    g_readLimit = size;
    g_readsLeft = -1;
    g_outputSize = 0;
    g_writeLimit = SIZE_MAX;
    g_writesLeft = -1;
    CHECK(stdio_handle_create(-1, O_RDWR, 0, FILE_SIGNATURE, NULL, &handle) == 0);
    CHECK(stdio_handle_set_buffered(handle, NULL, _IORW, bufferMode) == 0);
    stream = stdio_handle_stream(handle);
    CHECK(stream != NULL);
    stdio_handle_release(handle);
    g_expectedFileCloses++;
    return stream;
}

// Asks for count elements and checks how many fread returns, the bytes and both
// flags. start is the position in the file of the first byte that is expected,
// and bytes is how many bytes arrive. The memory has one more byte, which must
// keep its value. ASan reports a write behind that.
static void
__CheckRead(FILE* stream, size_t size, size_t count, size_t start, size_t bytes, int atEnd, int failed)
{
    char*  data = malloc(bytes + 1);
    size_t i;

    CHECK(data != NULL);
    data[bytes] = 0x55;
    CHECK(fread(data, size, count, stream) == bytes / size);
    for (i = 0; i < bytes; i++) {
        CHECK(data[i] == __FileByte(start + i));
    }
    CHECK(data[bytes] == 0x55);
    CHECK((feof(stream) != 0) == atEnd);
    CHECK((ferror(stream) != 0) == failed);
    free(data);
}

// The end of the file and failed reads, with a stream buffer and without one.
// Small reads of a buffered stream fill the buffer of the stream first. Reads of
// an unbuffered stream go directly to the memory of the caller.
static void
__CheckFileReads(uint16_t bufferMode)
{
    FILE* stream;

    // More than the file holds, and a second read after the end.
    stream = __OpenFile(227, bufferMode);
    __CheckRead(stream, 1, 256, 0, 227, 1, 0);
    __CheckRead(stream, 1, 256, 0, 0, 1, 0);
    CHECK(fclose(stream) == 0);

    // The same after the first bytes were read. A buffered stream has the rest
    // of the file in its buffer then.
    stream = __OpenFile(227, bufferMode);
    __CheckRead(stream, 1, 100, 0, 100, 0, 0);
    __CheckRead(stream, 1, 256, 100, 127, 1, 0);
    CHECK(fclose(stream) == 0);

    // A read that takes the last byte does not see the end. The next one does.
    stream = __OpenFile(227, bufferMode);
    __CheckRead(stream, 1, 227, 0, 227, 0, 0);
    __CheckRead(stream, 1, 1, 0, 0, 1, 0);
    CHECK(fclose(stream) == 0);

    // Only complete elements count. The last 7 bytes are stored but not counted.
    stream = __OpenFile(227, bufferMode);
    __CheckRead(stream, 10, 30, 0, 227, 1, 0);
    CHECK(fclose(stream) == 0);

    // A file that hands out few bytes at a time.
    stream = __OpenFile(90, bufferMode);
    g_readLimit = 30;
    __CheckRead(stream, 1, 100, 0, 90, 1, 0);
    CHECK(fclose(stream) == 0);

    // The first read fails.
    stream = __OpenFile(90, bufferMode);
    g_readsLeft = 0;
    __CheckRead(stream, 1, 50, 0, 0, 0, 1);
    CHECK(fclose(stream) == 0);

    // A later read fails. The bytes before it count, and after clearerr the
    // stream goes on behind them.
    stream = __OpenFile(90, bufferMode);
    g_readLimit = 30;
    g_readsLeft = 1;
    __CheckRead(stream, 1, 50, 0, 30, 0, 1);
    clearerr(stream);
    g_readsLeft = -1;
    __CheckRead(stream, 1, 100, 30, 60, 1, 0);
    CHECK(fclose(stream) == 0);
}

static void
__CheckFread(void)
{
    static const size_t requests[] = { (size_t)INT_MAX + 11, ((size_t)UINT_MAX + 1) + 5 };
    FILE*               stream;
    size_t              i;

    __CheckFileReads(_IOFBF);
    __CheckFileReads(_IONBF);

    // The buffer has the rest of the file, and the read of the file fails.
    stream = __OpenFile(227, _IOFBF);
    __CheckRead(stream, 1, 100, 0, 100, 0, 0);
    g_readsLeft = 0;
    __CheckRead(stream, 1, 200, 100, 127, 0, 1);
    CHECK(fclose(stream) == 0);

    // A request that does not fit in the buffer goes directly to the memory of
    // the caller, also on a buffered stream.
    stream = __OpenFile(100000, _IOFBF);
    __CheckRead(stream, 1, 100, 0, 100, 0, 0);
    __CheckRead(stream, 1, 200000, 100, 99900, 1, 0);
    CHECK(fclose(stream) == 0);

    // The size of a request can be above INT_MAX. The bytes in the buffer still
    // come first. The memory only has room for the bytes that the file has left.
    for (i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        stream = __OpenFile(40, _IOFBF);
        __CheckRead(stream, 1, 10, 0, 10, 0, 0);
        __CheckRead(stream, 1, requests[i], 10, 30, 1, 0);
        CHECK(fclose(stream) == 0);
    }
}

// Checks that the next bytes of the stream are those of the file from start on.
static void
__CheckNext(FILE* stream, size_t start, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++) {
        CHECK(fgetc(stream) == (unsigned char)__FileByte(start + i));
    }
}

// A character that is pushed back is the next one that is read, and the stream
// goes on with the file after it.
static void
__CheckPushBack(uint16_t bufferMode)
{
    FILE*   stream;
    char    data[10];
    wchar_t wide;

    // Before the first read.
    stream = __OpenFile(40, bufferMode);
    CHECK(ungetc('Z', stream) == 'Z');
    CHECK(fgetc(stream) == 'Z');
    __CheckNext(stream, 0, 40);
    CHECK(fgetc(stream) == EOF && feof(stream) != 0);

    // At the end of the file. The flag is cleared, and set again at the next end.
    CHECK(ungetc(EOF, stream) == EOF && feof(stream) != 0);
    CHECK(ungetc('Z', stream) == 'Z' && feof(stream) == 0);
    CHECK(fgetc(stream) == 'Z' && feof(stream) == 0);
    CHECK(fgetc(stream) == EOF && feof(stream) != 0);
    CHECK(fclose(stream) == 0);

    // The same when fread met the end, and with fread as the reader.
    stream = __OpenFile(40, bufferMode);
    __CheckRead(stream, 1, 100, 0, 40, 1, 0);
    __CheckRead(stream, 1, 100, 40, 0, 1, 0);
    CHECK(ungetc('Z', stream) == 'Z' && feof(stream) == 0);
    CHECK(fread(data, 1, sizeof(data), stream) == 1 && data[0] == 'Z' && feof(stream) != 0);
    CHECK(fclose(stream) == 0);

    // Between two reads, and with a character that is not the one of the file.
    stream = __OpenFile(40, bufferMode);
    __CheckNext(stream, 0, 5);
    CHECK(ungetc('Z', stream) == 'Z');
    CHECK(ungetc(EOF, stream) == EOF);
    CHECK(fread(data, 1, 3, stream) == 3);
    CHECK(data[0] == 'Z' && data[1] == __FileByte(5) && data[2] == __FileByte(6));
    __CheckNext(stream, 7, 33);
    CHECK(fclose(stream) == 0);

    // More than one while there is room. The last one comes back first. ungetwc
    // pushes the bytes of a wide character back this way.
    stream = __OpenFile(40, bufferMode);
    CHECK(ungetc('Y', stream) == 'Y' && ungetc('Z', stream) == 'Z');
    CHECK(fgetc(stream) == 'Z' && fgetc(stream) == 'Y');
    __CheckNext(stream, 0, 1);
    CHECK(fclose(stream) == 0);
    stream = __OpenFile(40, bufferMode);
    CHECK(ungetwc(L'a', stream) == L'a');
    CHECK(fread(&wide, sizeof(wide), 1, stream) == 1 && wide == L'a');
    __CheckNext(stream, 0, 1);

    // Only clearerr clears the error flag.
    __CheckNext(stream, 1, 39);
    g_readsLeft = 0;
    CHECK(fgetc(stream) == EOF && ferror(stream) != 0);
    CHECK(ungetc('Z', stream) == 'Z' && ferror(stream) != 0);
    CHECK(fgetc(stream) == 'Z');
    CHECK(fclose(stream) == 0);
}

static void
__CheckUngetc(void)
{
    FILE* stream;
    int   bufferSize;

    __CheckPushBack(_IOFBF);
    __CheckPushBack(_IONBF);

    // Every byte of a full buffer was read. There is room for one character.
    stream = __OpenFile(1, _IOFBF);
    __CheckNext(stream, 0, 1);
    bufferSize = stream->BufferSize;
    CHECK(fclose(stream) == 0);
    stream = __OpenFile(bufferSize, _IOFBF);
    __CheckNext(stream, 0, bufferSize);
    CHECK(ungetc('Z', stream) == 'Z' && fgetc(stream) == 'Z');
    CHECK(fgetc(stream) == EOF);
    CHECK(fclose(stream) == 0);

    // The buffer is full, and one character is pushed back already. The second
    // one is refused and changes nothing.
    stream = __OpenFile(bufferSize + 1, _IOFBF);
    __CheckNext(stream, 0, 1);
    CHECK(ungetc('Y', stream) == 'Y');
    g_errno = 0;
    CHECK(ungetc('Z', stream) == EOF && g_errno == ENOBUFS);
    CHECK(fgetc(stream) == 'Y');
    __CheckNext(stream, 1, bufferSize);
    CHECK(fclose(stream) == 0);

    // The buffer has bytes that are not in the file yet, and a seek went back to
    // the first one. The character is refused, as it would end up in the file.
    stream = __OpenDisk(0, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -3, SEEK_CUR) == 0);
    g_errno = 0;
    CHECK(ungetc('Z', stream) == EOF && g_errno == ENOBUFS);
    CHECK(fgetc(stream) == 'a');
    __CloseDisk(stream, 3, 0, "abc");
}

// Closes a stream and checks that its file got the first size bytes of data.
static void
__CloseOutput(FILE* stream, const char* data, size_t size)
{
    CHECK(fclose(stream) == 0);
    CHECK(g_outputSize == size && memcmp(g_output, data, size) == 0);
    g_expectedFileBytes += size;
}

static void
__CheckFwrite(void)
{
    static const size_t requests[] = { (size_t)INT_MAX + 11, ((size_t)UINT_MAX + 1) + 5 };
    static char         data[200100];
    FILE*               stream;
    char*               exact;
    size_t              prefix;
    size_t              i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = __FileByte(i);
    }

    // Small writes stay in the buffer. The large one fills the buffer, and the
    // rest goes directly to the file.
    stream = __OpenFile(0, _IOFBF);
    prefix = 100;
    CHECK(fwrite(data, 1, prefix, stream) == prefix && g_outputSize == 0);
    CHECK(fwrite(&data[prefix], 100, 2000, stream) == 2000 && ferror(stream) == 0);
    __CloseOutput(stream, data, sizeof(data));

    // A file that takes few bytes at a time.
    stream = __OpenFile(0, _IONBF);
    g_writeLimit = 30;
    CHECK(fwrite(data, 1, 100, stream) == 100 && ferror(stream) == 0);
    __CloseOutput(stream, data, 100);

    // The stream cannot be written.
    stream = __OpenFile(0, _IOFBF);
    stream->Flags &= ~_IOWR;
    g_errno = 0;
    CHECK(fwrite(data, 1, 10, stream) == 0);
    CHECK(ferror(stream) != 0 && g_errno == EACCES);
    __CloseOutput(stream, data, 0);

    // The first write to the file fails, without a stream buffer and with one that
    // is too small for the request.
    stream = __OpenFile(0, _IONBF);
    g_writesLeft = 0;
    CHECK(fwrite(data, 1, 10, stream) == 0 && ferror(stream) != 0);
    __CloseOutput(stream, data, 0);
    stream = __OpenFile(0, _IOFBF);
    g_writesLeft = 0;
    CHECK(fwrite(data, 1, sizeof(data), stream) == 0 && ferror(stream) != 0);
    __CloseOutput(stream, data, 0);

    // A later write fails. 30 bytes are 7 complete elements of 4.
    stream = __OpenFile(0, _IONBF);
    g_writeLimit = 30;
    g_writesLeft = 1;
    CHECK(fwrite(data, 4, 25, stream) == 7 && ferror(stream) != 0);
    __CloseOutput(stream, data, 30);

    // The request fills the buffer, and writing the buffer out fails. No byte of
    // the request counts, and none may reach the file later. The bytes of the write
    // before it do.
    stream = __OpenFile(0, _IOFBF);
    CHECK(fwrite(data, 1, prefix, stream) == prefix);
    g_writesLeft = 0;
    CHECK(fwrite(&data[prefix], 100, 2000, stream) == 0 && ferror(stream) != 0);
    g_writesLeft = -1;
    __CloseOutput(stream, data, prefix);

    // The size of a request can be above INT_MAX. The buffer is filled and written
    // first, and the write after it fails. The memory only has the bytes that fit in
    // the buffer.
    for (i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        size_t room;

        stream = __OpenFile(0, _IOFBF);
        CHECK(fwrite(data, 1, prefix, stream) == prefix);
        room = stream->BufferSize - prefix;
        exact = malloc(room);
        CHECK(exact != NULL);
        memcpy(exact, &data[prefix], room);
        g_writesLeft = 1;
        CHECK(fwrite(exact, 1, requests[i], stream) == room && ferror(stream) != 0);
        free(exact);
        __CloseOutput(stream, data, prefix + room);
    }

    // The count can be above INT_MAX as well.
    stream = __OpenFile(0, _IONBF);
    g_countOnly = 1;
    CHECK(fwrite(data, 1, requests[1], stream) == requests[1] && ferror(stream) == 0);
    g_countOnly = 0;
    g_expectedFileBytes += requests[1];
    __CloseOutput(stream, data, 0);

    // A seek went back to the first byte of a buffer that is not in the file yet.
    // The bytes behind the new ones stay.
    stream = __OpenDisk(0, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -3, SEEK_CUR) == 0);
    CHECK(fwrite("X", 1, 1, stream) == 1);
    __CloseDisk(stream, 3, 0, "Xbc");
}

// Writes after reads. Only the bytes that were written may change in the file.
static void
__CheckReadThenWrite(void)
{
    FILE*   stream;
    char    data[8];
    wchar_t wide = L'w';
    char    text[sizeof(wide) + 1] = { 0 };

    stream = __OpenDisk(40, 32);
    __CheckNext(stream, 0, 1);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    CHECK(fwrite("#", 1, 1, stream) == 1);
    CHECK(ftelli64(stream) == 2);
    __CloseDisk(stream, 40, 1, "#");

    stream = __OpenDisk(40, 32);
    __CheckNext(stream, 0, 5);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    CHECK(fputc('#', stream) == '#');
    __CloseDisk(stream, 40, 5, "#");

    // putw stores 16 bits of the value in a wide character.
    memcpy(text, &wide, sizeof(wide));
    stream = __OpenDisk(40, 32);
    __CheckNext(stream, 0, 5);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    CHECK(putw(L'w', stream) == L'w');
    CHECK(fflush(stream) == 0);
    CHECK(g_diskSize == 40 && memcmp(&g_disk[5], &wide, sizeof(wide)) == 0);
    CHECK(g_disk[4] == __FileByte(4) && g_disk[5 + sizeof(wide)] == __FileByte(5 + sizeof(wide)));
    CHECK(fclose(stream) == 0);

    // Every byte of the buffer was read, and a write that is larger than the buffer.
    stream = __OpenDisk(100, 8);
    __CheckNext(stream, 0, 8);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    CHECK(fwrite("0123456789", 1, 10, stream) == 10);
    __CloseDisk(stream, 100, 8, "0123456789");

    // The descriptor cannot go back. Nothing is written then, as it would end up in
    // the wrong place, and the unread bytes are still there.
    stream = __OpenDisk(40, 32);
    __CheckNext(stream, 0, 1);
    g_diskFailSeeks = 1;
    CHECK(fwrite("#", 1, 1, stream) == 0 && ferror(stream) != 0);
    clearerr(stream);
    CHECK(fputc('#', stream) == EOF && ferror(stream) != 0);
    clearerr(stream);
    CHECK(putw('#', stream) == EOF && ferror(stream) != 0);
    g_diskFailSeeks = 0;
    __CheckNext(stream, 1, 39);
    __CloseDisk(stream, 40, 0, "");

    // Reads after writes. The data is written before the buffer is filled again.
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    __CheckNext(stream, 3, 2);
    __CloseDisk(stream, 40, 0, "abc");
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
    CHECK(fread(data, 1, 2, stream) == 2 && data[0] == __FileByte(3) && data[1] == __FileByte(4));
    __CloseDisk(stream, 40, 0, "abc");

    // A flush in the middle of the data. The next write goes on there.
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -2, SEEK_CUR) == 0);
    CHECK(fflush(stream) == 0);
    CHECK(fwrite("X", 1, 1, stream) == 1);
    __CloseDisk(stream, 40, 0, "aXc");

    // A stream that is only read does not move its descriptor at the exit.
    stream = __OpenDisk(40, 32);
    stream->Flags &= ~_IOWR;
    __CheckNext(stream, 0, 1);
    CHECK(fflush(stream) == 0 && g_diskPosition == 32);
    __CloseDisk(stream, 40, 0, "");
}

static void
__CheckSeeks(void)
{
    // Offsets from the current position 5. The buffer has the first 32 bytes.
    static const int offsets[] = { -5, -1, 0, 1, 26, 27, 28, 32, 100 };
    FILE*            stream;
    size_t           i;
    int              target;

    for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        target = 5 + offsets[i];

        stream = __OpenDisk(200, 32);
        __CheckNext(stream, 0, 5);
        CHECK(ftelli64(stream) == 5);
        CHECK(fseeki64(stream, offsets[i], SEEK_CUR) == 0);
        CHECK(ftelli64(stream) == target);
        __CheckNext(stream, target, 3);
        CHECK(fseeki64(stream, target, SEEK_SET) == 0);
        CHECK(ftelli64(stream) == target);
        __CheckNext(stream, target, 3);
        CHECK(fseeki64(stream, target - 200, SEEK_END) == 0);
        CHECK(ftelli64(stream) == target);
        __CheckNext(stream, target, 3);
        CHECK(fclose(stream) == 0);
    }

    // A seek in the buffer does not touch the descriptor. A seek that fails leaves
    // the stream where it was.
    stream = __OpenDisk(200, 32);
    __CheckNext(stream, 0, 5);
    g_diskFailSeeks = 1;
    CHECK(fseeki64(stream, 4, SEEK_CUR) == 0);
    CHECK(fseeki64(stream, 100, SEEK_CUR) == -1);
    CHECK(fseeki64(stream, 100, SEEK_SET) == -1);
    g_diskFailSeeks = 0;
    CHECK(ftelli64(stream) == 9);
    __CheckNext(stream, 9, 3);
    CHECK(fclose(stream) == 0);

    // The end of the file includes the data that is still in the buffer.
    stream = __OpenDisk(0, 32);
    CHECK(fwrite("abcdef", 1, 6, stream) == 6);
    CHECK(fseeki64(stream, -2, SEEK_END) == 0 && ftelli64(stream) == 4);
    CHECK(fgetc(stream) == 'e');
    CHECK(fclose(stream) == 0);

    // The position is never negative after a character was pushed back.
    stream = __OpenDisk(40, 32);
    CHECK(ungetc('Z', stream) == 'Z' && ftelli64(stream) == 0);
    CHECK(fclose(stream) == 0);
}

static void
__CheckShortWrites(void)
{
    FILE* stream;
    char  data[10];

    // The file takes a few bytes at a time.
    stream = __OpenDisk(0, 32);
    g_diskWriteLimit = 4;
    CHECK(fwrite("0123456789", 1, 10, stream) == 10);
    CHECK(fflush(stream) == 0 && g_diskSize == 10 && ferror(stream) == 0);
    CHECK(memcmp(g_disk, "0123456789", 10) == 0);
    CHECK(fclose(stream) == 0);

    // It is full halfway. The rest stays in the buffer and is written later.
    stream = __OpenDisk(0, 32);
    CHECK(fwrite("0123456789", 1, 10, stream) == 10);
    g_diskRoom = 4;
    CHECK(fflush(stream) == -1 && g_diskSize == 4 && ferror(stream) != 0);
    CHECK(ftelli64(stream) == 10);
    CHECK(fwrite("ab", 1, 2, stream) == 2);
    g_diskRoom = SIZE_MAX;
    CHECK(fflush(stream) == 0 && g_diskSize == 12);
    CHECK(memcmp(g_disk, "0123456789ab", 12) == 0);
    CHECK(fclose(stream) == 0);

    // The buffer has 3 bytes, and fwrite fills it with 5 of its own. The file takes
    // none, 2 or 6 of the 8. Only bytes that are in the file count, and the first 3
    // are not lost.
    for (size_t room = 0; room <= 6; room += room == 0 ? 2 : 4) {
        stream = __OpenDisk(0, 8);
        CHECK(fwrite("012", 1, 3, stream) == 3);
        g_diskRoom = room;
        CHECK(fwrite("3456789a", 1, 8, stream) == (room > 3 ? room - 3 : 0) && ferror(stream) != 0);
        g_diskRoom = SIZE_MAX;
        CHECK(fclose(stream) == 0);
        CHECK(g_diskSize == (room > 3 ? room : 3) && memcmp(g_disk, "0123456789a", g_diskSize) == 0);
    }

    // fread takes the 4 bytes that are in the buffer, and writes them to the file
    // before it reads on. When that fails, they are one complete element.
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abcd", 1, 4, stream) == 4);
    CHECK(fseeki64(stream, -4, SEEK_CUR) == 0);
    g_diskRoom = 0;
    CHECK(fread(data, 3, 3, stream) == 1 && memcmp(data, "abcd", 4) == 0);
    CHECK(ferror(stream) != 0 && feof(stream) == 0);
    g_diskRoom = SIZE_MAX;
    __CloseDisk(stream, 40, 0, "abcd");

    // A write that goes directly to a file that takes nothing.
    stream = __OpenDisk(0, 8);
    g_diskRoom = 20;
    CHECK(fwrite(g_disk, 1, 100, stream) == 20 && ferror(stream) != 0);
    g_diskRoom = SIZE_MAX;
    CHECK(fclose(stream) == 0);
}

// Characters that are pushed back in front of data that is not in the file yet.
static void
__CheckPushBackAfterWrite(void)
{
    FILE*   stream;
    wchar_t wide;

    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -3, SEEK_CUR) == 0 && fgetc(stream) == 'a');
    CHECK(ungetc('Z', stream) == 'Z');
    CHECK(fgetc(stream) == 'Z' && fgetc(stream) == 'b' && fgetc(stream) == 'c');
    __CheckNext(stream, 3, 1);
    __CloseDisk(stream, 40, 0, "abc");

    // The same character changes nothing, so no write is needed.
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -3, SEEK_CUR) == 0 && fgetc(stream) == 'a');
    CHECK(ungetc('a', stream) == 'a' && g_diskPosition == 0);
    CHECK(fgetc(stream) == 'a' && fgetc(stream) == 'b');
    __CloseDisk(stream, 40, 0, "abc");

    // The data cannot be written, so the character is refused.
    stream = __OpenDisk(40, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    g_diskRoom = 0;
    CHECK(ungetc('Z', stream) == EOF);
    g_diskRoom = SIZE_MAX;
    __CloseDisk(stream, 40, 0, "abc");

    // The result is the character as an unsigned char.
    stream = __OpenDisk(40, 32);
    CHECK(ungetc(-23, stream) == 233 && fgetc(stream) == 233);
    CHECK(ungetc(255, stream) == 255 && fgetc(stream) == 255);
    CHECK(fclose(stream) == 0);

    // A wide character can have bytes that are negative as a char, and 255.
    stream = __OpenDisk(40, 32);
    wide = 0xFFE9;
    CHECK(ungetwc(wide, stream) == wide);
    CHECK(fgetc(stream) == 0xE9 && fgetc(stream) == 0xFF);
    CHECK(fclose(stream) == 0);
}

// Runs calls in a random order and compares each result with a plain array. The
// sequence is the same in every run. In append mode every write goes to the end.
static void
__CheckRandom(int unbuffered, int append)
{
    static char expected[4000];
    char        data[40];
    FILE*       stream;
    uint32_t    seed = 1;
    size_t      size = 200;
    size_t      position = 0;
    size_t      count;
    size_t      i;
    int         step;

    stream = __OpenDisk(size, 16);
    if (unbuffered) {
        CHECK(setvbuf(stream, NULL, _IONBF, 0) == 0);
    }
    if (append) {
        stdio_handle_get(stream->IOD)->XTFlags |= __IO_APPEND;
        stream->Flags &= ~_IOAPPEND;
    }
    g_diskWriteLimit = 7;
    memcpy(expected, g_disk, sizeof(expected));
    for (step = 0; step < 200000; step++) {
        seed = seed * 1103515245U + 12345U;
        count = (seed >> 8) % sizeof(data);
        switch ((seed >> 20) % 8) {
            case 0:
                CHECK(fgetc(stream) == (position < size ? (unsigned char)expected[position] : EOF));
                position += position < size ? 1 : 0;
                break;
            case 1:
                i = position < size ? size - position : 0;
                i = i < count ? i : count;
                CHECK(fread(data, 1, count, stream) == i);
                CHECK(memcmp(data, &expected[position], i) == 0);
                position += i;
                break;
            case 2:
            case 3:
                // One byte with fputc, or several with fwrite.
                if ((seed >> 20) % 8 == 2) {
                    count = 1;
                }
                if (count == 0 || (append ? size + count > 3500 : position + count > 300)) {
                    break;
                }
                position = append ? size : position;
                for (i = 0; i < count; i++) {
                    data[i] = expected[position + i] = (char)(seed >> (i % 24));
                }
                if (count == 1) {
                    CHECK(fputc(data[0], stream) == data[0]);
                } else {
                    CHECK(fwrite(data, 1, count, stream) == count);
                }
                position += count;
                size = position > size ? position : size;
                break;
            case 4:
                CHECK(fseeki64(stream, (long long)count - (long long)(position < 20 ? position : 20), SEEK_CUR) == 0);
                position += count - (position < 20 ? position : 20);
                break;
            case 5:
                position = (seed >> 8) % (size + 1);
                if (count % 2) {
                    CHECK(fseeki64(stream, (long long)position, SEEK_SET) == 0);
                } else {
                    CHECK(fseeki64(stream, (long long)position - (long long)size, SEEK_END) == 0);
                }
                break;
            case 6:
                CHECK(fflush(stream) == 0 && g_diskPosition == position);
                break;
            default:
                // A character is refused at the first byte of unwritten data. A seek
                // ends its effect, but the position stays one less.
                if (ungetc((int)count, stream) != EOF) {
                    if (seed >> 31) {
                        position -= position > 0 ? 1 : 0;
                        CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
                        break;
                    }
                    CHECK(fgetc(stream) == (int)count);
                }
                CHECK(fseeki64(stream, (long long)position, SEEK_SET) == 0);
                break;
        }
        CHECK(ftelli64(stream) == (long long)position);
        // A seek can leave a gap behind the end, which the next write fills with 0.
    }
    CHECK(ferror(stream) == 0 && fclose(stream) == 0);
    CHECK(g_diskSize == size && memcmp(g_disk, expected, size) == 0);
}

// fflush(NULL) flushes every stream and reports a failure of any of them.
static void
__CheckFlushAll(void)
{
    FILE* first;
    FILE* disk;
    FILE* last;
    int   error;

    first = __OpenFile(0, _IOFBF);
    disk = __OpenDisk(0, 32);
    last = __OpenFile(0, _IOFBF);
    CHECK(fflush(NULL) == 0);

    // The first and the last stream fail. The one between them is written.
    CHECK(fwrite("abc", 1, 3, first) == 3);
    CHECK(fwrite("disk", 1, 4, disk) == 4);
    g_writesLeft = 0;
    g_errno = 0;
    CHECK(fflush(first) == EOF);
    error = g_errno;
    CHECK(error != 0);
    g_errno = 0;
    CHECK(fflush(NULL) == EOF && g_errno == error);
    CHECK(g_diskSize == 4 && memcmp(g_disk, "disk", 4) == 0 && ferror(disk) == 0);
    CHECK(fwrite("def", 1, 3, last) == 3);
    CHECK(fwrite("more", 1, 4, disk) == 4);
    CHECK(fflush(NULL) == EOF && g_diskSize == 8);

    // Nothing is lost, and the next flush works.
    g_writesLeft = -1;
    CHECK(fflush(NULL) == 0);
    CHECK(g_outputSize == 6 && memcmp(g_output, "abcdef", 6) == 0);
    g_expectedFileBytes += 6;
    CHECK(fclose(first) == 0 && fclose(disk) == 0 && fclose(last) == 0);
    CHECK(g_warningLines == 3);
    g_warningLines = 0;
}

static void
__SetBothFlags(FILE* stream)
{
    stream->Flags |= _IOEOF | _IOERR;
}

// A seek that works clears the end of file flag and keeps the error flag. One that
// fails changes nothing.
static void
__CheckSeekFlags(void)
{
    FILE*  stream;
    fpos_t position;
    int    unbuffered;

    for (unbuffered = 0; unbuffered < 2; unbuffered++) {
        stream = __OpenDisk(100, 32);
        if (unbuffered) {
            CHECK(setvbuf(stream, NULL, _IONBF, 0) == 0);
        }
        __CheckNext(stream, 0, 5);
        CHECK(fgetpos(stream, &position) == 0 && position == 5);

        __SetBothFlags(stream);
        CHECK(fseeki64(stream, 1, SEEK_CUR) == 0);
        CHECK(feof(stream) == 0 && ferror(stream) != 0);
        __SetBothFlags(stream);
        CHECK(fseeki64(stream, 90, SEEK_SET) == 0);
        CHECK(feof(stream) == 0 && ferror(stream) != 0);
        __SetBothFlags(stream);
        CHECK(fsetpos(stream, &position) == 0);
        CHECK(feof(stream) == 0 && ferror(stream) != 0);
        __CheckNext(stream, 5, 2);

        // The character that was pushed back is still there after a failed seek.
        CHECK(ungetc('Z', stream) == 'Z');
        __SetBothFlags(stream);
        g_diskFailSeeks = 1;
        CHECK(fseeki64(stream, 90, SEEK_SET) == -1);
        CHECK(feof(stream) != 0 && ferror(stream) != 0);
        rewind(stream);
        CHECK(feof(stream) != 0 && ferror(stream) == 0);
        g_diskFailSeeks = 0;
        CHECK(fgetc(stream) == 'Z');
        __CheckNext(stream, 7, 1);

        // A character that is pushed back counts in the position, and a seek starts
        // from there.
        CHECK(ftelli64(stream) == 8);
        CHECK(ungetc('Z', stream) == 'Z' && ftelli64(stream) == 7);
        CHECK(fseeki64(stream, 0, SEEK_CUR) == 0 && ftelli64(stream) == 7);
        __CheckNext(stream, 7, 1);
        CHECK(ungetc('Z', stream) == 'Z' && fseeki64(stream, 2, SEEK_CUR) == 0);
        __CheckNext(stream, 9, 1);
        rewind(stream);
        CHECK(ungetc('Z', stream) == 'Z' && ftelli64(stream) == 0);
        CHECK(fseeki64(stream, 0, SEEK_CUR) == 0);
        __CheckNext(stream, 0, 1);

        // rewind clears both flags.
        __SetBothFlags(stream);
        rewind(stream);
        CHECK(feof(stream) == 0 && ferror(stream) == 0);
        __CheckNext(stream, 0, 2);
        CHECK(fclose(stream) == 0);
    }
}

// The position of a stream in append mode, which has written data in its buffer.
static void
__CheckAppendPosition(void)
{
    FILE*           stream;
    stdio_handle_t* handle;

    stream = __OpenDisk(40, 32);
    handle = stdio_handle_get(stream->IOD);
    handle->XTFlags |= __IO_APPEND;
    stream->Flags &= ~_IOAPPEND;
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(ftelli64(stream) == 43 && g_diskSize == 40);
    CHECK(atomic_load(&handle->Uses) == 1);
    CHECK(fputc('d', stream) == 'd');
    CHECK(ftelli64(stream) == 44);
    CHECK(fflush(stream) == 0 && ftelli64(stream) == 44);
    __CloseDisk(stream, 44, 40, "abcd");

    // Bytes that were read are not written, so their position is their own.
    stream = __OpenDisk(40, 32);
    stdio_handle_get(stream->IOD)->XTFlags |= __IO_APPEND;
    stream->Flags &= ~_IOAPPEND;
    __CheckNext(stream, 0, 2);
    CHECK(ftelli64(stream) == 2);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(ftelli64(stream) == 43);
    __CloseDisk(stream, 43, 40, "abc");

    // stdout has no flag for a seek either, but it writes where its descriptor is.
    stream = __OpenDisk(40, 32);
    stream->Flags &= ~_IOAPPEND;
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(ftelli64(stream) == 3);
    g_errno = 0;
    CHECK(fseeki64(stream, 0, SEEK_SET) == -1 && g_errno == EACCES);
    __CloseDisk(stream, 40, 0, "abc");
}

static void
__SetAppendMode(FILE* stream)
{
    stdio_handle_get(stream->IOD)->XTFlags |= __IO_APPEND;
    stream->Flags &= ~_IOAPPEND;
}

// Reads of a stream in append mode start where a seek went. Its writes go to the end.
static void
__CheckAppendSeek(void)
{
    FILE* stream;
    int   unbuffered;

    for (unbuffered = 0; unbuffered < 2; unbuffered++) {
        stream = __OpenDisk(40, 32);
        __SetAppendMode(stream);
        if (unbuffered) {
            CHECK(setvbuf(stream, NULL, _IONBF, 0) == 0);
        }
        CHECK(fseeki64(stream, 10, SEEK_SET) == 0 && ftelli64(stream) == 10);
        CHECK(atomic_load(&stdio_handle_get(stream->IOD)->Uses) == 1);
        __CheckNext(stream, 10, 2);
        CHECK(fseeki64(stream, 3, SEEK_CUR) == 0);
        __CheckNext(stream, 15, 1);

        CHECK(fseeki64(stream, 5, SEEK_SET) == 0);
        CHECK(fwrite("abc", 1, 3, stream) == 3 && ftelli64(stream) == 43);

        // A move back must not make the next write replace the last byte.
        CHECK(fseeki64(stream, -1, SEEK_CUR) == 0 && ftelli64(stream) == 42);
        CHECK(fgetc(stream) == 'c');
        CHECK(fseeki64(stream, -2, SEEK_CUR) == 0);
        CHECK(fwrite("X", 1, 1, stream) == 1 && ftelli64(stream) == 44);
        rewind(stream);
        __CheckNext(stream, 0, 3);
        __CloseDisk(stream, 44, 40, "abcX");
    }

    // The same with data that is still in the buffer.
    stream = __OpenDisk(40, 32);
    __SetAppendMode(stream);
    CHECK(fwrite("abc", 1, 3, stream) == 3);
    CHECK(fseeki64(stream, -1, SEEK_CUR) == 0);
    CHECK(fwrite("X", 1, 1, stream) == 1);
    __CloseDisk(stream, 44, 40, "abcX");
}

/**
 * fmemopen. Every buffer that the test hands over is allocated with its exact size.
 */

#define MEMORY_SIZE 8

static char*
__NewMemory(const char* text)
{
    char* memory = malloc(MEMORY_SIZE);

    CHECK(memory != NULL);
    memset(memory, '#', MEMORY_SIZE);
    memcpy(memory, text, strlen(text));
    return memory;
}

static FILE*
__OpenMemory(char* memory, const char* mode, int bufferMode)
{
    FILE* stream = fmemopen(memory, MEMORY_SIZE, mode);

    CHECK(stream != NULL);
    CHECK(setvbuf(stream, NULL, bufferMode, 0) == 0);
    return stream;
}

// Writes length bytes to a stream of 8 bytes. text has no byte behind its last one.
static void
__CheckMemoryWrite(size_t length)
{
    char*  memory = __NewMemory("");
    char*  text = malloc(length);
    FILE*  stream = __OpenMemory(memory, "wb", _IONBF);
    size_t fits = length < MEMORY_SIZE ? length : MEMORY_SIZE;
    size_t i;

    CHECK(text != NULL);
    memset(text, 'a', length);
    CHECK(memory[0] == 0);
    CHECK(fwrite(text, 1, length, stream) == fits);
    CHECK((ferror(stream) != 0) == (length > MEMORY_SIZE));
    CHECK(fclose(stream) == 0);
    for (i = 0; i < MEMORY_SIZE; i++) {
        CHECK(memory[i] == (i < fits ? 'a' : i == fits ? 0 : '#'));
    }
    free(text);
    free(memory);
}

static void
__CheckMemoryModes(void)
{
    char* memory;
    char  data[2 * MEMORY_SIZE];
    FILE* stream;

    // "r" reads the whole buffer and changes nothing.
    memory = __NewMemory("hello");
    stream = __OpenMemory(memory, "rb", _IONBF);
    CHECK(fwrite("X", 1, 1, stream) == 0 && ferror(stream) != 0);
    CHECK(fread(data, 1, sizeof(data), stream) == MEMORY_SIZE && feof(stream) != 0);
    CHECK(memcmp(data, "hello###", MEMORY_SIZE) == 0 && fclose(stream) == 0);
    CHECK(memcmp(memory, "hello###", MEMORY_SIZE) == 0);

    // "r+" replaces bytes, and what is behind them stays.
    stream = __OpenMemory(memory, "r+b", _IOFBF);
    CHECK(fwrite("J", 1, 1, stream) == 1 && fclose(stream) == 0);
    CHECK(memcmp(memory, "Jello###", MEMORY_SIZE) == 0);
    free(memory);

    // "a" goes on at the first zero byte.
    memory = __NewMemory("abc");
    memory[3] = 0;
    stream = __OpenMemory(memory, "a+b", _IOFBF);
    CHECK(ftelli64(stream) == 3);
    CHECK(fwrite("de", 1, 2, stream) == 2 && ftelli64(stream) == 5);
    rewind(stream);
    CHECK(fread(data, 1, sizeof(data), stream) == 5 && memcmp(data, "abcde", 5) == 0);
    CHECK(fclose(stream) == 0);
    CHECK(memcmp(memory, "abcde\0##", MEMORY_SIZE) == 0);
    free(memory);

    // There is no zero byte in the buffer, so there is no room.
    memory = __NewMemory("");
    stream = __OpenMemory(memory, "ab", _IONBF);
    CHECK(ftelli64(stream) == MEMORY_SIZE);
    CHECK(fwrite("X", 1, 1, stream) == 0 && ferror(stream) != 0);
    CHECK(fclose(stream) == 0 && memcmp(memory, "########", MEMORY_SIZE) == 0);
    free(memory);

    // A buffer of the stream. Only bytes that were written can be read.
    stream = __OpenMemory(NULL, "w+b", _IOFBF);
    CHECK(fgetc(stream) == EOF);
    CHECK(fwrite("abc", 1, 3, stream) == 3 && fseeki64(stream, 0, SEEK_SET) == 0);
    CHECK(fread(data, 1, sizeof(data), stream) == 3 && memcmp(data, "abc", 3) == 0);
    CHECK(fclose(stream) == 0);

    // The data is still in the stream buffer when fclose finds that it does not fit.
    memory = __NewMemory("");
    stream = __OpenMemory(memory, "wb", _IOFBF);
    CHECK(fwrite("0123456789", 1, 10, stream) == 10);
    CHECK(fclose(stream) == EOF && g_warningLines == 1);
    g_warningLines = 0;
    CHECK(memcmp(memory, "01234567", MEMORY_SIZE) == 0);
    free(memory);
}

static void
__CheckMemoryPositions(void)
{
    char* memory = __NewMemory("");
    FILE* stream = __OpenMemory(memory, "w+b", _IONBF);
    int   unread;

    // The end is the one of the contents. A seek can go behind it, up to the size.
    CHECK(fwrite("abcd", 1, 4, stream) == 4);
    CHECK(fseeki64(stream, -1, SEEK_END) == 0 && ftelli64(stream) == 3);
    CHECK(ioctl(stream->IOD, FIONREAD, &unread) == 0 && unread == 1);
    CHECK(fgetc(stream) == 'd' && fgetc(stream) == EOF);
    CHECK(fseeki64(stream, -1, SEEK_SET) == -1 && fseeki64(stream, MEMORY_SIZE + 1, SEEK_SET) == -1);
    CHECK(ftelli64(stream) == 4);
    CHECK(fseeki64(stream, MEMORY_SIZE, SEEK_SET) == 0);
    CHECK(ioctl(stream->IOD, FIONREAD, &unread) == 0 && unread == 0);
    CHECK(fgetc(stream) == EOF);
    CHECK(fseeki64(stream, 6, SEEK_SET) == 0 && fgetc(stream) == EOF);
    CHECK(fwrite("g", 1, 1, stream) == 1 && memory[6] == 'g' && memory[7] == 0);

    // The size of the contents changes in place, as the buffer is not the stream's.
    CHECK(chsize(stream->IOD, MEMORY_SIZE + 1) == -1 && chsize(stream->IOD, -1) == -1);
    CHECK(chsize(stream->IOD, 2) == 0);
    CHECK(memcmp(memory, "ab\0\0\0\0\0\0", MEMORY_SIZE) == 0);
    CHECK(chsize(stream->IOD, MEMORY_SIZE) == 0);
    CHECK(fseeki64(stream, 0, SEEK_END) == 0 && ftelli64(stream) == MEMORY_SIZE);
    CHECK(fclose(stream) == 0);
    free(memory);
}

static void
__CheckMemoryStreams(void)
{
    size_t length;

    for (length = 1; length <= MEMORY_SIZE + 2; length++) {
        __CheckMemoryWrite(length);
    }
    __CheckMemoryModes();
    __CheckMemoryPositions();
}

// A seek ends the effect of ungetc, also when it stays close.
static void
__CheckSeekAfterPushBack(void)
{
    static const int offsets[] = { -4, -1, 0, 1, 20 };
    FILE*            stream;
    size_t           i;

    // The character takes the place of byte 4, and the position is 4.
    for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        stream = __OpenDisk(100, 32);
        __CheckNext(stream, 0, 5);
        CHECK(ungetc('#', stream) == '#' && ftelli64(stream) == 4);
        CHECK(fseeki64(stream, offsets[i], SEEK_CUR) == 0);
        __CheckNext(stream, 4 + offsets[i], 8);

        // The buffer matches the file again, so a seek inside it needs no descriptor.
        g_diskFailSeeks = 1;
        CHECK(fseeki64(stream, -2, SEEK_CUR) == 0);
        g_diskFailSeeks = 0;
        __CheckNext(stream, 4 + offsets[i] + 6, 1);
        CHECK(fclose(stream) == 0);
    }

    // The character was read already, and the seek goes back over it.
    stream = __OpenDisk(100, 32);
    __CheckNext(stream, 0, 5);
    CHECK(ungetc('#', stream) == '#' && fgetc(stream) == '#');
    CHECK(fseeki64(stream, -1, SEEK_CUR) == 0);
    __CheckNext(stream, 4, 3);
    CHECK(fclose(stream) == 0);

    // Two characters, one of them in front of the first byte of the buffer. There is
    // room for it, as the file is smaller than the buffer.
    stream = __OpenDisk(20, 32);
    __CheckNext(stream, 0, 1);
    CHECK(ungetc('Y', stream) == 'Y' && ungetc('Z', stream) == 'Z');
    CHECK(fseeki64(stream, 1, SEEK_CUR) == 0);
    __CheckNext(stream, 1, 3);
    CHECK(fclose(stream) == 0);
}

// The stream and its descriptor are gone after fclose, also when it fails.
static void
__CheckFailedClose(void)
{
    FILE* stream;
    int   iod;

    stream = __OpenDisk(0, 32);
    iod = stream->IOD;
    CHECK(fwrite("0123456789", 1, 10, stream) == 10);
    g_diskRoom = 4;
    g_errno = 0;
    CHECK(fclose(stream) == EOF && g_errno != 0);
    CHECK(stdio_handle_get(iod) == NULL && g_warningLines == 1);
    g_warningLines = 0;

    // The rest is lost, and nothing writes it later.
    g_diskRoom = SIZE_MAX;
    CHECK(fflush(NULL) == 0);
    CHECK(g_diskSize == 4 && memcmp(g_disk, "0123", 4) == 0);

    // All data is written, and only the way back to the unread byte fails.
    stream = __OpenDisk(0, 32);
    CHECK(fwrite("abc", 1, 3, stream) == 3 && fseeki64(stream, -1, SEEK_CUR) == 0);
    g_diskFailSeeks = 1;
    CHECK(fclose(stream) == 0 && g_warningLines == 0);
    g_diskFailSeeks = 0;
    CHECK(g_diskSize == 3 && memcmp(g_disk, "abc", 3) == 0);
}

// size * count does not fit in a size_t. The product wraps around to 0 or to 2.
static void
__CheckOverflow(void)
{
    static const size_t sizes[] = { SIZE_MAX / 2 + 1, SIZE_MAX / 2 + 2 };
    FILE*               stream;
    char                data[4] = "...";
    size_t              i;

    stream = __OpenDisk(40, 32);
    __CheckNext(stream, 0, 1);
    for (i = 0; i < 2; i++) {
        g_errno = 0;
        CHECK(fread(data, sizes[i], 2, stream) == 0);
        CHECK(ferror(stream) != 0 && feof(stream) == 0 && g_errno == EOVERFLOW);
        clearerr(stream);
        g_errno = 0;
        CHECK(fwrite(data, 2, sizes[i], stream) == 0);
        CHECK(ferror(stream) != 0 && g_errno == EOVERFLOW);
        clearerr(stream);
    }
    CHECK(memcmp(data, "...", 4) == 0);

    // No bytes at all is no error.
    CHECK(fread(data, 0, SIZE_MAX, stream) == 0 && fwrite(data, SIZE_MAX, 0, stream) == 0);
    CHECK(ferror(stream) == 0);
    __CheckNext(stream, 1, 2);
    __CloseDisk(stream, 40, 0, "");
}

// Scenarios:
//   (none)        Every stream operation on the standard streams, then exit().
//   exit          Only exit(), like a service that fails during setup before
//                 it writes anything. That was the signal 8 seen from served.
//   bad           Calls on a descriptor that is not open, then exit().
//   fread         Reads from the file of the test, then exit().
//   ungetc        Pushes characters back to the file of the test, then exit().
//   fwrite        Writes to the file of the test, then exit().
//   update        Reads, writes and seeks on one stream, then exit().
//   rules         Rules of the C standard, then exit().
//   memory        Streams of fmemopen, then exit().
//   exit-full     exit() with data in a buffer that the file does not take.
//   exit N        N more descriptors are open at exit().
//   count N       The same, but the test calls __close_io_descriptors itself
//                 the way __CleanupSTDIO does and checks the counts.
//   exit-nomem N  The same as exit N, but the allocation of the list of
//                 descriptors to close fails.
//   exit-stuck N, exit-nomem-stuck N
//                 The same as exit N and exit-nomem N, with one more shared
//                 descriptor whose close fails and leaves it open.
int
main(int argc, char** argv)
{
    stdio_handle_t* handle;
    stdio_handle_t* copy;
    char            buffer[8];
    int             iod;
    int             count;
    int             priority;

    CHECK(atexit(__CheckCleanup) == 0);
    StdioInitialize();
    StdioConfigureStandardHandles();
    if (argc > 1 && strcmp(argv[1], "exit") == 0 && argc == 2) {
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "bad") == 0) {
        __CheckUnknownDescriptor();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "fread") == 0) {
        __CheckFread();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "ungetc") == 0) {
        __CheckUngetc();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "fwrite") == 0) {
        __CheckFwrite();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "update") == 0) {
        __CheckReadThenWrite();
        __CheckSeeks();
        __CheckShortWrites();
        __CheckPushBackAfterWrite();
        __CheckRandom(0, 0);
        __CheckRandom(1, 0);
        __CheckRandom(0, 1);
        __CheckRandom(1, 1);
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "rules") == 0) {
        __CheckFlushAll();
        __CheckSeekFlags();
        __CheckAppendPosition();
        __CheckAppendSeek();
        __CheckSeekAfterPushBack();
        __CheckFailedClose();
        __CheckOverflow();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "memory") == 0) {
        __CheckMemoryStreams();
        exit(0);
    }

    if (argc > 1 && strcmp(argv[1], "exit-full") == 0) {
        CHECK(fwrite("abc", 1, 3, __OpenDisk(0, 32)) == 3);
        g_diskRoom = 0;
        exit(0);
    }

    if (argc == 3) {
        count = atoi(argv[2]);
        CHECK(count >= 0);
        priority = __OpenDescriptors(count);
        if (strstr(argv[1], "-stuck") != NULL) {
            CHECK(stdio_handle_create(-1, 0, 0, NULL_SIGNATURE, NULL, &handle) == 0);
            stdio_handle_set_shared(handle);
            g_stuckIod = handle->IOD;
            stdio_handle_release(handle);
        }

        if (strcmp(argv[1], "exit") == 0 || strcmp(argv[1], "exit-stuck") == 0) {
            exit(0);
        } else if (strcmp(argv[1], "count") == 0) {
            // The first pass closes everything but the priority descriptors,
            // which includes the three standard streams. The second pass
            // closes the rest.
            io_buffer_flush_all(0xFFFFU);
            CHECK(__close_io_descriptors(__IO_PRIORITY) == count - priority + 3);
            CHECK(g_fileCloses == g_expectedFileCloses);
            CHECK(g_priorityCloses == 0);
            CHECK(__close_io_descriptors(0) == priority);
            CHECK(__close_io_descriptors(0) == 0);
            exit(0);
        } else if (strcmp(argv[1], "exit-nomem") == 0 || strcmp(argv[1], "exit-nomem-stuck") == 0) {
            g_failCoreAllocations = 1;
            exit(0);
        }
        __Fail(__LINE__, "unknown scenario");
    }

    // Every standard descriptor goes nowhere, and still has operations.
    for (iod = STDIN_FILENO; iod <= STDERR_FILENO; iod++) {
        handle = stdio_handle_get(iod);
        CHECK(handle != NULL);
        CHECK(handle->Signature == NULL_SIGNATURE);
        CHECK(handle->Stream != NULL);
    }

    // Raw writes report every byte as written.
    CHECK(write(STDOUT_FILENO, "out", 3) == 3);
    CHECK(write(STDERR_FILENO, "err", 3) == 3);

    // stderr is unbuffered, so fputc writes straight to the descriptor. This
    // is the path of the served crash, vfprintf to streamout to fputc to write.
    CHECK(fputc('x', stderr) == 'x');
    CHECK(__Print(stderr, "%s %d\n", "error", 42) == 9);
    CHECK(ferror(stderr) == 0);

    // stdout is line buffered. The newline and fflush write the buffer out.
    CHECK(__Print(stdout, "%s\n", "line") == 5);
    CHECK(fputs("buffered", stdout) >= 0);
    CHECK(fflush(stdout) == 0);
    CHECK(ferror(stdout) == 0);

    // stdin reads end of file, both raw and through the stream.
    CHECK(read(STDIN_FILENO, buffer, sizeof(buffer)) == 0);
    CHECK(fgetc(stdin) == EOF);
    CHECK(feof(stdin) != 0);
    CHECK(ferror(stdin) == 0);

    // Seeking the empty stream reports position 0.
    CHECK(lseeki64(STDOUT_FILENO, 0, SEEK_CUR) == 0);

    // A copy gets the same operations, and closing it leaves the original.
    CHECK(stdio_handle_clone(stdio_handle_get(STDOUT_FILENO), &copy) == 0);
    CHECK(copy->Ops == stdio_handle_get(STDOUT_FILENO)->Ops);
    CHECK(write(copy->IOD, "copy", 4) == 4);
    iod = copy->IOD;
    stdio_handle_release(copy);
    CHECK(close(iod) == 0);
    CHECK(stdio_handle_get(STDOUT_FILENO) != NULL);

    // Leave something in the stdout buffer for the exit handler to flush.
    CHECK(fputs("left in the buffer", stdout) >= 0);

    // exit() flushes and closes every descriptor through __CleanupSTDIO.
    exit(0);
}
