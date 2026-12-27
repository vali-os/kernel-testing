/**
 * Host test for demand-paged userspace job stacks (librt/libos/uthreads/stack.c)
 * and error rollback in usched_job_queue3 (librt/libos/uthreads/job.c).
 *
 * Uses fake MemoryAllocate, MemoryFree, MemoryQueryAttributes, and MemoryPageSize
 * adapters to check reserve flags, alignment, LIFO reuse, cache cap, watermark
 * trimming, custom sizes, and discard semantics without touching uncommitted pages.
 */
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <os/memory.h>
#include <os/mutex.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include "../librt/libos/uthreads/private.h"

#define TEST_PAGE_SIZE   4096U
#define TEST_CACHE_LIMIT 16U
#define TEST_TRIM_BYTES  (64U * 1024U)
#define TEST_MAX_TRACKED 64

struct __TrackedStack {
    void*        Base;
    size_t       Length;
    unsigned int Flags;
    bool         Live;
    bool         Protected;
    bool         WatermarkCommitted;
};

static struct __TrackedStack g_stacks[TEST_MAX_TRACKED];
static int                   g_stackCount;
static int                   g_allocateCalls;
static int                   g_freeCalls;
static int                   g_queryCalls;
static int                   g_logWarnings;
static int                   g_logErrors;
static bool                  g_failAllocate;
static bool                  g_protectAllocated;
static bool                  g_failQuery;
static bool                  g_watermarkCommitted;
static bool                  g_failTlsInit;
static bool                  g_failStartDetached;
static int                   g_mutexLocks;
static int                   g_mutexUnlocks;
static bool                  g_failMutexLock;
static struct execution_manager g_manager;
static struct job_entry         g_jobEntry;

static void
__ResetFakes(void)
{
    int i;

    for (i = 0; i < g_stackCount; i++) {
        if (g_stacks[i].Live) {
            assert(munmap(g_stacks[i].Base, g_stacks[i].Length) == 0);
        }
    }
    memset(g_stacks, 0, sizeof(g_stacks));
    g_stackCount = 0;
    g_allocateCalls = 0;
    g_freeCalls = 0;
    g_queryCalls = 0;
    g_logWarnings = 0;
    g_logErrors = 0;
    g_failAllocate = false;
    g_protectAllocated = false;
    g_failQuery = false;
    g_watermarkCommitted = false;
    g_failTlsInit = false;
    g_failStartDetached = false;
    g_mutexLocks = 0;
    g_mutexUnlocks = 0;
    g_failMutexLock = false;
    free(g_jobEntry.context);
    memset(&g_jobEntry, 0, sizeof(g_jobEntry));
}

static struct __TrackedStack*
__FindStack(
    _In_ void* base)
{
    int i;

    for (i = 0; i < g_stackCount; i++) {
        if (g_stacks[i].Live && g_stacks[i].Base == base) {
            return &g_stacks[i];
        }
    }
    return NULL;
}

static struct __TrackedStack*
__FindStackContaining(
    _In_ void* address)
{
    int i;

    for (i = 0; i < g_stackCount; i++) {
        uintptr_t start = (uintptr_t)g_stacks[i].Base;
        uintptr_t end = start + g_stacks[i].Length;
        if (g_stacks[i].Live && (uintptr_t)address >= start && (uintptr_t)address < end) {
            return &g_stacks[i];
        }
    }
    return NULL;
}

size_t
MemoryPageSize(void)
{
    return TEST_PAGE_SIZE;
}

