// The driver_ended event of deviced in usbd (services/usbd/topology.c and main.c).
// The event arrives in the job that reads every message of usbd's client. The
// topology worker can wait for one of those messages at that time, so the handler
// must return without waiting for the worker. The jobs of usbd are modelled here:
// each gives the processor away only where it waits.
#include "../services/usbd/main.c"
#include "../services/usbd/topology.c"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_JOBS  8
#define TEST_STACK (256 * 1024)

enum JobState {
    JOB_UNUSED,
    JOB_READY,
    JOB_FOR_LOCK,   // waits for the lock of the queue
    JOB_FOR_NOTIFY, // waits for a condition
    JOB_FOR_ANSWER, // waits for a message that the event loop reads
    JOB_ENDED
};

struct Job {
    ucontext_t         Context;
    void*              Stack;
    enum JobState      State;
    usched_task_fn     Entry;
    void*              Argument;
    struct usched_cnd* Condition;
};

static ucontext_t  g_scheduler;
static struct Job  g_jobs[TEST_JOBS];
static struct Job* g_current;
static struct Job* g_lockHolder;
static bool        g_failQueue;

static int   g_errors;
static char  g_steps[128];
static int   g_registered; // How often the events of deviced were registered.
static int   g_served;     // How often the service protocol was registered.
static const struct sys_device_client_events* g_events;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)format;
    g_errors += level == OSSYSLOGLEVEL_ERROR ? 1 : 0;
}

static int g_errno;
int* __errno(void) { return &g_errno; }
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0xC1; }

static void
__Step(
    _In_ const char* text,
    _In_ uuid_t      id)
{
    snprintf(g_steps + strlen(g_steps), sizeof(g_steps) - strlen(g_steps), "%s%u ", text, id);
}

// ---------------------------------------------------------------------------
// The jobs.
// ---------------------------------------------------------------------------
static void
__Wait(
    _In_ enum JobState state)
{
    // The scheduler has no job of its own that could wait.
    CHECK(g_current != NULL);
    g_current->State = state;
    CHECK(swapcontext(&g_current->Context, &g_scheduler) == 0);
}

static void
__JobMain(void)
{
    g_current->Entry(g_current->Argument, NULL);
    CHECK(g_lockHolder != g_current);
    __Wait(JOB_ENDED);
}

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    if (g_failQueue) {
        return UUID_INVALID;
    }
    for (int i = 0; i < TEST_JOBS; i++) {
        struct Job* job = &g_jobs[i];
        if (job->State != JOB_UNUSED) {
            continue;
        }
        job->Entry = entry;
        job->Argument = argument;
        job->Stack = malloc(TEST_STACK);
        CHECK(job->Stack != NULL && getcontext(&job->Context) == 0);
        job->Context.uc_stack.ss_sp = job->Stack;
        job->Context.uc_stack.ss_size = TEST_STACK;
        makecontext(&job->Context, __JobMain, 0);
        job->State = JOB_READY;
        return (uuid_t)(i + 1);
    }
    CHECK(!"too many jobs");
    return UUID_INVALID;
}

uuid_t usched_job_current(void) { return (uuid_t)(g_current - g_jobs) + 1; }
int usched_job_join(uuid_t id, int* exitCode) { CHECK(!"not used"); return -1; }
void usched_mtx_init(struct usched_mtx* mutex, int type) { memset(mutex, 0, sizeof(*mutex)); }
void usched_cnd_init(struct usched_cnd* condition) { memset(condition, 0, sizeof(*condition)); }

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_topology.Mutex && (g_current == NULL || g_lockHolder != g_current));
    while (g_lockHolder != NULL) {
        __Wait(JOB_FOR_LOCK);
    }
    g_lockHolder = g_current;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_topology.Mutex && g_lockHolder == g_current);
    g_lockHolder = NULL;
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_FOR_LOCK) {
            g_jobs[i].State = JOB_READY;
        }
    }
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    usched_mtx_unlock(mutex);
    g_current->Condition = condition;
    __Wait(JOB_FOR_NOTIFY);
    usched_mtx_lock(mutex);
}

void
usched_cnd_notify_one(struct usched_cnd* condition)
{
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_FOR_NOTIFY && g_jobs[i].Condition == condition) {
            g_jobs[i].State = JOB_READY;
            return;
        }
    }
}

// Runs the jobs until none can go on.
static void
__RunJobs(void)
{
    bool ran;

    do {
        ran = false;
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State != JOB_READY) {
                continue;
            }
            g_current = &g_jobs[i];
            CHECK(swapcontext(&g_scheduler, &g_current->Context) == 0);
            g_current = NULL;
            if (g_jobs[i].State == JOB_ENDED) {
                free(g_jobs[i].Stack);
                memset(&g_jobs[i], 0, sizeof(struct Job));
            }
            ran = true;
        }
    } while (ran);
}

