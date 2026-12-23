// Test how the file calls of libc and libos, the wide character calls and the
// short lookups use the handle of their descriptor. The calls, the file
// operations of open.c, the descriptor table and close() are the production code.
// The functions of libos that ask filed are replaced.
//
// As in libc_descriptor_wait_test.c there are two kinds of calls. A call that
// needs only the ID of the file gives its use back before it waits for filed, so
// the file is released when another thread closes the descriptor. A call that uses
// memory of the handle, such as the staging buffer of a file, holds its use until
// it returns.
//
// The replaced functions close the descriptor in the middle of the wait. A hook
// closes it right after the lookup. The number can also be used again at once, and
// the call must then still work on the file it started with.

#include "libc_descriptor_support.inc"

#include <gracht/link/vali.h>
#include <inet/socket.h>
#include <internal/_file.h>
#include <internal/_tls.h>
#include <internal/_utils.h>
#include <ioctl.h>
#include <os/convert/file.h>
#include <os/grants.h>
#include <os/services/file.h>
#include <os/services/lookup.h>
#include <os/shm.h>
#include <sys/mman.h>
#include <sys_file_service_client.h>
#include <wchar.h>

// IDs of files start here. Each open gets the next one, so a call that reaches
// the wrong file is seen.
#define FIRST_FILE 700
#define SHM_ID     600
#define PAGE_SIZE  4096

// Descriptors without any operation. I/O sets and sockets are not used here.
stdio_ops_t g_iosetOps;
stdio_ops_t g_netOps;

static uuid_t        g_nextFile = FIRST_FILE;
static uuid_t        g_expectedFile;
static int           g_closeIod = -1;
static int           g_reuse;
static int           g_waits;
static oserr_t       g_fileStatus;
static int           g_memoryKind;
static struct thread_storage g_tls;

struct thread_storage*
__tls_current(void)
{
    return &g_tls;
}

oserr_t
OSOpenPath(const char* path, unsigned int flags, unsigned int permissions, OSHandle_t* handleOut)
{
    (void)path;
    (void)flags;
    (void)permissions;
    *handleOut = (OSHandle_t) { .ID = g_nextFile++, .Payload = malloc(1) };
    return OS_EOK;
}

static int
__Open(int flags)
{
    int iod = open("/file", flags);

    CHECK(iod >= 0);
    g_expectedFile = g_nextFile - 1;
    return iod;
}

// What the other thread does with g_closeIod: it closes the descriptor and, with
// g_reuse, opens another file that gets the same number.
static void
__CloseAction(void)
{
    stdio_handle_t* handle;
    int             iod = g_closeIod;

    g_closeIod = -1;
    CHECK(close(iod) == 0);
    if (g_reuse) {
        CHECK(stdio_handle_create(iod, O_RDWR, __IO_APPEND, FILE_SIGNATURE, NULL, &handle) == 0);
        stdio_handle_set_shared(handle);
        stdio_handle_set_handle(handle, &(OSHandle_t) { .ID = g_nextFile++, .Payload = malloc(1) });
        stdio_handle_release(handle);
    }
}

// Every request to filed ends up here with the ID of its file.
static oserr_t
__Wait(uuid_t file)
{
    int before = atomic_load(&g_osReleases);

    g_waits++;
    CHECK(g_locksHeld == 0);
    CHECK(file == g_expectedFile);
    if (g_closeIod != -1) {
        __CloseAction();
        CHECK(atomic_load(&g_osReleases) == before + (g_memoryKind ? 0 : 1));
    }
    return g_fileStatus;
}

/**
 * libos and filed.
 */

size_t
MemoryPageSize(void)
{
    return PAGE_SIZE;
}

oserr_t
SHMCreate(SHM_t* shm, OSHandle_t* handleOut)
{
    void* buffer = calloc(1, shm->Size);

    CHECK(buffer != NULL);
    *handleOut = (OSHandle_t) { .ID = SHM_ID, .Payload = buffer };
    return OS_EOK;
}

