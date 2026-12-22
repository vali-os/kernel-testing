// Run the descriptor table of libc on several threads at the same time. The
// table, the close at exit, fflush(NULL), the selection of inherited
// descriptors, the number bitmap, close() and the spinlock are the production
// code. Streams, OS handles and the log are replaced here.
//
// The roles:
// - Churn threads create, look up and delete their own descriptors. They open
//   enough of them to make the table grow and shrink all the time.
// - A flush thread flushes every stream. The streams stay open for the whole
//   test, as nothing keeps a stream alive while another thread closes it.
// - An export thread selects the descriptors that a child would inherit.
// - A close thread opens descriptors and closes them the way exit() does, both
//   with and without memory for the list of descriptors.
//
// The descriptors of the churn threads and the streams carry __IO_PRIORITY, so
// the close thread leaves them alone.
//
// The threads only show that the unchanged code works. How they meet differs from
// run to run, so a missing lock is looked for in a fixed order instead: one thread
// changes the table, then a second one uses it, in turns that TSan does not see.
//
// Every lock call goes through this file, which counts how many spinlocks the
// thread holds. A flush, a close, a log line or an allocation by core.c with a
// lock held fails the test, and so does a thread that takes a second lock.

// The test starts its threads with the host functions. The target headers have
// no pthread.h, so the two functions are declared here. pthread_t is an
// unsigned long on the hosts that run the tests.
extern int pthread_create(unsigned long* thread, const void* attributes,
                          void* (*function)(void*), void* argument);
extern int pthread_join(unsigned long thread, void** result);
extern int sched_yield(void);

#include <stdlib.h>
static void* __TestMalloc(size_t size);

// The production spinlock, under other names. A thread that waits for it lets
// others run now and then, as the holder may need this core when the host is busy.
#if defined(__i386__) || defined(__x86_64__)
#include <immintrin.h>
static inline void
__PauseOrYield(void)
{
    static _Thread_local unsigned int pauses;

    _mm_pause();
    if (++pauses % 128 == 0) {
        sched_yield();
    }
}
#undef _mm_pause
#define _mm_pause() __PauseOrYield()
#endif
#define spinlock_init        __real_spinlock_init
#define spinlock_try_acquire __real_spinlock_try_acquire
#define spinlock_acquire     __real_spinlock_acquire
#define spinlock_release     __real_spinlock_release
#include "../librt/libos/spinlock.c"
#undef spinlock_init
#undef spinlock_try_acquire
#undef spinlock_acquire
#undef spinlock_release
extern void spinlock_acquire(spinlock_t* lock);
extern void spinlock_release(spinlock_t* lock);

#ifndef STDIO_CORE_SOURCE
#define STDIO_CORE_SOURCE "../librt/libc/stdio/core/core.c"
#endif
#ifndef FILE_STREAM_SOURCE
#define FILE_STREAM_SOURCE "../librt/libc/stdio/core/file_stream.c"
#endif
#ifndef EXPORT_SOURCE
#define EXPORT_SOURCE "../librt/libc/stdio/core/export.c"
#endif
#define malloc __TestMalloc
#include STDIO_CORE_SOURCE
#undef malloc
#include "../librt/libc/stdio/core/iod_bitmap.c"
#include FILE_STREAM_SOURCE
#include EXPORT_SOURCE
#include "../librt/libc/io/close.c"

#define CHECK(x) do { if (!(x)) { __Fail(__LINE__, #x); } } while (0)

#define CHURN_THREADS     4
#define CHURN_DESCRIPTORS 40
#define CHURN_ROUNDS      25
#define STREAMS           6
#define CLOSE_DESCRIPTORS 10
#define CLOSE_ROUNDS      25

// The signature tells the kinds of descriptors apart in the operations.
#define CHURN_SIGNATURE FILE_SIGNATURE
#define CLOSE_SIGNATURE PIPE_SIGNATURE

// Whose turn it is in the fixed order.
#define TURN_CHANGE 1
#define TURN_USE    2
#define TURN_DONE   3

extern int dprintf(int iod, const char* format, ...);

_Noreturn static void
__Fail(int line, const char* text)
{
    dprintf(2, "line %d: %s\n", line, text);
    _Exit(1);
}

