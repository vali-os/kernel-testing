// The life of a device in the USB HID driver: production main.c, hid.c and
// functions.c, with the device and the USB calls of hid_setup_test.c. Each
// request runs as a job. A job gives the processor away when the driver waits
// for the USB controller or for another job, as on the one execution unit of a
// driver.
#define HID_REMOVAL_TEST
#include "hid_setup_test.c"
#include "../modules/input/hid-usb/main.c"
#include <ucontext.h>

// From the address sanitizer: the bytes that are allocated now.
size_t __sanitizer_get_current_allocated_bytes(void);

#define TEST_DEVICE     70
#define TEST_STACK_SIZE (256 * 1024)
#define TEST_JOBS       5

enum JobState {
    JOB_UNUSED,
    JOB_READY,
    JOB_FOR_ANSWER, // waits for the USB controller
    JOB_FOR_CHANGE, // waits for g_changed
    JOB_ENDED
};

enum JobKind {
    JOB_REGISTER,
    JOB_REMOVE,
    JOB_UNLOAD,
    JOB_EVENT_LOOP, // the event loop of the module
    JOB_QUEUED      // a job that the driver queued
};

// A message that waits for the event loop.
enum LoopMessage {
    LOOP_NOTHING,
    LOOP_STALL,          // a stall event of the USB controller
    LOOP_REMOVE_REQUEST  // a remove_device request of deviced
};

enum LoopState {
    LOOP_NONE, // the test answers the driver itself
    LOOP_RUNS, // only the event loop reads answers
    LOOP_ENDS
};

struct Job {
    ucontext_t              Context;
    void*                   Stack;
    enum JobState           State;
    enum JobKind            Kind;
    enum DeviceRemoveReason Reason;
    usched_task_fn          Entry;
    void*                   Argument;
    oserr_t                 Result;
};

static ucontext_t   g_scheduler;
static struct Job   g_jobs[TEST_JOBS];
static struct Job*  g_current;
static int          g_locked;
static unsigned int g_answersWaited;
static unsigned int g_cleanups;
static unsigned int g_jobsQueued;
static int          g_failJobQueue;

static enum LoopState          g_loop;
static enum LoopMessage        g_loopMessages[4];
static enum DeviceRemoveReason g_loopReason;
static struct Job*             g_removalJob;

// The list of libds (librt/libds/list.c) is linked in.
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_lock && !g_locked);
    g_locked = 1;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_lock && g_locked);
    g_locked = 0;
}

static void
__SwitchJob(enum JobState state)
{
    // No job may keep the lock while it waits.
    CHECK(g_current != NULL && !g_locked);
    g_current->State = state;
    CHECK(swapcontext(&g_current->Context, &g_scheduler) == 0);
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    CHECK(condition == &g_changed);
    usched_mtx_unlock(mutex);
    __SwitchJob(JOB_FOR_CHANGE);
    usched_mtx_lock(mutex);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    CHECK(condition == &g_changed && g_locked);
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_FOR_CHANGE) {
            g_jobs[i].State = JOB_READY;
        }
    }
}

// A wait for the USB controller. Outside a job the answer comes at once.
static void
__WaitForAnswer(void)
{
    if (g_current != NULL) {
        g_answersWaited++;
        __SwitchJob(JOB_FOR_ANSWER);
    }
}

void
UsbCleanup(void)
{
    // The pool is freed here, so no device may be left.
    CHECK(g_devices.head == NULL);
    g_cleanups++;
}

static struct Job*
__NewJob(enum JobKind kind, enum DeviceRemoveReason reason);

// Queues a job behind the ones that are ready, as the scheduler of libos does.
uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct Job* job;

    if (g_failJobQueue) {
        return UUID_INVALID;
    }
    job = __NewJob(JOB_QUEUED, DeviceRemoveGone);
    job->Entry = entry;
    job->Argument = argument;
    g_jobsQueued++;
    return (uuid_t)(job - &g_jobs[0]) + 1;
}

