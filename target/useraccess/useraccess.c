/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Test of the pointers that a program passes to the kernel. A test program, never part
 * of the normal system: it is built by testing/useraccess_boot.py and only goes into its
 * test images.
 *
 * Many system calls read from the memory of the program or write a result there. The
 * kernel copies these bytes (docs/x86-no-execute-design.md, section 5.10). This program
 * uses the calls that go through the copy functions of the kernel today. More calls
 * follow with the later stages of the design.
 *
 * The parts of the test:
 *
 *   pointers  Each call gets good pointers and wrong ones: into the kernel, to nothing, to
 *             read-only memory for a result, to a range that ends in a missing page, and
 *             to one that goes past the last address. The good ones must work, and
 *             each wrong one must give OS_EINVALPARAMS.
 *   fresh     Each call gets memory that was never touched. The kernel fills it. A kernel
 *             from before stage 4 of the design refuses it. The program reports which. All
 *             calls must do the same.
 *   unmap     A second thread frees the memory while the kernel writes there. A call can
 *             work or fail, but it must fail once the memory is gone.
 *   flags     The calls run with the flag AC of the CPU set. AMD64 only.
 *   cost      The time of system calls that copy nothing, a little and much. Nothing
 *             judges the numbers here.
 *
 * The argument line is "<seconds> <part> ...". The program waits for the seconds, so that
 * the boot can finish first.
 *
 * Log lines that testing/useraccess_boot.py reads:
 *   useraccess: arguments "..."
 *   useraccess: running <part>
 *   useraccess: PASS <part> calls=<n>
 *   useraccess: fresh memory works, or: useraccess: fresh memory is refused
 *   useraccess: cost <call> calls=<n> batches=<n> batch ns min=<n> low=<n> median=<n> high=<n>
 *   useraccess: FAIL <part> <reason>
 *   useraccess: PASS all <count> parts, or
 *   useraccess: FAIL <count> of <count> parts   (the last line)
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_syscalls.h>
#include <ioset.h>
#include <os/futex.h>
#include <os/handle.h>
#include <os/ipc.h>
#include <os/memory.h>
#include <os/notification_queue.h>
#include <os/threads.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifndef USERACCESS_ARGUMENTS
#define USERACCESS_ARGUMENTS "5 pointers"
#endif

#define __PAGE_SIZE 4096U

// An address of the kernel that is mapped. A program cannot use it.
#if defined(__aarch64__)
#define __KERNEL_ADDRESS 0xFFFF800000001000ULL
#else
#define __KERNEL_ADDRESS 0x100000ULL
#endif

// What the memory around a buffer holds.
#define __PATTERN 0xA5

// The size of the message ring, and of the largest message.
#define __RING_SIZE     0x10000U
#define __LONG_MESSAGE  4096U
#define __SHORT_MESSAGE 64U

// ScMemoryQueryAttributes copies the attributes of 64 pages at a time.
#define __FEW_PAGES  64U
#define __MANY_PAGES 1024U

// testing/useraccess_boot.py knows the numbers of each part.
#define __UNMAP_ROUNDS 256
#define __FLAG_ROUNDS  1000
#define __COST_BATCHES 200

#define __FLAG_ALIGNMENT 0x40000U

// How a thread of the test ended. The thread stores it itself, as its last step.
enum __ThreadResult {
    __RESULT_NONE, // it has not reached its last step
    __RESULT_GOOD,
    __RESULT_BAD   // it has logged the reason
};

// What the kernel did with memory that was never touched.
enum __FreshMemory {
    __FRESH_UNKNOWN,
    __FRESH_WORKS,
    __FRESH_REFUSED
};

// A system call that takes a pointer. Call gets the pointer under test.
struct __PointerCall {
    const char* Name;
    oserr_t     (*Call)(void* pointer);
    oserr_t     Good;     // the answer to a good pointer
    size_t      Size;     // of the object there
    int         IsResult; // the kernel writes there
};

// A system call whose time is measured.
struct __CostCall {
    const char* Name;
    int         Calls; // in a batch
    oserr_t     (*Call)(void);
    oserr_t     Good;
};

// The part that runs. The signal handler names it.
static const char* volatile g_part = "";

static _Atomic(int) g_word = 1;

// Zero is a time that has passed long ago. No call of the test may wait.
static OSTimestamp_t g_deadline;

static OSHandle_t g_ring;
static OSHandle_t g_queue;
static OSHandle_t g_eventSource;