static _Thread_local int g_errno;
static _Thread_local int g_locksHeld;
static _Thread_local int g_failCoreAllocations;
static _Thread_local int g_openDuringAllocation;
static _Thread_local int g_closes;
static _Thread_local int g_flushes;
static _Thread_local int g_errorLines;
static _Thread_local int g_warningLines;
static FILE*             g_streams[STREAMS];
static FILE*             g_failingStream;
static _Atomic(int)      g_churnRunning;
static int               g_turn;
static _Thread_local int g_inFixedOrder;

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

// The turns of the fixed order. TSan must not see that they order the threads, as
// only the table lock may do that. Without these attributes it would find no race.
__attribute__((disable_sanitizer_instrumentation, noinline)) static void
__GiveTurn(int turn)
{
    __atomic_store_n(&g_turn, turn, __ATOMIC_SEQ_CST);
}

__attribute__((disable_sanitizer_instrumentation, noinline)) static int
__WaitForOtherTurn(int turn)
{
    int current;

    while ((current = __atomic_load_n(&g_turn, __ATOMIC_SEQ_CST)) == turn) {
        sched_yield();
    }
    return current;
}

void
spinlock_acquire(spinlock_t* lock)
{
    // A thread that waits for a lock it holds waits forever.
    CHECK(g_locksHeld == 0);
    __real_spinlock_acquire(lock);
    g_locksHeld++;
}

void
spinlock_release(spinlock_t* lock)
{
    CHECK(g_locksHeld == 1);
    g_locksHeld--;
    __real_spinlock_release(lock);

    // The table changes again before the operation goes on, so a read that comes
    // after the release races with that change.
    if (g_inFixedOrder && lock == &g_stdioObjectsLock) {
        __GiveTurn(TURN_CHANGE);
        (void)__WaitForOtherTurn(TURN_CHANGE);
    }
}

static void*
__TestMalloc(size_t size)
{
    CHECK(g_locksHeld == 0);
    if (g_failCoreAllocations) {
        return NULL;
    }

    // Stands in for another thread that opens a descriptor at this moment.
    if (g_openDuringAllocation) {
        stdio_handle_t* handle;

        g_openDuringAllocation = 0;
        CHECK(stdio_handle_create(-1, 0, 0, CLOSE_SIGNATURE, NULL, &handle) == 0);
        stdio_handle_release(handle);
    }
    return malloc(size);
}

// The table allocates while it grows and shrinks, which happens with the lock
// held.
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

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)format;
    CHECK(g_locksHeld == 0);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLines++;
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warningLines++;
    }
}

int
fflush(FILE* stream)
{
    CHECK(g_locksHeld == 0);

    // The real function writes to the descriptor, which looks it up.
    CHECK(stdio_handle_get(stream->IOD) != NULL);

    // No stream is flushed twice in one call, also after a failed flush.
    CHECK(g_flushes < STREAMS);
    g_flushes++;
    return stream == g_failingStream ? -1 : 0;
}

int
stdio_handle_close_stream(stdio_handle_t* handle, FILE* stream)
{
    (void)handle;
    (void)stream;
    __Fail(__LINE__, "a stream is closed, but no closed descriptor has a stream");
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    (void)mutex;
    (void)type;
}

// The replaced fflush locks no stream.
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
    __Fail(__LINE__, "usched_mtx_lock called");
}

int
usched_mtx_trylock(struct usched_mtx* mutex)
{
    (void)mutex;
    __Fail(__LINE__, "usched_mtx_trylock called");
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    __Fail(__LINE__, "usched_mtx_unlock called");
}

// The descriptors of the test have no OS handle and are not shared.
void
OSHandleDestroy(OSHandle_t* handle)
{
    (void)handle;
    __Fail(__LINE__, "OSHandleDestroy called");
}

oserr_t
OSHandleRelease(OSHandle_t* handle)
{
    (void)handle;
    __Fail(__LINE__, "OSHandleRelease called");
}

int
OsErrToErrNo(oserr_t error)
{
    return error == OS_EOK ? 0 : -1;
}

static void
__CloseDescriptor(stdio_handle_t* handle, int options)
{
    (void)options;
    CHECK(g_locksHeld == 0);
    CHECK(handle->Signature == CLOSE_SIGNATURE);
    g_closes++;
}

