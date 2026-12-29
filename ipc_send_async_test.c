/**
 * Runs an IPC send with an async context through the real kernel code: the send
 * (kernel/ipc.c), the ring (librt/libds/streambuffer.c), its kernel wait
 * (librt/libds/support/ds.c), the futex (kernel/sync/futex.c) and the wait
 * records (kernel/sync/async_queue.c).
 *
 * Handles, the scheduler and the clock are replaced. The test plays the part of
 * the job in userspace. It reads the results from the completion ring and makes
 * the send again, as IPCContextSend in librt/libos/ipc.c does. No send may fork
 * its thread, and a message must arrive once.
 */
#include <arch/cpu.h>
#include <async_queue.h>
#include <component/cpu.h>
#include <component/timer.h>
#include <ds/streambuffer.h>
#include <futex.h>
#include <handles/global.h>
#include <handles/set.h>
#include <handles/types.h>
#include <ipc_context.h>
#include <memoryspace.h>
#include <scheduler.h>
#include <shm/shm.h>
#include <threading.h>
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE_ID          0x51
#define QUEUE_BUFFER_ID   0x52
#define SENDER_ID         0x60
#define RECEIVER_ID       0x61
#define RECEIVER_CAPACITY 256
#define JOBS              40
#define MAX_RECORDS       128 // The records of a queue in one page.
#define PHYSICAL_OFFSET   0x10000000
#define FILLER            0xFFFFFFFFU

static _Alignas(64) uint8_t           g_queueMemory[4096];
static OSAsyncCompletionRing_t* const g_results = (OSAsyncCompletionRing_t*)g_queueMemory;
static void*                          g_queue;
static streambuffer_t*                g_receiver;
static streambuffer_t*                g_sender;
static bool                           g_receiverExists;
static int                            g_references;
static unsigned int                   g_notifications;
static OSTimestamp_t                  g_now;
static OSTimestamp_t                  g_future = {.Seconds = 1000};
static MemorySpace_t                  g_space = {.GroupGlobalHandleID = 11};
static MSContextSecurity_t            g_security = {.GlobalHandleID = 11, .Capabilities = 7};

// The one thread of this test, and how often it slept in the kernel and was woken.
static int g_thread;
static int g_blockedThreads;
static int g_wokenThreads;

// Runs once, right before the next lock is taken.
static void (*g_lockHook)(void);

void*         kmalloc(size_t size) { return malloc(size); }
void          kfree(void* memory) { free(memory); }
irqstate_t    ArchIrqStateDisable(void) { return 0; }
irqstate_t    ArchIrqStateRestore(irqstate_t state) { return state; }
void          SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void          SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }
uuid_t        ArchProcessorCoreId(void) { return 0; }
Thread_t*     CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)1; }
oserr_t       SchedulerGetTimeoutReason(void) { return OS_EOK; }
MemorySpace_t* GetCurrentMemorySpace(void) { return &g_space; }
MSContextSecurity_t* MemorySpaceGetSecurityContext(void) { return &g_security; }
SystemCpuCore_t* GetProcessorCore(uuid_t id) { (void)id; return (SystemCpuCore_t*)1; }
SchedulerObject_t* ThreadSchedulerHandle(Thread_t* thread) { (void)thread; return (SchedulerObject_t*)&g_thread; }
uuid_t        ThreadCurrentHandle(void) { return 1; }

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    void (*hook)(void) = g_lockHook;

    if (hook != NULL) {
        g_lockHook = NULL;
        hook();
    }
    assert(atomic_exchange(&lock->Current, 1) == 0);
}

// Physical addresses differ from virtual ones, so a private futex and a shared
// one never meet.
oserr_t
GetMemorySpaceMapping(
    _In_  MemorySpace_t* space,
    _In_  vaddr_t        address,
    _In_  int            count,
    _Out_ paddr_t*       result)
{
    assert(space == &g_space && count == 1);
    *result = address + PHYSICAL_OFFSET;
    return OS_EOK;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    memcpy(kernelBuffer, userBuffer, length);
    return OS_EOK;
}

void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    *time = g_now;
}

oserr_t
ThreadFork(
    _In_ OSAsyncContext_t* context)
{
    (void)context;
    assert(!"an IPC send forked its thread");
    return OS_EOOM;
}

oserr_t
SchedulerBlock(
    _In_ list_t*        queue,
    _In_ OSTimestamp_t* deadline)
{
    (void)deadline;
    assert(queue == NULL && "the futex keeps its own queue");
    g_blockedThreads++;
    return OS_EOK;
}