// Memory whose attributes are asked for.
static void* g_pages;

static uint8_t      g_message[__LONG_MESSAGE];
static uint8_t      g_received[__LONG_MESSAGE];
static unsigned int g_attributes[__MANY_PAGES];

// The part unmap: the memory of the round, whether it is gone, and the end of the test.
static _Atomic(uintptr_t) g_target;
static _Atomic(int)       g_isGone;
static _Atomic(int)       g_stop;
static _Atomic(int)       g_freeResult;

// ---- The system calls ----

// Waits for a value that the word does not have, so the call returns at once.
static oserr_t
__Wait(
    _In_ void* deadline)
{
    OSFutexParameters_t parameters = {
        .Futex0 = &g_word,
        .Expected0 = 0,
        .Flags = FUTEX_FLAG_WAIT | FUTEX_FLAG_PRIVATE,
        .Deadline = deadline
    };
    return Syscall_FutexWait(NULL, &parameters);
}

// Sends a message to the own ring and takes it out again. Taking it out is no system call.
static oserr_t
__Send(
    _In_ unsigned int length,
    _In_ void*        deadline)
{
    IPCAddress_t        address = IPC_ADDRESS_HANDLE_INIT(g_ring.ID);
    IPCMessageContext_t context;
    size_t              received = 0;
    oserr_t             oserr;

    oserr = IPCContextSend(&g_ring, &address, &g_message[0], length, deadline, NULL);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = IPCContextRecv(&g_ring, &g_received[0], length, IPC_DONTWAIT, NULL, NULL, &context, &received);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return received == length ? OS_EOK : OS_EUNKNOWN;
}

static oserr_t
__SendShort(
    _In_ void* deadline)
{
    return __Send(__SHORT_MESSAGE, deadline);
}

// Reports an event and takes it. These are two system calls.
static oserr_t
__TakeEvent(
    _In_ void* deadline)
{
    struct ioset_event event;
    int                count = 0;
    oserr_t            oserr;

    oserr = OSNotificationQueuePost(&g_eventSource, IOSETIN);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = OSNotificationQueueWait(&g_queue, &event, 1, 0, deadline, &count, NULL);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return count == 1 ? OS_EOK : OS_EUNKNOWN;
}

static oserr_t
__QueryOnePage(
    _In_ void* attributes)
{
    return MemoryQueryAttributes(g_pages, __PAGE_SIZE, attributes);
}

static oserr_t
__QueryFewPages(
    _In_ void* attributes)
{
    return MemoryQueryAttributes(g_pages, __FEW_PAGES * __PAGE_SIZE, attributes);
}

static oserr_t
__QueryManyPages(
    _In_ void* attributes)
{
    return MemoryQueryAttributes(g_pages, __MANY_PAGES * __PAGE_SIZE, attributes);
}

static oserr_t
__QueryAllocation(
    _In_ void* descriptor)
{
    return MemoryQueryAllocation(g_pages, descriptor);
}

static const struct __PointerCall g_calls[] = {
    { "wait", __Wait, OS_EINTERRUPTED, sizeof(OSTimestamp_t), 0 },
    { "event", __TakeEvent, OS_EOK, sizeof(OSTimestamp_t), 0 },
    { "send", __SendShort, OS_EOK, sizeof(OSTimestamp_t), 0 },
    { "query-1", __QueryOnePage, OS_EOK, sizeof(unsigned int), 1 },
    { "query-64", __QueryFewPages, OS_EOK, __FEW_PAGES * sizeof(unsigned int), 1 },
    { "query-1024", __QueryManyPages, OS_EOK, __MANY_PAGES * sizeof(unsigned int), 1 },
    { "allocation", __QueryAllocation, OS_EOK, sizeof(OSMemoryDescriptor_t), 1 },
};
#define __CALL_COUNT (int)(sizeof(g_calls) / sizeof(g_calls[0]))

// ---- Memory ----

static oserr_t
__AllocatePages(
    _In_  unsigned int pageCount,
    _In_  unsigned int flags,
    _Out_ uint8_t**    pagesOut)
{
    void*   memory = NULL;
    oserr_t oserr;

    oserr = MemoryAllocate(NULL, (size_t)pageCount * __PAGE_SIZE, MEMORY_READ | MEMORY_WRITE | MEMORY_CLEAN | flags, &memory);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL %s cannot allocate %u pages: %u", g_part, pageCount, oserr);
        return oserr;
    }
    *pagesOut = memory;
    return OS_EOK;
}