stdio_ops_t g_fmemOps;
stdio_ops_t g_memstreamOps;
stdio_ops_t g_evtOps;
stdio_ops_t g_iosetOps;
stdio_ops_t g_fileOps;
stdio_ops_t g_ipcOps;
stdio_ops_t g_netOps;
stdio_ops_t g_pipeOps = {
    .close = __CloseDescriptor
};

static void
__CreateTable(void)
{
    CHECK(hashtable_construct(&g_stdioObjects, 0, sizeof(struct stdio_object_entry), stdio_hash, stdio_cmp) == 0);
    stdio_bitmap_initialize();
}

static void
__DestroyTable(void)
{
    CHECK(g_stdioObjects.element_count == 0);
    hashtable_destroy(&g_stdioObjects);
    free(g_stdioHandles);
}

static void
__OpenStreams(void)
{
    stdio_handle_t* handle;
    int             i;

    for (i = 0; i < STREAMS; i++) {
        CHECK(stdio_handle_create(-1, 0, __IO_PRIORITY, CHURN_SIGNATURE, NULL, &handle) == 0);
        CHECK(stdio_handle_set_buffered(handle, NULL, _IOWR | _IOMOD, _IOFBF) == 0);
        g_streams[i] = handle->Stream;
        stdio_handle_release(handle);
    }
}

static void
__CloseStreams(void)
{
    int i;

    for (i = 0; i < STREAMS; i++) {
        CHECK(close(g_streams[i]->IOD) == 0);
        free(g_streams[i]);
    }
}

static void
__OpenDescriptorsToClose(void)
{
    stdio_handle_t* handle;
    int             i;

    for (i = 0; i < CLOSE_DESCRIPTORS; i++) {
        CHECK(stdio_handle_create(-1, 0, 0, CLOSE_SIGNATURE, NULL, &handle) == 0);
        stdio_handle_release(handle);
    }
}

// Flushes every stream once, also when one of them fails and keeps its flags.
static void
__FlushStreams(int expectedWarnings)
{
    g_flushes = 0;
    g_warningLines = 0;
    io_buffer_flush_all(_IOMOD);
    CHECK(g_flushes == STREAMS);
    CHECK(g_warningLines == expectedWarnings);
}

// Closes the descriptors without __IO_PRIORITY and checks that each of them was
// closed once.
static void
__CloseDescriptors(int withoutList)
{
    __OpenDescriptorsToClose();
    g_closes = 0;
    g_errorLines = 0;
    g_failCoreAllocations = withoutList;
    CHECK(__close_io_descriptors(__IO_PRIORITY) == CLOSE_DESCRIPTORS);
    g_failCoreAllocations = 0;
    CHECK(g_closes == CLOSE_DESCRIPTORS);
    CHECK(g_errorLines == withoutList);
}

static void*
__ChurnThread(void* argument)
{
    stdio_handle_t* handles[CHURN_DESCRIPTORS];
    int             round;
    int             i;

    for (round = 0; round < CHURN_ROUNDS; round++) {
        for (i = 0; i < CHURN_DESCRIPTORS; i++) {
            CHECK(stdio_handle_create(-1, 0, __IO_PRIORITY, CHURN_SIGNATURE, argument, &handles[i]) == 0);
            CHECK(stdio_handle_get(handles[i]->IOD) == handles[i]);
            stdio_handle_release(handles[i]);
        }

        // Every descriptor of this thread must still be found, whatever the
        // other threads did to the table.
        for (i = 0; i < CHURN_DESCRIPTORS; i++) {
            CHECK(stdio_handle_get(handles[i]->IOD) == handles[i]);
            CHECK(handles[i]->OpsContext == argument);
        }

        for (i = 0; i < CHURN_DESCRIPTORS; i++) {
            CHECK(close(handles[i]->IOD) == 0);
        }
    }
    atomic_fetch_sub(&g_churnRunning, 1);
    return NULL;
}

static void*
__FlushThread(void* argument)
{
    (void)argument;
    while (atomic_load(&g_churnRunning) > 0) {
        __FlushStreams(1);
    }
    return NULL;
}

