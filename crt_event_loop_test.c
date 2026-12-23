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
 * The event loop of services (librt/libcrt/service.c) and drivers (module.c)
 * when every receive buffer of the Gracht server is in use. The handlers must
 * go on, interrupts and answers must be handled at once, and the requests that
 * wait must be read when a buffer is free. An event of the server's descriptor
 * whose message has been read already must not stop the loop. START_MODULE picks
 * the start-up code of a driver.
 *
 * The Gracht server is the real one, with its buffers and its jobs, and so is
 * the server side of its Vali link. The scheduler, the event set, the clock, the
 * ring under the link and the client are models. The
 * scheduler runs one job at a time and only switches when a job blocks, like the
 * one execution unit of a program. The clock only moves when every job waits.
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

// The start-up code gets the models of exit, atexit and at_quick_exit.
void __TestExit(int code);
int  __TestAtExit(void (*function)(void));
#define exit __TestExit
#define atexit __TestAtExit
#define at_quick_exit __TestAtExit

#ifdef START_MODULE
#ifndef START_SOURCE
#define START_SOURCE "../librt/libcrt/module.c"
#endif
#else
#ifndef START_SOURCE
#define START_SOURCE "../librt/libcrt/service.c"
#endif
#endif
#include START_SOURCE
#ifndef EVENTS_SOURCE
#define EVENTS_SOURCE "../librt/libcrt/server-events.c"
#endif
#include EVENTS_SOURCE
#include "../librt/libcrt/client.c"

#undef exit
#undef atexit
#undef at_quick_exit

#include "control.h"
#include "link/vali-ipc/private.h"
#include "utils.h"
#include <ipcontext.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

// The start-up code asks for two workers, and the server makes 32 buffers for
// each (configure_server in librt/libgracht/runtime/server.c).
#define SERVER_BUFFERS 64

#define MAX_JOBS      200
#define MAX_REQUESTS  128
#define MAX_ENTRIES   4
#define STACK_SIZE    (128 * 1024)
#define SET_IOD       39
#define SERVER_IOD    40
#define CLIENT_IOD    41
#define INTERRUPT_IOD 42
#define PROTOCOL_ID   7

// Calls of ioset_wait without a job switch in between. The loop may read a full
// set of buffers in a row. A loop that keeps the execution unit reaches this.
#define MAX_WAITS_IN_A_ROW 200

// The start-up code pauses for one millisecond at a time. No case takes longer
// than the limit, unless the loop never stops looking.
#define MS         UINT64_C(1000000)
#define TIME_LIMIT (1000 * MS)

enum JobState {
    JOB_READY,
    JOB_IN_SET,
    JOB_IN_HANDLER,
    JOB_IN_RECEIVE,
    JOB_ENDED
};

struct Job {
    ucontext_t     Context;
    enum JobState  State;
    usched_task_fn Entry;
    void*          Argument;
    unsigned int   Order;
};

// One descriptor of the event set. Pending is what the kernel has queued.
struct Entry {
    int                Iod;
    struct ioset_event Event;
    unsigned int       Pending;
};

// What happens at a point in time, once every job waits.
struct Step {
    uint64_t Time;
    void   (*Run)(void);
};

static ucontext_t   g_schedulerContext;
static struct Job   g_jobs[MAX_JOBS];
static int          g_jobCount;
static struct Job*  g_current;
static unsigned int g_order;
static uint64_t     g_now;

static struct Entry g_entries[MAX_ENTRIES];
static int          g_entryCount;
static uint64_t     g_setDeadline;
static int          g_waitsInARow;
static int          g_timedWaits;
static int          g_changes;
static bool         g_listenFails;

// Requests in the ring of the server, by number, and when each handler began.
static uint32_t g_ring[MAX_REQUESTS];
static int      g_ringCount;
static int      g_receiveError;
static int      g_emptyReceives;
static uint32_t g_posted;
static uint64_t g_startTime[MAX_REQUESTS];
static int      g_started;
static int      g_ended;
static int      g_permits;

static int      g_unreadAnswers;
static uint64_t g_answerTime;
static uint64_t g_interruptTime;

static int g_errors;
static int g_pauseBegins;
static int g_pauseEnds;