static oserr_t
__FreePages(
    _In_ uint8_t*     pages,
    _In_ unsigned int pageCount)
{
    oserr_t oserr = MemoryFree(pages, (size_t)pageCount * __PAGE_SIZE);

    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL %s cannot free %u pages: %u", g_part, pageCount, oserr);
    }
    return oserr;
}

// Gives back the last page of an allocation. Nothing else gets its address before the rest of
// the allocation is freed, so the page stays missing until then.
static oserr_t
__FreeLastPage(
    _In_ uint8_t* page)
{
    oserr_t oserr = MemoryFree(page, __PAGE_SIZE);

    // The kernel says with OS_EINCOMPLETE that other pages of the allocation are left.
    if (oserr != OS_EINCOMPLETE) {
        ERROR("useraccess: FAIL %s cannot free the last page: %u", g_part, oserr);
        return oserr == OS_EOK ? OS_EUNKNOWN : oserr;
    }
    return OS_EOK;
}

// ---- The part pointers ----

// Makes the call with this pointer and compares the answer.
static int
__CheckCall(
    _In_ const struct __PointerCall* call,
    _In_ void*                       pointer,
    _In_ const char*                 kind,
    _In_ oserr_t                     expected)
{
    oserr_t oserr = call->Call(pointer);

    if (oserr != expected) {
        ERROR("useraccess: FAIL %s %s with %s: the kernel answered %u and not %u", g_part, call->Name, kind, oserr, expected);
        return -1;
    }
    return 0;
}

// Checks that only the object at the offset was written. A deadline is never written.
static int
__CheckSurroundings(
    _In_ const struct __PointerCall* call,
    _In_ const uint8_t*              pages,
    _In_ size_t                      offset,
    _In_ size_t                      length)
{
    for (size_t i = 0; i < length; i++) {
        if (i >= offset && i < offset + call->Size) {
            continue;
        }
        if (pages[i] != __PATTERN) {
            ERROR("useraccess: FAIL %s %s wrote 0x%x at the byte %u, outside of its buffer", g_part, call->Name,
                  pages[i], (unsigned int)i);
            return -1;
        }
    }
    return 0;
}

// Fills the pages with a pattern and puts a deadline there when the call reads one.
static void
__FillPages(
    _In_ const struct __PointerCall* call,
    _In_ uint8_t*                    pages,
    _In_ size_t                      offset,
    _In_ size_t                      length)
{
    memset(pages, __PATTERN, length);
    if (!call->IsResult) {
        memset(&pages[offset], 0, call->Size);
    }
}

// Uses four pages: two good ones, a read-only one, and one that is given back.
static int
__CheckPointers(
    _In_ const struct __PointerCall* call,
    _In_ uint8_t*                    pages)
{
    uint8_t*     readOnly = &pages[2 * __PAGE_SIZE];
    uint8_t*     missing = &pages[3 * __PAGE_SIZE];
    size_t       half = call->Size / 2;
    size_t       offsets[2] = { 0, __PAGE_SIZE - half };
    unsigned int previous;
    oserr_t      oserr;

    // Good memory, at the start of a page and over a page border.
    for (int i = 0; i < 2; i++) {
        __FillPages(call, pages, offsets[i], 2 * __PAGE_SIZE);
        if (__CheckCall(call, &pages[offsets[i]], i == 0 ? "good memory" : "two good pages", call->Good) != 0 ||
            __CheckSurroundings(call, pages, offsets[i], 2 * __PAGE_SIZE) != 0) {
            return -1;
        }
    }

    // Read-only memory is good for everything but a result.
    __FillPages(call, readOnly, 0, __PAGE_SIZE);
    oserr = MemoryProtect(readOnly, __PAGE_SIZE, MEMORY_READ, &previous);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL %s cannot make a page read-only: %u", g_part, oserr);
        return -1;
    }
    if (__CheckCall(call, readOnly, "read-only memory", call->IsResult ? OS_EINVALPARAMS : call->Good) != 0) {
        return -1;
    }
    oserr = MemoryProtect(readOnly, __PAGE_SIZE, MEMORY_READ | MEMORY_WRITE, &previous);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL %s cannot make a page writable: %u", g_part, oserr);
        return -1;
    }

    // The last page is gone. The object starts there, or ends there.
    if (__FreeLastPage(missing) != OS_EOK) {
        return -1;
    }
    memset(readOnly, __PATTERN, __PAGE_SIZE - half);
    memset(missing - half, 0, half);
    if (__CheckCall(call, missing, "memory that is gone", OS_EINVALPARAMS) != 0 ||
        __CheckCall(call, missing - half, "a missing second page", OS_EINVALPARAMS) != 0 ||
        __CheckSurroundings(call, readOnly, __PAGE_SIZE - half, __PAGE_SIZE - half) != 0) {
        return -1;
    }

    if (__CheckCall(call, (void*)(uintptr_t)__KERNEL_ADDRESS, "an address of the kernel", OS_EINVALPARAMS) != 0 ||
        __CheckCall(call, (void*)(UINTPTR_MAX - half + 1), "a range past the last address", OS_EINVALPARAMS) != 0) {
        return -1;
    }
    return 0;
}