static void*
__ExportThread(void* argument)
{
    struct InheritanceOptions options = { .Flags = PROCESS_INHERIT_FILES };
    stdio_handle_t**          selected;

    // The selected handles belong to other threads. The selection has a use on
    // each, so they can be read here after their descriptors are closed.
    selected = calloc(INTERNAL_MAXFILES, sizeof(*selected));
    CHECK(selected != NULL);
    while (atomic_load(&g_churnRunning) > 0) {
        CHECK(__SelectInheritedFiles(&options, selected) == OS_EOK);
        CHECK(selected[*(int*)argument] != NULL);
        for (int i = 0; i < INTERNAL_MAXFILES; i++) {
            CHECK(selected[i] == NULL || selected[i]->IOD == i);
            stdio_handle_release(selected[i]);
            selected[i] = NULL;
        }
    }
    free(selected);
    return NULL;
}

static void*
__CloseThread(void* argument)
{
    int round;

    (void)argument;
    for (round = 0; round < CLOSE_ROUNDS; round++) {
        __CloseDescriptors(round & 1);
    }
    return NULL;
}

// Each operation on one thread. The checks in the replaced functions find work
// that is done with the lock held.
static void
__TestSingleThread(void)
{
    __CreateTable();
    __OpenStreams();
    __FlushStreams(0);
    g_failingStream = g_streams[1];
    __FlushStreams(1);
    __CloseDescriptors(0);
    __CloseDescriptors(1);

    // The streams are left, so a close that excludes nothing would find them.
    CHECK(__close_io_descriptors(__IO_PRIORITY) == 0);
    CHECK(g_stdioObjects.element_count == STREAMS);
    __CloseStreams();
    CHECK(__close_io_descriptors(0) == 0);

    // A descriptor that is opened after the list was sized does not fit. It is
    // left for the next pass.
    __OpenDescriptorsToClose();
    g_openDuringAllocation = 1;
    CHECK(__close_io_descriptors(0) == CLOSE_DESCRIPTORS);
    CHECK(g_stdioObjects.element_count == 1);
    CHECK(__close_io_descriptors(0) == 1);
    __DestroyTable();
}

// The operations that use the table. Each runs on its own thread, right after the
// table was changed.
static stdio_handle_t* g_changedHandle;

static void
__CreateOperation(void)
{
    stdio_handle_t* handle;

    CHECK(stdio_handle_create(-1, 0, __IO_PRIORITY, CHURN_SIGNATURE, NULL, &handle) == 0);
    stdio_handle_release(handle);
}

static void
__CloseOperation(void)
{
    CHECK(close(g_changedHandle->IOD) == 0);
}

static void
__GetOperation(void)
{
    CHECK(stdio_handle_get(g_changedHandle->IOD) == g_changedHandle);
}

static void
__AcquireOperation(void)
{
    CHECK(stdio_handle_acquire(g_changedHandle->IOD) == g_changedHandle);
    stdio_handle_release(g_changedHandle);
}

static void
__CountEntry(int index, const void* element, void* context)
{
    (void)index;
    (void)element;
    (*(int*)context)++;
}

static void
__EnumerateOperation(void)
{
    int count = 0;

    stdio_handle_enumerate(__CountEntry, &count);
    CHECK(count == 1);
}

static void
__FindOperation(void)
{
    CHECK(stdio_handle_find(-1, __should_close, 0) == g_changedHandle);
    stdio_handle_release(g_changedHandle);
}

static void
__CloseAllOperation(void)
{
    // Every descriptor has this flag, so the walk closes none.
    CHECK(__close_io_descriptors(__IO_OPEN) == 0);
}

static void
__ExportOperation(void)
{
    struct InheritanceOptions options = { .Flags = PROCESS_INHERIT_FILES };
    stdio_handle_t**          selected;

    selected = calloc(INTERNAL_MAXFILES, sizeof(*selected));
    CHECK(selected != NULL);
    CHECK(__SelectInheritedFiles(&options, selected) == OS_EOK);
    CHECK(selected[g_changedHandle->IOD] == g_changedHandle);
    stdio_handle_release(g_changedHandle);
    free(selected);
}

