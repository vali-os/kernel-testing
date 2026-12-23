// Test who frees a FILE of libc, and how the walks over the descriptor table use
// the handles they find. The walks are fflush(NULL), the close of all descriptors
// at exit and the selection of inherited descriptors. The table, the streams,
// fclose, fopen, freopen, fflush, the memory streams and the export are the
// production code.
//
// The other thread of each test is played by a hook, which runs right after the
// descriptor table lock was released, while a stream is written, or while a
// descriptor is exported. The order of the two is then the same in every run. A
// missing use is a use after free, and a use that is never given back leaves the
// OS handle open.

// The allocations of core.c go through __TestMalloc, so the test can fail the one
// of a new stream. stdlib.h comes first, so its malloc keeps its name.
#include <stdlib.h>
static int   g_failCoreAllocations;
static void* __TestMalloc(size_t size);
#define malloc __TestMalloc
#include "libc_descriptor_support.inc"
#undef malloc

#include <internal/_file.h>
#include <os/grants.h>
#include <os/services/file.h>

#define HANDLE_ID 700

static void*
__TestMalloc(size_t size)
{
    return g_failCoreAllocations ? NULL : malloc(size);
}

extern FILE* fmemopen(void* buffer, size_t size, const char* mode);
extern FILE* open_memstream(char** buffer, size_t* size);

// The stream lock. It is recursive, and the test has one thread. The counter is
// memory of the stream, so a lock of a freed stream is a use after free.
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    mutex->references++;
}

int
usched_mtx_trylock(struct usched_mtx* mutex)
{
    mutex->references++;
    return 0;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(mutex->references > 0);
    mutex->references--;
}

// The descriptors under the streams.
static void     (*g_duringWrite)(void);
static size_t   g_written;
static int      g_writeReleases;
static int      g_failWrites;
static int      g_failOpens;

oserr_t
OSOpenPath(const char* path, unsigned int flags, unsigned int permissions, OSHandle_t* handleOut)
{
    (void)path;
    (void)flags;
    (void)permissions;
    if (g_failOpens) {
        return OS_ENOENT;
    }
    *handleOut = (OSHandle_t) { .ID = HANDLE_ID, .Payload = malloc(1) };
    return OS_EOK;
}

int
write(int iod, const void* buffer, unsigned int length)
{
    void (*action)(void) = g_duringWrite;

    (void)buffer;
    CHECK(g_locksHeld == 0);
    CHECK(iod >= 0);
    if (g_failWrites) {
        g_errno = EIO;
        return -1;
    }
    if (action != NULL) {
        g_duringWrite = NULL;
        action();
    }
    g_written += length;

    // Says whether the file was still open when the data reached it.
    g_writeReleases = atomic_load(&g_osReleases);
    return (int)length;
}

// freopen without a name changes the access of the open file. The data has to be
// written before that, as the new access can be read-only.
static size_t g_writtenBeforeAccess;

oserr_t
ChangeFileHandleAccessFromFd(int iod, unsigned int access)
{
    (void)access;
    CHECK(stdio_handle_get(iod) != NULL);
    g_writtenBeforeAccess = g_written;
    return OS_EOK;
}

// The files are empty, so every seek ends at the position it asks for.
oserr_t
OSGetFilePosition(uuid_t handle, UInteger64_t* position)
{
    (void)handle;
    position->QuadPart = 0;
    return OS_EOK;
}

oserr_t
OSGetFileSize(uuid_t handle, UInteger64_t* size)
{
    (void)handle;
    size->QuadPart = 0;
    return OS_EOK;
}

oserr_t
OSSeekFile(uuid_t handle, UInteger64_t* position)
{
    (void)position;
    CHECK(handle == HANDLE_ID);
    return OS_EOK;
}

/**
 * The export of a descriptor.
 */

static void (*g_duringExport)(void);
static int  g_exported;
static int  g_failTokens;

