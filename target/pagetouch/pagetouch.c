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
 * Test of the first use of memory. A test program, never part of the normal
 * system: it is built by testing/pagetouch_boot.py and only goes into its test
 * images.
 *
 * Memory that a program asks for is only reserved at first. The first access to a
 * page gives a page fault. The kernel then takes a page of RAM, fills it with zeros
 * and adds it to the page table, and the access runs again. The program must not
 * notice any of that (docs/x86-no-execute-design.md, section 6.5).
 *
 * The parts of the test:
 *
 *   touch     Eight threads use the same new page at the same moment, page after page.
 *             Each thread reads its own word of the page, which must be zero, and writes a
 *             value there. When all have done so, every value must still be there, and
 *             the rest of the page must be zero. A kernel that shows the page before it
 *             is zeroed fails here. A kernel that takes the second thread for a mistake
 *             ends the program.
 *   nearby    Four threads use new pages of their own, while two others map and unmap
 *             memory without a pause. The page fault then has to wait for a lock, and
 *             another thread runs on the core. The registers of the thread must be the
 *             same after the fault. With one core all threads meet on it.
 *   fresh     Four threads ask for memory that has its pages from the start. All of it
 *             must be zero.
 *   readonly  Shared memory that is asked for with its pages, zeroed and read-only. It
 *             must be zero and readable. A kernel from before the repair writes the zeros
 *             through the read-only mapping. AArch64 refuses that write also to the kernel,
 *             which then stops. x86 refuses it only when CR0.WP is set. So this part only
 *             runs when it is named, and it must be the last one.
 *
 * The pages are filled with a pattern before they are given back, so a page that
 * nobody zeroes shows.
 *
 * It is a service, as processd starts every service in the initial ramdisk. A service
 * gets no command line, so the arguments are built in as one text line,
 * PAGETOUCH_ARGUMENTS: the seconds to wait for the end of the boot, then the parts to run
 * in order. For example:
 *
 *   5 touch nearby fresh
 *
 * Result lines. A part logs a line before it and one after it, and never one for each page or
 * round:
 *   pagetouch: running <part>
 *   pagetouch: PASS <part> threads=<count> pages=<count>
 *   pagetouch: FAIL <part> <reason>
 *   pagetouch: PASS all <count> parts, or
 *   pagetouch: FAIL <count> of <count> parts   (the last line)
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/handle.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/threads.h>
#include <os/usched/job.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifndef PAGETOUCH_ARGUMENTS
#define PAGETOUCH_ARGUMENTS "5 touch"
#endif

#define __PAGE_SIZE 4096
#define __PAGE_WORDS (__PAGE_SIZE / sizeof(uint64_t))

// What a page holds when it is given back.
#define __OLD_CONTENTS 0xA5

// testing/pagetouch_boot.py knows the pages of each part.
#define __TOUCH_THREADS   8
#define __TOUCH_ROUNDS    64
#define __TOUCH_PAGES     32
#define __NEARBY_THREADS  4
#define __NEARBY_ROUNDS   64
#define __NEARBY_PAGES    32
#define __MAPPER_THREADS  2
#define __MAPPER_PAGES    64
#define __FRESH_THREADS   4
#define __FRESH_ROUNDS    64
#define __FRESH_PAGES     16
#define __READONLY_ROUNDS 8
#define __READONLY_PAGES  16

#define __THREADS_MAX 8

// How often a waiting thread looks before it gives its core away.
#define __SPINS_BEFORE_YIELD 1000

// How a thread of the test ended. The thread stores it itself, as its last step.
enum __ThreadResult {
    __RESULT_NONE, // it has not reached its last step
    __RESULT_GOOD,
    __RESULT_BAD   // it has logged the reason, or another thread has
};

typedef int (*__ThreadFunction_t)(int index);

// A thread of a part.
struct __TestThread {
    __ThreadFunction_t Function;
    int                Index;
    uuid_t             ThreadId;
    _Atomic(int)       Result;
};

