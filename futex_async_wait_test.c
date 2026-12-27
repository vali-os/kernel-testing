/**
 * Runs the waits of a job through the real code on both sides of the system call:
 * the stream (librt/libds/streambuffer.c), the event (librt/libos/event.c), OSFutex
 * (librt/libos/futex.c), the job scheduler (librt/libos/uthreads) with its queue
 * (librt/libos/async_queue.c), and the kernel's futex and wait records.
 *
 * Everything runs on one thread. main plays the part of the other side: it runs the
 * scheduler until no job can run, changes a stream or the clock, and runs it again.
 * Every wait of a job must start with a clean async context. Otherwise it ends at
 * once with the result of an earlier wait, and its record stays in the kernel.
 *
 * futex_async_wait_kernel.c replaces the parts of the kernel that are not under test.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <ds/streambuffer.h>
#include <internal/_syscalls.h>
#include <internal/_tls.h>
#include <os/event.h>
#include <os/futex.h>
#include <os/handle.h>
#include <os/memory.h>
#include <os/notification_queue.h>
#include <os/shm.h>
#include <os/spinlock.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include "../librt/libos/uthreads/private.h"
#include "futex_async_wait.h"

// The numbers of the system calls this test answers, taken from the generated
// wrappers in <internal/_syscalls.h>. While the constants are defined, syscallN
// gives only its number.
#define syscall1(number, ...) (number)
#define syscall2(number, ...) (number)
#define syscall4(number, ...) (number)
enum __TestSyscall {
    __SC_FUTEX_WAIT         = Syscall_FutexWait(0, 0),
    __SC_FUTEX_WAKE         = Syscall_FutexWake(0),
    __SC_EVENT_CREATE       = Syscall_EventCreate(0, 0, 0, 0),
    __SC_ASYNC_QUEUE_CREATE = Syscall_AsyncQueueCreate(0, 0),
    __SC_ASYNC_QUEUE_CANCEL = Syscall_AsyncQueueCancel(0, 0)
};
#undef syscall1
#undef syscall2
#undef syscall4

#define EVENT_ID        0x70
#define STREAM_CAPACITY 64
#define WRITE_LENGTH    200

extern oserr_t ScFutexWait(OSAsyncContext_t*, OSFutexParameters_t*);
extern oserr_t ScFutexWake(OSFutexParameters_t*);
extern oserr_t ScAsyncQueueCancel(uuid_t, OSAsyncContext_t*);

static struct execution_manager       g_manager;
static struct usched_execution_context g_execution;
static struct execution_unit_tls      g_unit = { .context = &g_execution };
static struct thread_storage          g_threadTls;
static struct thread_storage*         g_currentTls = &g_threadTls;
static struct timespec                g_now = { .tv_sec = 100 };
static atomic_int                     g_eventValue;
static int                            g_waits;

// What a job works on, and what it got.
struct __JobState {
    streambuffer_t* Stream;
    streambuffer_t* Second;
    OSHandle_t      Event;
    OSTimestamp_t   Deadline;
    char            Buffer[WRITE_LENGTH];
    size_t          Transferred;
    int             Finished;
};

// Replacements for the parts of libc and libos that are not under test.

struct thread_storage* __tls_current(void) { return g_currentTls; }
void __tls_switch(struct thread_storage* tls) { g_currentTls = tls; }
int  __tls_prepare_modules(void) { return 0; }
int  __tls_initialize(struct thread_storage* tls, int use) { (void)use; memset(tls, 0, sizeof(*tls)); return 0; }
void __tls_destroy(struct thread_storage* tls) { (void)tls; }
void __cxa_threadinitialize(void) { }
void __cxa_threadfinalize(void) { }

struct execution_manager*  __xunit_manager(void) { return &g_manager; }
struct execution_unit_tls* __usched_xunit_tls_current(void) { return &g_unit; }

int
__xunit_start_detached(
    _In_ struct usched_job*            job,
    _In_ struct usched_job_parameters* params)
{
    (void)job;
    (void)params;
    assert(!"no job of this test is detached");
    return -1;
}

// The scheduler enters a new job with the calling convention of Vali.
extern void TestTaskMain(struct usched_job* job);
__attribute__((ms_abi)) void __usched_task_main(struct usched_job* job) { TestTaskMain(job); }

// Only one thread runs, so no lock is ever taken twice.
oserr_t MutexInitialize(Mutex_t* mutex, int flags) { (void)mutex; (void)flags; return OS_EOK; }
oserr_t MutexLock(Mutex_t* mutex) { (void)mutex; return OS_EOK; }
oserr_t MutexUnlock(Mutex_t* mutex) { (void)mutex; return OS_EOK; }
void    spinlock_init(spinlock_t* lock) { (void)lock; }
void    spinlock_acquire(spinlock_t* lock) { (void)lock; }
void    spinlock_release(spinlock_t* lock) { (void)lock; }

size_t
MemoryPageSize(void)
{
    return (size_t)sysconf(_SC_PAGESIZE);
}

oserr_t
MemoryAllocate(
    _In_  void*        hint,
    _In_  size_t       length,
    _In_  unsigned int flags,
    _Out_ void**       memoryOut)
{
    size_t pageSize;
    size_t totalLength;
    void*  base;

    (void)hint;
    if (length == 0 || memoryOut == NULL) {
        return OS_EINVALPARAMS;
    }

    pageSize = MemoryPageSize();
    if (flags & MEMORY_STACK) {
        totalLength = length + pageSize;
        base = mmap(NULL, totalLength, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            return OS_EOOM;
        }
        assert(mprotect(base, pageSize, PROT_NONE) == 0);
        *memoryOut = (void*)((uintptr_t)base + totalLength);
        return OS_EOK;
    }

    base = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return OS_EOOM;
    }
    *memoryOut = base;
    return OS_EOK;
}

oserr_t
MemoryFree(
    _In_ void*  memory,
    _In_ size_t length)
{
    size_t pageSize;

    if (memory == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    pageSize = MemoryPageSize();
    // Job stacks allocated by this test include a guard page below memory.
    assert(munmap((void*)((uintptr_t)memory - pageSize), length + pageSize) == 0);
    return OS_EOK;
}

oserr_t
MemoryQueryAttributes(
    _In_ void*         memory,
    _In_ size_t        length,
    _In_ unsigned int* attributeArray)
{
    if (memory == NULL || length == 0 || attributeArray == NULL) {
        return OS_EINVALPARAMS;
    }
    *attributeArray = MEMORY_READ | MEMORY_WRITE;
    return OS_EOK;
}

int
TestGetTime(
    _Out_ struct timespec* time,
    _In_  int              base)
{
    assert(base == TIME_MONOTONIC);
    *time = g_now;
    return base;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

oserr_t
SHMCreate(
    _In_  SHM_t*      shm,
    _Out_ OSHandle_t* handleOut)
{
    (void)shm;
    *handleOut = (OSHandle_t) { .ID = TEST_BUFFER_ID, .Payload = g_testRing };
    return OS_EOK;
}

void* SHMBuffer(OSHandle_t* handle) { return handle->Payload; }
void  OSHandleDestroy(struct OSHandle* handle) { (void)handle; }

oserr_t
OSHandleWrap(
    _In_ uuid_t            id,
    _In_ enum OSHandleType type,
    _In_ void*             payload,
    _In_ bool              ownership,
    _In_ struct OSHandle*  handle)
{
    (void)ownership;
    *handle = (OSHandle_t) { .ID = id, .Type = type, .Payload = payload };
    return OS_EOK;
}

oserr_t
OSNotificationQueuePost(
    _In_ OSHandle_t*  handle,
    _In_ unsigned int flags)
{
    (void)flags;
    assert(handle->ID == TEST_QUEUE_ID);
    return OS_EOK;
}

oserr_t
OSHandlesRegisterHandlers(
    _In_ enum OSHandleType type,
    _In_ OSHandleOps_t*    ops)
{
    (void)type;
    (void)ops;
    return OS_EOK;
}

SCTYPE
_syscall(SCTYPE function, SCTYPE a, SCTYPE b, SCTYPE c, SCTYPE d, SCTYPE e)
{
    (void)e;
    switch (function) {
        case __SC_FUTEX_WAIT:
            // One job waits at a time, so no record can be left when a wait starts.
            if (TestRecordCount() != 0) {
                fprintf(stderr, "wait %i ended before its wake: %i record is left when wait %i starts\n",
                        g_waits, TestRecordCount(), g_waits + 1);
                assert(!"a wait ended without its own result");
            }
            g_waits++;
            return ScFutexWait((OSAsyncContext_t*)(uintptr_t)a, (OSFutexParameters_t*)(uintptr_t)b);
        case __SC_FUTEX_WAKE:
            return ScFutexWake((OSFutexParameters_t*)(uintptr_t)a);
        case __SC_EVENT_CREATE:
            atomic_store(&g_eventValue, (int)a);
            *(uuid_t*)(uintptr_t)c = EVENT_ID;
            *(atomic_int**)(uintptr_t)d = &g_eventValue;
            return OS_EOK;
        case __SC_ASYNC_QUEUE_CREATE:
            assert(a == TEST_BUFFER_ID);
            *(uuid_t*)(uintptr_t)b = TEST_QUEUE_ID;
            return OS_EOK;
        case __SC_ASYNC_QUEUE_CANCEL:
            return ScAsyncQueueCancel((uuid_t)a, (OSAsyncContext_t*)(uintptr_t)b);
        default:
            assert(!"unexpected system call");
            return OS_ENOTSUPPORTED;
    }
}

// Tests.

static uint64_t __HashJob(const void* element) { return ((const struct job_entry*)element)->id; }

static int
__CompareJobs(
    _In_ const void* first,
    _In_ const void* second)
{
    return ((const struct job_entry*)first)->id == ((const struct job_entry*)second)->id ? 0 : -1;
}

// Runs the scheduler until every job waits or has ended.
static void
__RunJobs(void)
{
    struct timespec deadline;

    while (usched_yield(&deadline) == 0) { }
}

static uuid_t
__StartJob(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    uuid_t job;

    job = usched_job_queue(entry, argument);
    assert(job != UUID_INVALID);
    __RunJobs();
    return job;
}

// Checks that the job sleeps in its wait with this number. A second run of the
// scheduler must not end the wait, as nothing has changed.
static void
__ExpectWaiting(
    _In_ const struct __JobState* state,
    _In_ int                      wait)
{
    for (int i = 0; i < 2; i++) {
        assert(!state->Finished && g_waits == wait && TestRecordCount() == 1);
        __RunJobs();
    }
}

static void
__ExpectFinished(
    _In_ const struct __JobState* state,
    _In_ int                      waits)
{
    assert(state->Finished && g_waits == waits && TestRecordCount() == 0);
}

static streambuffer_t*
__CreateStream(void)
{
    streambuffer_t* stream;

    assert(streambuffer_create(STREAM_CAPACITY, 0, &stream) == OS_EOK);
    return stream;
}

static void
__Write(
    _In_ streambuffer_t* stream,
    _In_ const char*     text)
{
    streambuffer_rw_options_t options = { .flags = STREAMBUFFER_NO_BLOCK };

    assert(streambuffer_stream_out(stream, (void*)text, strlen(text), &options) == strlen(text));
    __RunJobs();
}

static size_t
__ReadInJob(
    _In_ streambuffer_t* stream,
    _In_ void*           buffer,
    _In_ size_t          length,
    _In_ OSTimestamp_t*  deadline)
{
    streambuffer_rw_options_t options = {
        .async_context = __tls_current()->async_context,
        .deadline = deadline
    };
    return streambuffer_stream_in(stream, buffer, length, &options);
}

static void
__ReadJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __JobState* state = argument;

    // The socket calls prepare the context once, before the stream call.
    (void)cancellationToken;
    OSAsyncContextInitialize(__tls_current()->async_context);
    state->Transferred = __ReadInJob(state->Stream, state->Buffer, 8, NULL);
    state->Finished = 1;
}

// The first wake brings too few bytes, so the same call waits again.
static void
__TestReadWaitsTwice(void)
{
    struct __JobState state = { .Stream = __CreateStream() };

    g_waits = 0;
    __StartJob(__ReadJob, &state);
    __ExpectWaiting(&state, 1);
    __Write(state.Stream, "abcd");
    __ExpectWaiting(&state, 2);
    __Write(state.Stream, "efgh");
    __ExpectFinished(&state, 2);
    assert(state.Transferred == 8 && memcmp(state.Buffer, "abcdefgh", 8) == 0);
    free(state.Stream);
}

static void
__WriteJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __JobState*        state = argument;
    streambuffer_rw_options_t options = {
        .flags = STREAMBUFFER_ALLOW_PARTIAL,
        .async_context = __tls_current()->async_context
    };

    // The pipe calls never prepare the context. That of a new job holds whatever
    // was in its memory before, so it can name a queue that does not exist.
    (void)cancellationToken;
    *options.async_context = (OSAsyncContext_t) { .NotificationHandle = 0, .ErrorCode = OS_EOK };
    state->Transferred = streambuffer_stream_out(state->Stream, state->Buffer, WRITE_LENGTH, &options);
    state->Finished = 1;
}

// A write that is larger than the stream waits once for each time it is full.
static void
__TestLargeWrite(void)
{
    streambuffer_rw_options_t options = { .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL };
    struct __JobState         state = { .Stream = __CreateStream() };
    char                      received[WRITE_LENGTH];
    size_t                    count = 0;

    for (int i = 0; i < WRITE_LENGTH; i++) {
        state.Buffer[i] = (char)i;
    }

    g_waits = 0;
    __StartJob(__WriteJob, &state);
    for (int wait = 1; wait <= WRITE_LENGTH / STREAM_CAPACITY; wait++) {
        __ExpectWaiting(&state, wait);
        count += streambuffer_stream_in(state.Stream, &received[count], STREAM_CAPACITY, &options);
        assert(count == (size_t)wait * STREAM_CAPACITY);
        __RunJobs();
    }
    __ExpectFinished(&state, WRITE_LENGTH / STREAM_CAPACITY);
    count += streambuffer_stream_in(state.Stream, &received[count], WRITE_LENGTH - count, &options);
    assert(state.Transferred == WRITE_LENGTH && count == WRITE_LENGTH);
    assert(memcmp(received, state.Buffer, WRITE_LENGTH) == 0);
    free(state.Stream);
}

static void
__EventJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __JobState* state = argument;
    OSAsyncContext_t*  context = __tls_current()->async_context;

    (void)cancellationToken;
    assert(OSEventLock(&state->Event, 0) == OS_EOK);

    // Only a wait resets the context. A wake leaves it alone.
    assert(context->ErrorCode == OS_EOK);
    assert(OSEventUnlock(&state->Event, 1) == OS_EOK);
    assert(context->ErrorCode == OS_EOK && "a wake changed the async context");
    state->Finished = 1;
}

// Someone else takes the unit before the woken job runs, so it waits again.
static void
__TestEventTakenByOther(void)
{
    struct __JobState state = { 0 };

    assert(OSEvent(0, 1, &state.Event) == OS_EOK);
    g_waits = 0;
    __StartJob(__EventJob, &state);
    __ExpectWaiting(&state, 1);
    assert(OSEventUnlock(&state.Event, 1) == OS_EOK);
    assert(OSEventLock(&state.Event, OSEVENT_LOCK_NONBLOCKING) == OS_EOK);
    __RunJobs();
    __ExpectWaiting(&state, 2);
    assert(OSEventUnlock(&state.Event, 1) == OS_EOK);
    __RunJobs();
    __ExpectFinished(&state, 2);
    free(state.Event.Payload);
}

static void
__DeadlineJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __JobState* state = argument;

    (void)cancellationToken;
    assert(__ReadInJob(state->Stream, state->Buffer, 4, &state->Deadline) == 0);
    state->Transferred = __ReadInJob(state->Second, state->Buffer, 4, NULL);
    state->Finished = 1;
}

// A wait that ends at its deadline takes its record with it. A late write to the
// first stream must not end the next wait, which is on another stream.
static void
__TestDeadline(void)
{
    struct __JobState state = {
        .Stream = __CreateStream(),
        .Second = __CreateStream(),
        .Deadline = { .Seconds = g_now.tv_sec + 1 }
    };

    g_waits = 0;
    __StartJob(__DeadlineJob, &state);
    __ExpectWaiting(&state, 1);
    g_now.tv_sec++;
    __RunJobs();
    __ExpectWaiting(&state, 2);
    __Write(state.Stream, "late");
    __ExpectWaiting(&state, 2);
    __Write(state.Second, "next");
    __ExpectFinished(&state, 2);
    assert(state.Transferred == 4 && memcmp(state.Buffer, "next", 4) == 0);
    free(state.Stream);
    free(state.Second);
}

static void
__CancelledJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __JobState* state = argument;

    assert(__ReadInJob(state->Stream, state->Buffer, 4, NULL) == 4);
    assert(usched_is_cancelled(cancellationToken));
    state->Transferred = __ReadInJob(state->Second, state->Buffer, 4, NULL);
    state->Finished = 1;
}

// Only a job can cancel another one, as the call takes a lock of the scheduler.
static void
__CancelJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)cancellationToken;
    assert(usched_job_cancel(*(uuid_t*)argument) == 0);
}

// Cancelling a job only marks it. Its wait goes on until the wake, and so does
// the next one.
static void
__TestCancelledJob(void)
{
    struct __JobState state = { .Stream = __CreateStream(), .Second = __CreateStream() };
    uuid_t            job;

    g_waits = 0;
    job = __StartJob(__CancelledJob, &state);
    __ExpectWaiting(&state, 1);
    (void)__StartJob(__CancelJob, &job);
    __ExpectWaiting(&state, 1);
    __Write(state.Stream, "stop");
    __ExpectWaiting(&state, 2);
    __Write(state.Second, "next");
    __ExpectFinished(&state, 2);
    assert(state.Transferred == 4 && memcmp(state.Buffer, "next", 4) == 0);
    free(state.Stream);
    free(state.Second);
}

static const struct {
    const char* Name;
    void        (*Run)(void);
} g_tests[] = {
    { "read", __TestReadWaitsTwice },
    { "write", __TestLargeWrite },
    { "event", __TestEventTakenByOther },
    { "deadline", __TestDeadline },
    { "cancel", __TestCancelledJob }
};

// Runs every test, or only the one that is named.
int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    int count = 0;

    TestKernelInitialize();
    hashtable_construct(&g_manager.jobs, 0, sizeof(struct job_entry), __HashJob, __CompareJobs);
    __usched_startup();
    __usched_init(&g_execution, &(struct usched_init_params) { .detached_job = NULL });

    for (size_t i = 0; i < sizeof(g_tests) / sizeof(g_tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], g_tests[i].Name) != 0) {
            continue;
        }
        g_tests[i].Run();
        printf("%s passed\n", g_tests[i].Name);
        count++;
    }
    assert(count != 0 && "no test has this name");
    return 0;
}