void*
SHMBuffer(OSHandle_t* handle)
{
    return handle->Payload;
}

oserr_t
OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* token)
{
    CHECK(id == SHM_ID);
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

oserr_t
OSTransferFileBuffer(uuid_t handle, const SHMTransfer_t* transfer, bool write, size_t* bytesTransferred)
{
    oserr_t oserr = __Wait(handle);

    (void)write;
    *bytesTransferred = oserr == OS_EOK ? transfer->RequestedLength : 0;
    return oserr;
}

oserr_t
OSGetFilePosition(uuid_t handle, UInteger64_t* position)
{
    position->QuadPart = 0;
    return __Wait(handle);
}

oserr_t
OSGetFileSize(uuid_t handle, UInteger64_t* size)
{
    size->QuadPart = 100;
    return __Wait(handle);
}

static int     g_seeks;
static oserr_t g_seekStatus;

oserr_t
OSSeekFile(uuid_t handle, UInteger64_t* position)
{
    (void)position;
    CHECK(handle == g_expectedFile);
    g_seeks++;
    return g_seekStatus;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

uuid_t
OSServiceGetFile(void)
{
    return 1;
}

uuid_t
__crt_process_id(void)
{
    return 1;
}

int
gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    (void)client;
    (void)context;
    (void)flags;
    return 0;
}

// Every request has an answer when the wait ends.
int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    return GRACHT_MESSAGE_COMPLETED;
}

// The requests for one file. Each stands for the whole wait.
static oserr_t g_requestStatus;

static int
__Request(uuid_t file)
{
    g_requestStatus = __Wait(file);
    return 0;
}

static int
__Result(oserr_t* result)
{
    *result = g_requestStatus;
    return 0;
}

int
sys_file_set_size(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
                  const uuid_t handle, const unsigned int low, const unsigned int high)
{
    (void)client; (void)context; (void)process; (void)low; (void)high;
    return __Request(handle);
}

int
sys_file_set_size_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client; (void)context;
    return __Result(result);
}

int
sys_file_set_access(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
                    const uuid_t handle, const unsigned int access)
{
    (void)client; (void)context; (void)process; (void)access;
    return __Request(handle);
}

int
sys_file_set_access_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client; (void)context;
    return __Result(result);
}

int
sys_file_get_path(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
                  const uuid_t handle)
{
    (void)client; (void)context; (void)process;
    return __Request(handle);
}

int
sys_file_get_path_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result,
                         char* path, const uint32_t length)
{
    (void)client; (void)context; (void)path; (void)length;
    return __Result(result);
}

int
sys_file_ststat(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
                const uuid_t handle)
{
    (void)client; (void)context; (void)process;
    return __Request(handle);
}

int
sys_file_ststat_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result,
                       struct sys_disk_descriptor* descriptor)
{
    (void)client; (void)context;
    memset(descriptor, 0, sizeof(*descriptor));
    if (g_requestStatus == OS_EOK) {
        descriptor->serial = strdup("");
        descriptor->model = strdup("");
    }
    return __Result(result);
}

int
sys_file_fsstat(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
                const uuid_t handle)
{
    (void)client; (void)context; (void)process;
    return __Request(handle);
}

int
sys_file_fsstat_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result,
                       struct sys_filesystem_descriptor* descriptor)
{
    (void)client; (void)context;
    memset(descriptor, 0, sizeof(*descriptor));
    if (g_requestStatus == OS_EOK) {
        descriptor->serial = strdup("");
    }
    return __Result(result);
}

int
sys_file_fstat(gracht_client_t* client, struct gracht_message_context* context, const uuid_t process,
               const uuid_t handle)
{
    (void)client; (void)context; (void)process;
    return __Request(handle);
}

int
sys_file_fstat_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result,
                      struct sys_file_descriptor* descriptor)
{
    (void)client; (void)context;
    memset(descriptor, 0, sizeof(*descriptor));
    return __Result(result);
}