// Takes the entry of the descriptor out and puts it back. That writes the entry
// and the number of entries, and the handle stays the same. An entry that the
// operation has removed stays away.
static void
__ChangeTable(void)
{
    struct stdio_object_entry  entry = { .id = g_changedHandle->IOD, .handle = g_changedHandle };
    struct stdio_object_entry* stored;

    spinlock_acquire(&g_stdioObjectsLock);
    stored = hashtable_get(&g_stdioObjects, &entry);
    if (stored != NULL) {
        hashtable_remove(&g_stdioObjects, &entry);
        hashtable_set(&g_stdioObjects, &entry);
    }
    spinlock_release(&g_stdioObjectsLock);
}

static void*
__OperationThread(void* argument)
{
    void (*operation)(void) = *(void (**)(void))argument;

    (void)__WaitForOtherTurn(TURN_CHANGE);
    g_inFixedOrder = 1;
    operation();
    g_inFixedOrder = 0;
    __GiveTurn(TURN_DONE);
    return NULL;
}

// Only the table lock orders the change and the operation for TSan. An operation
// without it is a data race in every run, whatever else the machine does.
static void
__TestFixedOrder(void)
{
    static void (*const operations[])(void) = {
        __CreateOperation, __CloseOperation, __GetOperation, __AcquireOperation,
        __EnumerateOperation, __FindOperation, __CloseAllOperation, __ExportOperation
    };
    unsigned long thread;
    size_t        i;

    for (i = 0; i < sizeof(operations) / sizeof(operations[0]); i++) {
        __CreateTable();
        CHECK(stdio_handle_create(-1, 0, 0, CHURN_SIGNATURE, NULL, &g_changedHandle) == 0);

        // The change comes after the start of the thread, as TSan sees that the
        // start orders everything before it.
        __GiveTurn(TURN_CHANGE);
        CHECK(pthread_create(&thread, NULL, __OperationThread, (void*)&operations[i]) == 0);
        do {
            __ChangeTable();
            __GiveTurn(TURN_USE);
        } while (__WaitForOtherTurn(TURN_USE) != TURN_DONE);
        CHECK(pthread_join(thread, NULL) == 0);

        stdio_handle_release(g_changedHandle);
        (void)__close_io_descriptors(0);
        __DestroyTable();
    }
}

static void
__TestThreads(void)
{
    unsigned long   threads[CHURN_THREADS + 3];
    stdio_handle_t* inherited;
    int             inheritedIod;
    int             i;

    __CreateTable();
    __OpenStreams();
    g_failingStream = g_streams[1];

    // One descriptor that every export must select. The close thread closes
    // descriptors without __IO_PRIORITY, so it runs without the export thread.
    for (int withClose = 0; withClose < 2; withClose++) {
        if (!withClose) {
            CHECK(stdio_handle_create(-1, 0, 0, CHURN_SIGNATURE, NULL, &inherited) == 0);
            inheritedIod = inherited->IOD;
            stdio_handle_release(inherited);
        }

        atomic_store(&g_churnRunning, CHURN_THREADS);
        for (i = 0; i < CHURN_THREADS; i++) {
            CHECK(pthread_create(&threads[i], NULL, __ChurnThread, &threads[i]) == 0);
        }
        CHECK(pthread_create(&threads[i++], NULL, __FlushThread, NULL) == 0);
        if (withClose) {
            CHECK(pthread_create(&threads[i++], NULL, __CloseThread, NULL) == 0);
        } else {
            CHECK(pthread_create(&threads[i++], NULL, __ExportThread, &inheritedIod) == 0);
        }

        while (i-- > 0) {
            CHECK(pthread_join(threads[i], NULL) == 0);
        }

        if (!withClose) {
            CHECK(close(inheritedIod) == 0);
        }
    }

    CHECK(g_stdioObjects.element_count == STREAMS);
    __CloseStreams();
    __DestroyTable();
}

// An argument leaves out the threads that run at the same time. A mutant runs that
// way, so it fails in every run or never.
int
main(int argc, char** argv)
{
    (void)argv;
    __TestSingleThread();
    __TestFixedOrder();
    if (argc > 1) {
        return 0;
    }
    __TestThreads();
    dprintf(1, "descriptor table: create, look up, enumerate and delete on several threads passed\n");
    return 0;
}