// The part that runs. The signal handler names it.
static const char* volatile g_part = "";

// Set by the first thread that finds a mistake. All others stop then, and only that one logs.
static _Atomic(int) g_failed;

// The threads of the part touch meet here, twice for each page.
static _Atomic(int)          g_arrived;
static _Atomic(unsigned int) g_meeting;

// The pages that the threads of the part touch share in a round.
static uint64_t* volatile g_sharedPages;

// Set when the threads of the part nearby have finished, so that the mappers stop.
static _Atomic(int) g_touchingDone;

// Tells whether the caller is the first one to report a mistake.
static int
__IsFirstFailure(void)
{
    return atomic_exchange(&g_failed, 1) == 0;
}

static oserr_t
__AllocatePages(
    _In_  int          pageCount,
    _In_  unsigned int flags,
    _Out_ uint64_t**   pagesOut)
{
    void*   memory = NULL;
    oserr_t oserr;

    oserr = MemoryAllocate(NULL, (size_t)pageCount * __PAGE_SIZE, MEMORY_READ | MEMORY_WRITE | MEMORY_CLEAN | flags, &memory);
    if (oserr != OS_EOK) {
        if (__IsFirstFailure()) {
            ERROR("pagetouch: FAIL %s cannot allocate %i pages: %u", g_part, pageCount, oserr);
        }
        return oserr;
    }
    *pagesOut = memory;
    return OS_EOK;
}

// Fills the pages with a pattern and gives them back, so that they are not zero when
// somebody gets them next.
static oserr_t
__FreePages(
    _In_ uint64_t* pages,
    _In_ int       pageCount)
{
    oserr_t oserr;

    memset(pages, __OLD_CONTENTS, (size_t)pageCount * __PAGE_SIZE);
    oserr = MemoryFree(pages, (size_t)pageCount * __PAGE_SIZE);
    if (oserr != OS_EOK && __IsFirstFailure()) {
        ERROR("pagetouch: FAIL %s cannot free %i pages: %u", g_part, pageCount, oserr);
    }
    return oserr;
}

// Returns the first word of the page that is not zero, or -1.
static int
__FindWord(
    _In_ const uint64_t* page)
{
    for (size_t i = 0; i < __PAGE_WORDS; i++) {
        if (page[i] != 0) {
            return (int)i;
        }
    }
    return -1;
}

// Checks pages that nobody has written to. Returns 0 when all of them are zero.
static int
__CheckZeros(
    _In_ const uint64_t* pages,
    _In_ int             pageCount,
    _In_ int             round)
{
    for (int i = 0; i < pageCount; i++) {
        const uint64_t* page = &pages[(size_t)i * __PAGE_WORDS];
        int             word = __FindWord(page);

        if (word >= 0) {
            if (__IsFirstFailure()) {
                ERROR("pagetouch: FAIL %s round %i: page %i holds 0x%llx at the byte %i", g_part, round, i,
                      (unsigned long long)page[word], word * (int)sizeof(uint64_t));
            }
            return -1;
        }
    }
    return 0;
}

// Waits until all threads of the part touch are here. Returns 0, or -1 when a thread has
// failed. Threads that spin go on at the same moment.
static int
__Meet(void)
{
    unsigned int meeting = atomic_load(&g_meeting);

    if (atomic_fetch_add(&g_arrived, 1) + 1 == __TOUCH_THREADS) {
        atomic_store(&g_arrived, 0);
        atomic_fetch_add(&g_meeting, 1);
        return atomic_load(&g_failed) ? -1 : 0;
    }

    for (unsigned int spins = 1; atomic_load(&g_meeting) == meeting; spins++) {
        if (atomic_load(&g_failed)) {
            return -1;
        }
        if (spins % __SPINS_BEFORE_YIELD == 0) {
            ThreadsYield();
        }
    }
    return atomic_load(&g_failed) ? -1 : 0;
}