// The event loop of the module. It handles every message that waits, as after one
// ioset_wait, and then reads the answers. A callback that waits for an answer
// itself never gets one, as no other job reads it.
static void
__EventLoop(void)
{
    while (g_loop == LOOP_RUNS) {
        for (unsigned int i = 0; i < 4; i++) {
            enum LoopMessage message = g_loopMessages[i];

            g_loopMessages[i] = LOOP_NOTHING;
            if (message == LOOP_STALL) {
                g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
            } else if (message == LOOP_REMOVE_REQUEST) {
                g_removalJob = __NewJob(JOB_REMOVE, g_loopReason);
            }
        }
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_FOR_ANSWER) {
                g_jobs[i].State = JOB_READY;
            }
        }
        __SwitchJob(JOB_READY);
    }
}

static void
__JobMain(void)
{
    struct sys_device device;

    switch (g_current->Kind) {
        case JOB_REGISTER:
            memset(&device, 0, sizeof(device));
            device.content_type = SYS_DEVICE_CONTENT_USB;
            device.content.usb.id = TEST_DEVICE;
            device.content.usb.identification.product = "test keyboard";
            device.content.usb.controller_driver_id = 73;
            device.content.usb.configuration_length = sizeof(g_builtConfiguration);
            ctt_driver_register_device_invocation(NULL, &device);
            break;
        case JOB_REMOVE:
            g_current->Result = OnDeviceRemove(TEST_DEVICE, g_current->Reason);
            break;
        case JOB_UNLOAD:
            OnUnload();
            break;
        case JOB_EVENT_LOOP:
            __EventLoop();
            break;
        case JOB_QUEUED:
            g_current->Entry(g_current->Argument, NULL);
            break;
    }
    __SwitchJob(JOB_ENDED);
}

// Lets a job run until it waits or ends.
static void
__Resume(struct Job* job)
{
    g_current = job;
    CHECK(swapcontext(&g_scheduler, &job->Context) == 0);
    g_current = NULL;
}

static struct Job*
__NewJob(enum JobKind kind, enum DeviceRemoveReason reason)
{
    struct Job* job = NULL;

    for (int i = 0; i < TEST_JOBS && job == NULL; i++) {
        if (g_jobs[i].State == JOB_UNUSED) {
            job = &g_jobs[i];
        }
    }
    CHECK(job != NULL);
    job->State = JOB_READY;
    job->Kind = kind;
    job->Reason = reason;
    job->Result = OS_EUNKNOWN;
    job->Stack = malloc(TEST_STACK_SIZE);
    CHECK(job->Stack != NULL && getcontext(&job->Context) == 0);
    job->Context.uc_stack.ss_sp = job->Stack;
    job->Context.uc_stack.ss_size = TEST_STACK_SIZE;
    makecontext(&job->Context, __JobMain, 0);
    return job;
}

// Starts a job and lets it run until it waits or ends.
static struct Job*
__StartJob(enum JobKind kind, enum DeviceRemoveReason reason)
{
    struct Job* job = __NewJob(kind, reason);

    __Resume(job);
    return job;
}

// Frees the jobs. Every one must have ended.
static void
__ClearJobs(void)
{
    for (int i = 0; i < TEST_JOBS; i++) {
        CHECK(g_jobs[i].State == JOB_ENDED || g_jobs[i].State == JOB_UNUSED);
        free(g_jobs[i].Stack);
        g_jobs[i].Stack = NULL;
        g_jobs[i].State = JOB_UNUSED;
    }
}

// Lets every ready job run once, in turn. Returns how many ran.
static unsigned int
__RunReadyJobs(void)
{
    unsigned int ran = 0;

    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_READY) {
            __Resume(&g_jobs[i]);
            ran++;
        }
    }
    return ran;
}

// Answers every wait until all jobs have ended.
static void
__FinishJobs(void)
{
    unsigned int turns = 0;
    int          left = 1;

    while (left) {
        left = 0;
        CHECK(turns++ < 100);
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_READY || g_jobs[i].State == JOB_FOR_ANSWER) {
                __Resume(&g_jobs[i]);
            }
            left |= g_jobs[i].State != JOB_ENDED && g_jobs[i].State != JOB_UNUSED;
        }
    }
    __ClearJobs();
}