static int
__CountJobs(void)
{
    int count = 0;

    for (int i = 0; i < TEST_JOBS; i++) {
        count += g_jobs[i].State != JOB_UNUSED ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------
// The rest of usbd. A port event waits for an answer of the controller driver.
// ---------------------------------------------------------------------------
oserr_t UsbCoreInitialize(void) { return UsbTopologyStart(); }

void
UsbCorePortEvent(
    _In_ uuid_t  hubDeviceId,
    _In_ uint8_t portAddress)
{
    __Step("event", hubDeviceId);
    __Wait(JOB_FOR_ANSWER);
    __Step("done", hubDeviceId);
}

void UsbCoreDriverEnded(uuid_t deviceId) { __Step("ended", deviceId); }

void UsbCorePortError(uuid_t hub, uint8_t port) { CHECK(!"not used"); }
void UsbCoreHubsUnregister(uuid_t hub) { CHECK(!"not used"); }
int UsbCoreControllerCount(void) { CHECK(!"not used"); return 0; }
void UsbCoreControllerSnapshot(int index, USBControllerDevice_t* out) { CHECK(!"not used"); }
oserr_t UsbCoreControllerUnregister(uuid_t id) { CHECK(!"not used"); return OS_EOK; }

oserr_t
UsbCoreControllerRegister(uuid_t driver, Device_t* device, enum USBControllerKind kind, int ports)
{
    CHECK(!"not used");
    return OS_EOK;
}

oserr_t
UsbCoreHubsRegisterAndConfigure(uuid_t parent, uuid_t hub, uuid_t driver, int ports, uint16_t characteristics)
{
    CHECK(!"not used");
    return OS_EOK;
}

int
sys_device_client_register(gracht_client_t* client, const struct sys_device_client_events* events)
{
    // usbd takes no request before it can hear the events.
    CHECK(client == GetGrachtClient() && g_served == 0);
    g_events = events;
    g_registered++;
    return 0;
}

gracht_protocol_t sys_usb_server_protocol;

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    CHECK(protocol == &sys_usb_server_protocol);
    g_served++;
    return 0;
}

int sys_usb_register_hub_response(struct gracht_message* message, oserr_t result) { return 0; }
int sys_usb_get_controller_count_response(struct gracht_message* message, int count) { return 0; }

int
sys_usb_get_controller_response(struct gracht_message* message, uint8_t* device, uint32_t count)
{
    return 0;
}

// ---------------------------------------------------------------------------
// The event loop. It reads the messages of the client one after the other.
// ---------------------------------------------------------------------------
enum Message {
    MESSAGE_ENDED,  // the driver_ended event, for Argument
    MESSAGE_ANSWER, // the answer the worker waits for
    MESSAGE_NONE
};

struct Input {
    enum Message Kind;
    uuid_t       DeviceId;
};

static const struct Input* g_input;

static void
__EventLoop(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
    for (; g_input->Kind != MESSAGE_NONE; g_input++) {
        if (g_input->Kind == MESSAGE_ENDED) {
            g_events->driver_ended(GetGrachtClient(), NULL, g_input->DeviceId);
            continue;
        }
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_FOR_ANSWER) {
                g_jobs[i].State = JOB_READY;
            }
        }
    }
    __Step("loop", 0);
}

static void
__PortEventJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)cancellationToken;
    sys_usb_port_event_invocation(NULL, (uuid_t)(uintptr_t)argument, 1);
}

static void
__Read(
    _In_ const struct Input* input)
{
    g_input = input;
    CHECK(usched_job_queue(__EventLoop, NULL) != UUID_INVALID);
    __RunJobs();
    CHECK(g_input->Kind == MESSAGE_NONE);
}

// The worker waits for an answer when the event arrives, and the answer comes
// after the event.
static void
__TestWorkerWaits(void)
{
    static const struct Input input[] = {
        { MESSAGE_ENDED, 31 }, { MESSAGE_ENDED, 0x80000001 }, { MESSAGE_ANSWER }, { MESSAGE_NONE }
    };

    CHECK(usched_job_queue(__PortEventJob, (void*)7) != UUID_INVALID);
    __RunJobs();
    CHECK(strcmp(g_steps, "event7 ") == 0);

    // The handlers return, the loop reads the answer, and the worker takes the two
    // commands afterwards, in the order of the events.
    __Read(input);
    CHECK(strcmp(g_steps, "event7 loop0 done7 ended31 ended2147483649 ") == 0);
    CHECK(g_errors == 0 && g_lockHolder == NULL);

    // Only the worker is left. The jobs of the events have ended.
    CHECK(__CountJobs() == 1);
    puts("usbd driver ended: the event loop does not wait for the topology worker passed");
}

// A worker with nothing to do takes the command at once. Without a job for the
// event there is one error line, and the loop goes on.
static void
__TestIdleWorker(void)
{
    static const struct Input input[] = { { MESSAGE_ENDED, 40 }, { MESSAGE_NONE } };

    g_steps[0] = '\0';
    __Read(input);
    CHECK(strcmp(g_steps, "loop0 ended40 ") == 0 && __CountJobs() == 1);

    g_steps[0] = '\0';
    g_failQueue = true;
    g_events->driver_ended(GetGrachtClient(), NULL, 41);
    g_failQueue = false;
    __RunJobs();
    CHECK(g_errors == 1 && g_steps[0] == '\0' && __CountJobs() == 1);
    puts("usbd driver ended: an idle worker and a job that cannot be queued passed");
}

int
main(void)
{
    struct ServiceStartupOptions options = { 0 };

    ServiceInitialize(&options);
    CHECK(g_registered == 1 && g_served == 1);
    // deviced sends usbd no other event.
    CHECK(g_events->protocol_device == NULL && g_events->device_update == NULL);
    __RunJobs();
    __TestWorkerWaits();
    __TestIdleWorker();
    puts("usbd driver ended tests passed");
    return 0;
}