// The value that a thread writes to its word. It is different for each page and round.
static uint64_t
__ValueOf(
    _In_ int index,
    _In_ int round,
    _In_ int page)
{
    return ((uint64_t)(round * __TOUCH_PAGES + page + 1) << 8) | (uint64_t)(index + 1);
}

// The word of a thread. The words are spread over the page.
static size_t
__WordOf(
    _In_ int index)
{
    return (size_t)index * (__PAGE_WORDS / __TOUCH_THREADS);
}

// All threads use the page now. Half of them read first, and the others write first.
static int
__TouchPage(
    _In_ uint64_t* page,
    _In_ int       index,
    _In_ int       round,
    _In_ int       number)
{
    volatile uint64_t* word = (volatile uint64_t*)&page[__WordOf(index)];
    uint64_t           seen = 0;

    if (index % 2 == 0) {
        seen = *word;
    }
    *word = __ValueOf(index, round, number);

    if (seen != 0) {
        if (__IsFirstFailure()) {
            ERROR("pagetouch: FAIL touch round %i page %i: thread %i read 0x%llx from the new page", round, number,
                  index, (unsigned long long)seen);
        }
        return -1;
    }
    return 0;
}

// Checks a page that all threads have used. Every value is there and the rest is zero.
static int
__CheckTouchedPage(
    _In_ uint64_t* page,
    _In_ int       round,
    _In_ int       number)
{
    for (int i = 0; i < __TOUCH_THREADS; i++) {
        uint64_t seen = page[__WordOf(i)];

        if (seen != __ValueOf(i, round, number)) {
            if (__IsFirstFailure()) {
                ERROR("pagetouch: FAIL touch round %i page %i: thread %i wrote 0x%llx and 0x%llx is there", round,
                      number, i, (unsigned long long)__ValueOf(i, round, number), (unsigned long long)seen);
            }
            return -1;
        }
        page[__WordOf(i)] = 0;
    }
    return __CheckZeros(page, 1, round);
}

static int
__TouchThread(
    _In_ int index)
{
    for (int round = 0; round < __TOUCH_ROUNDS; round++) {
        // The first thread makes the pages. The others see them after the meeting.
        if (index == 0) {
            uint64_t* pages = NULL;
            if (__AllocatePages(__TOUCH_PAGES, 0, &pages) != OS_EOK) {
                return -1;
            }
            g_sharedPages = pages;
        }

        for (int i = 0; i < __TOUCH_PAGES; i++) {
            uint64_t* page;

            if (__Meet() != 0) {
                return -1;
            }
            page = g_sharedPages + (size_t)i * __PAGE_WORDS;
            if (__TouchPage(page, index, round, i) != 0 || __Meet() != 0) {
                return -1;
            }
            if (index == 0 && __CheckTouchedPage(page, round, i) != 0) {
                return -1;
            }
        }

        // Nobody uses the pages any more.
        if (__Meet() != 0 || (index == 0 && __FreePages(g_sharedPages, __TOUCH_PAGES) != OS_EOK)) {
            return -1;
        }
    }
    return 0;
}

#define __REGISTER_COUNT 8

// The registers around the first access to a page. The assembly loads Before, reads the
// page, and stores After.
struct __Registers {
    uint64_t Before[__REGISTER_COUNT];
    uint64_t After[__REGISTER_COUNT];
};