oserr_t
OSFileViewCreate(OSHandle_t* handle, unsigned int flags, uint64_t offset, size_t length, void** mappingOut)
{
    (void)flags;
    (void)offset;
    (void)length;
    *mappingOut = (void*)0x1000;
    return __Wait(handle->ID);
}

extern void StdMmapInitialize(void);

// The lock and the list of mman.c. The test frees no mapping, so it only keeps
// what mmap added reachable for the leak check.
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
int  usched_mtx_trylock(struct usched_mtx* mutex) { (void)mutex; return 0; }

/**
 * The calls. Each returns 0 on success.
 */

static char g_buffer[8];

static int __CallRead(int iod) { return read(iod, g_buffer, sizeof(g_buffer)) == sizeof(g_buffer) ? 0 : -1; }
static int __CallWrite(int iod) { return write(iod, g_buffer, sizeof(g_buffer)) == sizeof(g_buffer) ? 0 : -1; }
static int __CallSeek(int iod) { return lseeki64(iod, 0, SEEK_END) == 100 ? 0 : -1; }
static int __CallResize(int iod) { return chsize(iod, 10); }
static int __CallSetSize(int iod) { return SetFileSizeFromFd(iod, 10) == OS_EOK ? 0 : -1; }
static int __CallSetAccess(int iod) { return ChangeFileHandleAccessFromFd(iod, 1) == OS_EOK ? 0 : -1; }
static int __CallGetPath(int iod) { return GetFilePathFromFd(iod, g_buffer, sizeof(g_buffer)) == OS_EOK ? 0 : -1; }

static int
__CallGetStorage(int iod)
{
    OSStorageDescriptor_t descriptor;
    return GetStorageInformationFromFd(iod, &descriptor) == OS_EOK ? 0 : -1;
}

static int
__CallGetFileSystem(int iod)
{
    OSFileSystemDescriptor_t descriptor;
    return GetFileSystemInformationFromFd(iod, &descriptor) == OS_EOK ? 0 : -1;
}

static int
__CallGetInformation(int iod)
{
    OSFileDescriptor_t descriptor;
    return GetFileInformationFromFd(iod, &descriptor) == OS_EOK ? 0 : -1;
}

static int
__CallMap(int iod)
{
    return mmap(NULL, PAGE_SIZE, PROT_READ, MAP_SHARED, iod, 0) != NULL ? 0 : -1;
}

struct __Call {
    const char* Name;
    int         MemoryKind;
    int       (*Call)(int iod);
};

static const struct __Call g_calls[] = {
    { "read",                           1, __CallRead },
    { "write",                          1, __CallWrite },
    { "lseeki64",                       1, __CallSeek },
    { "chsize",                         1, __CallResize },
    { "SetFileSizeFromFd",              0, __CallSetSize },
    { "ChangeFileHandleAccessFromFd",   0, __CallSetAccess },
    { "GetFilePathFromFd",              0, __CallGetPath },
    { "GetStorageInformationFromFd",    0, __CallGetStorage },
    { "GetFileSystemInformationFromFd", 0, __CallGetFileSystem },
    { "GetFileInformationFromFd",       0, __CallGetInformation },
    { "mmap",                           0, __CallMap }
};
#define CALL_COUNT (sizeof(g_calls) / sizeof(g_calls[0]))

// Checks that only the table uses a descriptor, and that its close cleans up.
static void
__CloseAndCheck(int iod)
{
    int before = atomic_load(&g_osReleases);

    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_osReleases) > before);
}

// Runs a call whose descriptor is closed after it, during its wait or right after
// its lookup. In the last two cases the number is used again if reuse is set.
enum __CloseTime {
    CLOSE_AFTER,
    CLOSE_DURING_WAIT,
    CLOSE_AFTER_LOOKUP
};