oserr_t
CRTPrepareInheritedHandle(const stdio_handle_t* handle, unsigned int* flagsOut, GrantTokenOptions_t* optionsOut)
{
    void (*action)(void) = g_duringExport;

    if (action != NULL) {
        g_duringExport = NULL;
        action();
    }
    CHECK(handle->OSHandle.ID == HANDLE_ID && handle->Shared);
    *optionsOut = (GrantTokenOptions_t) {
        .ResourceType = GrantTokenResourceTypeProvider,
        .TargetType = GrantTokenTargetTypeAny,
        .Flags = GrantTokenFlagsSingleUse,
        .Scope = __FILE_READ_ACCESS
    };
    *flagsOut = 0;
    g_exported++;
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* token)
{
    CHECK(id == HANDLE_ID);
    if (g_failTokens) {
        return OS_EOOM;
    }
    *token = (GrantToken_t) { .Version = GRANT_TOKEN_VERSION, .ControlHandleID = 1,
                              .ExportGlobalHandleID = 1, .Options = *options };
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(uuid_t control)
{
    (void)control;
    return OS_EOK;
}

/**
 * Helpers.
 */

static int g_actionIod;
static FILE* g_actionStream;

static int
__Open(void)
{
    int iod = open("/file", O_RDWR);

    CHECK(iod >= 0);
    return iod;
}

// Opens a file with a stream that has unwritten data. buffer and mode go to
// setvbuf. An unbuffered stream has no data.
static FILE*
__OpenBufferedStream(char* buffer, int mode)
{
    FILE* stream = fopen("/file", "w+");

    CHECK(stream != NULL);
    if (buffer != NULL || mode != _IOFBF) {
        CHECK(setvbuf(stream, buffer, mode, 16) == 0);
    }
    io_buffer_ensure(stream);
    if (mode == _IONBF) {
        return stream;
    }
    stream->Base[0] = 'x';
    stream->Current = stream->Base + 1;
    stream->BytesValid = 1;
    stream->Flags |= _IOMOD;
    return stream;
}

static FILE*
__OpenStream(void)
{
    return __OpenBufferedStream(NULL, _IOFBF);
}

// Runs action as another thread, after the table lock was released skips times
// and then once more.
static void
__AfterLock(int skips, void (*action)(void))
{
    g_hookLock = &g_stdioObjectsLock;
    g_hookSkips = skips;
    g_hook = action;
}

// Checks that only the table uses a descriptor, and that its close cleans up.
static void
__CloseAndCheck(int iod)
{
    int before = atomic_load(&g_osReleases);

    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_osReleases) == before + 1);
}

static void
__Begin(void)
{
    CHECK(hashtable_construct(&g_stdioObjects, 0, sizeof(struct stdio_object_entry), stdio_hash, stdio_cmp) == 0);
    stdio_bitmap_initialize();
    atomic_store(&g_osReleases, 0);
    g_errorLines = 0;
    g_warningLines = 0;
    g_written = 0;
    g_exported = 0;
}

static void
__End(int expectedReleases, int expectedWarnings)
{
    CHECK(g_hook == NULL && g_duringRelease == NULL && g_duringWrite == NULL && g_duringExport == NULL);
    CHECK(g_stdioObjects.element_count == 0);
    CHECK(atomic_load(&g_osReleases) == expectedReleases);
    CHECK(g_errorLines == 0 && g_warningLines == expectedWarnings);
    hashtable_destroy(&g_stdioObjects);
    free(g_stdioHandles);
}

/**
 * What the other thread does.
 */

static void
__CloseStreamAction(void)
{
    CHECK(fclose(g_actionStream) == 0);
}

static void
__CloseAction(void)
{
    CHECK(close(g_actionIod) == 0);
}

