// A removal that comes in while other jobs of the USB CDC Ethernet driver use
// the adapter. The driver's own files run against the fakes of usb_cdc_test.c.
// Each request of the module runtime, each call of the client and the worker is
// a job here. A job gives the processor away when the driver waits for an answer
// of the USB controller driver, and when it waits for the adapter lock, as on the
// one execution unit of a driver. The lock goes to the job that waited longest.
#define USB_CDC_REMOVAL_TEST
#include "usb_cdc_test.c"
#include <ucontext.h>

#define TEST_STACK_SIZE (256 * 1024)
#define TEST_JOBS       3

enum JobState {
    JOB_UNUSED,
    JOB_READY,
    JOB_FOR_ANSWER,
    JOB_FOR_LOCK,
    JOB_ENDED
};

struct Job {
    ucontext_t    Context;
    void*         Stack;
    enum JobState State;
    void        (*Entry)(void);
    // The place of the job among those that wait for the lock.
    unsigned int  LockTurn;
};

// What the device does once the removal was asked for.
enum DeviceAnswers {
    DEVICE_STILL_ANSWERS,
    DEVICE_FAILS
};

static ucontext_t              g_scheduler;
static struct Job              g_jobs[TEST_JOBS];
static struct Job*             g_current;
static unsigned int            g_lockTurns;
static unsigned int            g_waits;
static enum DeviceAnswers      g_deviceAnswers;
static bool                    g_removalAsked;
static enum DeviceRemoveReason g_reason;
static oserr_t                 g_removalStatus;

static void
__SwitchJob(
    _In_ enum JobState state)
{
    g_current->State = state;
    CHECK(swapcontext(&g_current->Context, &g_scheduler) == 0);
}

// A request waits for its answer. Every later request fails when the device is
// gone and the controller driver says so.
static void
__OnHostWait(void)
{
    if (g_current == NULL) {
        return;
    }
    g_waits++;
    __SwitchJob(JOB_FOR_ANSWER);
    if (g_removalAsked && g_deviceAnswers == DEVICE_FAILS) {
        g_host.ConfigurationCode = USBTRANSFERCODE_CANCELLED;
        g_host.MacCode = USBTRANSFERCODE_CANCELLED;
        g_host.SetInterfaceCode = USBTRANSFERCODE_CANCELLED;
        g_host.FilterCode = USBTRANSFERCODE_CANCELLED;
        g_host.ClearHaltCode = USBTRANSFERCODE_CANCELLED;
        g_host.In.OpenStatus = OS_ENOENT;
        g_host.Out.OpenStatus = OS_ENOENT;
        g_host.EndpointResetStatus = OS_ENOENT;
        g_host.PeriodicStatus = OS_ENOENT;
        g_host.PeriodicResetStatus = OS_ENOENT;
    }
}

static void
__OnLockBusy(void)
{
    CHECK(g_current != NULL);
    g_current->LockTurn = ++g_lockTurns;
    __SwitchJob(JOB_FOR_LOCK);
}

// Hands the lock to the job that has waited longest, as usched_mtx_unlock does.
static bool
__OnUnlock(void)
{
    struct Job* next = NULL;

    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_FOR_LOCK && (next == NULL || g_jobs[i].LockTurn < next->LockTurn)) {
            next = &g_jobs[i];
        }
    }
    if (next == NULL) {
        return false;
    }
    next->State = JOB_READY;
    return true;
}

static void
__JobMain(void)
{
    g_current->Entry();
    __SwitchJob(JOB_ENDED);
}

// Lets a job run until it waits or ends.
static void
__Resume(
    _In_ struct Job* job)
{
    g_current = job;
    CHECK(swapcontext(&g_scheduler, &job->Context) == 0);
    g_current = NULL;
}

static struct Job*
__StartJob(
    _In_ void (*entry)(void))
{
    struct Job* job = NULL;

    for (int i = 0; i < TEST_JOBS && job == NULL; i++) {
        if (g_jobs[i].State == JOB_UNUSED) {
            job = &g_jobs[i];
        }
    }
    CHECK(job != NULL);
    job->Entry = entry;
    job->Stack = malloc(TEST_STACK_SIZE);
    CHECK(job->Stack != NULL && getcontext(&job->Context) == 0);
    job->Context.uc_stack.ss_sp = job->Stack;
    job->Context.uc_stack.ss_size = TEST_STACK_SIZE;
    makecontext(&job->Context, __JobMain, 0);
    __Resume(job);
    return job;
}

// Answers every request and runs the jobs until all have ended.
static void
__RunJobs(void)
{
    bool ran = true;

    while (ran) {
        ran = false;
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_READY || g_jobs[i].State == JOB_FOR_ANSWER) {
                __Resume(&g_jobs[i]);
                ran = true;
            }
        }
    }
    for (int i = 0; i < TEST_JOBS; i++) {
        CHECK(g_jobs[i].State == JOB_UNUSED || g_jobs[i].State == JOB_ENDED);
        free(g_jobs[i].Stack);
        memset(&g_jobs[i], 0, sizeof(g_jobs[i]));
    }
}

static void
__SetupJob(void)
{
    struct gracht_message message = { .client = 9 };
    struct sys_device     description = {
        .content_type = SYS_DEVICE_CONTENT_USB,
        .content.usb = {
            .id = TEST_DEVICE_ID, .controller_device_id = 12, .controller_driver_id = 13,
            .port_address = 4, .device_address = 1, .configuration_index = 1, .speed = USBSPEED_FULL
        }
    };

    ctt_driver_register_device_invocation(&message, &description);
}