// Starts the event loop, which is the only one that reads answers from here on.
static struct Job*
__StartLoop(void)
{
    g_loop = LOOP_RUNS;
    return __StartJob(JOB_EVENT_LOOP, DeviceRemoveGone);
}

// Runs the jobs until only the event loop is left, and ends it. The loop must
// stay ready all the time. A loop that waits never reads the answer it waits for.
static void
__FinishLoop(struct Job* loop)
{
    unsigned int turns = 0;
    int          busy = 1;

    while (busy) {
        CHECK(turns++ < 100);
        CHECK(loop->State == JOB_READY);
        (void)__RunReadyJobs();
        busy = g_loopMessages[0] != LOOP_NOTHING;
        for (int i = 0; i < TEST_JOBS; i++) {
            busy |= &g_jobs[i] != loop && g_jobs[i].State != JOB_ENDED && g_jobs[i].State != JOB_UNUSED;
        }
    }
    g_loop = LOOP_ENDS;
    __Resume(loop);
    g_loop = LOOP_NONE;
    __ClearJobs();
}

static void
__ResetTest(void)
{
    __UseDevice(g_report, sizeof(g_report), HID_SUBCLASS_BOOT, HID_PROTOCOL_KEYBOARD, 8);
    g_eventDevice = TEST_DEVICE;
    g_waitHook = __WaitForAnswer;
    g_queuedTransfers = 0;
    g_subscribes = 0;
    g_unsubscribes = 0;
    g_failQueue = 0;
    g_answersWaited = 0;
    g_cleanups = 0;
    g_jobsQueued = 0;
    g_failJobQueue = 0;
    g_loop = LOOP_NONE;
    memset(g_loopMessages, 0, sizeof(g_loopMessages));
    g_clearResult = USBTRANSFERCODE_SUCCESS;
    g_endpointResult = OS_EOK;
    g_restartResult = OS_EOK;
    g_sent[0] = 0;
    CHECK(g_devices.head == NULL && !g_bufferAllocated);
}

static void
__CheckGone(void)
{
    CHECK(g_devices.head == NULL && HIDDeviceGet(TEST_DEVICE) == NULL);
    CHECK(g_subscribes == g_unsubscribes);
}

static void
__AddReadyDevice(void)
{
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    __FinishJobs();
    CHECK(HIDDeviceGet(TEST_DEVICE) != NULL && HIDDeviceGet(TEST_DEVICE)->RunState == HID_DEVICE_READY);
    CHECK(g_bufferAllocated && g_queuedTransfers == 1 && g_subscribes == 1);
}

static oserr_t
__Remove(enum DeviceRemoveReason reason)
{
    struct Job* job = __StartJob(JOB_REMOVE, reason);
    oserr_t     result;

    __FinishJobs();
    result = job->Result;
    return result;
}