// Closes the descriptor and opens another one with the same number. The new one
// is excluded from the first pass of the exit.
static void
__ReuseAction(void)
{
    stdio_handle_t* handle;

    CHECK(close(g_actionIod) == 0);
    CHECK(stdio_handle_create(g_actionIod, 0, __IO_PRIORITY, NULL_SIGNATURE, NULL, &handle) == 0);
    stdio_handle_release(handle);
}

/**
 * fclose. The leak check of ASan finds a stream that nobody freed, and a stream
 * that was freed twice is an error.
 */

static void
__TestClose(void)
{
    stdio_handle_t* handle;
    FILE*           stream;
    int             iod;

    __Begin();
    stream = __OpenStream();
    CHECK(atomic_load(&stdio_handle_get(stream->IOD)->Uses) == 1);
    CHECK(fclose(stream) == 0);
    CHECK(g_written == 1 && atomic_load(&g_osReleases) == 1);

    // Another user of the handle keeps the stream in memory.
    stream = __OpenStream();
    iod = stream->IOD;
    handle = stdio_handle_acquire(iod);
    CHECK(fclose(stream) == 0);
    CHECK(stdio_handle_get(iod) == NULL && atomic_load(&g_osReleases) == 1);
    CHECK(stdio_handle_stream(handle) == stream && (stream->Flags & _IOCLOSED) && stream->IOD == -1);

    // A second close of the stream finds the mark and leaves the stream to the
    // last user, whether it comes from the program or from the exit. The exit also
    // gives its use back.
    g_errno = 0;
    CHECK(fclose(stream) == -1 && g_errno == EBADFD);
    CHECK(stdio_handle_stream(handle) == stream && (stream->Flags & _IOCLOSED));
    g_errno = 0;
    CHECK(stdio_handle_close_stream(handle, stream) == -1 && g_errno == EBADFD);
    CHECK(atomic_load(&g_osReleases) == 2);

    // The data cannot be written. The stream and the descriptor are gone all the same.
    stream = __OpenStream();
    iod = stream->IOD;
    g_failWrites = 1;
    g_errno = 0;
    CHECK(fclose(stream) == -1 && g_errno != 0 && g_errno != EBADFD);
    g_failWrites = 0;
    CHECK(stdio_handle_get(iod) == NULL);
    __End(3, 1);

    // The same at the exit, which is told that the descriptor was closed.
    __Begin();
    stream = __OpenStream();
    iod = stream->IOD;
    g_failWrites = 1;
    CHECK(stdio_handle_close_stream(stdio_handle_acquire(iod), stream) == 0);
    g_failWrites = 0;
    CHECK(stdio_handle_get(iod) == NULL);
    __End(1, 1);
}

// A stream that its handle does not know any more is freed by fclose itself.
static void
__TestUnattached(void)
{
    FILE* first;
    FILE* second;
    int   iod;

    __Begin();

    // close() on the number leaves the stream to the program.
    first = fopen("/file", "w+");
    CHECK(first != NULL);
    CHECK(close(fileno(first)) == 0);
    CHECK(atomic_load(&g_osReleases) == 1 && first->IOD != -1);
    g_errno = 0;
    CHECK(fclose(first) == -1 && g_errno == EBADFD);

    // Two streams on one descriptor. The first fclose closes it.
    iod = __Open();
    first = fdopen(iod, "w+");
    second = fdopen(iod, "w+");
    CHECK(first != NULL && second != NULL && first != second);
    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(fclose(first) == 0);
    CHECK(stdio_handle_get(iod) == NULL);
    CHECK(fclose(second) == -1);

    // The same in the other order.
    iod = __Open();
    first = fdopen(iod, "w+");
    second = fdopen(iod, "w+");
    CHECK(fclose(second) == 0);
    CHECK(fclose(first) == -1);

    // Without a descriptor or without memory there is no stream, and the
    // descriptor stays as it was.
    CHECK(fdopen(500, "w+") == NULL && g_errno == EBADFD);
    iod = __Open();
    g_failCoreAllocations = 1;
    CHECK(fdopen(iod, "w+") == NULL);
    g_failCoreAllocations = 0;
    __CloseAndCheck(iod);
    __End(4, 0);
}