// Reads the first word of a page while registers hold known values.
static uint64_t
__ReadWithRegisters(
    _In_ struct __Registers*      registers,
    _In_ const volatile uint64_t* address)
{
    uint64_t value;

#if defined(__amd64__)
    __asm__ __volatile__ (
        "movq 0(%[registers]), %%r8\n"   "movq 8(%[registers]), %%r9\n"
        "movq 16(%[registers]), %%r10\n" "movq 24(%[registers]), %%r11\n"
        "movq 32(%[registers]), %%r12\n" "movq 40(%[registers]), %%r13\n"
        "movq 48(%[registers]), %%r14\n" "movq 56(%[registers]), %%r15\n"
        "movq (%[address]), %[value]\n"
        "movq %%r8, 64(%[registers])\n"   "movq %%r9, 72(%[registers])\n"
        "movq %%r10, 80(%[registers])\n"  "movq %%r11, 88(%[registers])\n"
        "movq %%r12, 96(%[registers])\n"  "movq %%r13, 104(%[registers])\n"
        "movq %%r14, 112(%[registers])\n" "movq %%r15, 120(%[registers])\n"
        : [value] "=&a" (value)
        : [registers] "D" (registers), [address] "S" (address)
        : "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "memory"
    );
#elif defined(__aarch64__)
    register uint64_t            result __asm__("x0");
    register struct __Registers* base __asm__("x1") = registers;
    register const volatile uint64_t* source __asm__("x2") = address;

    __asm__ __volatile__ (
        "ldp x9, x10, [%[registers]]\n"       "ldp x11, x12, [%[registers], #16]\n"
        "ldp x13, x14, [%[registers], #32]\n" "ldp x20, x21, [%[registers], #48]\n"
        "ldr %[value], [%[address]]\n"
        "stp x9, x10, [%[registers], #64]\n"  "stp x11, x12, [%[registers], #80]\n"
        "stp x13, x14, [%[registers], #96]\n" "stp x20, x21, [%[registers], #112]\n"
        : [value] "=&r" (result)
        : [registers] "r" (base), [address] "r" (source)
        : "x9", "x10", "x11", "x12", "x13", "x14", "x20", "x21", "memory"
    );
    value = result;
#else
#error "pagetouch: the registers of this architecture are not known"
#endif
    return value;
}

static int
__CheckFirstRead(
    _In_ uint64_t* page,
    _In_ int       index,
    _In_ int       round,
    _In_ int       number)
{
    struct __Registers registers;
    uint64_t           value;

    for (int i = 0; i < __REGISTER_COUNT; i++) {
        registers.Before[i] = ((uint64_t)(index + 1) << 56) | ((uint64_t)i << 48) |
            (uint64_t)(round * __NEARBY_PAGES + number);
        registers.After[i] = 0;
    }

    value = __ReadWithRegisters(&registers, page);
    for (int i = 0; i < __REGISTER_COUNT; i++) {
        if (registers.After[i] != registers.Before[i]) {
            if (__IsFirstFailure()) {
                ERROR("pagetouch: FAIL nearby round %i page %i: a register of thread %i held 0x%llx and holds 0x%llx",
                      round, number, index, (unsigned long long)registers.Before[i],
                      (unsigned long long)registers.After[i]);
            }
            return -1;
        }
    }
    if (value != 0) {
        if (__IsFirstFailure()) {
            ERROR("pagetouch: FAIL nearby round %i page %i: thread %i read 0x%llx from the new page", round, number,
                  index, (unsigned long long)value);
        }
        return -1;
    }
    return 0;
}

static int
__NearbyThread(
    _In_ int index)
{
    for (int round = 0; round < __NEARBY_ROUNDS; round++) {
        uint64_t* pages;

        if (__AllocatePages(__NEARBY_PAGES, 0, &pages) != OS_EOK) {
            return -1;
        }
        for (int i = 0; i < __NEARBY_PAGES; i++) {
            if (atomic_load(&g_failed) ||
                __CheckFirstRead(pages + (size_t)i * __PAGE_WORDS, index, round, i) != 0) {
                return -1;
            }
        }
        if (__CheckZeros(pages, __NEARBY_PAGES, round) != 0 || __FreePages(pages, __NEARBY_PAGES) != OS_EOK) {
            return -1;
        }
    }
    return 0;
}

// Maps and unmaps memory until the others have finished. Each call holds the lock that the
// page fault of another thread needs.
static int
__MapperThread(
    _In_ int index)
{
    _CRT_UNUSED(index);
    while (!atomic_load(&g_touchingDone) && !atomic_load(&g_failed)) {
        uint64_t* pages;

        if (__AllocatePages(__MAPPER_PAGES, MEMORY_COMMIT, &pages) != OS_EOK ||
            __FreePages(pages, __MAPPER_PAGES) != OS_EOK) {
            return -1;
        }
    }
    return atomic_load(&g_failed) ? -1 : 0;
}

