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
 * The jobs of syslogd on a host (jobs.h).
 */

#include <errno.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "check.h"
#include "jobs.h"

#define __JOBS_MAX 16

// Turns without a move of the clock before the test stops. A job that never waits
// would hang the service.
#define __TURNS_MAX 100000

#define __NEVER UINT64_MAX

enum __JobState {
    __JOB_READY,
    __JOB_WAITING,
    __JOB_ENDED
};

/**
 * One job. Object is what it waits for, and WakeAt the time in microseconds at which
 * the wait ends anyway. TimedOut tells which of the two ended it.
 */
struct __Job {
    pthread_t       Thread;
    pthread_cond_t  Turn;
    usched_task_fn  Entry;
    void*           Argument;
    enum __JobState State;
    const void*     Object;
    uint64_t        WakeAt;
    int             TimedOut;
    int             HeldLocks;
    int             Cancelled;
};

static struct {
    pthread_mutex_t Mutex;
    pthread_cond_t  TestTurn;
    struct __Job    Jobs[__JOBS_MAX];
    int             Count;
    int             Next;
    struct __Job*   Running;     // NULL while the test runs
    uint64_t        Now;         // microseconds
    int             Cancelled;
    bool            (*Poll)(void);
} g_jobs = {
    .Mutex    = PTHREAD_MUTEX_INITIALIZER,
    .TestTurn = PTHREAD_COND_INITIALIZER
};

void
JobsStart(
    _In_ bool (*poll)(void))
{
    CHECK(g_jobs.Running == NULL);
    for (int i = 0; i < g_jobs.Count; i++) {
        CHECK(g_jobs.Jobs[i].State == __JOB_ENDED);
    }
    memset(&g_jobs.Jobs[0], 0, sizeof(g_jobs.Jobs));
    g_jobs.Count     = 0;
    g_jobs.Next      = 0;
    g_jobs.Now       = 0;
    g_jobs.Cancelled = 0;
    g_jobs.Poll      = poll;
}

// Gives the turn back to the test, and returns when the job has it again.
static void
__GiveUpTurn(void)
{
    struct __Job* job = g_jobs.Running;

    pthread_mutex_lock(&g_jobs.Mutex);
    g_jobs.Running = NULL;
    pthread_cond_signal(&g_jobs.TestTurn);
    while (g_jobs.Running != job) {
        pthread_cond_wait(&job->Turn, &g_jobs.Mutex);
    }
    pthread_mutex_unlock(&g_jobs.Mutex);
}

static void*
__JobMain(
    _In_ void* argument)
{
    struct __Job* job = argument;

    pthread_mutex_lock(&g_jobs.Mutex);
    while (g_jobs.Running != job) {
        pthread_cond_wait(&job->Turn, &g_jobs.Mutex);
    }
    pthread_mutex_unlock(&g_jobs.Mutex);

    // The job itself is its cancellation token.
    job->Entry(job->Argument, job);
    CHECK(job->HeldLocks == 0);

    pthread_mutex_lock(&g_jobs.Mutex);
    JobsWake(job);
    job->State     = __JOB_ENDED;
    g_jobs.Running = NULL;
    pthread_cond_signal(&g_jobs.TestTurn);
    pthread_mutex_unlock(&g_jobs.Mutex);
    return NULL;
}

// Lets a job run until it gives up its turn.
static void
__RunJob(
    _In_ struct __Job* job)
{
    pthread_mutex_lock(&g_jobs.Mutex);
    g_jobs.Running = job;
    pthread_cond_signal(&job->Turn);
    while (g_jobs.Running != NULL) {
        pthread_cond_wait(&g_jobs.TestTurn, &g_jobs.Mutex);
    }
    pthread_mutex_unlock(&g_jobs.Mutex);
    if (job->State == __JOB_ENDED) {
        CHECK(pthread_join(job->Thread, NULL) == 0);
    }
}