static void
__CheckCall(const struct __Call* call, oserr_t status, enum __CloseTime time, int reuse)
{
    int iod = __Open(O_RDWR);
    int waits = g_waits;
    int before = atomic_load(&g_osReleases);

    g_fileStatus = status;
    g_memoryKind = call->MemoryKind;
    g_reuse = reuse;
    if (time != CLOSE_AFTER) {
        g_closeIod = iod;
    }
    if (time == CLOSE_AFTER_LOOKUP) {
        g_hookLock = &g_stdioObjectsLock;
        g_hook = __CloseAction;
    }

    CHECK(call->Call(iod) == (status == OS_EOK ? 0 : -1));
    CHECK(g_waits == waits + 1 && g_closeIod == -1 && g_hook == NULL);

    // The file is released, and nobody has a use on a new descriptor.
    if (time != CLOSE_AFTER) {
        CHECK(atomic_load(&g_osReleases) > before);
        CHECK((stdio_handle_get(iod) != NULL) == reuse);
    }
    if (time == CLOSE_AFTER || reuse) {
        __CloseAndCheck(iod);
    }
    g_reuse = 0;
}

static void
__TestCalls(void)
{
    size_t i;
    int    reuse;

    for (i = 0; i < CALL_COUNT; i++) {
        for (reuse = 0; reuse < 2; reuse++) {
            __CheckCall(&g_calls[i], OS_EOK, CLOSE_AFTER_LOOKUP, reuse);
            __CheckCall(&g_calls[i], OS_EBUSY, CLOSE_AFTER_LOOKUP, reuse);
            __CheckCall(&g_calls[i], OS_EOK, CLOSE_DURING_WAIT, reuse);
            __CheckCall(&g_calls[i], OS_EBUSY, CLOSE_DURING_WAIT, reuse);
        }
        __CheckCall(&g_calls[i], OS_EOK, CLOSE_AFTER, 0);
        __CheckCall(&g_calls[i], OS_EBUSY, CLOSE_AFTER, 0);
    }
}

// A write to a file that is appended to seeks first, and must seek the file it
// writes to.
static void
__TestAppend(void)
{
    int iod;

    // Another thread closes the descriptor and the number is used again, right
    // after the lookup and while the write asks for the size of the file.
    iod = __Open(O_RDWR | O_APPEND);
    g_fileStatus = OS_EOK;
    g_memoryKind = 1;
    g_reuse = 1;
    g_seeks = 0;
    g_closeIod = iod;
    g_hookLock = &g_stdioObjectsLock;
    g_hook = __CloseAction;
    CHECK(__CallWrite(iod) == 0 && g_seeks == 1);
    __CloseAndCheck(iod);

    iod = __Open(O_RDWR | O_APPEND);
    g_closeIod = iod;
    CHECK(__CallWrite(iod) == 0 && g_seeks == 2);
    __CloseAndCheck(iod);
    g_reuse = 0;

    // A failed seek is logged, and the write goes on as it always did.
    iod = __Open(O_RDWR | O_APPEND);
    g_seekStatus = OS_EBUSY;
    CHECK(g_warningLines == 0);
    CHECK(__CallWrite(iod) == 0 && g_warningLines == 1);
    g_seekStatus = OS_EOK;
    g_warningLines = 0;
    __CloseAndCheck(iod);
}

// Opens a descriptor without operations and runs a call that must fail on it.
#define REFUSED_ON(signature, call, expectedErrno) do {                                 \
        stdio_handle_t* handle;                                                         \
        int             iod;                                                            \
        CHECK(stdio_handle_create(-1, O_RDWR, 0, signature, NULL, &handle) == 0);       \
        stdio_handle_set_handle(handle, &(OSHandle_t) { .ID = 1 });                     \
        iod = handle->IOD;                                                              \
        stdio_handle_release(handle);                                                   \
        g_errno = 0;                                                                    \
        CHECK((call) == -1);                                                            \
        CHECK((expectedErrno) == 0 || g_errno == (expectedErrno));                      \
        __CloseAndCheck(iod);                                                           \
    } while (0)
