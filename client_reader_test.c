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
 * The client reader of the start-up code (librt/libcrt/client.c), as console
 * programs (console.c), services (service.c) and drivers (module.c) use it: a
 * message that arrives while a job waits is read, and a job that reads the
 * client itself gets the execution unit. A console program must also end while
 * its reader waits. START_SERVICE or START_MODULE picks another start-up code
 * than the one of a console program.
 *
 * The scheduler, the event set, the client and exit() are models. The scheduler
 * runs one job at a time and only switches when a job blocks or yields, like
 * the one execution unit of a program.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); fflush(NULL); _exit(1); } } while (0)

// The Vali headers take errno from this function.
static int g_errno;
int* __errno(void) { return &g_errno; }

// The start-up code gets the models of main and exit.
_Noreturn void __TestExit(int code);
#define main __ProgramEntry
#define exit __TestExit

#if defined(START_SERVICE)
#ifndef SERVICE_SOURCE
#define SERVICE_SOURCE "../librt/libcrt/service.c"
#endif
#include SERVICE_SOURCE
#include "../librt/libcrt/server-events.c"
#elif defined(START_MODULE)
#ifndef MODULE_SOURCE
#define MODULE_SOURCE "../librt/libcrt/module.c"
#endif
#include MODULE_SOURCE
#include "../librt/libcrt/server-events.c"
#else
#ifndef CONSOLE_SOURCE
#define CONSOLE_SOURCE "../librt/libcrt/console.c"
#endif
#include CONSOLE_SOURCE
#endif
#ifndef CLIENT_SOURCE
#define CLIENT_SOURCE "../librt/libcrt/client.c"
#endif
#include CLIENT_SOURCE

#undef main
#undef exit

// The receive buffers of the runtime's client: 16 messages of the default size
// (gracht_client_configuration_init, which librt/libc/os/init.c does not change).
#define CLIENT_BUFFERS 16

#define MAX_JOBS   (CLIENT_BUFFERS + 4)
#define STACK_SIZE (256 * 1024)
#define SET_IOD    39
#define SERVER_IOD 40
#define CLIENT_IOD 41

// Calls of ioset_wait without a job switch in between. A reader that keeps the
// execution unit reaches this limit, as no other job would ever run again.
#define MAX_WAITS_IN_A_ROW 100

// The exit code of the modelled program.
#define EXIT_CODE 7

enum JobState {
    JOB_READY,
    JOB_IN_SET,
    JOB_IN_RECEIVE,
    JOB_FOR_ANSWER,
    JOB_ENDED
};

struct Job {
    ucontext_t     Context;
    enum JobState  State;
    usched_task_fn Entry;
    void*          Argument;
    unsigned int   Order;
};

enum SetState {
    SET_NONE,
    SET_OPEN,
    SET_CLOSED
};

static ucontext_t   g_schedulerContext;
static struct Job   g_jobs[MAX_JOBS];
static int          g_jobCount;
static struct Job*  g_current;
static unsigned int g_order;
static unsigned int g_waitsInARow;

static enum SetState g_set;
static bool          g_clientInSet;
static bool          g_clientEvent;
static struct Job*   g_clientHolder;
static int           g_unread;
static int           g_requests;
static int           g_answers;
static int           g_usedBuffers;
static int           g_noBuffer;
static int           g_dropErrno;
static bool          g_cancelled;

// What a case makes fail, and what it expects.
enum Failure {
    FAIL_NOTHING,
    FAIL_QUEUE,
    FAIL_SET,
    FAIL_CTRL,
    FAIL_WAIT
};
static enum Failure g_failure;
static int          g_errors;
static int          g_expectedErrors;
static int          g_expectedExit;
static void       (*g_program)(void);

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

// Scheduler.
static void
__SwitchJob(enum JobState state)
{
    struct Job* job = g_current;

    job->State = state;
    job->Order = ++g_order;
    g_waitsInARow = 0;
    CHECK(swapcontext(&job->Context, &g_schedulerContext) == 0);
}