static struct __Job*
__NextReady(void)
{
    for (int i = 0; i < g_jobs.Count; i++) {
        struct __Job* job = &g_jobs.Jobs[(g_jobs.Next + i) % g_jobs.Count];

        if (job->State == __JOB_READY) {
            g_jobs.Next = (int)(job - &g_jobs.Jobs[0]) + 1;
            return job;
        }
    }
    return NULL;
}

// Moves the clock to the end of the first wait, but not past limit. Returns false
// when no wait ends by then.
static bool
__MoveClock(
    _In_ uint64_t limit)
{
    uint64_t first = __NEVER;

    for (int i = 0; i < g_jobs.Count; i++) {
        if (g_jobs.Jobs[i].State == __JOB_WAITING && g_jobs.Jobs[i].WakeAt < first) {
            first = g_jobs.Jobs[i].WakeAt;
        }
    }
    if (first == __NEVER || first > limit) {
        g_jobs.Now = limit;
        return false;
    }

    if (first > g_jobs.Now) {
        g_jobs.Now = first;
    }
    for (int i = 0; i < g_jobs.Count; i++) {
        if (g_jobs.Jobs[i].State == __JOB_WAITING && g_jobs.Jobs[i].WakeAt <= g_jobs.Now) {
            g_jobs.Jobs[i].State    = __JOB_READY;
            g_jobs.Jobs[i].TimedOut = 1;
        }
    }
    return true;
}

void
JobsRun(
    _In_ uint32_t milliseconds)
{
    uint64_t      end = g_jobs.Now + (uint64_t)milliseconds * 1000U;
    int           turns = 0;
    struct __Job* job;

    CHECK(g_jobs.Running == NULL);
    for (;;) {
        CHECK(turns++ < __TURNS_MAX);
        job = __NextReady();
        if (job != NULL) {
            __RunJob(job);
        } else if (!g_jobs.Poll()) {
            if (!__MoveClock(end)) {
                return;
            }
            turns = 0;
        }
    }
}

void
JobsSpend(
    _In_ uint64_t microseconds)
{
    CHECK(g_jobs.Running != NULL);
    g_jobs.Now += microseconds;
}

void
JobsCancel(void)
{
    g_jobs.Cancelled = 1;
}

int
JobsLeft(void)
{
    int left = 0;

    for (int i = 0; i < g_jobs.Count; i++) {
        left += g_jobs.Jobs[i].State != __JOB_ENDED;
    }
    return left;
}

// Lets the running job wait for object until a time. Returns false when the time came
// first.
static bool
__WaitUntil(
    _In_ const void* object,
    _In_ uint64_t    wakeAt)
{
    struct __Job* job = g_jobs.Running;

    CHECK(job != NULL);
    job->State    = __JOB_WAITING;
    job->Object   = object;
    job->WakeAt   = wakeAt;
    job->TimedOut = 0;
    __GiveUpTurn();
    job->Object = NULL;
    job->WakeAt = __NEVER;
    return !job->TimedOut;
}

void
JobsWait(
    _In_ const void* object)
{
    (void)__WaitUntil(object, __NEVER);
}

void
JobsWake(
    _In_ const void* object)
{
    for (int i = 0; i < g_jobs.Count; i++) {
        if (g_jobs.Jobs[i].State == __JOB_WAITING && g_jobs.Jobs[i].Object == object) {
            g_jobs.Jobs[i].State = __JOB_READY;
        }
    }
}

uint64_t
JobsNow(void)
{
    return g_jobs.Now / 1000U;
}

uint64_t
JobsNowUs(void)
{
    return g_jobs.Now;
}

int
JobsHeldLocks(void)
{
    return g_jobs.Running != NULL ? g_jobs.Running->HeldLocks : 0;
}

int
JobsQueued(void)
{
    return g_jobs.Count;
}

/////////////////////////////////////////////////////////////////////////////
// The calls of usched.

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    struct __Job* job;

    CHECK(g_jobs.Count < __JOBS_MAX);
    job = &g_jobs.Jobs[g_jobs.Count++];
    job->Entry    = entry;
    job->Argument = argument;
    job->State    = __JOB_READY;
    job->WakeAt   = __NEVER;
    CHECK(pthread_cond_init(&job->Turn, NULL) == 0);
    CHECK(pthread_create(&job->Thread, NULL, __JobMain, job) == 0);
    return (uuid_t)g_jobs.Count;
}

