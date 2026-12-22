/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the session handles of the bcm-display module
 * (session_handle.c) and of the handle service it shares with the V3D module
 * (modules/graphics/session-handle), stages 2 and 4 of
 * docs/display-session-end-design.md. They compile the files unchanged
 * against the stand-ins of module_host.c, which answer for the kernel's
 * handle service calls as kernel/handles/provider.c and grants.c do.
 *
 * Cases:
 * - The start makes the cleanup queue, the registration with that queue and
 *   the cleanup job, in that order. Each failure is logged and undoes the
 *   earlier steps in reverse order.
 * - service.c gives display-common the calls of session_handle.c.
 * - Create makes a resource of the registration and a single-use token of
 *   it for the caller's group, and then closes the module's own reference,
 *   so the token alone holds the resource. A principal a token cannot name
 *   is refused without a call. Each failure leaves nothing that holds the
 *   resource. Revoke revokes the token.
 * - The kernel's view of a session: the client imports the token, the
 *   module's revoke of the used token changes nothing, and the client's end
 *   queues the resource.
 * - The cleanup job reads the IDs in batches until a read gives none, also
 *   when there are more than one batch holds, takes the module lock for
 *   each batch and never waits with it held or without an asynchronous
 *   context. An empty wakeup costs one empty read. A failed read or wait is
 *   logged and does not end the job. OS_EBUSY of display-common (the
 *   client's last list is not taken yet) is logged as a notice of what
 *   happens next, any answer other than OS_EOK and OS_ENOENT as an error.
 * - A close while the job runs does nothing.
 * - The stop ends the job through its queue, also when it waits, and no ID
 *   that comes after the stop reaches display-common. The close destroys
 *   the registration before the queue, and the closed registration frees
 *   its queued IDs.
 *
 * What the host cannot show: the order of the unload in main.c (join, then
 * close, then the display service stop), as main.c is not built here, and
 * whether the kernel's queue wait wakes for a post of the registration. Both
 * are read in the code and shown by the board runs.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "module_host.h"

// The group of the client in these tests.
#define __CLIENT_GROUP 41U

static void
__SetUp(struct BcmDisplayDevice* device)
{
    ModuleHostReset(device);
    ModuleHostRenderReset(device);
}

static void
__StartHandles(struct BcmDisplayDevice* device)
{
    uuid_t job = UUID_INVALID;

    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplaySessionHandlesStart(device, &job) == OS_EOK);
    usched_mtx_unlock(device->ModuleLock);
    assert(job != UUID_INVALID);
    assert(device->SessionHandles.State == SessionHandleServiceRunning);
}

static void
__StopHandles(struct BcmDisplayDevice* device)
{
    usched_mtx_lock(device->ModuleLock);
    SessionHandleServiceStop(&device->SessionHandles);
    usched_mtx_unlock(device->ModuleLock);
}

/** The resource of the last OSHandleCreate. */
static struct ModuleHostResource*
__LastResource(void)
{
    uint32_t count;

    return ModuleHostFindResource((uuid_t)ModuleHostEvents(&count)[ModuleHostFindLast(HostHandleCreate)].Value);
}

