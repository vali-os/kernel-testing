// Test the use count of the descriptor handles of libc (Uses in
// stdio_handle_t). The table, the close, the number bitmap, the spinlock and
// every function that creates a descriptor are the production code. OS handles
// and the services behind them are replaced here.
//
// A second thread that acts at a chosen moment is played by a hook. The hook
// runs right after the thread under test has released a chosen spinlock, which
// is the first moment where another thread can get in. The order of the two is
// then the same in every run. The last tests use real threads for the races
// that TSan has to see.

#include "libc_descriptor_support.inc"

#include <event.h>
#include <inet/local.h>
#include <inet/socket.h>
#include <ioset.h>
#include <ipcontext.h>
#include <os/services/file.h>
#include <os/services/net.h>
#include <os/shm.h>

#define ACTION_THREADS 4
#define SHARED_ROUNDS  3000
#define CLOSE_ROUNDS   1000

// The descriptors of the count tests have this signature. Their context is one
// allocated integer, which the close method frees. A user that reads the
// context after the clean up is a use after free.
#define USE_SIGNATURE IOSET_SIGNATURE
#define USE_CONTEXT   0x5553

static _Atomic(int) g_closes;

// The services behind the functions that create descriptors.
static oserr_t
__NewHandle(OSHandle_t* handle)
{
    *handle = (OSHandle_t) { .ID = 900 };
    return OS_EOK;
}

oserr_t
OSOpenPath(const char* path, unsigned int flags, unsigned int permissions, OSHandle_t* handleOut)
{
    (void)path;
    (void)flags;
    (void)permissions;
    return __NewHandle(handleOut);
}

oserr_t
SHMCreate(SHM_t* shm, OSHandle_t* handleOut)
{
    (void)shm;
    return __NewHandle(handleOut);
}

void*
SHMBuffer(OSHandle_t* handle)
{
    (void)handle;
    return NULL;
}

void
streambuffer_construct(streambuffer_t* stream, size_t capacity, unsigned int options)
{
    (void)stream;
    (void)capacity;
    (void)options;
}

oserr_t
OSEvent(unsigned int initialValue, unsigned int maxValue, OSHandle_t* handleOut)
{
    (void)initialValue;
    (void)maxValue;
    return __NewHandle(handleOut);
}

oserr_t
OSNotificationQueueCreate(unsigned int flags, OSHandle_t* handleOut)
{
    (void)flags;
    return __NewHandle(handleOut);
}

oserr_t
IPCContextCreate(size_t length, IPCAddress_t* address, OSHandle_t* handleOut)
{
    (void)length;
    (void)address;
    return __NewHandle(handleOut);
}

oserr_t
OSSocketOpen(int domain, int type, int protocol, OSHandle_t* handleOut)
{
    (void)domain;
    (void)type;
    (void)protocol;
    return __NewHandle(handleOut);
}

oserr_t
OSSocketAccept(OSHandle_t* handle, struct sockaddr* address, socklen_t* addressLength, OSHandle_t* handleOut)
{
    (void)handle;
    (void)address;
    (void)addressLength;
    return __NewHandle(handleOut);
}

// The I/O set of the production code, except for the close method of the
// descriptors in the count tests.
extern stdio_ops_t g_iosetOps;

static void
__CloseUse(stdio_handle_t* handle, int options)
{
    (void)options;
    CHECK(g_locksHeld == 0);
    CHECK(*(int*)handle->OpsContext == USE_CONTEXT);
    free(handle->OpsContext);
    atomic_fetch_add(&g_closes, 1);
    g_errno = ENOENT;
}

static stdio_ops_t g_useOps = {
    .close = __CloseUse
};

// Opens a descriptor and keeps the use of its creator.
static stdio_handle_t*
__Create(int iod, bool shared)
{
    stdio_handle_t* handle;
    int*            context = malloc(sizeof(int));

    CHECK(context != NULL);
    *context = USE_CONTEXT;
    if (stdio_handle_create(iod, 0, 0, USE_SIGNATURE, context, &handle) != 0) {
        free(context);
        return NULL;
    }
    handle->Ops = &g_useOps;
    if (shared) {
        stdio_handle_set_shared(handle);
    }
    stdio_handle_set_handle(handle, &(OSHandle_t) { .ID = 700 });
    return handle;
}

// Opens a descriptor that only the table uses, and returns its number.
static int
__Open(int iod, bool shared)
{
    stdio_handle_t* handle = __Create(iod, shared);
    int             opened;

    CHECK(handle != NULL);
    opened = handle->IOD;
    stdio_handle_release(handle);
    return opened;
}

