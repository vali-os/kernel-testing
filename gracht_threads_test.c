/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * Host test for the threads that gracht makes with pthreads (the HAVE_PTHREAD part of
 * librt/libgracht/include/thread_api.h).
 *
 * The header is the production code. malloc, free, pthread_create and pthread_join
 * are wrapped. A case can make a call fail, and the memory that is still allocated is
 * counted.
 *
 * Run without arguments to list the cases, or with the name of one to run it.
 */

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "thread_api.h"

// Seconds a case waits for another thread that must come.
#define __TIME_LIMIT 10

#define CHECK(expression)                                          \
    do {                                                           \
        if (!(expression)) {                                       \
            printf("line %i: failed: %s\n", __LINE__, #expression); \
            fflush(stdout);                                        \
            _Exit(1);                                              \
        }                                                          \
    } while (0)

struct __Case {
    const char* Name;
    void      (*Run)(void);
};

// What a thread gets and does.
struct __Work {
    int        Result;
    int        AllocationCount;
    atomic_int Runs;
};

// The place for a result, with something behind and in front of it.
struct __Result {
    int Before;
    int Value;
    int After;
};

static atomic_int g_allocationCount;
static int        g_isMemoryGone;
static int        g_createError;
static int        g_createCalls;
static int        g_joinError;

void* __real_malloc(size_t size);
void  __real_free(void* memory);
int   __real_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                            void* (*function)(void*), void* argument);
int   __real_pthread_join(pthread_t thread, void** result);

void*
__wrap_malloc(
    size_t size)
{
    void* memory;

    if (g_isMemoryGone) {
        return NULL;
    }

    memory = __real_malloc(size);
    CHECK(memory != NULL);
    atomic_fetch_add(&g_allocationCount, 1);
    return memory;
}

void
__wrap_free(
    void* memory)
{
    if (memory != NULL) {
        atomic_fetch_sub(&g_allocationCount, 1);
    }
    __real_free(memory);
}

int
__wrap_pthread_create(
    pthread_t*            thread,
    const pthread_attr_t* attributes,
    void*               (*function)(void*),
    void*                 argument)
{
    g_createCalls++;
    if (g_createError != 0) {
        return g_createError;
    }
    return __real_pthread_create(thread, attributes, function, argument);
}

int
__wrap_pthread_join(
    pthread_t thread,
    void**    result)
{
    return g_joinError != 0 ? g_joinError : __real_pthread_join(thread, result);
}

static int
__Run(
    void* argument)
{
    struct __Work* work = argument;

    work->AllocationCount = atomic_load(&g_allocationCount);
    atomic_fetch_add(&work->Runs, 1);
    return work->Result;
}

// The result of the thread comes back as it was, and nothing else is written.
static void
__TestResult(void)
{
    static const int results[] = { 0, 1, -1, 0x12345678, INT_MAX, INT_MIN };

    for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        struct __Work   work   = { .Result = results[i], .AllocationCount = -1 };
        struct __Result result = { 0x11111111, 0x22222222, 0x33333333 };
        thrd_t          thread;

        CHECK(thrd_create(&thread, __Run, &work) == thrd_success);
        CHECK(thrd_join(thread, &result.Value) == thrd_success);
        CHECK(result.Value == results[i]);
        CHECK(result.Before == 0x11111111);
        CHECK(result.After == 0x33333333);
        CHECK(atomic_load(&work.Runs) == 1);

        // The record of the start is gone before the function runs, so a thread that
        // never returns does not keep it.
        CHECK(work.AllocationCount == 0);
        CHECK(atomic_load(&g_allocationCount) == 0);
    }
}

// Many threads at once each get their own argument.
static void
__TestManyThreads(void)
{
    struct __Work work[32] = { 0 };
    thrd_t        threads[32];

    for (int i = 0; i < 32; i++) {
        work[i].Result = i * 3 - 7;
        CHECK(thrd_create(&threads[i], __Run, &work[i]) == thrd_success);
    }
    for (int i = 0; i < 32; i++) {
        int result = 0;

        CHECK(thrd_join(threads[i], &result) == thrd_success);
        CHECK(result == i * 3 - 7);
        CHECK(atomic_load(&work[i].Runs) == 1);
    }
    CHECK(atomic_load(&g_allocationCount) == 0);
}