static int
__FreshThread(
    _In_ int index)
{
    _CRT_UNUSED(index);
    for (int round = 0; round < __FRESH_ROUNDS && !atomic_load(&g_failed); round++) {
        uint64_t* pages;

        if (__AllocatePages(__FRESH_PAGES, MEMORY_COMMIT, &pages) != OS_EOK ||
            __CheckZeros(pages, __FRESH_PAGES, round) != 0 ||
            __FreePages(pages, __FRESH_PAGES) != OS_EOK) {
            return -1;
        }
    }
    return atomic_load(&g_failed) ? -1 : 0;
}

static int
__ThreadMain(
    _In_ void* argument)
{
    struct __TestThread* thread = argument;
    int                  failed = thread->Function(thread->Index);

    atomic_store(&thread->Result, failed ? __RESULT_BAD : __RESULT_GOOD);
    return failed ? -1 : 0;
}

// Starts threads with the indices from 0. Returns how many were started.
static int
__StartThreads(
    _Out_ struct __TestThread* threads,
    _In_  int                  count,
    _In_  __ThreadFunction_t   function)
{
    OSThreadParameters_t parameters;
    oserr_t              oserr;

    for (int i = 0; i < count; i++) {
        threads[i].Function = function;
        threads[i].Index    = i;
        atomic_store(&threads[i].Result, __RESULT_NONE);

        ThreadParametersInitialize(&parameters);
        parameters.Name = "pagetouch";
        oserr = ThreadsCreate(&threads[i].ThreadId, &parameters, __ThreadMain, &threads[i]);
        if (oserr != OS_EOK) {
            if (__IsFirstFailure()) {
                ERROR("pagetouch: FAIL %s cannot create thread %i: %u", g_part, i, oserr);
            }
            return i;
        }
    }
    return count;
}

// Waits until the threads have ended. The first one that ended early is reported.
static void
__JoinThreads(
    _In_ struct __TestThread* threads,
    _In_ int                  count)
{
    for (int i = 0; i < count; i++) {
        int     exitCode = 0;
        oserr_t oserr = ThreadsJoin(threads[i].ThreadId, &exitCode);

        // The kernel answers OS_ENOENT for a thread that has ended already. The result that
        // the thread has stored tells how it ended.
        if ((oserr != OS_EOK && oserr != OS_ENOENT) || atomic_load(&threads[i].Result) == __RESULT_NONE) {
            if (__IsFirstFailure()) {
                ERROR("pagetouch: FAIL %s thread %i did not end the normal way: %u", g_part, i, oserr);
            }
        }
    }
}

static int
__RunThreads(
    _In_ __ThreadFunction_t function,
    _In_ int                count)
{
    struct __TestThread threads[__THREADS_MAX];
    int                 started = __StartThreads(&threads[0], count, function);

    __JoinThreads(&threads[0], started);
    return atomic_load(&g_failed) ? -1 : 0;
}

static int
__TestNearby(void)
{
    struct __TestThread mappers[__MAPPER_THREADS];
    int                 started;

    atomic_store(&g_touchingDone, 0);
    started = __StartThreads(&mappers[0], __MAPPER_THREADS, __MapperThread);
    (void)__RunThreads(__NearbyThread, __NEARBY_THREADS);
    atomic_store(&g_touchingDone, 1);
    __JoinThreads(&mappers[0], started);
    return atomic_load(&g_failed) ? -1 : 0;
}