static void
__TestReasons(void)
{
    static const oserr_t dequeueErrors[] = { OS_EBUSY, OS_EUNKNOWN, OS_EPROTOCOL, OS_ENOENT };

    // Gone: the controller has ended the transfer. Nothing is sent.
    __ResetTest();
    __AddReadyDevice();
    g_lineCount = 0;
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
    __CheckGone();
    CHECK(g_dequeues == 0 && !g_bufferAllocated);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 70: the device is gone, the driver let it go") == 1);
    CHECK(g_lineCount == 1);

    // The driver does not know the device any more.
    CHECK(__Remove(DeviceRemoveGone) == OS_ENOENT && g_lineCount == 1);

    // The bus may still write the buffer, so it is never freed.
    __ResetTest();
    __AddReadyDevice();
    CHECK(__Remove(DeviceRemoveGoneBusNotStopped) == OS_EOK);
    __CheckGone();
    CHECK(g_dequeues == 0 && g_bufferAllocated);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG,
          "HID 70: the report buffer is kept, as the USB controller may still write it") == 1);
    g_bufferAllocated = 0;

    // The device is still there.
    __ResetTest();
    __AddReadyDevice();
    CHECK(__Remove(DeviceRemoveLeaving) == OS_EOK);
    __CheckGone();
    CHECK(g_dequeues == 1 && !g_bufferAllocated);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    // A dequeue that fails is logged. Nobody knows whether the controller has
    // stopped, so the buffer is not freed. OS_ENOENT is no proof either.
    for (size_t i = 0; i < sizeof(dequeueErrors) / sizeof(dequeueErrors[0]); i++) {
        __ResetTest();
        __AddReadyDevice();
        g_dequeueResult = dequeueErrors[i];
        CHECK(__Remove(DeviceRemoveLeaving) == OS_EOK);
        g_dequeueResult = OS_EOK;
        __CheckGone();
        CHECK(g_dequeues == 1 && g_bufferAllocated);
        CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 1);
        g_bufferAllocated = 0;
    }
    puts("HID removal: transfer and buffer for each reason, unknown device passed");
}

// A report that arrives while the device leaves is not read.
static void
__TestReportWhileLeaving(void)
{
    struct Job* removal;

    __ResetTest();
    __AddReadyDevice();
    removal = __StartJob(JOB_REMOVE, DeviceRemoveLeaving);
    CHECK(removal->State == JOB_FOR_ANSWER && g_dequeues == 1);
    g_interruptBuffer[2] = 0x04;
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
    CHECK(g_buttonEvents == 0 && g_jobsQueued == 0 && __CountLines(OSSYSLOGLEVEL_WARNING) == 0);
    __FinishJobs();
    CHECK(removal->Result == OS_EOK);
    __CheckGone();

    // An event of a transfer that is gone finds no device.
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    CHECK(g_buttonEvents == 0);
    puts("HID removal: a report of a leaving device is ignored passed");
}

// A removal in each wait of the setup. The setup job tears the device down, and
// the removal answers after that. fail lets the transfer be refused, as for a
// device that the controller does not know any more.
static void
__TestRemoveDuringSetup(int fail)
{
    unsigned int waits;

    __ResetTest();
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    __FinishJobs();
    waits = g_answersWaited;
    CHECK(waits >= 6 && __Remove(DeviceRemoveGone) == OS_EOK);

    for (unsigned int stop = 1; stop <= waits; stop++) {
        struct Job* setup;
        struct Job* removal;

        __ResetTest();
        setup = __StartJob(JOB_REGISTER, DeviceRemoveGone);
        while (g_answersWaited < stop) {
            __Resume(setup);
        }
        CHECK(setup->State == JOB_FOR_ANSWER);
        CHECK(HIDDeviceGet(TEST_DEVICE) != NULL && HIDDeviceGet(TEST_DEVICE)->RunState == HID_DEVICE_STARTING);

        removal = __StartJob(JOB_REMOVE, DeviceRemoveGone);
        CHECK(removal->State == JOB_FOR_CHANGE);
        g_failQueue = fail;
        while (setup->State != JOB_ENDED) {
            CHECK(removal->State != JOB_ENDED);
            __Resume(setup);
        }
        __FinishJobs();
        CHECK(removal->Result == OS_EOK && g_dequeues == 0 && !g_bufferAllocated);
        __CheckGone();
        // Only a removal in the last wait finds a transfer that is started.
        CHECK(g_queuedTransfers == (stop == waits && !fail ? 1U : 0U));
        CHECK(__CountLine(OSSYSLOGLEVEL_ERROR,
              "ctt_driver_register_device_invocation failed to create HID device") == 0);
    }
    printf("HID removal: a removal in each of %u waits of the setup, transfer %s passed\n",
           waits, fail ? "refused" : "accepted");
}