// The release of the OS handle fails, so the descriptor stays open.
static void
__TestFailedClose(void)
{
    FILE* stream;
    int   iod;

    __Begin();

    // The stream is gone after an fclose, and the handle must not know it.
    stream = __OpenStream();
    iod = stream->IOD;
    g_failReleases = 1;
    CHECK(fclose(stream) == -1 && g_errno == EBUSY);
    CHECK(stdio_handle_get(iod) != NULL && stdio_handle_stream(stdio_handle_get(iod)) == NULL);
    __CloseAndCheck(iod);

    // The stream stays with the descriptor when only the number was closed.
    stream = __OpenStream();
    iod = stream->IOD;
    g_failReleases = 1;
    CHECK(close(iod) == -1 && g_errno == EBUSY);
    CHECK(stdio_handle_stream(stdio_handle_get(iod)) == stream);
    CHECK(fclose(stream) == 0);

    // The exit tries a descriptor again in its second pass, without the stream.
    stream = __OpenStream();
    g_failReleases = 1;
    CHECK(__close_io_descriptors(0) == 1);
    CHECK(g_warningLines == 1);
    CHECK(__close_io_descriptors(0) == 1);
    __End(3, 1);
}

// The state of a stream after freopen is that of a new one, whatever its buffer was
// before. It is fully buffered and gets its buffer on the next use.
static void
__CheckReopened(FILE* stream)
{
    CHECK(stream->BufferMode == _IOFBF && stream->Flags == (_IORW | _IOAPPEND));
    CHECK(stream->Base == NULL && stream->Current == NULL);
    CHECK(stream->BufferSize == 0 && stream->BytesValid == 0);
    CHECK(stdio_handle_stream(stdio_handle_get(stream->IOD)) == stream);
    io_buffer_ensure(stream);
    CHECK(stream->BufferSize == 64 * 1024 && stream->Flags == (_IORW | _IOAPPEND | _IOMYBUF));
    CHECK(fclose(stream) == 0);
}

// freopen gives a stream the same flags as fopen with the same mode, and so the
// same reads, writes and seeks.
static void
__TestReopenModes(void)
{
    const char* modes[] = { "r", "w", "a", "r+", "w+", "a+", "rb", "wb", "ab", "r+b", "w+b", "a+b" };
    FILE*       opened;
    FILE*       reopened;
    int         differences = 0;
    size_t      i;

    __Begin();
    for (i = 0; i < SIZEOF_ARRAY(modes); i++) {
        stdio_handle_t* handles[2];
        bool            canRead = strchr(modes[i], 'r') != NULL || strchr(modes[i], '+') != NULL;
        bool            canWrite = strchr(modes[i], 'r') == NULL || strchr(modes[i], '+') != NULL;

        opened = fopen("/file", modes[i]);
        reopened = fopen("/other", "w+");
        CHECK(opened != NULL && reopened != NULL);
        CHECK(freopen("/file", modes[i], reopened) == reopened);

        handles[0] = stdio_handle_get(opened->IOD);
        handles[1] = stdio_handle_get(reopened->IOD);
        if (opened->Flags != reopened->Flags || opened->BufferMode != reopened->BufferMode ||
            handles[0]->XTFlags != handles[1]->XTFlags) {
            dprintf(2, "mode %-3s: fopen stream 0x%04x descriptor 0x%x, freopen stream 0x%04x descriptor 0x%x\n",
                    modes[i], opened->Flags, handles[0]->XTFlags, reopened->Flags, handles[1]->XTFlags);
            differences++;
        } else {
            CHECK(fseek(reopened, 0, SEEK_SET) == 0);
            g_errno = 0;
            CHECK(canRead || (fgetc(reopened) == EOF && g_errno == EACCES));
            g_errno = 0;
            CHECK(canWrite == (fputc('x', reopened) == 'x'));
            CHECK(canWrite || g_errno == EACCES);
        }
        CHECK(fclose(opened) == 0);
        CHECK(fclose(reopened) == 0);
    }
    CHECK(differences == 0);
    __End(3 * (int)SIZEOF_ARRAY(modes), 0);
}