enum SchedulerReadyResult
SchedulerMakeReady(
    _In_ SchedulerObject_t* object)
{
    assert(object == (SchedulerObject_t*)&g_thread);
    return SchedulerReadyResult_SEND_NEEDED;
}

oserr_t
SchedulerSendReadyObject(
    _In_ SchedulerObject_t* object)
{
    assert(object == (SchedulerObject_t*)&g_thread);
    g_wokenThreads++;
    return OS_EOK;
}

oserr_t
SHMAcquireAsyncBufferReference(
    _In_  uuid_t  handle,
    _Out_ void**  bufferOut,
    _Out_ size_t* lengthOut)
{
    assert(handle == QUEUE_BUFFER_ID);
    *bufferOut = g_queueMemory;
    *lengthOut = sizeof(g_queueMemory);
    return OS_EOK;
}

uuid_t
CreateHandle(
    _In_ HandleType_t       type,
    _In_ HandleDestructorFn grantCleanup,
    _In_ HandleDestructorFn globalCleanup,
    _In_ void*              resource)
{
    (void)grantCleanup;
    (void)globalCleanup;
    assert(type == HandleTypeAsyncQueue && g_queue == NULL);
    g_queue = resource;
    return QUEUE_ID;
}

oserr_t
AcquireHandleReference(
    _In_  uuid_t       handle,
    _In_  HandleType_t type,
    _Out_ void**       resourceOut)
{
    assert(handle == QUEUE_ID && type == HandleTypeAsyncQueue);
    g_references++;
    *resourceOut = g_queue;
    return OS_EOK;
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handle,
    _In_  HandleType_t type,
    _Out_ void**       resourceOut)
{
    return AcquireHandleReference(handle, type, resourceOut);
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    (void)handle;
    assert(g_references > 0);
    g_references--;
    return OS_EOK;
}

oserr_t
LookupHandleByPath(
    _In_  const char* path,
    _Out_ uuid_t*     handle)
{
    (void)path;
    (void)handle;
    assert(!"These tests use handle addresses");
    return OS_ENOENT;
}

oserr_t
SHMAcquireGlobalIPCBuffer(
    _In_  uuid_t handle,
    _Out_ void** mapping)
{
    assert(handle == RECEIVER_ID);
    if (!g_receiverExists) {
        return OS_ENOENT;
    }
    g_references++;
    *mapping = g_receiver;
    return OS_EOK;
}

oserr_t
SHMAcquireIPCBufferReference(
    _In_  uuid_t handle,
    _Out_ void** mapping)
{
    assert(handle == SENDER_ID);
    g_references++;
    *mapping = g_sender;
    return OS_EOK;
}

oserr_t
MarkHandle(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    (void)events;
    assert(handle == RECEIVER_ID);
    g_notifications++;
    return OS_EOK;
}

// Reads one message as the receiver does, and wakes the senders. Returns false
// when the ring is empty.
static bool
__ReadMessage(
    _Out_ unsigned int* valueOut)
{
    streambuffer_rw_options_t options = {.flags = STREAMBUFFER_NO_BLOCK};
    streambuffer_packet_ctx_t packet;
    IPCMessageContext_t       context;

    if (streambuffer_read_packet_start(g_receiver, &options, &packet) == 0) {
        return false;
    }
    assert(packet._length == sizeof(context) + sizeof(*valueOut));
    streambuffer_read_packet_data(&context, sizeof(context), &packet);
    streambuffer_read_packet_data(valueOut, sizeof(*valueOut), &packet);
    streambuffer_read_packet_end(&packet);
    assert(context.SenderGlobalHandleID == SENDER_ID);
    return true;
}

static void
__ReadFiller(void)
{
    unsigned int value;

    assert(__ReadMessage(&value) && value == FILLER);
}

// A thread that yields after it blocked runs again once the receiver made room.
void
ArchThreadYield(void)
{
    __ReadFiller();
    assert(g_wokenThreads == g_blockedThreads);
}

static oserr_t
__Send(
    _In_ unsigned int      value,
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    IPCAddress_t  address = IPC_ADDRESS_HANDLE_INIT(RECEIVER_ID);
    IPCMessage_t  message = {SENDER_ID, &address, &value, sizeof(value)};
    IPCMessage_t* batch = &message;
    oserr_t       oserr;

    if (asyncContext != NULL) {
        *asyncContext = (OSAsyncContext_t) { .NotificationHandle = QUEUE_ID, .ErrorCode = OS_ESCSTARTED };
    }
    oserr = IpcContextSendMultiple(&batch, 1, deadline, asyncContext);
    assert(g_references == 0 && "a send kept a handle reference");
    return oserr;
}