/** Starts the display service and the handle service of a test device. */
static void
__SetUpServing(struct BcmDisplayDevice* device)
{
    __SetUp(device);
    assert(BcmDisplayBcm2711Create(&(struct BcmDisplayHwConfig) { 0 }, &device->Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    __StartHandles(device);
}

static void
__TestStart(void)
{
    struct BcmDisplayDevice device;
    uuid_t                  job = UUID_INVALID;
    int                     queue;
    int                     registration;
    int                     queued;

    __SetUp(&device);
    __StartHandles(&device);
    queue = ModuleHostFind(HostQueueCreate, 0);
    registration = ModuleHostFind(HostRegister, 0);
    queued = ModuleHostFind(HostJobQueue, 0);
    assert(queue >= 0 && queue < registration && registration < queued);
    assert(ModuleHostQueueState() == HostObjectLive && ModuleHostRegistrationState() == HostObjectLive);
    ModuleHostDestroy(&device);

    // The queue cannot be made: nothing else is tried.
    __SetUp(&device);
    ModuleHostFailCall(HostQueueCreate, 1, OS_EOOM);
    usched_mtx_lock(device.ModuleLock);
    assert(BcmDisplaySessionHandlesStart(&device, &job) == OS_EOOM);
    usched_mtx_unlock(device.ModuleLock);
    assert(ModuleHostCount(HostRegister, false, 0) == 0 && ModuleHostCount(HostJobQueue, false, 0) == 0);
    assert(device.SessionHandles.State == SessionHandleServiceNone);
    assert(ModuleHostLogContains("creating the cleanup queue of the session handles failed") == 1);
    ModuleHostDestroy(&device);

    // The registration fails: the queue goes again.
    __SetUp(&device);
    ModuleHostFailCall(HostRegister, 1, OS_EPERMISSIONS);
    usched_mtx_lock(device.ModuleLock);
    assert(BcmDisplaySessionHandlesStart(&device, &job) == OS_EPERMISSIONS);
    usched_mtx_unlock(device.ModuleLock);
    assert(ModuleHostQueueState() == HostObjectDestroyed && ModuleHostCount(HostJobQueue, false, 0) == 0);
    assert(device.SessionHandles.State == SessionHandleServiceNone);
    assert(ModuleHostLogContains("registering as the handle service of the session handles failed") == 1);
    ModuleHostDestroy(&device);

    // The job cannot be queued: the registration goes, then the queue.
    __SetUp(&device);
    ModuleHostFailCall(HostJobQueue, 1, OS_EOOM);
    usched_mtx_lock(device.ModuleLock);
    assert(BcmDisplaySessionHandlesStart(&device, &job) == OS_EOOM);
    usched_mtx_unlock(device.ModuleLock);
    assert(ModuleHostRegistrationState() == HostObjectDestroyed && ModuleHostQueueState() == HostObjectDestroyed);
    assert(ModuleHostFind(HostRegistrationDestroy, 0) < ModuleHostFind(HostQueueDestroy, 0));
    assert(device.SessionHandles.State == SessionHandleServiceNone);
    assert(ModuleHostLogContains("queueing the cleanup job of the session handles failed") == 1);

    // A stop or close of a handle service that never started does nothing.
    __StopHandles(&device);
    SessionHandleServiceClose(&device.SessionHandles);
    assert(ModuleHostCount(HostQueuePost, false, 0) == 0);
    assert(device.SessionHandles.State == SessionHandleServiceNone);
    ModuleHostDestroy(&device);
}

static void
__TestServiceGivesCalls(void)
{
    struct BcmDisplayDevice               device;
    const struct DisplaySessionHandleOps* handles;
    struct DisplaySessionHandleOps        expected;

    __SetUp(&device);
    assert(BcmDisplayBcm2711Create(&(struct BcmDisplayHwConfig) { 0 }, &device.Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(&device, 1U) == OS_EOK);
    handles = ModuleHostDisplayHandles();
    expected = BcmDisplaySessionHandleCalls(&device);
    assert(handles->Create == expected.Create && handles->Revoke == expected.Revoke);
    assert(handles->Context == &device);
    ModuleHostDestroy(&device);
}

static void
__TestCreate(void)
{
    struct BcmDisplayDevice        device;
    struct DisplaySessionHandleOps calls;
    struct DisplaySessionHandle    handle;
    struct ModuleHostResource*     resource;
    int                            token;
    int                            release;

    __SetUp(&device);
    __StartHandles(&device);
    calls = BcmDisplaySessionHandleCalls(&device);

    // The token is made from the module's reference, and that reference is
    // closed after it, so only the token holds the resource.
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EOK);
    resource = ModuleHostFindResource(handle.ResourceId);
    assert(resource != NULL && resource->Module == HostReferenceNone && resource->Token == HostTokenActive);
    assert(resource->State == HostResourceLive);
    token = ModuleHostFind(HostTokenCreate, 0);
    release = ModuleHostFind(HostHandleRelease, 0);
    assert(token >= 0 && token < release);
    assert(handle.Token.ExportGlobalHandleID == resource->TokenValue.ExportGlobalHandleID);
    assert(handle.Token.Options.ResourceType == GrantTokenResourceTypeProvider);
    assert(handle.Token.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(handle.Token.Options.TargetGlobalHandleID == __CLIENT_GROUP);
    assert(handle.Token.Options.Flags == GrantTokenFlagsSingleUse);
    assert(ModuleHostPendingCleanups() == 0);

    // The client imports it, once and only for its own group.
    assert(ModuleHostClientImport(&handle.Token, __CLIENT_GROUP + 1) == OS_EPERMISSIONS);
    assert(ModuleHostClientImport(&handle.Token, __CLIENT_GROUP) == OS_EOK);
    assert(ModuleHostClientImport(&handle.Token, __CLIENT_GROUP) == OS_ECANCELLED);

    // The revoke of the used token changes nothing for the client, and a
    // second revoke finds no token.
    assert(calls.Revoke(calls.Context, &handle) == OS_EOK);
    assert(resource->Client == HostReferenceHeld && resource->State == HostResourceLive);
    assert(calls.Revoke(calls.Context, &handle) == OS_ENOENT);

    // The end of the client queues the resource and posts the queue.
    ModuleHostClientRelease(handle.ResourceId);
    assert(resource->State == HostResourceQueued && ModuleHostPendingCleanups() == 1);
    assert(ModuleHostQueuePosted());

    // A token never imported: its revoke lets go of the resource.
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EOK);
    resource = ModuleHostFindResource(handle.ResourceId);
    assert(calls.Revoke(calls.Context, &handle) == OS_EOK);
    assert(resource->State == HostResourceQueued && ModuleHostPendingCleanups() == 2);
    assert(ModuleHostClientImport(&handle.Token, __CLIENT_GROUP) == OS_EINVALPARAMS);

    // A failing revoke answers with its error.
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EOK);
    ModuleHostFailCall(HostTokenRevoke, ModuleHostCount(HostTokenRevoke, false, 0) + 1, OS_EUNKNOWN);
    assert(calls.Revoke(calls.Context, &handle) == OS_EUNKNOWN);
    assert(ModuleHostFindResource(handle.ResourceId)->Token == HostTokenActive);
    ModuleHostDestroy(&device);
}

static void
__TestCreateFailures(void)
{
    struct BcmDisplayDevice        device;
    struct DisplaySessionHandleOps calls;
    struct DisplaySessionHandle    handle;
    struct ModuleHostResource*     resource;
    uint32_t                       creates;
    uint32_t                       releases;

    __SetUp(&device);
    __StartHandles(&device);
    calls = BcmDisplaySessionHandleCalls(&device);

    // A principal a token cannot name makes no call.
    creates = ModuleHostCount(HostHandleCreate, false, 0);
    assert(calls.Create(calls.Context, (uint64_t)UINT32_MAX + 1U, &handle) == OS_EPERMISSIONS);
    assert(calls.Create(calls.Context, 0, &handle) == OS_EPERMISSIONS);
    assert(ModuleHostCount(HostHandleCreate, false, 0) == creates);
    assert(ModuleHostLogContains("cannot be named by a session token") == 2);

    // The resource cannot be made.
    ModuleHostFailCall(HostHandleCreate, creates + 1, OS_EOOM);
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EOOM);
    assert(ModuleHostLogContains("creating a session handle failed") == 1);

    // The token cannot be made: the module's reference is closed, so the
    // resource ends and its ID names no session.
    ModuleHostFailCall(HostTokenCreate, 1, OS_EOOM);
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EOOM);
    resource = __LastResource();
    assert(resource != NULL && resource->Module == HostReferenceNone && resource->State == HostResourceQueued);
    assert(ModuleHostLogContains("creating the token of session handle") == 1);

    // The module's reference cannot be closed: the token is revoked, so no
    // client can import a handle of a failed open.
    releases = ModuleHostCount(HostHandleRelease, false, 0);
    ModuleHostFailCall(HostHandleRelease, releases + 1, OS_EBUSY);
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EBUSY);
    resource = __LastResource();
    assert(resource->Token == HostTokenGone && resource->Module == HostReferenceHeld);
    assert(ModuleHostLogContains("closing the module's reference of session handle") == 1);

    // After the stop no handle is made.
    __StopHandles(&device);
    creates = ModuleHostCount(HostHandleCreate, false, 0);
    assert(calls.Create(calls.Context, __CLIENT_GROUP, &handle) == OS_EBUSY);
    assert(ModuleHostCount(HostHandleCreate, false, 0) == creates);
    ModuleHostDestroy(&device);
}