static const struct Step* g_steps;
static void             (*g_program)(void);

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_pauseBegins += strstr(format, "no receive buffer is free") != NULL;
        g_pauseEnds += strstr(format, "the pause is over") != NULL;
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
    g_waitsInARow = 0;
    CHECK(swapcontext(&g_current->Context, &g_schedulerContext) == 0);
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct Job* job;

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
bool usched_is_cancelled(const void* cancellationToken) { CHECK(cancellationToken == g_current); return false; }

static void
__WakeJobs(enum JobState state, int count)
{
    for (int i = 0; i < g_jobCount && count > 0; i++) {
        if (g_jobs[i].State == state) {
            g_jobs[i].State = JOB_READY;
            g_jobs[i].Order = ++g_order;
            count--;
        }
    }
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

// Runs the jobs. When all of them wait, the clock moves to the next step of the
// case or to the deadline of the event loop. The case passed when neither is left.
void
usched_xunit_main_loop(usched_task_fn startFn, void* argument)
{
    CHECK(usched_job_queue(startFn, argument) != UUID_INVALID);
    for (;;) {
        while (__RunNext()) { }

        if (g_steps->Run == NULL && g_setDeadline == 0) {
            _exit(0);
        }
        if (g_steps->Run != NULL && (g_setDeadline == 0 || g_steps->Time <= g_setDeadline)) {
            g_now = g_steps->Time;
            g_steps->Run();
            g_steps++;
        } else {
            g_now = g_setDeadline > g_now ? g_setDeadline : g_now;
            g_setDeadline = 0;
            __WakeJobs(JOB_IN_SET, 1);
        }
        CHECK(g_now < TIME_LIMIT);
    }
}

// Clock. It starts above zero, as a deadline of zero means none in this model.
int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    uint64_t time = g_now + microseconds * 1000;

    until->tv_sec = (time_t)(time / 1000000000);
    until->tv_nsec = (long)(time % 1000000000);
    return 0;
}

int
usched_job_sleep(const struct timespec* until)
{
    g_setDeadline = (uint64_t)until->tv_sec * 1000000000 + (uint64_t)until->tv_nsec;
    __SwitchJob(JOB_IN_SET);
    return 0;
}

// Event set.
int ioset(int flags) { CHECK(flags == 0); return SET_IOD; }

int
ioset_ctrl(int set, int op, int iod, struct ioset_event* event)
{
    CHECK(set == SET_IOD && event != NULL && event->data.iod == iod);
    if (op == IOSET_ADD) {
        CHECK(g_entryCount < MAX_ENTRIES);
        g_entries[g_entryCount++] = (struct Entry) { .Iod = iod, .Event = *event };
        return 0;
    }

    CHECK(op == IOSET_MOD);
    g_changes++;
    if (g_listenFails && event->events != 0) {
        g_listenFails = false;
        errno = EIO;
        return -1;
    }
    for (int i = 0; i < g_entryCount; i++) {
        if (g_entries[i].Iod == iod) {
            // Like the kernel, a change reports nothing that was there before.
            g_entries[i].Event = *event;
            return 0;
        }
    }
    CHECK(!"the descriptor is not in the set");
    return -1;
}

// Queues an event, if the set listens for it, and wakes the loop.
static void
__Mark(int iod)
{
    for (int i = 0; i < g_entryCount; i++) {
        if (g_entries[i].Iod == iod && (g_entries[i].Event.events & IOSETIN)) {
            g_entries[i].Pending |= IOSETIN;
            g_setDeadline = 0;
            __WakeJobs(JOB_IN_SET, 1);
        }
    }
}

// Takes the events of the set. A level-triggered descriptor with unread bytes is
// always reported, as ioset_wait in librt/libc/compat/ioset.c looks for them.
static int
__TakeEvents(struct ioset_event* events, int maxEvents)
{
    int count = 0;

    for (int i = 0; i < g_entryCount && count < maxEvents; i++) {
        struct Entry* entry = &g_entries[i];
        bool          unread = (entry->Iod == SERVER_IOD && g_ringCount > 0) ||
                               (entry->Iod == CLIENT_IOD && g_unreadAnswers > 0);

        if ((unread && (entry->Event.events & (IOSETIN | IOSETLVT)) == (IOSETIN | IOSETLVT)) || entry->Pending) {
            entry->Pending = 0;
            events[count].events = IOSETIN;
            events[count++].data = entry->Event.data;
        }
    }
    return count;
}