oserr_t
MemoryAllocate(
    _In_  void*        hint,
    _In_  size_t       length,
    _In_  unsigned int flags,
    _Out_ void**       memoryOut)
{
    void* base;
    int   prot;

    g_allocateCalls++;
    assert(hint == NULL);
    assert(length > 0 && (length % TEST_PAGE_SIZE) == 0);
    assert(flags == (MEMORY_STACK | MEMORY_READ | MEMORY_WRITE));
    assert((flags & MEMORY_COMMIT) == 0);
    assert(memoryOut != NULL);

    if (g_failAllocate) {
        return OS_EOOM;
    }

    assert(g_stackCount < TEST_MAX_TRACKED);
    prot = g_protectAllocated ? PROT_NONE : (PROT_READ | PROT_WRITE);
    base = mmap(NULL, length, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(base != MAP_FAILED);

    g_stacks[g_stackCount].Base = base;
    g_stacks[g_stackCount].Length = length;
    g_stacks[g_stackCount].Flags = flags;
    g_stacks[g_stackCount].Live = true;
    g_stacks[g_stackCount].Protected = g_protectAllocated;
    g_stacks[g_stackCount].WatermarkCommitted = g_watermarkCommitted;
    g_stackCount++;

    *memoryOut = (void*)((uintptr_t)base + length);
    return OS_EOK;
}

oserr_t
MemoryFree(
    _In_ void*  memory,
    _In_ size_t length)
{
    struct __TrackedStack* tracked;

    g_freeCalls++;
    tracked = __FindStack(memory);
    assert(tracked != NULL);
    assert(tracked->Length == length);

    assert(munmap(tracked->Base, tracked->Length) == 0);
    tracked->Live = false;
    return OS_EOK;
}

oserr_t
MemoryQueryAttributes(
    _In_ void*         memory,
    _In_ size_t        length,
    _In_ unsigned int* attributeArray)
{
    struct __TrackedStack* tracked;
    uintptr_t              expectedWatermark;

    g_queryCalls++;
    assert(length == TEST_PAGE_SIZE);
    assert(attributeArray != NULL);
    if (g_failQuery) {
        return OS_EUNKNOWN;
    }

    tracked = __FindStackContaining(memory);
    assert(tracked != NULL);
    expectedWatermark = (uintptr_t)tracked->Base + tracked->Length - TEST_TRIM_BYTES;
    assert((uintptr_t)memory == expectedWatermark);

    *attributeArray = MEMORY_READ | MEMORY_WRITE;
    if (tracked->WatermarkCommitted) {
        *attributeArray |= MEMORY_COMMIT;
    }
    return OS_EOK;
}

oserr_t
MutexLock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
    if (g_failMutexLock) {
        return OS_EUNKNOWN;
    }
    g_mutexLocks++;
    return OS_EOK;
}

oserr_t
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
    g_mutexUnlocks++;
    return OS_EOK;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_logWarnings++;
    } else if (level == OSSYSLOGLEVEL_ERROR) {
        g_logErrors++;
    }
}

// Stubs required by librt/libos/uthreads/job.c.
struct execution_manager* __xunit_manager(void) { return &g_manager; }
struct execution_unit_tls* __usched_xunit_tls_current(void) { abort(); }
struct usched_execution_context* __usched_get_execution(void) { abort(); }
void __cxa_threadinitialize(void) { }
void __cxa_threadfinalize(void) { }
int __tls_initialize(struct thread_storage* tls, int use) { (void)tls; (void)use; return g_failTlsInit ? -1 : 0; }
void __tls_destroy(struct thread_storage* tls) { (void)tls; }
void usched_mtx_init(struct usched_mtx* mutex, int flags) { (void)mutex; (void)flags; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
void usched_cnd_init(struct usched_cnd* cond) { (void)cond; }
void usched_cnd_notify_all(struct usched_cnd* cond) { (void)cond; }
void usched_cnd_wait(struct usched_cnd* cond, struct usched_mtx* mutex) { (void)cond; (void)mutex; abort(); }
int usched_yield(struct timespec* deadline) { (void)deadline; abort(); }
void __usched_wait_prepare(struct usched_wait* wait, const struct timespec* until) { (void)wait; (void)until; abort(); }
void* hashtable_get(hashtable_t* table, const void* key) { (void)table; (void)key; return g_jobEntry.context ? &g_jobEntry : NULL; }
void* hashtable_set(hashtable_t* table, const void* value) { (void)table; g_jobEntry = *(const struct job_entry*)value; return NULL; }
void __usched_add_job_ready(struct usched_job* job) { (void)job; }
int __xunit_start_detached(struct usched_job* job, struct usched_job_parameters* params)
{
    (void)job;
    (void)params;
    if (g_failStartDetached) {
        return -1;
    }
    return 0;
}

static void
__DummyEntry(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
}

static void
__DrainCache(void)
{
    void*        bases[TEST_CACHE_LIMIT];
    unsigned int sizes[TEST_CACHE_LIMIT];
    unsigned int count = 0;

    g_failAllocate = false;
    g_protectAllocated = false;
    while (count < TEST_CACHE_LIMIT) {
        int before = g_allocateCalls;
        assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &bases[count], &sizes[count]) == OS_EOK);
        if (g_allocateCalls != before) {
            int beforeFree = g_freeCalls;
            __usched_stack_release(bases[count], sizes[count], UschedStackRelease_DISCARD);
            assert(g_freeCalls == beforeFree + 1);
            break;
        }
        count++;
    }
    for (unsigned int i = 0; i < count; i++) {
        int beforeFree = g_freeCalls;
        __usched_stack_release(bases[i], sizes[i], UschedStackRelease_DISCARD);
        assert(g_freeCalls == beforeFree + 1);
    }
    __ResetFakes();
}