// The reason of a removal during the setup decides about the buffer.
static void
__TestRemoveDuringSetupReason(void)
{
    struct Job* setup;
    struct Job* removal;

    __ResetTest();
    setup = __StartJob(JOB_REGISTER, DeviceRemoveGone);
    while (!g_bufferAllocated) {
        __Resume(setup);
    }
    removal = __StartJob(JOB_REMOVE, DeviceRemoveGoneBusNotStopped);
    __FinishJobs();
    CHECK(removal->Result == OS_EOK && g_queuedTransfers == 1 && g_dequeues == 0 && g_bufferAllocated);
    __CheckGone();
    g_bufferAllocated = 0;
    puts("HID removal: a buffer is kept when the bus was not stopped during the setup passed");
}

// A setup that fails without a removal leaves nothing behind, and does not end
// the events of the other devices.
static void
__TestFailedSetup(void)
{
    __ResetTest();
    // Another device of the driver gets events from the same controller.
    __SubscribeToController(73);
    CHECK(g_subscribes == 1);
    g_failConfiguration = 1;
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_unsubscribes == 0);
    __UnsubscribeToController(73);
    __CheckGone();
    CHECK(g_subscribes == 1 && g_dequeues == 0 && !g_bufferAllocated);
    CHECK(__CountLine(OSSYSLOGLEVEL_ERROR,
          "ctt_driver_register_device_invocation failed to create HID device") == 1);
    CHECK(__Remove(DeviceRemoveGone) == OS_ENOENT);

    __ResetTest();
    g_failQueue = 1;
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    __FinishJobs();
    __CheckGone();
    CHECK(g_subscribes == 1 && g_dequeues == 0 && !g_bufferAllocated);
    puts("HID removal: a failed setup leaves nothing behind passed");
}

// The same device sent twice, also while its setup still runs.
static void
__TestRegisterTwice(void)
{
    HIDDevice_t* device;

    __ResetTest();
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    device = HIDDeviceGet(TEST_DEVICE);
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    CHECK(__CountLine(OSSYSLOGLEVEL_WARNING, "HID 70: the driver has this device already") == 1);
    __FinishJobs();
    CHECK(g_devices.count == 1 && HIDDeviceGet(TEST_DEVICE) == device && g_queuedTransfers == 1);
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
    __CheckGone();
    puts("HID removal: a second registration of a device is refused passed");
}

// The unload waits for a setup and for a removal before the pool is freed.
static void
__TestUnload(void)
{
    struct Job* job;

    __ResetTest();
    __AddReadyDevice();
    (void)__StartJob(JOB_UNLOAD, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_cleanups == 1 && g_dequeues == 1 && !g_bufferAllocated);
    __CheckGone();

    __ResetTest();
    __AddReadyDevice();
    job = __StartJob(JOB_REMOVE, DeviceRemoveLeaving);
    (void)__StartJob(JOB_UNLOAD, DeviceRemoveGone);
    CHECK(g_cleanups == 0);
    __FinishJobs();
    CHECK(g_cleanups == 1 && g_dequeues == 1 && job->Result == OS_EOK);
    __CheckGone();

    __ResetTest();
    (void)__StartJob(JOB_REGISTER, DeviceRemoveGone);
    (void)__StartJob(JOB_UNLOAD, DeviceRemoveGone);
    CHECK(g_cleanups == 0);
    __FinishJobs();
    CHECK(g_cleanups == 1);
    __CheckGone();
    puts("HID removal: the unload waits for a setup and a removal passed");
}

// The pool of the test has one buffer, so a pull that loses it fails the next
// setup. A pull must also give every other allocation back.
static void
__TestManyPulls(void)
{
    size_t allocated = 0;

    __ResetTest();
    for (unsigned int i = 0; i < 12; i++) {
        if (i == 1) {
            allocated = __sanitizer_get_current_allocated_bytes();
        }
        g_queuedTransfers = g_subscribes = g_unsubscribes = 0;
        g_lineCount = 0;
        __AddReadyDevice();
        CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
        __CheckGone();
    }
    CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
    puts("HID removal: twelve pulls on one pool passed");
}