int
ioset_wait(int set, struct ioset_event* events, int maxEvents, const struct timespec* until)
{
    uint64_t deadline = 0;
    int      count;

    CHECK(set == SET_IOD && maxEvents >= 1);
    CHECK(++g_waitsInARow < MAX_WAITS_IN_A_ROW);
    if (until != NULL) {
        g_timedWaits++;
        deadline = (uint64_t)until->tv_sec * 1000000000 + (uint64_t)until->tv_nsec;
    }

    while ((count = __TakeEvents(events, maxEvents)) == 0) {
        if (until != NULL && g_now >= deadline) {
            errno = ETIME;
            return -1;
        }
        g_setDeadline = deadline;
        __SwitchJob(JOB_IN_SET);
    }
    return count;
}

// The ring of the server. Like iprecv in librt/libc/os/ipc.c, a receive on an
// empty ring fails with ENODATA, or puts the job to sleep until a message arrives
// when the caller did not pass IPC_DONTWAIT. No event of the set wakes that job.
int
iprecv(int iod, void* buffer, unsigned int length, int flags, const struct timespec* deadline,
       IPCMessageContext_t* context)
{
    uint8_t* message = buffer;

    CHECK(iod == SERVER_IOD && deadline == NULL && length >= GRACHT_MESSAGE_HEADER_SIZE);
    if (g_receiveError != 0) {
        errno = g_receiveError;
        g_receiveError = 0;
        return -1;
    }

    g_emptyReceives += g_ringCount == 0;
    while (g_ringCount == 0) {
        if (flags & IPC_DONTWAIT) {
            errno = ENODATA;
            return -1;
        }
        __SwitchJob(JOB_IN_RECEIVE);
    }

    memset(context, 0, sizeof(*context));
    context->SenderGlobalHandleID = 100;
    memset(message, 0, GRACHT_MESSAGE_HEADER_SIZE);
    memcpy(&message[0], &g_ring[0], sizeof(uint32_t));
    message[4] = GRACHT_MESSAGE_HEADER_SIZE;
    message[8] = PROTOCOL_ID;
    memmove(&g_ring[0], &g_ring[1], (size_t)--g_ringCount * sizeof(uint32_t));
    return GRACHT_MESSAGE_HEADER_SIZE;
}

// The rest of the link. No request is answered here.
extern void gracht_link_server_vali_api(struct gracht_link_vali* link);

static struct gracht_link_vali g_link = { .base.type = gracht_link_packet_based };

int gracht_vali_open(struct gracht_link_vali* link, IPCAddress_t* address)
{ (void)address; link->base.connection = SERVER_IOD; return SERVER_IOD; }
int gracht_vali_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length)
{ (void)link; (void)address; (void)data; (void)length; CHECK(!"no request is answered"); return -1; }
void gracht_vali_queue_close(struct gracht_link_vali* link) { (void)link; CHECK(!"the link is never destroyed"); }

int gracht_link_vali_create(struct gracht_link_vali** linkOut) { *linkOut = &g_link; return 0; }
void gracht_link_vali_set_listen(struct gracht_link_vali* link, int listen)
{ CHECK(listen == 1); gracht_link_server_vali_api(link); }
void gracht_link_vali_set_address(struct gracht_link_vali* link, IPCAddress_t* address) { (void)link; (void)address; }

// One thread runs every job, and no job switches while it holds a lock.
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_one(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{ (void)condition; (void)mutex; CHECK(!"no job waits for a lock"); }
void gracht_control_error_invocation(gracht_client_t* client, const uint32_t messageId, const int errorCode)
{ (void)client; (void)messageId; (void)errorCode; }

// The client. Only one job reads it here, so it is never busy.
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0x1000; }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { (void)client; return CLIENT_IOD; }