static int
__TestPointers(void)
{
    for (int i = 0; i < __CALL_COUNT; i++) {
        uint8_t* pages;
        int      failed;

        if (__AllocatePages(4, MEMORY_COMMIT, &pages) != OS_EOK) {
            return -1;
        }
        failed = __CheckPointers(&g_calls[i], pages);
        // The last page is gone already.
        if (failed || __FreePages(pages, 3) != OS_EOK) {
            return -1;
        }
    }
    return 0;
}

// ---- The part fresh ----

static int
__TestFresh(void)
{
    enum __FreshMemory seen = __FRESH_UNKNOWN;

    for (int i = 0; i < __CALL_COUNT; i++) {
        const struct __PointerCall* call = &g_calls[i];
        enum __FreshMemory          answer;
        uint8_t*                    pages;
        oserr_t                     oserr;

        // New memory is zero, which is a deadline that has passed.
        if (__AllocatePages(1, 0, &pages) != OS_EOK) {
            return -1;
        }
        oserr = call->Call(pages);
        if (oserr == call->Good) {
            answer = __FRESH_WORKS;
        } else if (oserr == OS_EINVALPARAMS) {
            answer = __FRESH_REFUSED;
        } else {
            ERROR("useraccess: FAIL fresh %s: the kernel answered %u", call->Name, oserr);
            return -1;
        }
        if (seen != __FRESH_UNKNOWN && answer != seen) {
            ERROR("useraccess: FAIL fresh %s %s new memory, and the calls before did not", call->Name,
                  answer == __FRESH_WORKS ? "works with" : "refuses");
            return -1;
        }
        seen = answer;

        // The rest of the page is zero, whoever touched it first.
        for (size_t j = call->IsResult ? call->Size : 0; j < __PAGE_SIZE; j++) {
            if (pages[j] != 0) {
                ERROR("useraccess: FAIL fresh %s: the byte %u of the new page holds 0x%x", call->Name, (unsigned int)j, pages[j]);
                return -1;
            }
        }
        if (__FreePages(pages, 1) != OS_EOK) {
            return -1;
        }
    }

    if (seen == __FRESH_WORKS) {
        NOTICE("useraccess: fresh memory works");
    } else {
        NOTICE("useraccess: fresh memory is refused");
    }
    return 0;
}

// ---- The part unmap ----

// Frees the memory of each round after a pause that gets longer with the rounds.
static int
__FreeThread(
    _In_ void* argument)
{
    enum __ThreadResult result = __RESULT_GOOD;

    _CRT_UNUSED(argument);
    for (unsigned int round = 0; !atomic_load(&g_stop); round++) {
        uint8_t* target;

        while ((target = (uint8_t*)atomic_load(&g_target)) == NULL && !atomic_load(&g_stop)) {
            ThreadsYield();
        }
        if (target == NULL) {
            break;
        }

        for (volatile unsigned int i = 0; i < (round % 64) * 200; i++) { }
        if (__FreeLastPage(target) != OS_EOK) {
            result = __RESULT_BAD;
        }
        atomic_store(&g_target, 0);
        atomic_store(&g_isGone, 1);
        if (result == __RESULT_BAD) {
            break;
        }
    }
    atomic_store(&g_freeResult, result);
    return result == __RESULT_GOOD ? 0 : -1;
}