// A ready device whose recovery has sent its first requests, as many as sent. The
// recovery then waits for the answer to the last one. With sent 0 its job is
// queued and has not run.
static HIDDevice_t*
__StallDevice(size_t sent, struct Job** recoveryOut)
{
    HIDDevice_t* device;

    __ResetTest();
    __AddReadyDevice();
    device = HIDDeviceGet(TEST_DEVICE);
    g_sent[0] = 0;
    g_lineCount = 0;
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
    CHECK(g_jobsQueued == 1 && g_sent[0] == 0 && device->Recovery == HID_RECOVERY_QUEUED);
    *recoveryOut = &g_jobs[0];
    CHECK((*recoveryOut)->Kind == JOB_QUEUED && (*recoveryOut)->State == JOB_READY);
    while (strlen(g_sent) < sent) {
        __Resume(*recoveryOut);
        CHECK(device->Recovery == HID_RECOVERY_RUNNING && (*recoveryOut)->State == JOB_FOR_ANSWER);
    }
    return device;
}

// A recovery that completes. Its answers are read only by the event loop, which
// must go on while the recovery waits.
static void
__TestRecovery(void)
{
    HIDDevice_t* device;
    struct Job*  loop;

    __ResetTest();
    __AddReadyDevice();
    device = HIDDeviceGet(TEST_DEVICE);
    for (unsigned int i = 1; i <= 2; i++) {
        g_sent[0] = 0;
        loop = __StartLoop();
        g_loopMessages[0] = LOOP_STALL;
        __FinishLoop(loop);
        CHECK(strcmp(g_sent, "CEP") == 0 && g_jobsQueued == i);
        CHECK(device->Recovery == HID_RECOVERY_IDLE && device->RunState == HID_DEVICE_READY);
        CHECK(__CountLines(OSSYSLOGLEVEL_ERROR) == 0);
    }

    // The device goes on reporting, and can be removed.
    g_interruptBuffer[2] = 0x04;
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
    CHECK(g_buttonEvents == 1 && g_keys[0] == VK_A);
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
    __CheckGone();
    puts("HID recovery: three requests in order, answered by the event loop, for each stall passed");
}

// The event loop reads a removal and then a stall event in one round. The removal
// has its own job by then. The recovery must not use the device after it.
static void
__TestRemovalBeforeStall(void)
{
    struct Job* loop;

    __ResetTest();
    __AddReadyDevice();
    g_sent[0] = 0;
    loop = __StartLoop();
    g_loopReason = DeviceRemoveGone;
    g_loopMessages[0] = LOOP_REMOVE_REQUEST;
    g_loopMessages[1] = LOOP_STALL;
    CHECK(__RunReadyJobs() != 0);
    CHECK(g_jobsQueued == 1 && g_removalJob != NULL);
    while (g_removalJob->State != JOB_ENDED) {
        CHECK(loop->State == JOB_READY && __RunReadyJobs() != 0);
    }
    CHECK(g_removalJob->Result == OS_EOK && g_devices.head == NULL);
    __FinishLoop(loop);
    CHECK(g_dequeues == 0 && !g_bufferAllocated);
    __CheckGone();
    puts("HID recovery: a removal that was read just before the stall event passed");
}