// The new file cannot be opened. The old descriptor is closed by then, and another
// one can get its number. The stream must not reach that one.
static void
__TestReopenFailure(void)
{
    FILE* stream;
    int   failWrites;
    int   iod;

    // The flush before the close can fail as well. The data is lost then.
    for (failWrites = 0; failWrites < 2; failWrites++) {
        __Begin();
        stream = __OpenStream();
        iod = fileno(stream);
        g_failWrites = failWrites;
        g_failOpens = 1;
        CHECK(freopen("/other", "w+", stream) == NULL);
        g_failOpens = 0;
        g_failWrites = 0;

        CHECK(__Open() == iod);
        g_written = 0;
        (void)fputc('x', stream);
        (void)fflush(stream);
        CHECK(g_written == 0);

        CHECK(fileno(stream) == -1);
        g_errno = 0;
        CHECK(fputc('x', stream) == EOF && g_errno == EACCES);
        g_errno = 0;
        CHECK(fgetc(stream) == EOF && g_errno == EACCES);
        CHECK(fseek(stream, 0, SEEK_SET) == -1);

        // fclose frees the stream, with the error of a stream without a descriptor.
        g_errno = 0;
        CHECK(fclose(stream) == -1 && g_errno == EBADFD);
        CHECK(g_written == 0 && stdio_handle_get(iod) != NULL);
        __CloseAndCheck(iod);
        __End(2, failWrites);
    }

    // The stream can still be opened again.
    __Begin();
    stream = __OpenStream();
    g_failOpens = 1;
    CHECK(freopen("/other", "w+", stream) == NULL);
    g_failOpens = 0;
    CHECK(freopen("/other", "w+", stream) == stream);
    __CheckReopened(stream);
    __End(2, 0);
}

// freopen writes the data that is left in the buffer to the old file.
static void
__TestReopenFlush(void)
{
    FILE* stream;
    int   modes[] = { _IOFBF, _IOLBF };
    int   i;

    for (i = 0; i < 2; i++) {
        __Begin();
        stream = __OpenBufferedStream(NULL, modes[i]);
        CHECK(freopen("/other", "w+", stream) == stream);
        CHECK(g_written == 1 && g_writeReleases == 0);
        __CheckReopened(stream);
        __End(2, 0);
    }

    // A failed write is logged, and the new file is opened all the same.
    __Begin();
    stream = __OpenStream();
    stream->Flags |= _IOEOF;
    g_failWrites = 1;
    CHECK(freopen("/other", "w+", stream) == stream);
    g_failWrites = 0;
    CHECK(g_warningLines == 1 && atomic_load(&g_osReleases) == 1);
    __CheckReopened(stream);
    __End(2, 1);

    // Without a name the file stays, and so do the stream and its buffer.
    __Begin();
    stream = __OpenStream();
    CHECK(freopen(NULL, "r", stream) == stream);
    CHECK(g_writtenBeforeAccess == 1 && stream->Base != NULL);
    CHECK(fclose(stream) == 0);
    __End(1, 0);
}