/**
 * Twenty clients ended. The job reads them in batches of
 * SESSION_HANDLE_CLEANUP_BATCH until a read gives none, gives each ID to
 * display-common once under the module lock, in order, and waits without a
 * lock.
 */
static void
__TestBatches(void)
{
    struct BcmDisplayDevice       device;
    const struct ModuleHostEvent* events;
    uint32_t                      count;
    uint32_t                      reads = 0;
    uint32_t                      ended = 0;
    uuid_t                        first;

    __SetUpServing(&device);
    first = ModuleHostEndClients(20);
    assert(ModuleHostQueuePosted());
    ModuleHostSetHandleClosedAnswer(OS_ENOENT);

    assert(SessionHandleServiceNext(&device.SessionHandles));
    events = ModuleHostEvents(&count);
    for (uint32_t i = 0; i < count; i++) {
        if (events[i].Call == HostReadCleanup) {
            assert(events[i].Value == (reads == 0 ? SESSION_HANDLE_CLEANUP_BATCH : reads == 1 ? 4U : 0U));
            reads++;
        } else if (events[i].Call == HostSessionHandleClosed) {
            assert(events[i].Value == first + ended);
            ended++;
        }
    }
    assert(reads == 3 && ended == 20);
    assert(ModuleHostPendingCleanups() == 0);
    assert(ModuleHostHandleFaults() == 0 && device.ModuleLock->references == 0);

    // OS_ENOENT is the normal answer for a client that closed first.
    assert(ModuleHostLogContains("ending the session of closed handle") == 0);

    // The partial first read left a wakeup on the queue with no ID behind
    // it any more. It costs one empty read.
    assert(ModuleHostQueuePosted());
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostReadCleanup, false, 0) == 4 && ModuleHostCount(HostSessionHandleClosed, false, 0) == 20);
    ModuleHostDestroy(&device);
}