int
gracht_client_wait_message(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    CHECK(client == GetGrachtClient() && context == NULL && flags == 0 && g_unreadAnswers > 0);
    g_unreadAnswers--;
    g_answerTime = g_now;
    return 0;
}

// The handler of every request. It waits until the case lets it end, and keeps
// its receive buffer meanwhile.
static void
__HandleRequest(struct gracht_message* message, struct gracht_buffer* buffer)
{
    uint32_t number;

    (void)buffer;
    memcpy(&number, &message->payload[0], sizeof(number));
    CHECK(number == (uint32_t)g_started);
    g_startTime[g_started++] = g_now;
    while (g_permits == 0) {
        __SwitchJob(JOB_IN_HANDLER);
    }
    g_permits--;
    g_ended++;
}

static gracht_protocol_function_t g_functions[] = { { 0, __HandleRequest } };
static gracht_protocol_t          g_protocol = GRACHT_PROTOCOL_INIT(PROTOCOL_ID, "test", 1, g_functions);

// Puts requests into the ring. The kernel reports them after that, with __Mark.
static void
__WriteRequests(int count)
{
    for (int i = 0; i < count; i++) {
        CHECK(g_ringCount < MAX_REQUESTS && g_posted < MAX_REQUESTS);
        g_ring[g_ringCount++] = g_posted++;
    }
    __WakeJobs(JOB_IN_RECEIVE, 1);
}

static void
__PostRequests(int count)
{
    __WriteRequests(count);
    __Mark(SERVER_IOD);
}

static void
__EndHandlers(int count)
{
    g_permits += count;
    __WakeJobs(JOB_IN_HANDLER, count);
}

// Start of the program.
static char* g_arguments[] = { "program", "--api-path", "/service/test", NULL };

char** __crt_argv(int* argcOut) { *argcOut = 3; return g_arguments; }
void __crt_initialize(thread_storage_t* threadStorage, int isPhoenix) { (void)threadStorage; CHECK(isPhoenix == 0); }
void __TestExit(int code) { printf("line %d: exit(%i)\n", __LINE__, code); fflush(NULL); _exit(1); }
int __TestAtExit(void (*function)(void)) { (void)function; return 0; }
uuid_t GetNativeHandle(int iod) { return (uuid_t)iod; }

static void
__StartProgram(gracht_server_t* server)
{
    CHECK(gracht_server_register_protocol(server, &g_protocol) == 0);
    CHECK(ioset_ctrl(SET_IOD, IOSET_ADD, INTERRUPT_IOD, &(struct ioset_event) {
        .data.iod = INTERRUPT_IOD,
        .events = IOSETIN
    }) == 0);
    g_program();
}

#ifdef START_MODULE
uuid_t OSServiceGetDevice(void) { return 3; }
int sys_device_notify(gracht_client_t* client, struct gracht_message_context* context,
                      const uuid_t driverId, const uuid_t driverHandle)
{ (void)client; (void)context; (void)driverId; (void)driverHandle; return 0; }
void OnUnload(void) { }
oserr_t OnLoad(void) { __StartProgram(__crt_get_module_server()); return OS_EOK; }

oserr_t
OnEvent(struct ioset_event* event)
{
    if (event->data.iod != INTERRUPT_IOD) {
        return OS_ENOENT;
    }
    g_interruptTime = g_now;
    return OS_EOK;
}

static bool __InterruptHandledNow(void) { return g_interruptTime == g_now; }
#else
void ServiceInitialize(struct ServiceStartupOptions* options) { __StartProgram(options->Server); }

// A service has no interrupts. The event is taken from the set and dropped.
static bool
__InterruptHandledNow(void)
{
    for (int i = 0; i < g_entryCount; i++) {
        if (g_entries[i].Iod == INTERRUPT_IOD) {
            return g_entries[i].Pending == 0;
        }
    }
    return false;
}
#endif

// Case "full": one more request than buffers, while every handler waits.
static void __FillBuffers(void) { __PostRequests(SERVER_BUFFERS + 1); }

static void
__SendOtherEvents(void)
{
    // Every handler with a buffer has begun, and the last request is unread.
    CHECK(g_started == SERVER_BUFFERS && g_ringCount == 1 && g_pauseBegins == 1);
    g_unreadAnswers++;
    __Mark(CLIENT_IOD);
    __Mark(INTERRUPT_IOD);
}