void
usched_job_yield(void)
{
    g_jobs.Running->State = __JOB_READY;
    __GiveUpTurn();
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    CHECK(JobsHeldLocks() == 0);
    (void)__WaitUntil(NULL, g_jobs.Now + microseconds);
    return 0;
}

bool
usched_is_cancelled(
    _In_ const void* cancellationToken)
{
    const struct __Job* job = cancellationToken;

    return g_jobs.Cancelled != 0 || (job != NULL && job->Cancelled);
}

static struct __Job*
__FindJob(
    _In_ uuid_t id)
{
    CHECK(id != UUID_INVALID && id <= (uuid_t)g_jobs.Count);
    return &g_jobs.Jobs[id - 1U];
}

int
usched_job_cancel(
    _In_ uuid_t jobID)
{
    struct __Job* job = __FindJob(jobID);

    if (job->State == __JOB_ENDED) {
        errno = ENOENT;
        return -1;
    }
    job->Cancelled = 1;
    return 0;
}

int
usched_job_join(
    _In_  uuid_t jobID,
    _Out_ int*   exitCode)
{
    struct __Job* job = __FindJob(jobID);

    // The job that is waited for can need a lock of the caller to end.
    CHECK(JobsHeldLocks() == 0 && job != g_jobs.Running);
    while (job->State != __JOB_ENDED) {
        JobsWait(job);
    }
    *exitCode = 0;
    return 0;
}

int
usched_deadline_after_us(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* until)
{
    uint64_t end = g_jobs.Now + microseconds;

    until->tv_sec  = (time_t)(end / 1000000U);
    until->tv_nsec = (long)(end % 1000000U) * 1000;
    return 0;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    CHECK(type == USCHED_MUTEX_PLAIN);
    memset(mutex, 0, sizeof(*mutex));
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    struct __Job* job = g_jobs.Running;

    // The test may take a free lock. It could never get one that a job holds.
    CHECK(mutex->references == 0 || job != NULL);
    CHECK(mutex->references == 0 || mutex->owner != (struct usched_job*)job);
    while (mutex->references != 0) {
        JobsWait(mutex);
    }
    mutex->references = 1;
    mutex->owner      = (struct usched_job*)job;
    if (job != NULL) {
        job->HeldLocks++;
    }
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    struct __Job* job = g_jobs.Running;

    CHECK(mutex->references == 1 && mutex->owner == (struct usched_job*)job);
    mutex->references = 0;
    mutex->owner      = NULL;
    if (job != NULL) {
        job->HeldLocks--;
    }
    JobsWake(mutex);
}

void
usched_cnd_init(
    _In_ struct usched_cnd* condition)
{
    memset(condition, 0, sizeof(*condition));
}

void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    // Another lock would stay held for the whole wait.
    CHECK(JobsHeldLocks() == 1);
    usched_mtx_unlock(mutex);
    JobsWait(condition);
    usched_mtx_lock(mutex);
}

void
usched_cnd_notify_one(
    _In_ struct usched_cnd* condition)
{
    // More than one waiter would need an order, which no test has had a use for.
    JobsWake(condition);
}

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    JobsWake(condition);
}

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*     condition,
    _In_ struct usched_mtx*     mutex,
    _In_ const struct timespec* until)
{
    // A wait does not end before its time, so a part of a microsecond counts as a whole.
    uint64_t wakeAt = (uint64_t)until->tv_sec * 1000000U + ((uint64_t)until->tv_nsec + 999U) / 1000U;
    bool     woken;

    // Another lock would stay held for the whole wait.
    CHECK(JobsHeldLocks() == 1);
    usched_mtx_unlock(mutex);
    woken = __WaitUntil(condition, wakeAt);
    usched_mtx_lock(mutex);
    if (!woken) {
        errno = ETIME;
        return -1;
    }
    return 0;
}