// Stores the finished results into their contexts, as OSAsyncQueueDeliver does.
// Returns the number of results.
static unsigned int
__DeliverResults(void)
{
    uint32_t     readIndex = atomic_load(&g_results->ReadIndex);
    unsigned int count = 0;

    for (; readIndex != atomic_load(&g_results->WriteIndex); readIndex++, count++) {
        OSAsyncCompletion_t* entry = &g_results->Entries[readIndex % g_results->Capacity];
        OSAsyncContext_t*    context = (OSAsyncContext_t*)(uintptr_t)entry->Cookie;

        assert(context->ErrorCode == OS_ESCSTARTED && "a wait got two results");
        context->ErrorCode = entry->Status;
    }
    atomic_store(&g_results->ReadIndex, readIndex);
    return count;
}

// Starts a new receiver with a ring that is filled with messages. Returns how
// many it holds.
static int
__StartReceiver(void)
{
    int count = 0;

    streambuffer_construct(g_receiver, RECEIVER_CAPACITY, STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS);
    g_receiverExists = true;
    g_now = (OSTimestamp_t) { .Seconds = 100 };

    // A deadline that has passed never waits, so this ends at the full ring.
    while (__Send(FILLER, &(OSTimestamp_t) { .Seconds = 1 }, NULL) == OS_EOK) {
        count++;
    }
    assert(count > 1);
    g_notifications = 0;
    g_blockedThreads = 0;
    g_wokenThreads = 0;
    return count;
}

static void
__TestOneSend(
    _In_ OSTimestamp_t* deadline)
{
    OSAsyncContext_t async;
    int              fillers = __StartReceiver();
    unsigned int     producer = atomic_load(&g_receiver->producer_index);
    unsigned int     value;

    // The full ring gives a wait record. Nothing is written and nobody sleeps.
    assert(__Send(1, deadline, &async) == OS_EFORKED);
    assert(atomic_load(&g_receiver->producer_index) == producer && g_notifications == 0);
    assert(g_blockedThreads == 0 && __DeliverResults() == 0);

    // The read of a message ends the wait. The next call sends the message.
    __ReadFiller();
    assert(__DeliverResults() == 1 && async.ErrorCode == OS_EOK);
    assert(__Send(1, deadline, &async) == OS_EOK && g_notifications == 1);

    for (int i = 1; i < fillers; i++) {
        __ReadFiller();
    }
    assert(__ReadMessage(&value) && value == 1);
    assert(!__ReadMessage(&value) && __DeliverResults() == 0);
}

// Room that comes after the last look at the ring and before the record is
// linked. The changed wait word ends the wait, and the send goes through.
static void
__TestRoomBeforeRecord(void)
{
    OSAsyncContext_t async;

    (void)__StartReceiver();
    g_lockHook = __ReadFiller;
    assert(__Send(1, &g_future, &async) == OS_EOK);
    assert(g_lockHook == NULL && g_notifications == 1 && __DeliverResults() == 0);
}

static void
__TestManySenders(void)
{
    OSAsyncContext_t contexts[JOBS];
    bool             sent[JOBS] = { false };
    int              received[JOBS] = { 0 };
    int              fillers = __StartReceiver();
    int              left = JOBS;
    unsigned int     value;
    oserr_t          oserr;

    for (int i = 0; i < JOBS; i++) {
        assert(__Send(i, &g_future, &contexts[i]) == OS_EFORKED);
    }

    // Every read wakes all jobs that wait. The ones that find no room wait again.
    while (left > 0) {
        assert(__ReadMessage(&value));
        if (value == FILLER) {
            fillers--;
        } else {
            received[value]++;
        }
        assert(__DeliverResults() == (unsigned int)left);
        for (int i = 0; i < JOBS; i++) {
            if (sent[i]) {
                continue;
            }
            assert(contexts[i].ErrorCode == OS_EOK);
            oserr = __Send(i, &g_future, &contexts[i]);
            assert(oserr == OS_EOK || oserr == OS_EFORKED);
            if (oserr == OS_EOK) {
                sent[i] = true;
                left--;
            }
        }
    }

    while (__ReadMessage(&value)) {
        assert(value < JOBS);
        received[value]++;
    }
    assert(fillers == 0 && g_notifications == JOBS && __DeliverResults() == 0);
    for (int i = 0; i < JOBS; i++) {
        assert(received[i] == 1);
    }
}