// freopen frees the buffer that stdio allocated, and leaves the one that the
// program passed to setvbuf. The leak check of ASan finds a buffer that is left.
static void
__TestReopenBuffer(void)
{
    FILE* stream;
    char* buffer;
    int   modes[] = { _IOFBF, _IOLBF, _IONBF };
    int   i;

    __Begin();
    buffer = malloc(16);
    CHECK(buffer != NULL);
    stream = __OpenBufferedStream(buffer, _IOFBF);
    CHECK(stream->Base == buffer);
    CHECK(freopen("/other", "w+", stream) == stream);
    CHECK(buffer[0] == 'x');
    __CheckReopened(stream);
    free(buffer);
    __End(2, 0);

    for (i = 0; i < 3; i++) {
        __Begin();
        stream = __OpenBufferedStream(NULL, modes[i]);
        CHECK(freopen("/other", "w+", stream) == stream);
        __CheckReopened(stream);
        __End(2, 0);
    }

    // The new file cannot be opened. The stream keeps its buffer for the program.
    __Begin();
    stream = __OpenStream();
    g_failOpens = 1;
    CHECK(freopen("/other", "w+", stream) == NULL);
    g_failOpens = 0;
    CHECK(stream->Base != NULL && (stream->Flags & _IOMYBUF));
    CHECK(fclose(stream) == -1);
    __End(1, 0);
}

static void
__TestReopen(void)
{
    FILE* stream;
    int   iod;

    __Begin();
    stream = __OpenStream();
    CHECK(fflush(stream) == 0);
    CHECK(freopen("/other", "w+", stream) == stream);
    iod = stream->IOD;
    CHECK(atomic_load(&g_osReleases) == 1);
    CHECK(stdio_handle_stream(stdio_handle_get(iod)) == stream);
    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(fclose(stream) == 0);
    CHECK(atomic_load(&g_osReleases) == 2);

    // The close of the old descriptor fails. Only the new one has the stream, so
    // the exit closes the stream once.
    stream = fopen("/file", "w+");
    g_failReleases = 1;
    CHECK(freopen("/other", "w+", stream) == stream);
    CHECK(g_warningLines == 1 && g_stdioObjects.element_count == 2);
    CHECK(__close_io_descriptors(0) == 2);

    // Nothing new could be opened. The stream still belongs to the program.
    stream = fopen("/file", "w+");
    g_failOpens = 1;
    CHECK(freopen("/other", "w+", stream) == NULL);
    g_failOpens = 0;
    CHECK(g_stdioObjects.element_count == 0);
    CHECK(fclose(stream) == -1);
    __End(5, 1);
}

static void
__TestMemoryStreams(void)
{
    char   buffer[16];
    char*  memory = NULL;
    size_t size = 0;
    FILE*  stream;

    __Begin();
    stream = fmemopen(buffer, sizeof(buffer), "r+");
    CHECK(stream != NULL && fclose(stream) == 0);
    stream = open_memstream(&memory, &size);
    CHECK(stream != NULL && fclose(stream) == 0);
    __End(0, 0);
}

/**
 * ungetc. Each way out of it gives the stream lock back. Otherwise the next thread
 * that uses the stream waits forever.
 */

static void
__TestPushBackLock(void)
{
    FILE* stream;

    __Begin();
    stream = __OpenStream();
    CHECK(ungetc('x', stream) == 'x');
    CHECK(stream->Current == stream->Base && stream->Base[0] == 'x' && g_written == 0);
    CHECK(stream->Lock.references == 0);

    // The start of the buffer has its own branch. It takes no character while the
    // buffer has unwritten data.
    CHECK(ungetc('z', stream) == EOF && errno == ENOBUFS);
    CHECK(stream->Lock.references == 0);
    stream->Flags &= ~_IOMOD;
    CHECK(ungetc('z', stream) == 'z');
    CHECK(stream->Lock.references == 0);

    // There is no room, and then the stream cannot be read.
    stream->BytesValid = stream->BufferSize;
    CHECK(ungetc('y', stream) == EOF && errno == ENOBUFS);
    CHECK(stream->Lock.references == 0);
    stream->Current = stream->Base + 1;
    stream->Flags &= ~_IORD;
    CHECK(ungetc('y', stream) == EOF && errno == EACCES);
    CHECK(stream->Lock.references == 0);

    // These return before the lock is taken.
    CHECK(ungetc(EOF, stream) == EOF && ungetc('y', NULL) == EOF);
    CHECK(stream->Lock.references == 0);
    CHECK(fclose(stream) == 0);

    // Another character than the unwritten one is behind a flush, which can fail.
    stream = __OpenStream();
    g_failWrites = 1;
    CHECK(ungetc('y', stream) == EOF);
    g_failWrites = 0;
    CHECK(stream->Lock.references == 0);
    CHECK(ungetc('y', stream) == 'y' && g_written == 1);
    CHECK(stream->Lock.references == 0);
    CHECK(fclose(stream) == 0);
    __End(2, 0);
}