static void
__JobMain(void)
{
    g_current->Entry(g_current->Argument, g_current);
    g_current->State = JOB_ENDED;
    CHECK(swapcontext(&g_current->Context, &g_schedulerContext) == 0);
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct Job* job;

    if (g_failure == FAIL_QUEUE) {
        return UUID_INVALID;
    }

    CHECK(g_jobCount < MAX_JOBS);
    job = &g_jobs[g_jobCount++];
    job->State = JOB_READY;
    job->Entry = entry;
    job->Argument = argument;
    job->Order = ++g_order;
    CHECK(getcontext(&job->Context) == 0);
    job->Context.uc_stack.ss_sp = malloc(STACK_SIZE);
    job->Context.uc_stack.ss_size = STACK_SIZE;
    CHECK(job->Context.uc_stack.ss_sp != NULL);
    makecontext(&job->Context, __JobMain, 0);
    return (uuid_t)g_jobCount;
}

void usched_job_yield(void) { __SwitchJob(JOB_READY); }
bool usched_is_cancelled(const void* cancellationToken) { CHECK(cancellationToken == g_current); return g_cancelled; }

// Makes the jobs in one of two states ready. The job that began to wait last
// runs first, as the scheduler of libos adds new waits at the head of its list.
static void
__WakeJobs(enum JobState first, enum JobState second)
{
    struct Job* last;

    do {
        last = NULL;
        for (int i = 0; i < g_jobCount; i++) {
            if ((g_jobs[i].State == first || g_jobs[i].State == second) &&
                (last == NULL || g_jobs[i].Order > last->Order)) {
                last = &g_jobs[i];
            }
        }
        if (last != NULL) {
            last->State = JOB_READY;
            last->Order = ++g_order;
        }
    } while (last != NULL);
}

static bool
__RunNext(void)
{
    struct Job* next = NULL;

    for (int i = 0; i < g_jobCount; i++) {
        if (g_jobs[i].State == JOB_READY && (next == NULL || g_jobs[i].Order < next->Order)) {
            next = &g_jobs[i];
        }
    }
    if (next == NULL) {
        return false;
    }
    g_current = next;
    CHECK(swapcontext(&g_schedulerContext, &next->Context) == 0);
    g_current = NULL;
    return true;
}

void
usched_xunit_main_loop(usched_task_fn startFn, void* argument)
{
    CHECK(usched_job_queue(startFn, argument) != UUID_INVALID);
    for (;;) {
        while (__RunNext()) { }

        // Every job waits. The answer to a request arrives now. Without one the
        // program would wait forever.
        CHECK(g_requests > 0);
        g_requests--;
        g_unread++;
        g_clientEvent = g_clientInSet;
        __WakeJobs(JOB_IN_RECEIVE, g_clientInSet ? JOB_IN_SET : JOB_IN_RECEIVE);
    }
}

// Client and event set.
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0x1000; }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { (void)client; return CLIENT_IOD; }

int
gracht_client_wait_message(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    CHECK(client == GetGrachtClient() && context == NULL && flags == 0);
    if (g_clientHolder != NULL) {
        errno = EBUSY;
        return -1;
    }
    if (g_unread == 0) {
        errno = ENODATA;
        return -1;
    }
    if (g_usedBuffers == CLIENT_BUFFERS) {
        g_noBuffer++;
        errno = ENOMEM;
        return -1;
    }
    g_unread--;
    if (g_dropErrno != 0) {
        errno = g_dropErrno;
        g_dropErrno = 0;
        return -1;
    }
    g_answers++;
    g_usedBuffers++;
    __WakeJobs(JOB_FOR_ANSWER, JOB_FOR_ANSWER);
    return 0;
}

int
ioset(int flags)
{
    CHECK(flags == 0 && g_set == SET_NONE);
    if (g_failure == FAIL_SET) {
        errno = ENOMEM;
        return -1;
    }
    g_set = SET_OPEN;
    return SET_IOD;
}

int
ioset_ctrl(int set, int op, int iod, struct ioset_event* event)
{
    CHECK(set == SET_IOD && op == IOSET_ADD && iod == CLIENT_IOD && event->data.iod == CLIENT_IOD);
    CHECK((event->events & (IOSETIN | IOSETLVT)) == (IOSETIN | IOSETLVT));
    if (g_failure == FAIL_CTRL) {
        errno = ENOMEM;
        return -1;
    }
    g_clientInSet = true;
    return 0;
}