// Calls until the memory is gone. The answer of a call can be old by the time it is here, so
// only a call that starts after the end of the memory has to fail.
static int
__CallUntilGone(
    _In_ uint8_t* page,
    _In_ int      round)
{
    for (;;) {
        int     wasGone = atomic_load(&g_isGone);
        oserr_t oserr = __QueryManyPages(page);

        if (oserr != OS_EOK && oserr != OS_EINVALPARAMS) {
            ERROR("useraccess: FAIL unmap round %i: the kernel answered %u", round, oserr);
            return -1;
        }
        if (wasGone) {
            if (oserr == OS_EOK) {
                ERROR("useraccess: FAIL unmap round %i: the kernel wrote to memory that is gone", round);
                return -1;
            }
            return 0;
        }
        // The memory is gone, but the other thread has not said so yet.
        if (oserr != OS_EOK) {
            ThreadsYield();
        }
    }
}

static int
__RunUnmapRounds(void)
{
    for (int round = 0; round < __UNMAP_ROUNDS; round++) {
        uint8_t* pages;
        uint8_t* last;

        if (__AllocatePages(2, MEMORY_COMMIT, &pages) != OS_EOK) {
            return -1;
        }
        last = &pages[__PAGE_SIZE];
        atomic_store(&g_isGone, 0);
        atomic_store(&g_target, (uintptr_t)last);
        if (__CallUntilGone(last, round) != 0 || atomic_load(&g_freeResult) == __RESULT_BAD) {
            return -1;
        }
        if (__FreePages(pages, 1) != OS_EOK) {
            return -1;
        }
    }
    return 0;
}

static int
__TestUnmap(void)
{
    OSThreadParameters_t parameters;
    uuid_t               threadId;
    int                  exitCode = 0;
    int                  failed;
    oserr_t              oserr;

    atomic_store(&g_stop, 0);
    atomic_store(&g_target, 0);
    atomic_store(&g_freeResult, __RESULT_NONE);
    ThreadParametersInitialize(&parameters);
    parameters.Name = "useraccess-free";
    oserr = ThreadsCreate(&threadId, &parameters, __FreeThread, NULL);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL unmap cannot create the second thread: %u", oserr);
        return -1;
    }

    failed = __RunUnmapRounds();
    atomic_store(&g_stop, 1);

    // The kernel answers OS_ENOENT for a thread that has ended already. The result that the
    // thread has stored tells how it ended.
    oserr = ThreadsJoin(threadId, &exitCode);
    if ((oserr != OS_EOK && oserr != OS_ENOENT) || atomic_load(&g_freeResult) == __RESULT_NONE) {
        ERROR("useraccess: FAIL unmap the second thread did not end the normal way: %u", oserr);
        return -1;
    }
    return failed;
}

// ---- The part flags ----

#if defined(__amd64__)
static uint64_t
__ReadFlags(void)
{
    uint64_t flags;

    __asm__ __volatile__ ("pushfq\npopq %0\n" : "=r" (flags));
    return flags;
}

static void
__WriteFlags(
    _In_ uint64_t flags)
{
    __asm__ __volatile__ ("pushq %0\npopfq\n" : : "r" (flags) : "memory", "cc");
}

static int
__TestFlags(void)
{
    for (int i = 0; i < __FLAG_ROUNDS; i++) {
        uint64_t before = __ReadFlags();
        uint64_t after;
        oserr_t  oserr;

        // No log line while the flag is set, as it can make an unaligned access fail.
        __WriteFlags(before | __FLAG_ALIGNMENT);
        oserr = __Wait(&g_deadline);
        after = __ReadFlags();
        __WriteFlags(before);
        if (oserr != OS_EINTERRUPTED || !(after & __FLAG_ALIGNMENT)) {
            ERROR("useraccess: FAIL flags round %i: the kernel answered %u, and the flags are 0x%llx", i, oserr,
                  (unsigned long long)after);
            return -1;
        }
    }
    return 0;
}
#else
static int
__TestFlags(void)
{
    ERROR("useraccess: FAIL flags is a part for AMD64");
    return -1;
}
#endif

// ---- The part cost ----

static oserr_t
__CostNothing(void)
{
    return Syscall_ThreadId() != UUID_INVALID ? OS_EOK : OS_EUNKNOWN;
}

static oserr_t
__CostClock(void)
{
    OSTimestamp_t time;
    return OSGetTime(OSTimeSource_MONOTONIC, &time);
}