/**
 * fflush(NULL) while another thread closes the stream.
 */

static void
__TestFlushAndClose(void)
{
    int skips;

    // The other thread runs right after the search, and once more after the
    // stream was read from the handle.
    for (skips = 0; skips < 2; skips++) {
        __Begin();
        g_actionStream = __OpenStream();
        __AfterLock(skips, __CloseStreamAction);
        CHECK(fflush(NULL) == 0);
        CHECK(g_hook == NULL && g_written == 1);
        __End(1, 0);
    }

    // It closes the descriptor while the stream is written.
    __Begin();
    g_actionStream = __OpenStream();
    g_actionIod = g_actionStream->IOD;
    g_duringWrite = __CloseAction;
    CHECK(fflush(NULL) == 0);
    CHECK(atomic_load(&g_osReleases) == 1 && g_written == 1);
    CHECK(fclose(g_actionStream) == -1);

    // Every stream is flushed once, and a failed one is passed by.
    g_actionStream = __OpenStream();
    g_failWrites = 1;
    CHECK(fflush(NULL) == EOF);
    g_failWrites = 0;
    CHECK(fclose(g_actionStream) == 0);
    __End(2, 1);
}

/**
 * The exit while another thread closes or uses a descriptor.
 */

// Runs the first pass of the exit, with or without memory for its list.
static int
__RunExit(int withoutList)
{
    return withoutList ? __close_io_descriptors_without_list(__IO_PRIORITY) : __close_io_descriptors(__IO_PRIORITY);
}

static void
__TestExit(int withoutList)
{
    // The table lock is released once before the walk with a list, for the count.
    int             walk = withoutList ? 0 : 1;
    int             skips;
    stdio_handle_t* handle;
    FILE*           stream;

    // The other thread closes the stream that the exit has found.
    for (skips = walk; skips < walk + 2; skips++) {
        __Begin();
        g_actionStream = __OpenStream();
        __AfterLock(skips, __CloseStreamAction);
        CHECK(__RunExit(withoutList) == 1);
        CHECK(g_hook == NULL && g_written == 1);
        __End(1, 0);
    }

    // It closes the descriptor, and the number is used again. The new descriptor
    // must stay open.
    for (skips = walk; skips < walk + 2; skips++) {
        __Begin();
        g_actionIod = __Open();
        __AfterLock(skips, __ReuseAction);
        CHECK(__RunExit(withoutList) == 1);
        CHECK(g_hook == NULL);
        CHECK(stdio_handle_get(g_actionIod) != NULL);
        CHECK(close(g_actionIod) == 0);
        __End(1, 0);
    }

    // The same with a stream that has nothing to flush.
    __Begin();
    stream = fopen("/file", "w+");
    g_actionIod = stream->IOD;
    __AfterLock(walk, __ReuseAction);
    CHECK(__RunExit(withoutList) == 1);
    CHECK(stdio_handle_get(g_actionIod) != NULL);
    CHECK(close(g_actionIod) == 0);
    __End(1, 0);

    // Another thread uses a descriptor, for example in a recv that waits. The
    // exit takes it out of the table and goes on without the clean up.
    __Begin();
    stream = __OpenStream();
    handle = stdio_handle_acquire(stream->IOD);
    CHECK(__RunExit(withoutList) == 1);
    CHECK(g_stdioObjects.element_count == 0 && atomic_load(&g_osReleases) == 0);
    CHECK(handle->OSHandle.ID == HANDLE_ID && handle->Stream == stream);
    stdio_handle_release(handle);
    __End(1, 0);
}