#define REFUSED(call, expectedErrno) REFUSED_ON(IOSET_SIGNATURE, call, expectedErrno)

static void
__TestRefusedCalls(void)
{
    int waits = g_waits;
    int iod;

    REFUSED(read(iod, g_buffer, 1), ENOTSUP);
    REFUSED(write(iod, g_buffer, 1), ENOTSUP);
    REFUSED(lseeki64(iod, 0, SEEK_SET), ENOTSUP);
    REFUSED(lseeki64(iod, 0, 3), EINVAL);
    REFUSED(ioctl(iod, FIONREAD, NULL), ENOTSUP);
    REFUSED(chsize(iod, 0), ENOTSUP);
    REFUSED(sockatmark(iod), ENOTSOCK);
    REFUSED_ON(NET_SIGNATURE, sockatmark(iod), ENOSYS);
    REFUSED(__CallMap(iod), EBADFD);
    REFUSED(__CallSetSize(iod), 0);
    REFUSED(__CallSetAccess(iod), 0);
    REFUSED(__CallGetPath(iod), 0);
    REFUSED(__CallGetStorage(iod), 0);
    REFUSED(__CallGetFileSystem(iod), 0);
    REFUSED(__CallGetInformation(iod), 0);

    // Arguments that a file refuses.
    iod = __Open(O_RDWR);
    CHECK(read(iod, g_buffer, 0) == 0);
    CHECK(GetStorageInformationFromFd(iod, NULL) == OS_EINVALPARAMS);
    CHECK(GetFileSystemInformationFromFd(iod, NULL) == OS_EINVALPARAMS);
    CHECK(GetFileInformationFromFd(iod, NULL) == OS_EINVALPARAMS);
    g_errno = 0;
    CHECK(ioctl(iod, FIONREAD, NULL) == -1 && g_errno == EBADF);
    stdio_handle_get(iod)->XTFlags |= __IO_UTF;
    g_errno = 0;
    CHECK(write(iod, g_buffer, 1) == -1 && g_errno == EINVAL);
    __CloseAndCheck(iod);
    CHECK(g_waits == waits);
}

/**
 * The calls that only look something up. Another thread closes the descriptor
 * right after the lookup, or the test closes it after the call.
 */

static FILE* g_stream;

static int __LookupTty(int iod) { return isatty(iod); }
static int __LookupMark(int iod) { return marktty(iod); }
static int __LookupHandle(int iod) { return GetNativeHandle(iod) == g_expectedFile ? 0 : -1; }

static int
__LookupDup(int iod)
{
    int copy = dup(iod);

    if (copy < 0) {
        return -1;
    }
    CHECK(stdio_handle_get(copy)->OSHandle.ID == g_expectedFile);

    // Both share the memory of the OS handle, and the test counts no references.
    stdio_handle_get(copy)->OSHandle.Payload = NULL;
    __CloseAndCheck(copy);
    return 0;
}

static int
__LookupSocket(int iod)
{
    g_errno = 0;
    return sockatmark(iod) == -1 && g_errno == ENOTSOCK ? 0 : -1;
}

// Files have an ioctl that refuses every request.
static int
__LookupControl(int iod)
{
    g_errno = 0;
    return ioctl(iod, FIONREAD, NULL) == -1 && g_errno == EBADF ? 0 : -1;
}

static int
__LookupBufferSize(int iod)
{
    (void)iod;
    io_buffer_allocate(g_stream);
    CHECK(g_stream->BufferSize == 64 * 1024);
    return 0;
}

// The wide character calls work on the stream after the lookup. When the
// descriptor is gone by then, they fail or keep the character in the buffer.
static int
__LookupGetWide(int iod)
{
    (void)iod;
    (void)fgetwc(g_stream);
    return 0;
}