int
ioset_wait(int set, struct ioset_event* events, int maxEvents, const struct timespec* until)
{
    CHECK(set == SET_IOD && maxEvents >= 1 && until == NULL);
    CHECK(++g_waitsInARow < MAX_WAITS_IN_A_ROW);
    if (g_failure == FAIL_WAIT) {
        errno = EIO;
        return -1;
    }

    // Level-triggered: an unread message ends the wait before it blocks.
    while (g_set == SET_OPEN && !(g_clientInSet && g_unread > 0) && !g_clientEvent) {
        __SwitchJob(JOB_IN_SET);
    }
    if (g_set != SET_OPEN) {
        errno = ENOENT;
        return -1;
    }
    g_clientEvent = false;
    events[0].events = IOSETIN;
    events[0].data.iod = CLIENT_IOD;
    return 1;
}

// The two ways a job waits for an answer: another job reads it, or the job
// reads the client itself and keeps it locked while it sleeps. An answer that
// another job read keeps a receive buffer until the job that waited runs.
static void
__AskAsync(void)
{
    int answers = g_answers;

    g_requests++;
    while (g_answers == answers) {
        __SwitchJob(JOB_FOR_ANSWER);
    }
    CHECK(g_usedBuffers > 0);
    g_usedBuffers--;
}

static void
__AskWithFlagsZero(void)
{
    CHECK(g_clientHolder == NULL);
    g_clientHolder = g_current;
    g_requests++;
    while (g_unread == 0) {
        __SwitchJob(JOB_IN_RECEIVE);
    }
    g_unread--;
    g_clientHolder = NULL;
}

// Start and end of the program.
void __crt_initialize(thread_storage_t* threadStorage, int isPhoenix) { (void)threadStorage; CHECK(isPhoenix == 0); }

static _Noreturn void
__Finish(int code)
{
    if (code != g_expectedExit || g_errors != g_expectedErrors) {
        printf("line %d: exit code %i, expected %i, errors %i, expected %i\n", __LINE__, code, g_expectedExit,
               g_errors, g_expectedErrors);
        fflush(NULL);
        _exit(1);
    }
    _exit(0);
}

#if defined(START_SERVICE) || defined(START_MODULE)
#include "client_reader_server.inc"
#else
static struct thread_storage g_storage;
struct thread_storage* __tls_current(void) { return &g_storage; }
char** __crt_argv(int* argcOut) { *argcOut = 1; return calloc(2, sizeof(char*)); }

int
__ProgramEntry(int argc, char** argv, char** envp)
{
    (void)envp;
    CHECK(argc == 1 && argv != NULL);
    g_program();
    return EXIT_CODE;
}

// The exit closes the set, which wakes the reader. It yields after that, as an
// exit handler can do, and the reader must have ended then.
void
__TestExit(int code)
{
    if (g_set == SET_OPEN && g_failure == FAIL_NOTHING) {
        g_set = SET_CLOSED;
        g_clientInSet = false;
        __WakeJobs(JOB_IN_SET, JOB_IN_SET);
        for (int i = 0; i < 3; i++) {
            __SwitchJob(JOB_READY);
        }
        CHECK(g_jobs[0].Entry == __ClientReaderMain && g_jobs[0].State == JOB_ENDED);
    }
    __Finish(code);
}

void
ThreadsFastExit(int code)
{
    CHECK(g_failure == FAIL_QUEUE && g_jobCount == 0);
    __Finish(code);
}

static void __ProgramNothing(void) { }

// A cancelled reader ends at its next event.
static void
__ProgramCancelled(void)
{
    __AskAsync();
    g_cancelled = true;
    g_clientEvent = true;
    __WakeJobs(JOB_IN_SET, JOB_IN_SET);
    for (int i = 0; i < 3; i++) {
        __SwitchJob(JOB_READY);
    }
    CHECK(g_jobs[0].State == JOB_ENDED);
}
#endif

// The programs. The first job listens to the client before the program sends
// its first request.
static void __ProgramFlagsZero(void) { CHECK(g_clientInSet); for (int i = 0; i < 20; i++) { __AskWithFlagsZero(); } }
static void __ProgramAsync(void) { CHECK(g_clientInSet); for (int i = 0; i < 20; i++) { __AskAsync(); } CHECK(g_answers == 20); }

static void
__ProgramMixed(void)
{
    for (int i = 0; i < 20; i++) {
        __AskWithFlagsZero();
        __AskWithFlagsZero();
        __AskAsync();
    }
    CHECK(g_answers == 20);
}