static int
__TestReadOnly(void)
{
    for (int round = 0; round < __READONLY_ROUNDS; round++) {
        OSHandle_t handle;
        uint64_t*  pages;
        oserr_t    oserr;
        int        failed;

        // Leaves pages behind that are not zero.
        if (__AllocatePages(__READONLY_PAGES, MEMORY_COMMIT, &pages) != OS_EOK ||
            __FreePages(pages, __READONLY_PAGES) != OS_EOK) {
            return -1;
        }

        oserr = SHMCreate(
            &(SHM_t) {
                .Flags = SHM_COMMIT | SHM_CLEAN,
                .Access = SHM_ACCESS_READ,
                .Size = __READONLY_PAGES * __PAGE_SIZE
            },
            &handle
        );
        if (oserr != OS_EOK) {
            ERROR("pagetouch: FAIL readonly round %i: cannot create the buffer: %u", round, oserr);
            return -1;
        }
        failed = __CheckZeros(SHMBuffer(&handle), __READONLY_PAGES, round);
        OSHandleDestroy(&handle);
        if (failed) {
            return -1;
        }
    }
    return 0;
}

// Runs the part with this name. Returns 0 when everything in it was right.
static int
__RunPart(
    _In_ const char* part)
{
    int threads = 1;
    int pages;
    int failed;

    g_part = part;
    atomic_store(&g_failed, 0);
    atomic_store(&g_arrived, 0);
    if (strcmp(part, "touch") == 0) {
        threads = __TOUCH_THREADS;
        pages   = __TOUCH_ROUNDS * __TOUCH_PAGES;
        failed  = __RunThreads(__TouchThread, __TOUCH_THREADS);
    } else if (strcmp(part, "nearby") == 0) {
        threads = __NEARBY_THREADS;
        pages   = __NEARBY_THREADS * __NEARBY_ROUNDS * __NEARBY_PAGES;
        failed  = __TestNearby();
    } else if (strcmp(part, "fresh") == 0) {
        threads = __FRESH_THREADS;
        pages   = __FRESH_THREADS * __FRESH_ROUNDS * __FRESH_PAGES;
        failed  = __RunThreads(__FreshThread, __FRESH_THREADS);
    } else if (strcmp(part, "readonly") == 0) {
        pages  = __READONLY_ROUNDS * __READONLY_PAGES;
        failed = __TestReadOnly();
    } else {
        ERROR("pagetouch: FAIL %s is not a part of the test", part);
        return -1;
    }

    if (failed == 0) {
        NOTICE("pagetouch: PASS %s threads=%i pages=%i", part, threads, pages);
    }
    return failed;
}

// No access of the test may end in a signal. The program is ended after this handler.
static void
__OnSignal(
    _In_ int   signal,
    _In_ void* address)
{
    ERROR("pagetouch: FAIL %s signal %i at 0x%llx", g_part, signal, (unsigned long long)(uintptr_t)address);
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    char          arguments[] = PAGETOUCH_ARGUMENTS;
    char*         context = NULL;
    char*         word;
    unsigned long seconds;
    int           parts = 0;
    int           failed = 0;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("pagetouch: arguments \"%s\"", PAGETOUCH_ARGUMENTS);
    word = strtok_r(&arguments[0], " ", &context);
    seconds = word != NULL ? strtoul(word, NULL, 10) : 0;
    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("pagetouch: FAIL waiting %lu seconds", seconds);
        return;
    }

    if (signal(SIGSEGV, (__sa_handler_t)__OnSignal) == SIG_ERR) {
        ERROR("pagetouch: FAIL installing the signal handler");
        return;
    }

    for (word = strtok_r(NULL, " ", &context); word != NULL; word = strtok_r(NULL, " ", &context)) {
        // Named before the part runs, as a kernel that stops leaves no other trace of it.
        NOTICE("pagetouch: running %s", word);
        parts++;
        if (__RunPart(word) != 0) {
            failed++;
        }
    }

    if (failed != 0 || parts == 0) {
        ERROR("pagetouch: FAIL %i of %i parts", failed, parts);
    } else {
        NOTICE("pagetouch: PASS all %i parts", parts);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("pagetouch: FAIL queueing the test job");
    }
}