static int
__LookupPutWide(int iod)
{
    (void)iod;
    return fputwc(L'a', g_stream) == L'a' ? 0 : -1;
}

static int
__LookupUngetWide(int iod)
{
    (void)iod;
    (void)ungetwc(L'a', g_stream);
    return 0;
}

// fseek looks at the descriptor of a stream that has no flag for a seek. The seek
// itself fails when the descriptor was closed.
static int
__LookupSeekAppend(int iod)
{
    (void)iod;
    (void)fseeki64(g_stream, 0, SEEK_SET);
    return 0;
}

static int (*const g_lookups[])(int iod) = {
    __LookupTty, __LookupMark, __LookupHandle, __LookupDup, __LookupSocket, __LookupControl,
    __LookupBufferSize, __LookupGetWide, __LookupPutWide, __LookupUngetWide,
    __LookupSeekAppend
};

static void
__TestLookups(void)
{
    size_t i;
    int    closeAfterLookup;
    int    iod;

    for (i = 0; i < SIZEOF_ARRAY(g_lookups); i++) {
        for (closeAfterLookup = 1; closeAfterLookup >= 0; closeAfterLookup--) {
            g_fileStatus = OS_EOK;
            g_memoryKind = 1;
            iod = __Open(O_RDWR);
            g_stream = fdopen(iod, "w+");
            CHECK(g_stream != NULL);
            // The buffer is there already, except for the call that allocates it.
            if (g_lookups[i] != __LookupBufferSize) {
                io_buffer_ensure(g_stream);
            }
            if (g_lookups[i] == __LookupSeekAppend) {
                stdio_handle_get(iod)->XTFlags |= __IO_APPEND;
                g_stream->Flags &= ~_IOAPPEND;
            }

            if (closeAfterLookup) {
                g_closeIod = iod;
                g_hookLock = &g_stdioObjectsLock;
                g_hook = __CloseAction;
            }
            CHECK(g_lookups[i](iod) == 0);
            CHECK(g_hook == NULL && g_closeIod == -1);
            if (!closeAfterLookup) {
                __CloseAndCheck(iod);
            }

            // Only the number was closed, so the stream is still ours.
            g_stream->Flags &= ~_IOMOD;
            CHECK(fclose(g_stream) == -1);
        }
    }
}

// stdin, stdout and stderr return the stream without a use. A close of the number
// leaves the stream to the program.
static void
__TestStandardStreams(void)
{
    FILE* stream;
    int   iod;

    StdioConfigureStandardHandles();
    for (iod = 0; iod < 3; iod++) {
        stream = stdio_handle_get(iod)->Stream;
        CHECK(__get_std_handle(iod) == stream);
        CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);

        g_closeIod = iod;
        g_hookLock = &g_stdioObjectsLock;
        g_hook = __CloseAction;
        CHECK(__get_std_handle(iod) == stream && g_hook == NULL);
        CHECK(stream->IOD == iod);
        CHECK(__get_std_handle(iod) == NULL);
        CHECK(fclose(stream) == -1);
    }
    CHECK(__get_std_handle(3) == NULL);
}

int
main(void)
{
    CHECK(hashtable_construct(&g_stdioObjects, 0, sizeof(struct stdio_object_entry), stdio_hash, stdio_cmp) == 0);
    stdio_bitmap_initialize();
    StdMmapInitialize();
    __TestCalls();

    // The seek logs an error for each request that filed refused above.
    CHECK(g_errorLines > 0 && g_warningLines == 0);
    g_errorLines = 0;
    __TestAppend();
    __TestRefusedCalls();
    __TestLookups();
    __TestStandardStreams();

    CHECK(g_stdioObjects.element_count == 0 && g_errorLines == 0 && g_warningLines == 0);
    hashtable_destroy(&g_stdioObjects);
    free(g_stdioHandles);
    dprintf(1, "descriptor files: transfers, append, filed requests, refused calls, lookups and standard streams passed\n");
    return 0;
}