// Wakes nobody, as no thread waits on the word.
static oserr_t
__CostWake(void)
{
    OSFutexParameters_t parameters = {
        .Futex0 = &g_word,
        .Expected0 = 1,
        .Flags = FUTEX_FLAG_WAKE | FUTEX_FLAG_PRIVATE
    };
    return Syscall_FutexWake(&parameters);
}

static oserr_t __CostWait(void) { return __Wait(NULL); }
static oserr_t __CostWaitDeadline(void) { return __Wait(&g_deadline); }
static oserr_t __CostEvent(void) { return __TakeEvent(NULL); }
static oserr_t __CostEventDeadline(void) { return __TakeEvent(&g_deadline); }
static oserr_t __CostSend(void) { return __Send(__SHORT_MESSAGE, NULL); }
static oserr_t __CostSendDeadline(void) { return __Send(__SHORT_MESSAGE, &g_deadline); }
static oserr_t __CostSendLong(void) { return __Send(__LONG_MESSAGE, NULL); }
static oserr_t __CostQueryOne(void) { return __QueryOnePage(&g_attributes[0]); }
static oserr_t __CostQueryFew(void) { return __QueryFewPages(&g_attributes[0]); }
static oserr_t __CostQueryMany(void) { return __QueryManyPages(&g_attributes[0]); }

// testing/useraccess_boot.py knows these names and what each call copies.
static const struct __CostCall g_costs[] = {
    { "nothing", 2000, __CostNothing, OS_EOK },
    { "clock", 1000, __CostClock, OS_EOK },
    { "wake", 1000, __CostWake, OS_ENOENT },
    { "wait", 1000, __CostWait, OS_EINTERRUPTED },
    { "wait-deadline", 1000, __CostWaitDeadline, OS_EINTERRUPTED },
    { "event", 500, __CostEvent, OS_EOK },
    { "event-deadline", 500, __CostEventDeadline, OS_EOK },
    { "send-64", 500, __CostSend, OS_EOK },
    { "send-64-deadline", 500, __CostSendDeadline, OS_EOK },
    { "send-4096", 500, __CostSendLong, OS_EOK },
    { "query-1", 1000, __CostQueryOne, OS_EOK },
    { "query-64", 200, __CostQueryFew, OS_EOK },
    { "query-1024", 20, __CostQueryMany, OS_EOK },
};
#define __COST_COUNT (int)(sizeof(g_costs) / sizeof(g_costs[0]))

static uint64_t g_times[__COST_COUNT][__COST_BATCHES];

// Makes the calls of a batch and measures the time of all of them.
static int
__MeasureBatch(
    _In_  const struct __CostCall* cost,
    _Out_ uint64_t*                timeOut)
{
    OSTimestamp_t start;
    OSTimestamp_t end;
    oserr_t       answer = cost->Good;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &start);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cost cannot read the start time: %u", oserr);
        return -1;
    }
    for (int i = 0; i < cost->Calls && answer == cost->Good; i++) {
        answer = cost->Call();
    }
    oserr = OSGetTime(OSTimeSource_MONOTONIC, &end);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cost cannot read the end time: %u", oserr);
        return -1;
    }
    if (answer != cost->Good) {
        ERROR("useraccess: FAIL cost %s: the kernel answered %u", cost->Name, answer);
        return -1;
    }
    *timeOut = (uint64_t)((end.Seconds - start.Seconds) * NSEC_PER_SEC + (end.Nanoseconds - start.Nanoseconds));
    return 0;
}

static int
__CompareTimes(
    _In_ const void* first,
    _In_ const void* second)
{
    uint64_t a = *(const uint64_t*)first;
    uint64_t b = *(const uint64_t*)second;
    return (a > b) - (a < b);
}

// Every round makes one batch of each call. A slow moment of the host then hits all calls and
// not all batches of one of them. The first round only warms the caches up.
static int
__TestCost(void)
{
    for (int round = 0; round <= __COST_BATCHES; round++) {
        for (int i = 0; i < __COST_COUNT; i++) {
            uint64_t time;

            if (__MeasureBatch(&g_costs[i], &time) != 0) {
                return -1;
            }
            if (round > 0) {
                g_times[i][round - 1] = time;
            }
        }
    }

    for (int i = 0; i < __COST_COUNT; i++) {
        uint64_t* times = &g_times[i][0];

        qsort(times, __COST_BATCHES, sizeof(times[0]), __CompareTimes);
        NOTICE("useraccess: cost %s calls=%i batches=%i batch ns min=%llu low=%llu median=%llu high=%llu",
               g_costs[i].Name, g_costs[i].Calls, __COST_BATCHES, (unsigned long long)times[0],
               (unsigned long long)times[__COST_BATCHES / 4], (unsigned long long)times[__COST_BATCHES / 2],
               (unsigned long long)times[__COST_BATCHES * 3 / 4]);
    }
    return 0;
}