// The scheduler in userspace ends a wait at its deadline. The next call then
// finds that the deadline has passed, and the message is not in the ring.
static void
__TestTimeout(void)
{
    OSTimestamp_t    deadline = { .Seconds = 101 };
    OSAsyncContext_t async;
    int              fillers = __StartReceiver();
    unsigned int     value;

    assert(__Send(1, &deadline, &async) == OS_EFORKED);
    g_now = deadline;
    assert(AsyncQueueCancel(QUEUE_ID, (uint64_t)(uintptr_t)&async) == OS_EOK);
    assert(__DeliverResults() == 1 && async.ErrorCode == OS_ETIMEOUT);
    assert(__Send(1, &deadline, &async) == OS_ETIMEOUT);

    // The record is gone, so a read gives no further result.
    for (int i = 0; i < fillers; i++) {
        __ReadFiller();
    }
    assert(!__ReadMessage(&value) && __DeliverResults() == 0 && g_notifications == 0);

    // With room by now the same send still goes through.
    assert(__Send(1, &deadline, &async) == OS_EOK);
}

static void
__TestNoFreeRecord(void)
{
    static OSAsyncContext_t contexts[MAX_RECORDS];
    OSAsyncContext_t        extra;

    (void)__StartReceiver();
    assert(g_results->Capacity == MAX_RECORDS);
    for (int i = 0; i < MAX_RECORDS; i++) {
        assert(__Send(i, &g_future, &contexts[i]) == OS_EFORKED);
    }
    assert(__Send(FILLER, &g_future, &extra) == OS_EBUSY);
    assert(g_blockedThreads == 0 && g_notifications == 0);

    // The results hold the records until the scheduler has read them.
    __ReadFiller();
    assert(__DeliverResults() == MAX_RECORDS && extra.ErrorCode == OS_ESCSTARTED);
    assert(__Send(FILLER, &g_future, &extra) == OS_EOK);
    assert(__Send(FILLER, &g_future, &extra) == OS_EFORKED);
    __ReadFiller();
    assert(__DeliverResults() == 1);
}

// The receiver goes away while a job waits. The destructor of the buffer wakes
// the word of the writers (see shm_creation_test.c). The receiver cleared the
// sleeper bit, which must not matter.
static void
__TestReceiverGone(void)
{
    OSAsyncContext_t async;

    (void)__StartReceiver();
    assert(__Send(1, &g_future, &async) == OS_EFORKED);
    atomic_store(&g_receiver->producer_wait_word, 0);
    g_receiverExists = false;
    assert(FutexWake(&g_receiver->producer_wait_word, INT_MAX, 0) == OS_EOK);
    assert(__DeliverResults() == 1 && async.ErrorCode == OS_EOK);
    assert(__Send(1, &g_future, &async) == OS_EINCOMPLETE);
    assert(FutexWake(&g_receiver->producer_wait_word, INT_MAX, 0) == OS_ENOENT);
}

// A send without a deadline never waits, with and without an async context. No record is
// linked, so a read gives no result.
static void
__TestNoDeadline(void)
{
    OSAsyncContext_t async;

    (void)__StartReceiver();
    assert(__Send(1, NULL, &async) == OS_EBUSY);
    assert(__Send(1, NULL, NULL) == OS_EBUSY);
    assert(g_blockedThreads == 0 && g_notifications == 0);
    __ReadFiller();
    assert(__DeliverResults() == 0 && async.ErrorCode == OS_ESCSTARTED);
    assert(__Send(1, NULL, &async) == OS_EOK && g_notifications == 1);
}

// A send without an async context sleeps in the kernel and needs no record.
static void
__TestThreadSend(void)
{
    (void)__StartReceiver();
    assert(__Send(1, &g_future, NULL) == OS_EOK);
    assert(g_blockedThreads == 1 && g_wokenThreads == 1 && g_notifications == 1);
    assert(__DeliverResults() == 0);
}

int
main(void)
{
    uuid_t queueHandle;

    assert(streambuffer_create(RECEIVER_CAPACITY, 0, &g_receiver) == OS_EOK);
    assert(streambuffer_create(RECEIVER_CAPACITY, 0, &g_sender) == OS_EOK);
    FutexInitialize();
    assert(AsyncQueueCreate(QUEUE_BUFFER_ID, &queueHandle) == OS_EOK);

    __TestOneSend(&(OSTimestamp_t) { .Seconds = 101 });
    __TestRoomBeforeRecord();
    __TestManySenders();
    __TestTimeout();
    __TestNoFreeRecord();
    __TestReceiverGone();
    __TestThreadSend();
    __TestNoDeadline();
    puts("Asynchronous IPC send: wait records, no deadline, room before the record, many senders, timeouts, no free record and a receiver that goes away passed");
    return 0;
}