// A removal while the recovery is queued, and in each of its three waits, for each
// reason. The removal ends after the recovery, and the recovery sends nothing more.
static void
__TestRemoveDuringRecovery(void)
{
    for (size_t sent = 0; sent <= 3; sent++) {
        for (unsigned int reason = DeviceRemoveGone; reason <= DeviceRemoveLeaving; reason++) {
            struct Job*  recovery;
            struct Job*  removal;
            HIDDevice_t* device = __StallDevice(sent, &recovery);

            removal = __StartJob(JOB_REMOVE, (enum DeviceRemoveReason)reason);
            CHECK(removal->State == JOB_FOR_CHANGE && device->RunState == HID_DEVICE_LEAVING);
            CHECK(g_bufferAllocated && g_dequeues == 0 && HIDDeviceGet(TEST_DEVICE) == device);

            // The device is gone, so the requests fail. That is no error now.
            g_clearResult = USBTRANSFERCODE_NORESPONSE;
            g_endpointResult = OS_ENOENT;
            g_restartResult = OS_ENOENT;
            if (sent == 1 && reason == DeviceRemoveLeaving) {
                // This device still answers.
                g_clearResult = USBTRANSFERCODE_SUCCESS;
            }
            __Resume(recovery);
            CHECK(recovery->State == JOB_ENDED && strlen(g_sent) == sent);
            CHECK(removal->State == JOB_READY);
            __FinishJobs();
            CHECK(removal->Result == OS_EOK && strlen(g_sent) == sent);
            CHECK(g_dequeues == (reason == DeviceRemoveLeaving ? 1U : 0U));
            CHECK(g_bufferAllocated == (reason == DeviceRemoveGoneBusNotStopped));
            CHECK(__CountLines(OSSYSLOGLEVEL_ERROR) == 0);
            g_bufferAllocated = 0;
            __CheckGone();
        }
    }
    puts("HID recovery: a removal before the recovery and in each of its waits, for each reason passed");
}

static void
__TestUnloadDuringRecovery(void)
{
    for (size_t sent = 0; sent <= 3; sent++) {
        struct Job* recovery;
        struct Job* unload;

        (void)__StallDevice(sent, &recovery);
        unload = __StartJob(JOB_UNLOAD, DeviceRemoveGone);
        CHECK(unload->State == JOB_FOR_CHANGE && g_cleanups == 0 && g_dequeues == 0);
        __FinishJobs();
        CHECK(g_cleanups == 1 && g_dequeues == 1 && strlen(g_sent) == sent && !g_bufferAllocated);
        __CheckGone();
    }
    puts("HID recovery: the unload waits for a recovery passed");
}

static void
__SendStall(void)
{
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
}

// One or two more stalls while the recovery is queued, and in each of its three
// waits. The queued job clears them too. The running one runs once more, also for
// two stalls.
static void
__TestStallDuringRecovery(void)
{
    for (size_t sent = 0; sent <= 3; sent++) {
        for (unsigned int stalls = 1; stalls <= 2; stalls++) {
            struct Job*  recovery;
            HIDDevice_t* device = __StallDevice(sent, &recovery);

            for (unsigned int i = 0; i < stalls; i++) {
                __SendStall();
            }
            CHECK(g_jobsQueued == 1);
            CHECK(device->Recovery == (sent == 0 ? HID_RECOVERY_QUEUED : HID_RECOVERY_STALLED_AGAIN));
            __FinishJobs();
            CHECK(strcmp(g_sent, sent == 0 ? "CEP" : "CEPCEP") == 0 && g_jobsQueued == 1);
            CHECK(device->Recovery == HID_RECOVERY_IDLE && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);
            CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
            __CheckGone();
        }
    }
    puts("HID recovery: a stall during a recovery leads to one more run passed");
}

// A removal with another stall marked, for each reason. The job ends without
// another request.
static void
__TestRemoveAfterSecondStall(void)
{
    for (size_t sent = 1; sent <= 3; sent++) {
        for (unsigned int reason = DeviceRemoveGone; reason <= DeviceRemoveLeaving; reason++) {
            struct Job*  recovery;
            struct Job*  removal;
            HIDDevice_t* device = __StallDevice(sent, &recovery);

            __SendStall();
            removal = __StartJob(JOB_REMOVE, (enum DeviceRemoveReason)reason);
            CHECK(removal->State == JOB_FOR_CHANGE && device->Recovery == HID_RECOVERY_STALLED_AGAIN);
            __Resume(recovery);
            CHECK(recovery->State == JOB_ENDED && removal->State == JOB_READY);
            __FinishJobs();
            CHECK(removal->Result == OS_EOK && strlen(g_sent) == sent && g_jobsQueued == 1);
            CHECK(g_bufferAllocated == (reason == DeviceRemoveGoneBusNotStopped));
            g_bufferAllocated = 0;
            __CheckGone();
        }
    }
    puts("HID recovery: a removal with another stall marked passed");
}