static void
__Begin(void)
{
    CHECK(hashtable_construct(&g_stdioObjects, 0, sizeof(struct stdio_object_entry), stdio_hash, stdio_cmp) == 0);
    stdio_bitmap_initialize();
    atomic_store(&g_closes, 0);
    atomic_store(&g_osReleases, 0);
    g_failReleases = 0;
    g_errorLines = 0;
}

static void
__End(int expectedCloses, int expectedOsReleases, int expectedErrors)
{
    CHECK(g_hook == NULL && g_duringRelease == NULL);
    CHECK(g_stdioObjects.element_count == 0);
    CHECK(atomic_load(&g_closes) == expectedCloses);
    CHECK(atomic_load(&g_osReleases) == expectedOsReleases);
    CHECK(g_errorLines == expectedErrors);
    hashtable_destroy(&g_stdioObjects);
    free(g_stdioHandles);
}

// The number that the hooks below act on.
static int g_actionIod;

static void
__CloseFromOtherThread(void)
{
    CHECK(close(g_actionIod) == 0);
}

static void
__OpenFromOtherThread(void)
{
    CHECK(__Open(g_actionIod, true) == g_actionIod);
}

// Without other users, close cleans up before it returns.
static void
__TestCloseAlone(void)
{
    stdio_handle_t* handle;
    int             iod;

    __Begin();
    iod = __Open(-1, true);
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_closes) == 1 && atomic_load(&g_osReleases) == 1);
    CHECK(stdio_handle_acquire(iod) == NULL);

    // The other order of clean up, for a descriptor without Shared.
    CHECK(close(__Open(iod, false)) == 0);
    CHECK(atomic_load(&g_closes) == 2 && atomic_load(&g_osReleases) == 2);

    // Close by handle takes the use of the caller with it.
    handle = __Create(iod, true);
    CHECK(stdio_handle_close(handle) == 0);
    CHECK(atomic_load(&g_closes) == 3);
    __End(3, 3, 0);
}

// A user keeps the handle while the descriptor is closed and its number is
// used again.
static void
__TestCloseWithUser(bool shared)
{
    stdio_handle_t* old;
    stdio_handle_t* handle;
    int             iod;

    __Begin();
    iod = __Open(-1, shared);
    old = stdio_handle_acquire(iod);
    CHECK(old != NULL);
    CHECK(close(iod) == 0);

    // The handle is read first. Without the use this is a use after free.
    CHECK(*(int*)old->OpsContext == USE_CONTEXT && old->OSHandle.ID == 700);
    CHECK(atomic_load(&g_closes) == 0 && atomic_load(&g_osReleases) == 0);
    CHECK(stdio_handle_acquire(iod) == NULL);

    // The number is free, and the new descriptor has nothing to do with the
    // old handle.
    CHECK(__Open(iod, shared) == iod);
    handle = stdio_handle_acquire(iod);
    CHECK(handle != NULL && handle != old);
    CHECK(*(int*)old->OpsContext == USE_CONTEXT && old->OSHandle.ID == 700);

    // The last user cleans up and keeps its errno.
    g_errno = EAGAIN;
    stdio_handle_release(old);
    CHECK(g_errno == EAGAIN);
    CHECK(atomic_load(&g_closes) == 1 && atomic_load(&g_osReleases) == 1);
    CHECK(*(int*)handle->OpsContext == USE_CONTEXT);

    // Release accepts the NULL of a failed lookup.
    stdio_handle_release(NULL);
    stdio_handle_release(handle);
    CHECK(close(iod) == 0);
    __End(2, 2, 0);
}

// Another thread closes the descriptor right after the lookup.
static void
__TestCloseAfterLookup(void)
{
    stdio_handle_t* handle;

    __Begin();
    g_actionIod = __Open(-1, true);
    g_hookLock = &g_stdioObjectsLock;
    g_hook = __CloseFromOtherThread;
    handle = stdio_handle_acquire(g_actionIod);
    CHECK(g_hook == NULL);
    CHECK(handle != NULL && *(int*)handle->OpsContext == USE_CONTEXT);
    CHECK(atomic_load(&g_closes) == 0);
    stdio_handle_release(handle);
    __End(1, 1, 0);
}

// Another thread takes the number as soon as close gives it back.
static void
__TestReuseDuringClose(bool withUser)
{
    stdio_handle_t* old = NULL;
    int             iod;

    __Begin();
    iod = __Open(-1, true);
    if (withUser) {
        old = stdio_handle_acquire(iod);
    }

    g_actionIod = iod;
    g_hookLock = &g_stdioHandlesLock;
    g_hook = __OpenFromOtherThread;
    CHECK(close(iod) == 0);
    CHECK(g_hook == NULL);
    CHECK(g_stdioObjects.element_count == 1);
    stdio_handle_release(old);
    CHECK(atomic_load(&g_closes) == 1);
    CHECK(close(iod) == 0);
    __End(2, 2, 0);
}