// The clock has not moved since the events were sent.
static void
__CheckOtherEvents(void)
{
    CHECK(g_answerTime == g_now && __InterruptHandledNow());
    CHECK(g_started == SERVER_BUFFERS);
}

static void __EndOne(void) { __EndHandlers(1); }

static void
__CheckLastRequest(void)
{
    CHECK(g_started == SERVER_BUFFERS + 1 && g_ended == 1);
    CHECK(g_startTime[SERVER_BUFFERS] <= 12 * MS);
    CHECK(g_pauseBegins == 1 && g_pauseEnds == 1);

    // Two waits for each millisecond of the pause: one that is paused, and one
    // that looks for the request. A loop that spins has many more.
    CHECK(g_timedWaits >= 10 && g_timedWaits <= 30);
}

static void __EndAll(void) { __EndHandlers(SERVER_BUFFERS); g_timedWaits = 0; g_changes = 0; }
static void __PostOne(void) { __PostRequests(1); }

// After the pause a request is read when it arrives, and the loop has no deadline.
static void
__CheckListening(void)
{
    CHECK(g_startTime[SERVER_BUFFERS + 1] == g_now && g_started == SERVER_BUFFERS + 2);
    CHECK(g_timedWaits == 0 && g_changes == 0 && g_errors == 0);
    CHECK(g_pauseBegins == 1 && g_pauseEnds == 1);
}

static const struct Step g_fullSteps[] = {
    { 6 * MS + MS / 2,  __SendOtherEvents },
    { 6 * MS + MS / 2,  __CheckOtherEvents },
    { 11 * MS,          __EndOne },
    { 16 * MS,          __CheckLastRequest },
    { 17 * MS,          __EndAll },
    { 20 * MS + MS / 2, __PostOne },
    { 20 * MS + MS / 2, __CheckListening },
    { 0, NULL }
};

// Case "overload": many requests wait, and one buffer is freed at a time. That
// is one pause with one line at each end.
#define OVERLOAD_REQUESTS 5

static void __Overload(void) { __PostRequests(SERVER_BUFFERS + OVERLOAD_REQUESTS); }

static void
__CheckOverload(void)
{
    CHECK(g_started == SERVER_BUFFERS + OVERLOAD_REQUESTS && g_ringCount == 0);
    CHECK(g_pauseBegins == 1 && g_pauseEnds == 1 && g_errors == 0);
}

static const struct Step g_overloadSteps[] = {
    { 5 * MS,  __EndOne },
    { 10 * MS, __EndOne },
    { 15 * MS, __EndOne },
    { 20 * MS, __EndOne },
    { 25 * MS, __EndOne },
    { 30 * MS, __CheckOverload },
    { 0, NULL }
};

// Case "quiet": a server that has buffers never pauses.
static void __Nothing(void) { }
static void __PostTwo(void) { __PostRequests(2); }

static void
__CheckQuiet(void)
{
    CHECK(g_started == 4 && g_ended == 2);
    CHECK(g_timedWaits == 0 && g_changes == 0 && g_pauseBegins == 0 && g_pauseEnds == 0 && g_errors == 0);
}

static const struct Step g_quietSteps[] = {
    { 5 * MS,  __PostTwo },
    { 10 * MS, __EndOne },
    { 11 * MS, __EndOne },
    { 15 * MS, __PostTwo },
    { 20 * MS, __CheckQuiet },
    { 0, NULL }
};

// Case "listen-fails": the loop stays paused when it cannot listen again, logs
// it, and tries again.
static void __FailListen(void) { g_listenFails = true; __EndHandlers(1); }

static void
__CheckListenFailed(void)
{
    CHECK(!g_listenFails && g_errors == 1);
    CHECK(g_started == SERVER_BUFFERS + 1 && g_pauseBegins == 1 && g_pauseEnds == 1);
}

static const struct Step g_listenFailsSteps[] = {
    { 5 * MS + MS / 2, __FailListen },
    { 15 * MS,         __CheckListenFailed },
    { 0, NULL }
};