/**
 * A wakeup with no ID behind it costs one empty read. A failed read is
 * logged, ends the round and leaves the IDs for the next one, which the
 * kernel posts. A failed wait is logged and the job sleeps a period. An
 * interrupted wait is no fault. Another error of display-common is logged.
 */
static void
__TestEdges(void)
{
    struct BcmDisplayDevice device;

    __SetUpServing(&device);
    ModuleHostPostQueue();
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostReadCleanup, false, 0) == 1 && ModuleHostCount(HostSessionHandleClosed, false, 0) == 0);

    (void)ModuleHostEndClients(2);
    ModuleHostFailCall(HostReadCleanup, 2, OS_EOOM);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 0 && ModuleHostPendingCleanups() == 2);
    assert(ModuleHostLogContains("reading the closed session handles failed") == 1);
    assert(ModuleHostQueuePosted());
    ModuleHostSetHandleClosedAnswer(OS_EDEVFAULT);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 2 && ModuleHostPendingCleanups() == 0);
    assert(ModuleHostLogContains("ending the session of closed handle") == 2);

    ModuleHostFailCall(HostQueueWait, ModuleHostCount(HostQueueWait, false, 0) + 1, OS_EUNKNOWN);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostLogContains("waiting on the cleanup queue of the session handles failed") == 1);
    assert(ModuleHostSleeps() == 1);
    ModuleHostFailCall(HostQueueWait, ModuleHostCount(HostQueueWait, false, 0) + 1, OS_EINTERRUPTED);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostLogContains("waiting on the cleanup queue of the session handles failed") == 1);
    assert(ModuleHostSleeps() == 1);

    // The client's last list is not taken yet: display-common keeps the
    // session closing and its collect ends it later
    // (testing/graphics/display/handles_test.c, __TestClosingSession). The
    // module logs that at a lower level and no error.
    ModuleHostSetHandleClosedAnswer(OS_EBUSY);
    (void)ModuleHostEndClients(1);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostLogContains("waits for the scaler to take its last list, a later worker step ends it") == 1);
    assert(ModuleHostLogContains("ending the session of closed handle") == 2);

    // The job still works after all of that.
    ModuleHostSetHandleClosedAnswer(OS_EOK);
    (void)ModuleHostEndClients(1);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 4);
    assert(ModuleHostHandleFaults() == 0);
    ModuleHostDestroy(&device);
}

// The ID of the client that ends while the unload starts.
static uuid_t g_lateClient;

static void
__StopDuringWait(void* context)
{
    struct BcmDisplayDevice* device = context;

    // A client ends just as the unload starts: its ID must not reach
    // display-common, as the stop of the display service ends its session.
    g_lateClient = ModuleHostEndClients(1);
    __StopHandles(device);
}