static void
__TestDefaultsAndAlignment(void)
{
    struct usched_job_parameters params;
    void*                        base = NULL;
    unsigned int                 size = 0;

#if __BITS == 64
    assert(USCHED_DEFAULT_STACK_SIZE == 1024U * 1024U);
#else
    assert(USCHED_DEFAULT_STACK_SIZE == 256U * 1024U);
#endif

    usched_job_parameters_init(&params);
    assert(params.stack_size == USCHED_DEFAULT_STACK_SIZE);

    assert(__usched_stack_allocate(0, &base, &size) == OS_EINVALPARAMS);
    assert(__usched_stack_allocate(UINT_MAX, &base, &size) == OS_EINVALPARAMS);
    assert(__usched_stack_allocate(16, NULL, &size) == OS_EINVALPARAMS);
    assert(__usched_stack_allocate(16, &base, NULL) == OS_EINVALPARAMS);
    assert(g_allocateCalls == 0);

    // Non-page-aligned custom size rounds up to page boundary for allocate and free.
    assert(__usched_stack_allocate(TEST_PAGE_SIZE + 1, &base, &size) == OS_EOK);
    assert(size == TEST_PAGE_SIZE * 2);
    assert(g_allocateCalls == 1);
    __usched_stack_release(base, size, UschedStackRelease_REUSE);
    assert(g_freeCalls == 1);
    assert(g_queryCalls == 0);

    // Large custom size (8 MiB) bypasses the cache.
    assert(__usched_stack_allocate(8U * 1024U * 1024U, &base, &size) == OS_EOK);
    assert(size == 8U * 1024U * 1024U);
    __usched_stack_release(base, size, UschedStackRelease_REUSE);
    assert(g_freeCalls == 2);
    assert(g_queryCalls == 0);

    // Allocation failure propagates and logs an error.
    g_failAllocate = true;
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &base, &size) == OS_EOOM);
    assert(g_logErrors == 1);

    __DrainCache();
}