// The second close of a number fails, and so does a close by handle when
// another descriptor has the number.
static void
__TestSecondClose(void)
{
    stdio_handle_t* first;
    stdio_handle_t* second;
    int             iod;

    __Begin();
    first = __Create(-1, true);
    iod = first->IOD;
    second = stdio_handle_acquire(iod);
    CHECK(close(iod) == 0);
    g_errno = 0;
    CHECK(close(iod) == -1);
    CHECK(g_errno == EBADFD);

    CHECK(__Open(iod, true) == iod);
    g_errno = 0;
    CHECK(stdio_handle_close(first) == -1);
    CHECK(g_errno == EBADFD);
    CHECK(stdio_handle_get(iod) != NULL && atomic_load(&g_closes) == 0);

    // This one also gives back the last use.
    g_errno = 0;
    CHECK(stdio_handle_close(second) == -1);
    CHECK(g_errno == EBADFD);
    CHECK(stdio_handle_get(iod) != NULL && atomic_load(&g_closes) == 1);
    CHECK(close(iod) == 0);
    __End(2, 2, 0);
}

// A failed release without other users leaves the descriptor open.
static void
__TestFailedRelease(bool byHandle)
{
    stdio_handle_t* handle;
    int             iod;

    __Begin();
    handle = __Create(-1, true);
    iod = handle->IOD;
    if (!byHandle) {
        stdio_handle_release(handle);
    }

    g_failReleases = 1;
    g_errno = 0;
    CHECK((byHandle ? stdio_handle_close(handle) : close(iod)) == -1);
    CHECK(g_errno == EBUSY);
    CHECK(atomic_load(&g_closes) == 0);
    CHECK(stdio_handle_get(iod) == handle && atomic_load(&handle->Uses) == 1);
    CHECK(*(int*)handle->OpsContext == USE_CONTEXT);

    // The number still belongs to the descriptor.
    CHECK(__Create(iod, true) == NULL);
    CHECK(close(iod) == 0);
    __End(1, 1, 0);
}

// A failed release at the last use cannot be retried. It is logged, and the
// rest of the handle is freed.
static void
__TestFailedReleaseWithUser(void)
{
    stdio_handle_t* handle;
    int             iod;

    __Begin();
    iod = __Open(-1, true);
    handle = stdio_handle_acquire(iod);
    CHECK(close(iod) == 0);
    g_failReleases = 1;
    stdio_handle_release(handle);
    CHECK(stdio_handle_get(iod) == NULL);
    __End(1, 0, 1);
}

// Opens descriptors until the table must grow for the next one, and lets that
// fail.
static void
__FillTable(void)
{
    while (g_stdioObjects.element_count < g_stdioObjects.grow_count) {
        (void)__Open(-1, true);
    }
    g_failTableAllocations = 1;
}

static void
__TestFailedPutBack(void)
{
    int opened;
    int iod;

    __Begin();
    iod = __Open(-1, true);
    g_failReleases = 1;
    g_duringRelease = __FillTable;
    CHECK(close(iod) == -1);
    CHECK(g_errno == EBUSY);
    g_failTableAllocations = 0;
    CHECK(stdio_handle_get(iod) == NULL && atomic_load(&g_closes) == 1);

    // The number is free again.
    CHECK(__Open(iod, true) == iod);
    opened = (int)g_stdioObjects.element_count;
    for (iod = 0; iod < INTERNAL_MAXFILES; iod++) {
        if (stdio_handle_get(iod) != NULL) {
            CHECK(close(iod) == 0);
        }
    }
    __End(opened + 1, opened, 1);
}

// A descriptor is ready when its creator returns: only the table uses it. One
// close must then release the OS handle. The leak check of ASan finds a context
// that was not freed.
static void
__CheckCreated(int iod)
{
    stdio_handle_t* handle = stdio_handle_get(iod);
    int             before = atomic_load(&g_osReleases);

    CHECK(iod >= 0 && handle != NULL);
    CHECK(atomic_load(&handle->Uses) == 1);

    CHECK(handle->OSHandle.ID != UUID_INVALID);
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_osReleases) == before + 1);
}

static void
__CheckCreatedStream(FILE* stream)
{
    int iod;

    CHECK(stream != NULL);
    iod = stream->IOD;
    CHECK(stdio_handle_get(iod) != NULL && stdio_handle_get(iod)->Stream == stream);
    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(close(iod) == 0);
    free(stream);
}