// A device that stalls again and again. The one job goes on, the event loop never
// waits, and a removal ends the job at its next answer.
static void
__TestEndlessStalls(void)
{
    struct Job*  loop;
    unsigned int requests = 0;

    __ResetTest();
    __AddReadyDevice();
    loop = __StartLoop();
    for (unsigned int i = 0; i < 60; i++) {
        g_sent[0] = 0;
        g_loopMessages[0] = LOOP_STALL;
        CHECK(loop->State == JOB_READY && __RunReadyJobs() != 0);
        CHECK(strlen(g_sent) <= 1 && g_jobsQueued == 1);
        requests += (unsigned int)strlen(g_sent);
    }
    CHECK(requests >= 50);

    // The removal is read behind one more stall. The recovery gets its answer and
    // may send one request before the job of the removal runs.
    g_sent[0] = 0;
    g_loopReason = DeviceRemoveGone;
    g_loopMessages[0] = LOOP_STALL;
    g_loopMessages[1] = LOOP_REMOVE_REQUEST;
    CHECK(__RunReadyJobs() != 0 && g_removalJob != NULL);
    __FinishLoop(loop);
    CHECK(strlen(g_sent) <= 1 && g_jobsQueued == 1 && !g_bufferAllocated);
    __CheckGone();
    puts("HID recovery: a device that stalls in every run can be removed passed");
}

// A stall of a device that is set up or leaves starts no job.
static void
__TestStallWithoutRecovery(void)
{
    struct Job* job;

    // The transfer of a device that is still set up has no ID yet, so the test
    // gives it one.
    __ResetTest();
    job = __StartJob(JOB_REGISTER, DeviceRemoveGone);
    HIDDeviceGet(TEST_DEVICE)->TransferId = 33;
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
    CHECK(g_jobsQueued == 0 && HIDDeviceGet(TEST_DEVICE)->Recovery == HID_RECOVERY_IDLE);
    HIDDeviceGet(TEST_DEVICE)->TransferId = UUID_INVALID;
    __FinishJobs();

    // The dequeue of a device that leaves waits.
    job = __StartJob(JOB_REMOVE, DeviceRemoveLeaving);
    CHECK(job->State == JOB_FOR_ANSWER);
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
    CHECK(g_jobsQueued == 0);
    __FinishJobs();
    __CheckGone();
    puts("HID recovery: none for a device that starts or leaves passed");
}

static void
__TestRecoveryNotQueued(void)
{
    HIDDevice_t* device;

    __ResetTest();
    __AddReadyDevice();
    device = HIDDeviceGet(TEST_DEVICE);
    g_failJobQueue = 1;
    g_usbhostEvents.transfer_status(NULL, NULL, 33, CTT_USB_TRANSFER_STATUS_STALL, 0);
    CHECK(__CountLine(OSSYSLOGLEVEL_ERROR,
          "HID 70: the job that clears the stall of the interrupt endpoint could not be queued") == 1);
    CHECK(g_jobsQueued == 0 && device->Recovery == HID_RECOVERY_IDLE);

    // Nothing waits for the job that is not there.
    CHECK(__Remove(DeviceRemoveGone) == OS_EOK);
    __CheckGone();
    puts("HID recovery: a job that could not be queued passed");
}

int
main(void)
{
    __TestReasons();
    __TestReportWhileLeaving();
    __TestRemoveDuringSetup(0);
    __TestRemoveDuringSetup(1);
    __TestRemoveDuringSetupReason();
    __TestFailedSetup();
    __TestRegisterTwice();
    __TestUnload();
    __TestManyPulls();
    __TestRecovery();
    __TestRemovalBeforeStall();
    __TestRemoveDuringRecovery();
    __TestUnloadDuringRecovery();
    __TestStallDuringRecovery();
    __TestRemoveAfterSecondStall();
    __TestEndlessStalls();
    __TestStallWithoutRecovery();
    __TestRecoveryNotQueued();
    return 0;
}