/**
 * The stop wakes the job through its queue while the job waits, and the job
 * ends without reading. The close destroys the registration before the
 * queue, and the registration's queued IDs are freed.
 */
static void
__TestStop(void)
{
    struct BcmDisplayDevice       device;
    const struct ModuleHostEvent* events;
    uint32_t                      count;

    __SetUpServing(&device);

    // A close while the job runs would take the registration and the queue
    // from under it: it does nothing.
    SessionHandleServiceClose(&device.SessionHandles);
    assert(device.SessionHandles.State == SessionHandleServiceRunning);
    assert(ModuleHostRegistrationState() == HostObjectLive && ModuleHostQueueState() == HostObjectLive);
    assert(ModuleHostCount(HostRegistrationDestroy, false, 0) == 0 && ModuleHostCount(HostQueueDestroy, false, 0) == 0);

    ModuleHostDuringQueueWait(__StopDuringWait, &device);
    SessionHandleCleanupJob(&device.SessionHandles, NULL);
    assert(device.SessionHandles.State == SessionHandleServiceStopping);
    events = ModuleHostEvents(&count);
    assert(ModuleHostCount(HostQueuePost, false, 0) == 1);
    assert(events[ModuleHostFind(HostQueuePost, 0)].Value == device.SessionHandles.Registration.ID);
    assert(ModuleHostCount(HostReadCleanup, false, 0) == 0);
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 0);
    assert(ModuleHostHandleFaults() == 0);

    SessionHandleServiceClose(&device.SessionHandles);
    assert(ModuleHostFind(HostRegistrationDestroy, 0) < ModuleHostFind(HostQueueDestroy, 0));
    assert(ModuleHostRegistrationState() == HostObjectDestroyed && ModuleHostQueueState() == HostObjectDestroyed);
    assert(ModuleHostFindResource(g_lateClient)->State == HostResourceFreed && ModuleHostPendingCleanups() == 0);
    assert(device.SessionHandles.State == SessionHandleServiceClosed);

    // A second stop or close does nothing.
    __StopHandles(&device);
    SessionHandleServiceClose(&device.SessionHandles);
    assert(ModuleHostCount(HostQueuePost, false, 0) == 1 && ModuleHostCount(HostRegistrationDestroy, false, 0) == 1);
    ModuleHostDestroy(&device);
}

/**
 * A stop before the job waits leaves the wakeup on the queue, so the job's
 * next wait returns at once and the job ends.
 */
static void
__TestStopBeforeWait(void)
{
    struct BcmDisplayDevice device;

    __SetUpServing(&device);
    __StopHandles(&device);
    assert(ModuleHostQueuePosted());
    SessionHandleCleanupJob(&device.SessionHandles, NULL);
    assert(ModuleHostCount(HostQueueWait, false, 0) == 1 && ModuleHostCount(HostReadCleanup, false, 0) == 0);
    ModuleHostDestroy(&device);
}

static void
__StopAfterRead(void* context)
{
    __StopHandles(context);
}

/**
 * The stop comes while the job reads: the IDs of that read do not reach
 * display-common, and the job ends.
 */
static void
__TestStopDuringRead(void)
{
    struct BcmDisplayDevice device;

    __SetUpServing(&device);
    (void)ModuleHostEndClients(3);
    ModuleHostDuringCleanupRead(__StopAfterRead, &device);
    assert(!SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostReadCleanup, false, 0) == 1);
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 0);
    ModuleHostDestroy(&device);
}

/**
 * The display service is gone while IDs come, as after a start that failed:
 * the IDs are read and dropped, and display-common is not called.
 */
static void
__TestNoDisplay(void)
{
    struct BcmDisplayDevice device;

    __SetUpServing(&device);
    (void)ModuleHostEndClients(2);
    ModuleHostDropDisplayDuring(HostReadCleanup);
    assert(SessionHandleServiceNext(&device.SessionHandles));
    assert(ModuleHostCount(HostSessionHandleClosed, false, 0) == 0 && ModuleHostPendingCleanups() == 0);
    ModuleHostDestroy(&device);
}

int
main(void)
{
    __TestStart();
    __TestServiceGivesCalls();
    __TestCreate();
    __TestCreateFailures();
    __TestBatches();
    __TestEdges();
    __TestStop();
    __TestStopBeforeWait();
    __TestStopDuringRead();
    __TestNoDisplay();
    printf("session_handle_test: PASSED\n");
    return 0;
}
