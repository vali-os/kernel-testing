/**
 * The kernel half of the futex wait test (futex_async_wait_test.c). The system
 * calls (kernel/api/sync.c), the futex (kernel/sync/futex.c) and the wait records
 * (kernel/sync/async_queue.c) are real. This file replaces what they call.
 */
#include <arch/cpu.h>
#include <async_queue.h>
#include <component/cpu.h>
#include <futex.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <memoryspace.h>
#include <scheduler.h>
#include <shm/shm.h>
#include <threading.h>
#include <userevent.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "futex_async_wait.h"

#define PHYSICAL_OFFSET 0x10000000

_Alignas(64) unsigned char g_testRing[4096];
static void*               g_queue;
static int                 g_references;
static unsigned int        g_linkedRecords;
static MemorySpace_t       g_space = { .GroupGlobalHandleID = 11 };

void*              kmalloc(size_t size) { return malloc(size); }
void               kfree(void* memory) { free(memory); }
irqstate_t         ArchIrqStateDisable(void) { return 0; }
irqstate_t         ArchIrqStateRestore(irqstate_t state) { return state; }
void               SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void               SpinlockAcquireIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 1) == 0); }
void               SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }
uuid_t             ArchProcessorCoreId(void) { return 0; }
void               ArchThreadYield(void) { assert(!"no thread sleeps in this test"); }
Thread_t*          CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)1; }
SystemCpuCore_t*   GetProcessorCore(uuid_t id) { (void)id; return (SystemCpuCore_t*)1; }
SchedulerObject_t* ThreadSchedulerHandle(Thread_t* thread) { (void)thread; return (SchedulerObject_t*)1; }
uuid_t             ThreadCurrentHandle(void) { return 1; }
MemorySpace_t*     GetCurrentMemorySpace(void) { return &g_space; }
oserr_t            SchedulerGetTimeoutReason(void) { return OS_EOK; }

oserr_t
SchedulerBlock(
    _In_ list_t*        queue,
    _In_ OSTimestamp_t* deadline)
{
    (void)queue;
    (void)deadline;
    assert(!"no thread sleeps in this test");
    return OS_EUNKNOWN;
}

enum SchedulerReadyResult
SchedulerMakeReady(
    _In_ SchedulerObject_t* object)
{
    (void)object;
    assert(!"no thread sleeps in this test");
    return SchedulerReadyResult_NOT_BLOCKED;
}

oserr_t
SchedulerSendReadyObject(
    _In_ SchedulerObject_t* object)
{
    (void)object;
    assert(!"no thread sleeps in this test");
    return OS_EUNKNOWN;
}

oserr_t
ThreadFork(
    _In_ OSAsyncContext_t* context)
{
    fprintf(stderr, "a wait forked a thread: queue 0x%x, result %u in the context, %i records\n",
            context->NotificationHandle, (unsigned int)context->ErrorCode, TestRecordCount());
    assert(!"a wait forked a thread");
    return OS_EOOM;
}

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

oserr_t
SHMAcquireAsyncBufferReference(
    _In_  uuid_t  handle,
    _Out_ void**  bufferOut,
    _Out_ size_t* lengthOut)
{
    assert(handle == TEST_BUFFER_ID);
    *bufferOut = g_testRing;
    *lengthOut = sizeof(g_testRing);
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
    return TEST_QUEUE_ID;
}

oserr_t
AcquireHandleReference(
    _In_  uuid_t       handle,
    _In_  HandleType_t type,
    _Out_ void**       resourceOut)
{
    // A context that was never prepared names no queue.
    if (handle != TEST_QUEUE_ID) {
        return OS_ENOENT;
    }
    assert(type == HandleTypeAsyncQueue);
    g_references++;
    *resourceOut = g_queue;
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    assert(handle == TEST_QUEUE_ID && g_references > 0);
    g_references--;
    return OS_EOK;
}

// kernel/api/sync.c is built with FutexWaitAsync renamed to this function.
oserr_t
TestFutexWaitAsync(
    _In_ OSAsyncContext_t* context,
    _In_ _Atomic(int)*     futex,
    _In_ int               expectedValue,
    _In_ int               flags)
{
    oserr_t oserr = FutexWaitAsync(context, futex, expectedValue, flags);

    if (oserr == OS_EFORKED) {
        g_linkedRecords++;
    }
    assert(g_references == 0);
    return oserr;
}

int
TestRecordCount(void)
{
    // Every record that was linked ends with one entry in the ring.
    OSAsyncCompletionRing_t* ring = (OSAsyncCompletionRing_t*)g_testRing;
    return (int)(g_linkedRecords - atomic_load(&ring->WriteIndex));
}

void
TestKernelInitialize(void)
{
    uuid_t handle;

    FutexInitialize();
    assert(AsyncQueueCreate(TEST_BUFFER_ID, &handle) == OS_EOK && handle == TEST_QUEUE_ID);
}