// An event whose message was read by the job itself is no error.
static void
__ProgramReadFirst(void)
{
    __AskAsync();
    g_clientEvent = true;
    __WakeJobs(JOB_IN_SET, JOB_IN_SET);
    __SwitchJob(JOB_READY);
    CHECK(!g_clientEvent);
}

// A message that the client drops does not end the reader.
static void
__AskWithDroppedMessage(int error)
{
    g_dropErrno = error;
    g_requests++;
    __AskAsync();
    CHECK(g_dropErrno == 0 && g_answers == 1);
}

// A broken message is logged once. The late answer to a request that the
// program gave up is not logged.
static void __ProgramBroken(void) { __AskWithDroppedMessage(EPROTO); }
static void __ProgramGivenUp(void) { __AskWithDroppedMessage(ENOENT); }

// One more answer arrives at once than the client has buffers. Every job gets
// its answer: the jobs run and free their buffers before the last one is read.
static int g_answeredJobs;

static void
__WaitForOwnAnswer(void* argument, void* cancellationToken)
{
    int number = (int)(intptr_t)argument;

    (void)cancellationToken;
    while (g_answers <= number) {
        __SwitchJob(JOB_FOR_ANSWER);
    }
    g_usedBuffers--;
    g_answeredJobs++;
}

static void
__ProgramNoBuffer(void)
{
    for (int i = 0; i <= CLIENT_BUFFERS; i++) {
        CHECK(usched_job_queue(__WaitForOwnAnswer, (void*)(intptr_t)i) != UUID_INVALID);
    }
    __SwitchJob(JOB_READY);
    g_unread = CLIENT_BUFFERS + 1;
    __WakeJobs(JOB_IN_SET, JOB_IN_SET);
    for (int i = 0; i < 4; i++) {
        __SwitchJob(JOB_READY);
    }
    CHECK(g_answeredJobs == CLIENT_BUFFERS + 1 && g_unread == 0 && g_usedBuffers == 0);
    CHECK(g_noBuffer == 1);
}

static const struct {
    const char*  Name;
    void       (*Program)(void);
    enum Failure Failure;
    int          Errors;
    int          Exit;
} g_cases[] = {
    { "async",     __ProgramAsync,     FAIL_NOTHING, 0, EXIT_CODE },
    { "zero",      __ProgramFlagsZero, FAIL_NOTHING, 0, EXIT_CODE },
    { "mixed",     __ProgramMixed,     FAIL_NOTHING, 0, EXIT_CODE },
    { "read",      __ProgramReadFirst, FAIL_NOTHING, 0, EXIT_CODE },
    { "broken",    __ProgramBroken,    FAIL_NOTHING, 1, EXIT_CODE },
    { "given-up",  __ProgramGivenUp,   FAIL_NOTHING, 0, EXIT_CODE },
    { "no-buffer", __ProgramNoBuffer,  FAIL_NOTHING, 0, EXIT_CODE },
#if !defined(START_SERVICE) && !defined(START_MODULE)
    { "nothing",   __ProgramNothing,   FAIL_NOTHING, 0, EXIT_CODE },
    { "cancelled", __ProgramCancelled, FAIL_NOTHING, 0, EXIT_CODE },
    { "no-queue",  __ProgramNothing,   FAIL_QUEUE,   1, -ENOMEM },
    { "no-set",    __ProgramNothing,   FAIL_SET,     1, -1 },
    { "no-ctrl",   __ProgramNothing,   FAIL_CTRL,    1, -1 },
    { "bad-wait",  __ProgramNothing,   FAIL_WAIT,    1, EXIT_CODE },
#endif
};

// Runs the case with the given name, or prints the names without one. The
// process ends with the program of the case.
int
main(int argc, char** argv)
{
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (!strcmp(argv[1], g_cases[i].Name)) {
            g_program = g_cases[i].Program;
            g_failure = g_cases[i].Failure;
            g_expectedErrors = g_cases[i].Errors;
            g_expectedExit = g_cases[i].Exit;
#if defined(START_SERVICE)
            __CrtServiceEntry();
#elif defined(START_MODULE)
            __CrtModuleEntry();
#else
            __CrtConsoleEntry();
#endif
        }
    }
    return argc < 2 ? 0 : 2;
}