static void
__TestLifoReuseAndCap(void)
{
    void*        bases[TEST_CACHE_LIMIT + 2];
    unsigned int sizes[TEST_CACHE_LIMIT + 2];
    void*        first = NULL;
    void*        second = NULL;
    unsigned int size = 0;

    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &first, &size) == OS_EOK);
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &second, &size) == OS_EOK);
    assert(size == USCHED_DEFAULT_STACK_SIZE);
    assert(g_allocateCalls == 2);

    // Push first then second; allocate must pop second then first (LIFO).
    __usched_stack_release(first, size, UschedStackRelease_REUSE);
    __usched_stack_release(second, size, UschedStackRelease_REUSE);
    assert(g_freeCalls == 0);
    assert(g_queryCalls == 2);

    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &bases[0], &sizes[0]) == OS_EOK);
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &bases[1], &sizes[1]) == OS_EOK);
    assert(bases[0] == second);
    assert(bases[1] == first);
    assert(g_allocateCalls == 2);

    // Fill the cache past its limit; the extra stack must be unmapped.
    for (unsigned int i = 2; i < TEST_CACHE_LIMIT + 1; i++) {
        assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &bases[i], &sizes[i]) == OS_EOK);
    }
    for (unsigned int i = 0; i < TEST_CACHE_LIMIT; i++) {
        __usched_stack_release(bases[i], sizes[i], UschedStackRelease_REUSE);
    }
    assert(g_freeCalls == 0);

    __usched_stack_release(bases[TEST_CACHE_LIMIT], sizes[TEST_CACHE_LIMIT], UschedStackRelease_REUSE);
    assert(g_freeCalls == 1);

    // Custom sizes do not consume cached default stacks.
    int beforeAlloc = g_allocateCalls;
    assert(__usched_stack_allocate(64U * 1024U, &first, &size) == OS_EOK);
    assert(g_allocateCalls == beforeAlloc + 1);
    __usched_stack_release(first, size, UschedStackRelease_REUSE);
    assert(g_freeCalls == 2);

    __DrainCache();
}

static void
__TestWatermarkAndErrors(void)
{
    void*        base = NULL;
    unsigned int size = 0;

    // A stack with its watermark page committed must be freed, not cached.
    g_watermarkCommitted = true;
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &base, &size) == OS_EOK);
    __usched_stack_release(base, size, UschedStackRelease_REUSE);
    assert(g_queryCalls == 1);
    assert(g_freeCalls == 1);

    // A failed attribute query logs a warning and frees the stack.
    g_watermarkCommitted = false;
    g_failQuery = true;
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &base, &size) == OS_EOK);
    __usched_stack_release(base, size, UschedStackRelease_REUSE);
    assert(g_logWarnings == 1);
    assert(g_freeCalls == 2);

    // Discard never probes or writes into stack memory (PROT_NONE enforces this).
    g_failQuery = false;
    g_protectAllocated = true;
    assert(__usched_stack_allocate(USCHED_DEFAULT_STACK_SIZE, &base, &size) == OS_EOK);
    __usched_stack_release(base, size, UschedStackRelease_DISCARD);
    assert(g_queryCalls == 2);
    assert(g_freeCalls == 3);

    __DrainCache();
}

static void
__TestJobQueueRollback(void)
{
    struct usched_job_parameters params;

    // Zero stack size fails cleanly before calling MemoryAllocate.
    usched_job_parameters_init(&params);
    params.stack_size = 0;
    assert(usched_job_queue3(__DummyEntry, NULL, &params) == UUID_INVALID);
    assert(g_allocateCalls == 0);

    // TLS init failure discards an uncommitted (PROT_NONE) stack without touching it.
    usched_job_parameters_init(&params);
    g_protectAllocated = true;
    g_failTlsInit = true;
    assert(usched_job_queue3(__DummyEntry, NULL, &params) == UUID_INVALID);
    assert(g_allocateCalls == 1);
    assert(g_freeCalls == 1);
    assert(g_queryCalls == 0);

    // Detached start failure also discards without touching or caching the stack.
    g_failTlsInit = false;
    g_failStartDetached = true;
    usched_job_parameters_set_detached(&params, true);
    assert(usched_job_queue3(__DummyEntry, NULL, &params) == UUID_INVALID);
    assert(g_allocateCalls == 2);
    assert(g_freeCalls == 2);
    assert(g_queryCalls == 0);

    __DrainCache();
}

int
main(void)
{
    __TestDefaultsAndAlignment();
    printf("stack: defaults, alignment, and custom sizes passed\n");
    __TestLifoReuseAndCap();
    printf("stack: LIFO reuse and cache cap passed\n");
    __TestWatermarkAndErrors();
    printf("stack: watermark trimming and discard passed\n");
    __TestJobQueueRollback();
    printf("stack: job queue rollback passed\n");
    assert(g_mutexLocks == g_mutexUnlocks);
    return 0;
}