static void
__RemovalJob(void)
{
    g_removalStatus = OnDeviceRemove(TEST_DEVICE_ID, g_reason);
}

static void
__WorkerJob(void)
{
    g_workerPasses = 2;
    g_worker(NULL, NULL);
}

// The calls of the shared Ethernet code for a request of the client. After a
// removal it no longer finds the adapter.
static void
__PrepareJob(void)
{
    EthernetLock();
    if (g_ethernet.Device != NULL) {
        g_ethernet.QueuesPrepared = true;
        (void)__Operations()->Prepare(g_ethernet.Device);
    }
    EthernetUnlock();
}

static void
__StopJob(void)
{
    EthernetLock();
    if (g_ethernet.Device != NULL) {
        (void)__Operations()->Stop(g_ethernet.Device);
    }
    EthernetUnlock();
}

// The state each job starts from.
static void
__NothingRuns(void)
{
}

static void
__AdapterIsIdle(void)
{
    __RegisterDevice(USBSPEED_FULL, SYS_DEVICE_CONTENT_USB);
}

static void
__AdapterRuns(void)
{
    __AdapterIsIdle();
    __StartRun(8);
}

// Both endpoints have failed, so the worker has three requests for each.
static void
__AdapterNeedsRecovery(void)
{
    static const uint32_t slot = 0;

    __AdapterRuns();
    __Finish(&g_host.In, &slot, 1, OS_EOK, CTT_USB_TRANSFER_STATUS_STALL, 0);
    __DeliverReport(NULL, 0, CTT_USB_TRANSFER_STATUS_STALL);
}

struct RemovalCase {
    const char*  Name;
    void       (*Before)(void);
    void       (*Entry)(void);
    // Waits of the job without a removal.
    unsigned int Waits;
};

// Starts the job and asks for the removal in its wait number waitIndex.
static void
__RunCase(
    _In_ const struct RemovalCase* test,
    _In_ unsigned int              waitIndex,
    _In_ enum DeviceRemoveReason   reason,
    _In_ enum DeviceAnswers        answers)
{
    struct Job* job;
    struct Job* removal;
    int         calls;

    __Reset();
    CHECK(OnLoad() == OS_EOK);
    g_removalAsked = false;
    g_reason = reason;
    g_deviceAnswers = answers;
    g_removalStatus = OS_EUNKNOWN;
    test->Before();

    g_waits = 0;
    job = __StartJob(test->Entry);
    while (g_waits < waitIndex) {
        CHECK(job->State == JOB_FOR_ANSWER);
        __Resume(job);
    }
    CHECK(job->State == JOB_FOR_ANSWER);

    // The removal waits for the job, whatever the job waits for.
    removal = __StartJob(__RemovalJob);
    CHECK(removal->State == JOB_FOR_LOCK && g_removalStatus == OS_EUNKNOWN);
    g_removalAsked = true;
    __RunJobs();

    // A setup that failed leaves no adapter to remove.
    if (test->Entry == __SetupJob && answers == DEVICE_FAILS) {
        CHECK(g_removalStatus == OS_EOK || g_removalStatus == OS_ENOENT);
    } else {
        CHECK(g_removalStatus == OS_EOK);
    }
    CHECK(g_ethernet.Device == NULL && g_ethernet.LockDepth == 0 && g_eventsLockDepth == 0);

    // OS_EOK means that no job sends a request for the device any more.
    calls = g_host.CallCount;
    g_ethernet.QueuesPrepared = false;
    __StartJob(__WorkerJob);
    __RunJobs();
    CHECK(g_host.CallCount == calls);

    if (reason == DeviceRemoveGone) {
        CHECK(g_host.Buffer == NULL);
    }
    OnUnload();
    CHECK(g_poolCleanups == 1);
}

int
main(void)
{
    static const struct RemovalCase cases[] = {
        { "setup",   __NothingRuns,          __SetupJob,   4 },
        { "worker",  __AdapterNeedsRecovery, __WorkerJob,  6 },
        { "prepare", __AdapterIsIdle,        __PrepareJob, 3 },
        { "stop",    __AdapterRuns,          __StopJob,    4 }
    };
    static const enum DeviceRemoveReason reasons[] = { DeviceRemoveGone, DeviceRemoveGoneBusNotStopped };

    g_onHostWait = __OnHostWait;
    g_onLockBusy = __OnLockBusy;
    g_onUnlock = __OnUnlock;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        // Count the waits first, so a new one is not left out below.
        __Reset();
        CHECK(OnLoad() == OS_EOK);
        g_removalAsked = false;
        cases[i].Before();
        g_waits = 0;
        __StartJob(cases[i].Entry);
        __RunJobs();
        if (g_waits != cases[i].Waits) {
            printf("the %s has %u waits, not %u\n", cases[i].Name, g_waits, cases[i].Waits);
        }
        CHECK(g_waits == cases[i].Waits);
        OnUnload();

        for (unsigned int wait = 1; wait <= cases[i].Waits; wait++) {
            for (int reason = 0; reason < 2; reason++) {
                __RunCase(&cases[i], wait, reasons[reason], DEVICE_STILL_ANSWERS);
                __RunCase(&cases[i], wait, reasons[reason], DEVICE_FAILS);
            }
        }
        printf("USB CDC removal during each of the %u waits of the %s passed\n", cases[i].Waits, cases[i].Name);
    }
    __Reset();
    return 0;
}