// The whole exit handler, with the standard streams.
static void
__TestCleanup(void)
{
    __Begin();
    StdioConfigureStandardHandles();
    (void)__OpenStream();
    (void)__Open();
    __CleanupSTDIO();
    __End(2, 0);
}

/**
 * The export while another thread closes a descriptor.
 */

static oserr_t
__Export(unsigned int flags, int standardOut)
{
    struct InheritanceOptions options = { .Flags = flags, .StdOutHandle = standardOut };
    struct inheritance_export exported;
    char                      buffer[4096];
    oserr_t                   oserr;

    oserr = CRTWriteInheritanceBlock(&options, buffer, sizeof(buffer), &exported);
    CRTReleaseInheritanceBlock(&exported);
    return oserr;
}

static void
__TestExport(void)
{
    int skips;
    int iod;

    // Success and a failure after the selection. All uses are given back.
    __Begin();
    iod = __Open();
    CHECK(__Export(PROCESS_INHERIT_FILES | PROCESS_INHERIT_STDOUT, iod) == OS_EOK);
    CHECK(g_exported == 2);
    g_failTokens = 1;
    CHECK(__Export(PROCESS_INHERIT_FILES | PROCESS_INHERIT_STDOUT, iod) == OS_EOOM);
    g_failTokens = 0;
    __CloseAndCheck(iod);

    // Descriptors that a child never gets.
    iod = __Open();
    stdio_handle_set_flags(stdio_handle_get(iod), __IO_NOINHERIT);
    g_exported = 0;
    CHECK(__Export(PROCESS_INHERIT_FILES | PROCESS_INHERIT_STDOUT, iod) == OS_EOK);
    stdio_handle_set_flags(stdio_handle_get(iod), __IO_PRIORITY);
    CHECK(__Export(PROCESS_INHERIT_FILES | PROCESS_INHERIT_STDOUT, iod) == OS_ENOTSUPPORTED);
    CHECK(g_exported == 0);
    __CloseAndCheck(iod);
    __End(2, 0);

    // The other thread closes the descriptor after the walk, and after the
    // lookup of the standard descriptor.
    for (skips = 0; skips < 2; skips++) {
        __Begin();
        g_actionIod = __Open();
        __AfterLock(0, __CloseAction);
        CHECK(__Export(skips == 0 ? PROCESS_INHERIT_FILES : PROCESS_INHERIT_STDOUT, g_actionIod) == OS_EOK);
        CHECK(g_exported == 1);
        __End(1, 0);
    }

    // It closes the descriptor while it is exported.
    __Begin();
    g_actionIod = __Open();
    g_duringExport = __CloseAction;
    CHECK(__Export(PROCESS_INHERIT_FILES, 0) == OS_EOK);
    CHECK(g_exported == 1);
    __End(1, 0);
}

int
main(void)
{
    // The walks come first. A walk that takes no use then fails with a use after
    // free, and not earlier because the count of a handle is wrong.
    __TestExit(0);
    __TestExit(1);
    __TestFlushAndClose();
    __TestExport();
    __TestClose();
    __TestUnattached();
    __TestFailedClose();
    __TestReopenModes();
    __TestReopenFailure();
    __TestReopenBuffer();
    __TestReopenFlush();
    __TestReopen();
    __TestMemoryStreams();
    __TestPushBackLock();
    __TestCleanup();
    dprintf(1, "descriptor streams: fclose, freopen, memory streams, ungetc, flush, exit and export passed\n");
    return 0;
}