// The caller does not want the result.
static void
__TestNoResult(void)
{
    struct __Work work = { .Result = 5 };
    thrd_t        thread;

    CHECK(thrd_create(&thread, __Run, &work) == thrd_success);
    CHECK(thrd_join(thread, NULL) == thrd_success);
    CHECK(atomic_load(&work.Runs) == 1);
}

// A thread that cannot be made leaves nothing behind.
static void
__TestFailedCreate(void)
{
    struct __Work work = { .Result = 5 };
    thrd_t        thread;

    CHECK(thrd_error != thrd_success && thrd_error != thrd_timedout);
    g_createError = EAGAIN;
    CHECK(thrd_create(&thread, __Run, &work) == thrd_error);
    CHECK(g_createCalls == 1);
    CHECK(atomic_load(&g_allocationCount) == 0);

    g_createError  = 0;
    g_isMemoryGone = 1;
    CHECK(thrd_create(&thread, __Run, &work) == thrd_error);
    CHECK(g_createCalls == 1);
    CHECK(atomic_load(&work.Runs) == 0);
}

// A join that fails writes no result.
static void
__TestFailedJoin(void)
{
    struct __Work work   = { .Result = 5 };
    int           result = 7;
    thrd_t        thread;

    CHECK(thrd_create(&thread, __Run, &work) == thrd_success);
    g_joinError = ESRCH;
    CHECK(thrd_join(thread, &result) == thrd_error);
    CHECK(result == 7);
    g_joinError = 0;
    CHECK(thrd_join(thread, &result) == thrd_success);
    CHECK(result == 5);
}

// Threads that wait on one condition.
struct __Waiters {
    mtx_t Lock;
    cnd_t Wake;
    cnd_t Changed;
    int   Waiting;
    int   Woken;
    int   IsWoken;
};

static int
__Wait(
    void* argument)
{
    struct __Waiters* waiters = argument;

    mtx_lock(&waiters->Lock);
    waiters->Waiting++;
    cnd_signal(&waiters->Changed);
    while (!waiters->IsWoken) {
        cnd_wait(&waiters->Wake, &waiters->Lock);
    }
    waiters->Woken++;
    cnd_signal(&waiters->Changed);
    mtx_unlock(&waiters->Lock);
    return 0;
}

// One broadcast wakes every thread that waits.
static void
__TestBroadcast(void)
{
    struct __Waiters waiters = { 0 };
    struct timespec  until;
    thrd_t           threads[3];

    CHECK(mtx_init(&waiters.Lock, mtx_plain) == thrd_success);
    CHECK(cnd_init(&waiters.Wake) == thrd_success);
    CHECK(cnd_init(&waiters.Changed) == thrd_success);
    for (int i = 0; i < 3; i++) {
        CHECK(thrd_create(&threads[i], __Wait, &waiters) == thrd_success);
    }

    mtx_lock(&waiters.Lock);
    while (waiters.Waiting < 3) {
        cnd_wait(&waiters.Changed, &waiters.Lock);
    }
    waiters.IsWoken = 1;
    CHECK(cnd_broadcast(&waiters.Wake) == thrd_success);

    // A thread that was not woken fails the check at the time limit.
    timespec_get(&until, TIME_UTC);
    until.tv_sec += __TIME_LIMIT;
    while (waiters.Woken < 3) {
        CHECK(cnd_timedwait(&waiters.Changed, &waiters.Lock, &until) == thrd_success);
    }
    mtx_unlock(&waiters.Lock);
    for (int i = 0; i < 3; i++) {
        CHECK(thrd_join(threads[i], NULL) == thrd_success);
    }
    cnd_destroy(&waiters.Changed);
    cnd_destroy(&waiters.Wake);
    mtx_destroy(&waiters.Lock);
}

static const struct __Case g_cases[] = {
    { "result",        __TestResult },
    { "many-threads",  __TestManyThreads },
    { "no-result",     __TestNoResult },
    { "failed-create", __TestFailedCreate },
    { "failed-join",   __TestFailedJoin },
    { "broadcast",     __TestBroadcast }
};

int
main(
    int    argc,
    char** argv)
{
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