// The loop has gone back to its wait. The first job of a program is the loop.
static bool __LoopWaits(void) { return g_jobs[0].Entry == __StartGrachtServer && g_jobs[0].State == JOB_IN_SET; }

// Case "late-event": the kernel writes a message and marks the ring after that.
// In between, the loop wakes for an interrupt and reads the message. The mark is
// then an event for an empty ring. It must not keep the loop from an interrupt.
static void
__WriteWithoutEvent(void)
{
    __WriteRequests(1);
    __Mark(INTERRUPT_IOD);
}

static void
__SendLateEvent(void)
{
    CHECK(g_started == 1 && g_ringCount == 0 && g_emptyReceives == 0);
    __Mark(SERVER_IOD);
    __Mark(INTERRUPT_IOD);
}

static void
__CheckInterrupt(void)
{
    CHECK(g_emptyReceives == 1);
    CHECK(__InterruptHandledNow());
    CHECK(__LoopWaits());
}

static void __SendInterrupt(void) { __Mark(INTERRUPT_IOD); }

static void
__CheckNextRequest(void)
{
    CHECK(g_started == 2 && g_startTime[1] == g_now && __LoopWaits());
    CHECK(g_timedWaits == 0 && g_changes == 0 && g_pauseBegins == 0 && g_pauseEnds == 0 && g_errors == 0);
}

static const struct Step g_lateEventSteps[] = {
    { 5 * MS,  __WriteWithoutEvent },
    { 10 * MS, __SendLateEvent },
    { 10 * MS, __CheckInterrupt },
    { 15 * MS, __SendInterrupt },
    { 15 * MS, __CheckInterrupt },
    { 20 * MS, __PostOne },
    { 20 * MS, __CheckNextRequest },
    { 0, NULL }
};

// Case "empty-events": more events for an empty ring than the server has receive
// buffers, and nothing else. None of them may keep a buffer.
#define EMPTY_EVENTS (SERVER_BUFFERS + 1)

static void
__MarkEmptyRing(void* argument, void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
    for (int i = 0; i < EMPTY_EVENTS; i++) {
        __Mark(SERVER_IOD);
        usched_job_yield();
    }
}

static void __SendEmptyEvents(void) { CHECK(usched_job_queue(__MarkEmptyRing, NULL) != UUID_INVALID); }

static void
__CheckEmptyEvents(void)
{
    CHECK(__LoopWaits() && g_started == 0);
    CHECK(g_emptyReceives == EMPTY_EVENTS);
    CHECK(g_timedWaits == 0 && g_pauseBegins == 0 && g_errors == 0);
}

static void __CheckFirstRequests(void) { CHECK(g_started == 2 && g_startTime[1] == g_now && __LoopWaits()); }

static const struct Step g_emptyEventsSteps[] = {
    { 5 * MS,  __SendEmptyEvents },
    { 5 * MS,  __CheckEmptyEvents },
    { 10 * MS, __PostTwo },
    { 10 * MS, __CheckFirstRequests },
    { 0, NULL }
};

// Case "late-event-in-pause": the request that waited has been read, and its event
// comes before the pause is over. A buffer is free by then, so the server looks at
// the empty ring. The pause must end like any other.
static void __EndTwo(void) { __EndHandlers(2); }

static void
__SendEventInPause(void)
{
    CHECK(g_started == SERVER_BUFFERS + 1 && g_ringCount == 0 && g_pauseBegins == 1 && g_pauseEnds == 0);
    __Mark(SERVER_IOD);
}

static void __CheckEventInPause(void) { CHECK(g_emptyReceives == 1 && __LoopWaits()); }

static void
__CheckPauseOver(void)
{
    CHECK(__LoopWaits() && g_pauseBegins == 1 && g_pauseEnds == 1 && g_errors == 0);
}

static void __CheckAfterPause(void) { CHECK(g_startTime[SERVER_BUFFERS + 1] == g_now && g_pauseBegins == 1); }