// ---- The run ----

// Makes the handles and the memory that the calls use. The process ends with the test, so
// nothing is given back.
static int
__Prepare(void)
{
    struct ioset_event event = { .events = IOSETIN };
    uint8_t*           pages;
    oserr_t            oserr;

    oserr = IPCContextCreate(__RING_SIZE, NULL, &g_ring);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cannot create the message ring: %u", oserr);
        return -1;
    }
    oserr = IPCContextCreate(__PAGE_SIZE, NULL, &g_eventSource);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cannot create the event source: %u", oserr);
        return -1;
    }
    oserr = OSNotificationQueueCreate(0, &g_queue);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cannot create the event queue: %u", oserr);
        return -1;
    }
    oserr = OSNotificationQueueCtrl(&g_queue, IOSET_ADD, &g_eventSource, &event);
    if (oserr != OS_EOK) {
        ERROR("useraccess: FAIL cannot add the event source: %u", oserr);
        return -1;
    }
    if (__AllocatePages(__MANY_PAGES, 0, &pages) != OS_EOK) {
        return -1;
    }

    // The attributes of a page need its page table, which the first touch may add.
    for (unsigned int i = 0; i < __MANY_PAGES; i++) {
        pages[(size_t)i * __PAGE_SIZE] = 1;
    }
    g_pages = pages;
    return 0;
}

// Runs the part with this name. Returns 0 when everything in it was right.
static int
__RunPart(
    _In_ const char* part)
{
    int calls;
    int failed;

    g_part = part;
    if (strcmp(part, "pointers") == 0) {
        calls  = __CALL_COUNT;
        failed = __TestPointers();
    } else if (strcmp(part, "fresh") == 0) {
        calls  = __CALL_COUNT;
        failed = __TestFresh();
    } else if (strcmp(part, "unmap") == 0) {
        calls  = __UNMAP_ROUNDS;
        failed = __TestUnmap();
    } else if (strcmp(part, "flags") == 0) {
        calls  = __FLAG_ROUNDS;
        failed = __TestFlags();
    } else if (strcmp(part, "cost") == 0) {
        calls  = __COST_COUNT;
        failed = __TestCost();
    } else {
        ERROR("useraccess: FAIL %s is not a part of the test", part);
        return -1;
    }

    if (failed == 0) {
        NOTICE("useraccess: PASS %s calls=%i", part, calls);
    }
    return failed;
}

// No access of the test may end in a signal. The program is ended after this handler.
static void
__OnSignal(
    _In_ int   signal,
    _In_ void* address)
{
    ERROR("useraccess: FAIL %s signal %i at 0x%llx", g_part, signal, (unsigned long long)(uintptr_t)address);
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    char          arguments[] = USERACCESS_ARGUMENTS;
    char*         context = NULL;
    char*         word;
    unsigned long seconds;
    int           parts = 0;
    int           failed = 0;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("useraccess: arguments \"%s\"", USERACCESS_ARGUMENTS);
    word = strtok_r(&arguments[0], " ", &context);
    seconds = word != NULL ? strtoul(word, NULL, 10) : 0;
    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("useraccess: FAIL waiting %lu seconds", seconds);
        return;
    }

    if (signal(SIGSEGV, (__sa_handler_t)__OnSignal) == SIG_ERR) {
        ERROR("useraccess: FAIL installing the signal handler");
        return;
    }
    if (__Prepare() != 0) {
        return;
    }

    for (word = strtok_r(NULL, " ", &context); word != NULL; word = strtok_r(NULL, " ", &context)) {
        // Named before the part runs, as a kernel that stops leaves no other trace of it.
        NOTICE("useraccess: running %s", word);
        parts++;
        if (__RunPart(word) != 0) {
            failed++;
        }
    }

    if (failed != 0 || parts == 0) {
        ERROR("useraccess: FAIL %i of %i parts", failed, parts);
    } else {
        NOTICE("useraccess: PASS all %i parts", parts);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("useraccess: FAIL queueing the test job");
    }
}