static void
__TestCreators(void)
{
    char   buffer[16];
    char*  memory = NULL;
    size_t memorySize = 0;
    int    source;
    int    iod;

    __Begin();
    __CheckCreated(open("/file", O_RDWR));
    __CheckCreated(pipe(0x1000, 0));
    __CheckCreated(eventd(1, EVT_RESET_EVENT));
    __CheckCreated(ioset(0));
    __CheckCreated(ipcontext(0x1000, NULL));

    source = socket(AF_LOCAL, SOCK_STREAM, 0);
    __CheckCreated(accept(source, NULL, NULL));
    __CheckCreated(dup(source));
    __CheckCreated(source);

    __CheckCreatedStream(fmemopen(buffer, sizeof(buffer), "r+"));
    __CheckCreatedStream(open_memstream(&memory, &memorySize));

    StdioConfigureStandardHandles();
    for (iod = 0; iod < 3; iod++) {
        __CheckCreatedStream(stdio_handle_get(iod)->Stream);
    }
    __End(0, 8, 0);
}

// Users look up one number all the time while its owner opens and closes it.
static _Atomic(int) g_running;
static int          g_sharedIod;

static void*
__UserThread(void* argument)
{
    stdio_handle_t* handle;

    (void)argument;
    while (atomic_load(&g_running)) {
        handle = stdio_handle_acquire(g_sharedIod);
        if (handle != NULL) {
            CHECK(*(int*)handle->OpsContext == USE_CONTEXT);
            stdio_handle_release(handle);
        }
    }
    return NULL;
}

static void
__TestUserThreads(void)
{
    unsigned long threads[ACTION_THREADS];
    int           i;

    __Begin();
    g_sharedIod = 40;
    atomic_store(&g_running, 1);
    for (i = 0; i < ACTION_THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, __UserThread, NULL) == 0);
    }

    // The operations are set in __Create after the descriptor is in the table.
    // The users read the context only, which is set before that.
    for (i = 0; i < SHARED_ROUNDS; i++) {
        CHECK(__Open(g_sharedIod, true) == g_sharedIod);
        CHECK(close(g_sharedIod) == 0);
    }
    atomic_store(&g_running, 0);
    for (i = 0; i < ACTION_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    __End(SHARED_ROUNDS, SHARED_ROUNDS, 0);
}

// Several threads close the same number at once. One of them closes it.
static _Atomic(int) g_round;
static _Atomic(int) g_finished;
static _Atomic(int) g_wins;

static void*
__CloserThread(void* argument)
{
    int round;

    (void)argument;
    for (round = 1; round <= CLOSE_ROUNDS; round++) {
        while (atomic_load(&g_round) < round) {
            sched_yield();
        }
        if (close(g_sharedIod) == 0) {
            atomic_fetch_add(&g_wins, 1);
        } else {
            CHECK(g_errno == EBADFD);
        }
        atomic_fetch_add(&g_finished, 1);
    }
    return NULL;
}

static void
__TestCloserThreads(void)
{
    unsigned long threads[ACTION_THREADS];
    int           round;
    int           i;

    __Begin();
    atomic_store(&g_round, 0);
    for (i = 0; i < ACTION_THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, __CloserThread, NULL) == 0);
    }
    for (round = 1; round <= CLOSE_ROUNDS; round++) {
        CHECK(__Open(g_sharedIod, true) == g_sharedIod);
        atomic_store(&g_finished, 0);
        atomic_store(&g_wins, 0);
        atomic_store(&g_round, round);
        while (atomic_load(&g_finished) < ACTION_THREADS) {
            sched_yield();
        }
        CHECK(atomic_load(&g_wins) == 1);
    }
    for (i = 0; i < ACTION_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    __End(CLOSE_ROUNDS, CLOSE_ROUNDS, 0);
}

static void
__TestThreads(void)
{
    __TestUserThreads();
    __TestCloserThreads();
}

// An argument leaves out the tests with real threads. A mutant runs that way, so
// it fails in every run or never.
int
main(int argc, char** argv)
{
    (void)argv;
    __TestCloseAlone();
    __TestCloseWithUser(true);
    __TestCloseWithUser(false);
    __TestCloseAfterLookup();
    __TestReuseDuringClose(false);
    __TestReuseDuringClose(true);
    __TestSecondClose();
    __TestFailedRelease(false);
    __TestFailedRelease(true);
    __TestFailedReleaseWithUser();
    __TestFailedPutBack();
    __TestCreators();
    if (argc > 1) {
        return 0;
    }
    __TestThreads();
    dprintf(1, "descriptor uses: close alone, with users, twice and failed, creators and threads passed\n");
    return 0;
}