static const struct Step g_lateEventInPauseSteps[] = {
    { 5 * MS + MS / 2, __EndTwo },
    { 6 * MS + MS / 2, __SendEventInPause },
    { 6 * MS + MS / 2, __CheckEventInPause },
    { 10 * MS,         __CheckPauseOver },
    { 15 * MS,         __PostOne },
    { 15 * MS,         __CheckAfterPause },
    { 0, NULL }
};

// Case "event-without-buffer": the ring is empty and no buffer is free. The server
// takes a buffer before it looks at the ring, so this begins a pause as well. It
// ends at the next look, and requests and interrupts are handled as usual.
static void __UseEveryBuffer(void) { __PostRequests(SERVER_BUFFERS); }

static void
__SendEventWithoutBuffer(void)
{
    CHECK(g_started == SERVER_BUFFERS && g_ringCount == 0 && g_pauseBegins == 0);
    __Mark(SERVER_IOD);
}

static void
__CheckShortPause(void)
{
    CHECK(g_pauseBegins == 1 && g_pauseEnds == 1 && g_timedWaits == 2 && g_errors == 0);
    CHECK(__LoopWaits() && g_emptyReceives == 0);
    __EndHandlers(1);
}

static void __CheckAfterShortPause(void) { CHECK(g_startTime[SERVER_BUFFERS] == g_now && g_pauseBegins == 1); }

static const struct Step g_eventWithoutBufferSteps[] = {
    { 5 * MS,  __SendEventWithoutBuffer },
    { 10 * MS, __CheckShortPause },
    { 15 * MS, __PostOne },
    { 15 * MS, __CheckAfterShortPause },
    { 0, NULL }
};

// Case "receive-fails": a receive that really fails is logged once, and the
// request after it is read.
static void __FailReceive(void) { g_receiveError = EPROTO; __Mark(SERVER_IOD); }
static void __CheckReceiveFailed(void) { CHECK(g_errors == 1 && g_pauseBegins == 0 && __LoopWaits()); }

static const struct Step g_receiveFailsSteps[] = {
    { 5 * MS,  __FailReceive },
    { 5 * MS,  __CheckReceiveFailed },
    { 10 * MS, __PostTwo },
    { 10 * MS, __CheckFirstRequests },
    { 0, NULL }
};

#ifdef START_MODULE
// Case "stopped": a driver that stops during the pause gets no request any more,
// also when a buffer is free.
static void __StopModule(void) { CHECK(__crt_module_stop() == OS_EOK); __EndHandlers(1); }

static void
__CheckStopped(void)
{
    CHECK(g_jobs[0].Entry == __StartGrachtServer && g_jobs[0].State == JOB_ENDED);
    CHECK(g_started == SERVER_BUFFERS && g_ringCount == 1 && g_ended == 1);
}

static const struct Step g_stoppedSteps[] = {
    { 5 * MS + MS / 2, __StopModule },
    { 10 * MS,         __CheckStopped },
    { 0, NULL }
};
#endif

static const struct {
    const char*        Name;
    void             (*Program)(void);
    const struct Step* Steps;
} g_cases[] = {
    { "full",                 __FillBuffers,    g_fullSteps },
    { "overload",             __Overload,       g_overloadSteps },
    { "quiet",                __Nothing,        g_quietSteps },
    { "listen-fails",         __FillBuffers,    g_listenFailsSteps },
    { "late-event",           __Nothing,        g_lateEventSteps },
    { "empty-events",         __Nothing,        g_emptyEventsSteps },
    { "late-event-in-pause",  __FillBuffers,    g_lateEventInPauseSteps },
    { "event-without-buffer", __UseEveryBuffer, g_eventWithoutBufferSteps },
    { "receive-fails",        __Nothing,        g_receiveFailsSteps },
#ifdef START_MODULE
    { "stopped",              __FillBuffers,    g_stoppedSteps },
#endif
};

// Runs the case with the given name, or prints the names without one. The
// process ends with the case.
int
main(int argc, char** argv)
{
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (!strcmp(argv[1], g_cases[i].Name)) {
            g_program = g_cases[i].Program;
            g_steps = g_cases[i].Steps;
            g_now = MS;
#ifdef START_MODULE
            __CrtModuleEntry();
#else
            __CrtServiceEntry();
#endif
        }
    }
    return argc < 2 ? 0 : 2;
}
