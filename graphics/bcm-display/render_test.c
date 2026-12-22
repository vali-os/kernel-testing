/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the render sources of the bcm-display module (render.c) and
 * of the worker report (service.c), stage 4 of
 * docs/display-render-wait-design.md. They compile platform.c, service.c,
 * interrupt.c and render.c unchanged against the stand-ins of module_host.c,
 * which answer for deviced, the graphics service, SHM and display-common.
 *
 * Cases:
 * - Attach only queues the source: no call to deviced, the graphics service
 *   or SHM, and a refusal once the module unloads.
 * - A setup that succeeds: deviced is asked, the session is opened with the
 *   driver deviced named, open_progress names the image's shared token, the
 *   record is attached and mapped read-only, and the report carries the
 *   source and the generation under the module lock, with no lock held
 *   during a wait. Read gives the record's values, Destroy releases it.
 * - A second image reuses the graphics session, and the unload closes it.
 * - Every failure of the setup is logged with the image and the graphics
 *   device, reported as a failed attach and leaves nothing attached: no
 *   driver, a refused or unanswered call of the graphics service, a refused
 *   attach or mapping, a short record token, a wrong layout version, another
 *   session generation.
 * - The image is released while the job runs, the module stops while the
 *   job runs, the display service stops after the record was mapped, the
 *   answer of deviced comes late. Every exit after the record token was
 *   attached releases the attachment exactly once.
 * - A record whose version changes after the setup is reported as broken.
 * - The worker: a held present wakes it, it does not poll a held present
 *   while the render wait job works and polls it after the job failed or
 *   stopped, it passes the time to display-common after the list report, and
 *   a held present given in its step goes to the scaler.
 * - The render wait job (render_wait.c, stage 5): a step with a present held
 *   starts it. It waits on the Changes word of the present's record with a
 *   shared, asynchronous futex wait, the value of display-common's last
 *   reading and the present's deadline, without a lock of the module. It
 *   wakes the worker after a wake of the graphics service, at the deadline
 *   and when the word no longer held the value, and logs the first wake of a
 *   record once. A present display-common has not seen yet (deadline zero)
 *   wakes the worker without a wait. A failed futex call is logged once and
 *   turns the worker's poll back on. A step whose held present changed, the
 *   release of the record and the unload wake the word, the last two while
 *   the record is still mapped, and the job then looks again without the
 *   worker. The unload ends the job.
 */

#include <assert.h>
#include <ctt_graphics_service.h>
#include <os/futex.h>
#include <stdio.h>
#include <string.h>
#include "module_host.h"

#define __IMAGE_EXPORT_ID 404U
#define __DEVICE_ID       300U
#define __DRIVER_ID       301U
#define __SOURCE_LOG      "bcm-display: image 1 of session 1, graphics device 300: "

static uint32_t g_workerWakes;

static void
__CountWake(void)
{
    g_workerWakes++;
}

static void
__SetUp(struct BcmDisplayDevice* device)
{
    ModuleHostReset(device);
    assert(BcmDisplayBcm2711Create(&(struct BcmDisplayHwConfig) { 0 }, &device->Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    ModuleHostRenderReset(device);
    device->WakeWorker = __CountWake;
    g_workerWakes = 0;
}

static const struct DisplayRenderSourceOps*
__Sources(void)
{
    const struct DisplayRenderSourceOps* sources = ModuleHostDisplayBackend()->RenderSources;

    assert(sources != NULL && sources == BcmDisplayRenderSourceOps());
    return sources;
}

static oserr_t
__Attach(struct BcmDisplayDevice* device, uint32_t imageSlot)
{
    struct DisplayRenderSourceRequest request = {
        .Image = { .SessionSlot = 1U, .ImageSlot = imageSlot, .Generation = 10U + imageSlot },
        .GraphicsDeviceId = __DEVICE_ID,
        .SharedToken = ModuleHostSharedToken(__IMAGE_EXPORT_ID)
    };

    return __Sources()->Attach(device, &request);
}

/** True when no call to deviced, the graphics service or SHM was made. */
static bool
__NoSetupCalls(void)
{
    static const enum ModuleHostCall calls[] = {
        HostDeviceSubscribe, HostDeviceLookup, HostGraphicsOpen, HostGraphicsOpenProgress, HostGraphicsClose,
        HostGraphicsAwait, HostShmAttach, HostShmMap, HostRenderDone
    };

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (ModuleHostCount(calls[i], false, 0) != 0) {
            return false;
        }
    }
    return true;
}

static void
__TestAttachOnlyQueues(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(__NoSetupCalls());
    assert(device.Render.QueueHead != NULL && device.Render.QueueHead->State == BcmDisplaySourceQueued);

    // The unload refuses new sources and reports the queued one as
    // cancelled, without a call.
    BcmDisplayRenderStop(&device);
    assert(__Attach(&device, 2U) == OS_ECANCELLED);
    assert(ModuleHostLogContains("bcm-display: image 2 of session 1, graphics device 300: "
                                 "the module unloads, the render source is refused") == 1U);
    BcmDisplayRenderSetupJob(&device, NULL);
    assert(device.Render.QueueHead == NULL);
    assert(ModuleHostLastReport()->Status == OS_ECANCELLED && ModuleHostLastReport()->Source == NULL);
    assert(ModuleHostCount(HostDeviceLookup, false, 0) == 0U);
    assert(ModuleHostCount(HostGraphicsOpen, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

static void
__TestSetupSucceeds(void)
{
    struct BcmDisplayDevice        device;
    const struct ModuleHostReport* report;
    struct DisplayRenderProgress   progress;
    GraphicsProgressRecord_t*      record;
    int                            subscribe;
    int                            lookup;
    int                            open;
    int                            openProgress;
    int                            attach;
    int                            map;
    int                            done;

    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(!BcmDisplayRenderSetupNext(&device));

    // deviced is asked for its events before it is asked for the drivers,
    // as it sends the answer only to a client that asked for events.
    subscribe = ModuleHostFind(HostDeviceSubscribe, 0);
    lookup = ModuleHostFind(HostDeviceLookup, 0);
    assert(subscribe >= 0 && subscribe < lookup);
    assert(ModuleHostCount(HostDeviceSubscribe, true, MODULE_HOST_DEVICED_ID) == 1U);
    assert(device.Render.DeviceEvents == BcmDisplayDeviceEventsAsked);

    // deviced first, then the driver it named, then the record.
    open = ModuleHostFind(HostGraphicsOpen, 0);
    openProgress = ModuleHostFind(HostGraphicsOpenProgress, 0);
    attach = ModuleHostFind(HostShmAttach, 0);
    map = ModuleHostFind(HostShmMap, 0);
    done = ModuleHostFind(HostRenderDone, 0);
    assert(lookup >= 0 && lookup < open && open < openProgress && openProgress < attach && attach < map &&
           map < done);
    assert(ModuleHostCount(HostDeviceLookup, true, MODULE_HOST_DEVICED_ID) == 1U);
    assert(ModuleHostCount(HostGraphicsOpen, true, __DRIVER_ID) == 1U);
    assert(ModuleHostCount(HostGraphicsOpenProgress, true, __IMAGE_EXPORT_ID) == 1U);
    assert(ModuleHostWaitFaults() == 0U);

    // The report carries the source and the generation, under the module
    // lock and outside the setup lock.
    report = ModuleHostLastReport();
    assert(report->Status == OS_EOK && report->Source != NULL && report->Generation == 7U);
    assert(report->Image.SessionSlot == 1U && report->Image.ImageSlot == 1U && report->Image.Generation == 11U);
    assert(report->ModuleLockHeld && !report->SetupLockHeld);
    assert(ModuleHostRecordAttachments() == 1U);
    assert(ModuleHostLogContains("bcm-display: image 1 of session 1 follows the progress record of "
                                 "graphics device 300 (session generation 7)") == 1U);
    assert(((struct BcmDisplayRenderSource*)report->Source)->State == BcmDisplaySourceReady);

    // Read gives what the record holds.
    record = ModuleHostRecord();
    atomic_store(&record->Changes, 3U);
    atomic_store(&record->AcceptedThrough, 20U);
    atomic_store(&record->EndedThrough, 18U);
    __Sources()->Read(&device, report->Source, &progress);
    assert(progress.Changes == 3U && progress.State == DisplayRenderSessionOpen);
    assert(progress.SessionGeneration == 7U && progress.AcceptedThrough == 20U && progress.EndedThrough == 18U);
    atomic_store(&record->State, GraphicsProgressStopped);
    __Sources()->Read(&device, report->Source, &progress);
    assert(progress.State == DisplayRenderSessionStopped);

    // Destroy releases the record.
    __Sources()->Destroy(&device, report->Source);
    assert(ModuleHostRecordAttachments() == 0U);
    assert(ModuleHostCount(HostShmRelease, false, 0) == 1U);
    ModuleHostDestroy(&device);
}

static void
__TestSessionIsKept(void)
{
    struct BcmDisplayDevice device;
    void*                   first;
    void*                   second;
    uint32_t                open = 0;

    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(__Attach(&device, 2U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    first = ModuleHostLastReport()->Source;
    assert(BcmDisplayRenderSetupNext(&device));
    second = ModuleHostLastReport()->Source;
    assert(first != NULL && second != NULL && first != second);

    // deviced is asked for the drivers for each source, and for its events
    // only once.
    assert(ModuleHostCount(HostDeviceLookup, false, 0) == 2U);
    assert(ModuleHostCount(HostDeviceSubscribe, false, 0) == 1U);

    // The service answers a repeated open with the same session, so the
    // module keeps one entry for the device.
    for (uint32_t i = 0; i < BCM_DISPLAY_GRAPHICS_SESSIONS; i++) {
        if (device.Render.Sessions[i].State == BcmDisplayGraphicsSessionOpen) {
            open++;
            assert(device.Render.Sessions[i].DeviceId == __DEVICE_ID);
            assert(device.Render.Sessions[i].DriverId == __DRIVER_ID);
        }
    }
    assert(open == 1U);

    // The first open gave the session handle. The second one returned the
    // same token, which is used up, so it is not imported again.
    assert(ModuleHostCount(HostGraphicsOpen, false, 0) == 2U);
    assert(ModuleHostCount(HostGraphicsHandleImport, false, 0) == 1U && ModuleHostGraphicsHandles() == 1U);
    assert(ModuleHostCount(HostGraphicsHandleRelease, false, 0) == 0U);

    // The sources end with their images, and the session with the module. The
    // handle goes after the close.
    __Sources()->Destroy(&device, first);
    __Sources()->Destroy(&device, second);
    assert(ModuleHostCount(HostGraphicsClose, false, 0) == 0U);
    BcmDisplayRenderCloseSessions(&device);
    assert(ModuleHostCount(HostGraphicsClose, true, __DRIVER_ID) == 1U);
    assert(ModuleHostCount(HostGraphicsCloseResult, false, 0) == 1U);
    assert(ModuleHostGraphicsHandles() == 0U);
    assert(ModuleHostFind(HostGraphicsHandleRelease, 0) > ModuleHostFind(HostGraphicsCloseResult, 0));
    for (uint32_t i = 0; i < BCM_DISPLAY_GRAPHICS_SESSIONS; i++) {
        assert(device.Render.Sessions[i].State == BcmDisplayGraphicsSessionFree);
    }
    BcmDisplayRenderCloseSessions(&device);
    assert(ModuleHostCount(HostGraphicsClose, false, 0) == 1U);
    assert(ModuleHostWaitFaults() == 0U);
    ModuleHostDestroy(&device);
}

/**
 * The graphics service restarted between two attaches: open gives another
 * session, so the handle of the old one is closed and the new token is
 * imported.
 */
static void
__TestSessionAfterRestart(void)
{
    struct BcmDisplayDevice device;
    void*                   first;
    void*                   second;

    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    first = ModuleHostLastReport()->Source;
    ModuleHostRestartGraphics();
    assert(__Attach(&device, 2U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    second = ModuleHostLastReport()->Source;
    assert(ModuleHostLastReport()->Status == OS_EOK && second != NULL);
    assert(ModuleHostCount(HostGraphicsHandleImport, false, 0) == 2U);
    assert(ModuleHostCount(HostGraphicsHandleRelease, false, 0) == 1U && ModuleHostGraphicsHandles() == 1U);
    __Sources()->Destroy(&device, first);
    __Sources()->Destroy(&device, second);
    BcmDisplayRenderCloseSessions(&device);
    assert(ModuleHostGraphicsHandles() == 0U && ModuleHostCount(HostGraphicsClose, false, 0) == 1U);
    ModuleHostDestroy(&device);
}

/**
 * A session whose handle cannot be imported is closed again, and the attach
 * fails. The next attach opens a new session.
 */
static void
__TestImportFailures(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t i = 0; i < 2U; i++) {
        __SetUp(&device);
        assert(__Attach(&device, 1U) == OS_EOK);
        if (i == 0) {
            ModuleHostFailCall(HostGraphicsHandleImport, 1, OS_EOOM);
        } else {
            ModuleHostSetBadSessionToken();
        }
        assert(BcmDisplayRenderSetupNext(&device));
        assert(ModuleHostLastReport()->Status != OS_EOK && ModuleHostLastReport()->Source == NULL);
        assert(ModuleHostLogContains("importing the session token (export 7801) of graphics driver 301 failed") +
               ModuleHostLogContains("converting the session token (export 7801) of graphics driver 301 failed") == 1U);
        assert(ModuleHostCount(HostGraphicsClose, true, __DRIVER_ID) == 1U);
        assert(ModuleHostCount(HostGraphicsOpenProgress, false, 0) == 0U);
        assert(ModuleHostGraphicsHandles() == 0U && ModuleHostWaitFaults() == 0U);
        assert(device.Render.Sessions[0].State == BcmDisplayGraphicsSessionFree);

        assert(__Attach(&device, 2U) == OS_EOK);
        assert(BcmDisplayRenderSetupNext(&device));
        assert(ModuleHostLastReport()->Status == OS_EOK && ModuleHostGraphicsHandles() == 1U);
        __Sources()->Destroy(&device, ModuleHostLastReport()->Source);
        BcmDisplayRenderCloseSessions(&device);
        assert(ModuleHostGraphicsHandles() == 0U);
        ModuleHostDestroy(&device);
    }
}

/** How one failure of the setup is caused, and what the module reports. */
struct __Failure {
    const char*         Name;
    enum ModuleHostCall FailCall;
    uint32_t            Occurrence;
    oserr_t             FailStatus;
    oserr_t             Expected;
    const char*         Line;
};

static const struct __Failure g_failures[] = {
    { "deviced events send", HostDeviceSubscribe, 1, OS_EUNKNOWN, OS_EPROTOCOL,
      "asking deviced for its device events failed" },
    { "deviced send", HostDeviceLookup, 1, OS_EUNKNOWN, OS_EPROTOCOL, "asking deviced for the graphics drivers failed" },
    { "open send", HostGraphicsOpen, 1, OS_EUNKNOWN, OS_EPROTOCOL, "sending open to graphics driver 301 failed" },
    { "open answer late", HostGraphicsAwait, 1, OS_ETIMEOUT, OS_ETIMEOUT, "graphics driver 301 did not answer open" },
    { "open answer unread", HostGraphicsOpenResult, 1, OS_EUNKNOWN, OS_EPROTOCOL, "reading the answer to open failed" },
    { "open_progress send", HostGraphicsOpenProgress, 1, OS_EUNKNOWN, OS_EPROTOCOL,
      "sending open_progress to graphics driver 301 failed" },
    { "open_progress answer late", HostGraphicsAwait, 2, OS_ETIMEOUT, OS_ETIMEOUT,
      "graphics driver 301 did not answer open_progress" },
    { "open_progress answer unread", HostGraphicsOpenProgressResult, 1, OS_EUNKNOWN, OS_EPROTOCOL,
      "reading the answer to open_progress failed" },
    { "record attach", HostShmAttach, 1, OS_EPERMISSIONS, OS_EPERMISSIONS,
      "attaching the record token (export 900) failed" },
    { "record mapping", HostShmMap, 1, OS_EPERMISSIONS, OS_EPERMISSIONS, "mapping the progress record failed" },
};

/**
 * The calls of SHMRelease the failure g_failures[index] must make: one when
 * the record token was attached, none otherwise.
 */
static uint32_t
__ExpectedReleases(enum ModuleHostCall failCall)
{
    return failCall == HostShmMap ? 1U : 0U;
}

// Checks what every failed setup must leave: one report of the failure
// without a source, under the module lock, a log line with the image and the
// graphics device, nothing attached and no wait with a lock held.
static void
__CheckFailure(const char* name, oserr_t expected, const char* line)
{
    const struct ModuleHostReport* report = ModuleHostLastReport();
    char                           text[MODULE_HOST_LINE_BYTES];
    bool                           passed;

    snprintf(text, sizeof(text), "%s%s", __SOURCE_LOG, line);
    passed = ModuleHostCount(HostRenderDone, false, 0) == 1U &&
             report->Status == expected && report->Source == NULL && report->Generation == 0U &&
             report->ModuleLockHeld && !report->SetupLockHeld &&
             report->Image.ImageSlot == 1U && report->Image.Generation == 11U &&
             ModuleHostLogContains(text) == 1U &&
             ModuleHostRecordAttachments() == 0U &&
             ModuleHostWaitFaults() == 0U;
    if (!passed) {
        printf("render_test: the failure of %s left the wrong state (status %u)\n", name, report->Status);
        ModuleHostPrint();
    }
    assert(passed);
}

static void
__TestSetupFailures(void)
{
    struct BcmDisplayDevice device;

    for (size_t i = 0; i < sizeof(g_failures) / sizeof(g_failures[0]); i++) {
        __SetUp(&device);
        assert(__Attach(&device, 1U) == OS_EOK);
        ModuleHostFailCall(g_failures[i].FailCall, g_failures[i].Occurrence, g_failures[i].FailStatus);
        assert(BcmDisplayRenderSetupNext(&device));
        __CheckFailure(g_failures[i].Name, g_failures[i].Expected, g_failures[i].Line);
        assert(device.Render.Search == BcmDisplaySearchIdle);
        assert(ModuleHostCount(HostShmRelease, false, 0) == __ExpectedReleases(g_failures[i].FailCall));
        ModuleHostDestroy(&device);
    }

    // A late answer is forgotten by the client, so it is dropped when it
    // comes.
    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    ModuleHostFailCall(HostGraphicsAwait, 2, OS_ETIMEOUT);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostCount(HostRequestAbandon, true, __DRIVER_ID) == 1U);
    assert(ModuleHostCount(HostGraphicsOpenProgressResult, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // No graphics driver: deviced names none within the wait, and no
    // session is opened.
    __SetUp(&device);
    ModuleHostSetGraphicsDevice(UUID_INVALID, UUID_INVALID);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("the driver search", OS_ENOENT, "deviced named no driver for the graphics device within 2000 ms");
    assert(ModuleHostCount(HostGraphicsOpen, false, 0) == 0U);
    assert(ModuleHostCount(HostSetupWait, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // The graphics service refuses the session.
    __SetUp(&device);
    ModuleHostSetGraphicsAnswer(HostGraphicsOpen, OS_ENOTSUPPORTED);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("the refused session", OS_ENOTSUPPORTED, "graphics driver 301 refused the session");
    assert(ModuleHostCount(HostGraphicsOpenProgress, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // No session imported the image.
    __SetUp(&device);
    ModuleHostSetGraphicsAnswer(HostGraphicsOpenProgress, OS_ENOENT);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("open_progress", OS_ENOENT, "graphics driver 301 gave no progress record for the image (export 404)");
    assert(ModuleHostCount(HostShmAttach, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // A generation of zero would match no reading.
    __SetUp(&device);
    ModuleHostSetOpenProgressGeneration(0U);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("generation zero", OS_EPROTOCOL, "graphics driver 301 named session generation 0 for the record");
    ModuleHostDestroy(&device);

    // A token too short for the record is not attached.
    __SetUp(&device);
    ModuleHostSetRecordLength(16U);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("short record token", OS_EINVALPARAMS, "the record token covers 16 bytes, the record has 40");
    assert(ModuleHostCount(HostShmAttach, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // A record of another layout version cannot be read.
    __SetUp(&device);
    ModuleHostRecord()->Version = 2U;
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("record version", OS_ENOTSUPPORTED,
                   "the progress record has layout version 2, the module reads version 1");
    assert(ModuleHostCount(HostShmRelease, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // A record of another session than open_progress named.
    __SetUp(&device);
    ModuleHostRecord()->SessionGeneration = 8U;
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("record generation", OS_EPROTOCOL,
                   "the progress record follows session generation 8, open_progress named 7");
    assert(ModuleHostCount(HostShmRelease, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // A mapping without an address cannot be read.
    __SetUp(&device);
    ModuleHostSetRecordAddressless();
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("record address", OS_EUNKNOWN, "the progress record has no address after the mapping");
    assert(ModuleHostCount(HostShmRelease, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // After a failure the image can be attached again.
    __SetUp(&device);
    ModuleHostSetGraphicsAnswer(HostGraphicsOpenProgress, OS_ENOENT);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    ModuleHostSetGraphicsAnswer(HostGraphicsOpenProgress, OS_EOK);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_EOK && ModuleHostLastReport()->Source != NULL);
    __Sources()->Destroy(&device, ModuleHostLastReport()->Source);
    assert(ModuleHostRecordAttachments() == 0U);
    ModuleHostDestroy(&device);
}

static void
__TestDeviceEventsAskedAgain(void)
{
    struct BcmDisplayDevice device;

    // The request for deviced's events cannot be sent: the source fails
    // before deviced is asked for the drivers, and the module remembers that
    // deviced does not know it yet.
    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(__Attach(&device, 2U) == OS_EOK);
    ModuleHostFailCall(HostDeviceSubscribe, 1, OS_EUNKNOWN);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_EPROTOCOL && ModuleHostLastReport()->Source == NULL);
    assert(ModuleHostCount(HostDeviceLookup, false, 0) == 0U);
    assert(device.Render.DeviceEvents == BcmDisplayDeviceEventsNotAsked);

    // The next source sends the request again, and its search is answered.
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_EOK && ModuleHostLastReport()->Source != NULL);
    assert(ModuleHostCount(HostDeviceSubscribe, false, 0) == 2U);
    assert(ModuleHostCount(HostDeviceLookup, false, 0) == 1U);
    assert(device.Render.DeviceEvents == BcmDisplayDeviceEventsAsked);
    assert(ModuleHostWaitFaults() == 0U);

    __Sources()->Destroy(&device, ModuleHostLastReport()->Source);
    BcmDisplayRenderCloseSessions(&device);
    ModuleHostDestroy(&device);
}

static void
__TestImageGoneDuringSetup(void)
{
    struct BcmDisplayDevice device;

    // display-common answers that the image is gone and ends the source at
    // once, so the record is released and nothing stays.
    __SetUp(&device);
    ModuleHostSetDoneAnswer(OS_ENOENT);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_EOK && ModuleHostLastReport()->ModuleLockHeld);
    assert(ModuleHostRecordAttachments() == 0U && ModuleHostCount(HostShmRelease, false, 0) == 1U);
    assert(ModuleHostLogContains("bcm-display: image 1 of session 1, graphics device 300: the image was gone, "
                                 "its render source was ended") == 1U);
    assert(ModuleHostLogContains("follows the progress record") == 0U);
    ModuleHostDestroy(&device);
}

static void
__TestDisplayStopsAfterMapping(void)
{
    struct BcmDisplayDevice device;

    // The display service stops after the record was mapped. Nobody takes
    // the report, so the record is released once and the source freed.
    __SetUp(&device);
    ModuleHostDropDisplayDuring(HostShmMap);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostCount(HostRenderDone, false, 0) == 0U);
    assert(ModuleHostRecordAttachments() == 0U);
    assert(ModuleHostCount(HostShmRelease, false, 0) == 1U);
    assert(ModuleHostLogContains(__SOURCE_LOG "the display service has stopped, the render source is dropped") == 1U);
    ModuleHostDestroy(&device);

    // The module unloads after the record was mapped. The setup is done, so
    // the source goes to display-common, which ends it with Destroy.
    __SetUp(&device);
    ModuleHostStopDuring(HostShmMap);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_EOK && ModuleHostLastReport()->Source != NULL);
    assert(ModuleHostRecordAttachments() == 1U && ModuleHostCount(HostShmRelease, false, 0) == 0U);
    __Sources()->Destroy(&device, ModuleHostLastReport()->Source);
    assert(ModuleHostRecordAttachments() == 0U && ModuleHostCount(HostShmRelease, false, 0) == 1U);
    ModuleHostDestroy(&device);
}

static void
__TestStopDuringSetup(void)
{
    struct BcmDisplayDevice device;

    // The module unloads while the job waits for the answer to open. The
    // next step is not taken, and the attach is reported as cancelled.
    __SetUp(&device);
    ModuleHostStopDuring(HostGraphicsOpen);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(__Attach(&device, 2U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("the unload", OS_ECANCELLED,
                   "the module unloads, the render source is cancelled before open_progress");
    assert(ModuleHostCount(HostGraphicsOpenProgress, false, 0) == 0U);

    // The job ends after it reported the source still queued.
    BcmDisplayRenderSetupJob(&device, NULL);
    assert(device.Render.QueueHead == NULL && device.Render.QueueTail == NULL);
    assert(ModuleHostCount(HostRenderDone, true, OS_ECANCELLED) == 2U);
    assert(ModuleHostLastReport()->Image.ImageSlot == 2U && ModuleHostLastReport()->Source == NULL);
    assert(ModuleHostCount(HostDeviceLookup, false, 0) == 1U);

    // The unload closes the session the first setup opened.
    BcmDisplayRenderCloseSessions(&device);
    assert(ModuleHostCount(HostGraphicsClose, true, __DRIVER_ID) == 1U);
    ModuleHostDestroy(&device);

    // An unload while deviced is asked ends the search.
    __SetUp(&device);
    ModuleHostSetGraphicsDevice(UUID_INVALID, UUID_INVALID);
    ModuleHostStopDuring(HostDeviceLookup);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    __CheckFailure("the unload during the search", OS_ECANCELLED,
                   "the module unloads, the render source is cancelled while deviced is asked");
    assert(ModuleHostCount(HostSetupWait, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

static void
__TestLateDeviceEvent(void)
{
    struct BcmDisplayDevice device;

    // deviced names the device only after the search gave up. The answer is
    // not wanted any more and changes nothing.
    __SetUp(&device);
    ModuleHostSetGraphicsDevice(UUID_INVALID, UUID_INVALID);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    assert(ModuleHostLastReport()->Status == OS_ENOENT);
    BcmDisplayRenderDeviceFound(&device, __DEVICE_ID, __DRIVER_ID, SERVICE_CTT_GRAPHICS_ID);
    assert(device.Render.Search == BcmDisplaySearchIdle && device.Render.FoundDriverId == UUID_INVALID);

    // An answer for another protocol is not wanted either.
    device.Render.Search = BcmDisplaySearchWaiting;
    device.Render.SearchDeviceId = __DEVICE_ID;
    BcmDisplayRenderDeviceFound(&device, __DEVICE_ID, __DRIVER_ID, SERVICE_CTT_GRAPHICS_ID + 1U);
    assert(device.Render.Search == BcmDisplaySearchWaiting);
    BcmDisplayRenderDeviceFound(&device, __DEVICE_ID, __DRIVER_ID, SERVICE_CTT_GRAPHICS_ID);
    assert(device.Render.Search == BcmDisplaySearchFound && device.Render.FoundDriverId == __DRIVER_ID);
    device.Render.Search = BcmDisplaySearchIdle;
    ModuleHostDestroy(&device);
}

static void
__TestBrokenRecord(void)
{
    struct BcmDisplayDevice      device;
    struct DisplayRenderProgress progress;
    void*                        source;

    // A record whose version changed after the setup reads as generation
    // zero, which no attach reported, so display-common drops the source.
    __SetUp(&device);
    assert(__Attach(&device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    source = ModuleHostLastReport()->Source;
    atomic_store(&ModuleHostRecord()->EndedThrough, 30U);
    ModuleHostRecord()->Version = 3U;
    __Sources()->Read(&device, source, &progress);
    assert(progress.SessionGeneration == 0U && progress.EndedThrough == 0U && progress.State == 0U);
    assert(ModuleHostLogContains(__SOURCE_LOG "the progress record changed to layout version 3, "
                                 "the source is broken") == 1U);
    __Sources()->Destroy(&device, source);
    ModuleHostDestroy(&device);
}

static void
__TestCloseFailures(void)
{
    struct BcmDisplayDevice device;
    void*                   source;

    for (uint32_t i = 0; i < 4U; i++) {
        __SetUp(&device);
        assert(__Attach(&device, 1U) == OS_EOK);
        assert(BcmDisplayRenderSetupNext(&device));
        source = ModuleHostLastReport()->Source;
        __Sources()->Destroy(&device, source);
        if (i == 0) {
            ModuleHostFailCall(HostGraphicsClose, 1, OS_EUNKNOWN);
        } else if (i == 1) {
            ModuleHostFailCall(HostGraphicsAwait, 3, OS_ETIMEOUT);
        } else if (i == 2) {
            ModuleHostFailCall(HostGraphicsCloseResult, 1, OS_EUNKNOWN);
        } else {
            ModuleHostSetGraphicsAnswer(HostGraphicsClose, OS_EBUSY);
        }
        BcmDisplayRenderCloseSessions(&device);
        assert(device.Render.Sessions[0].State == BcmDisplayGraphicsSessionFree);

        // The handle goes also then. Its end tells the service to end the
        // session.
        assert(ModuleHostGraphicsHandles() == 0U);
        assert(ModuleHostLogContains("bcm-display: sending close to graphics driver 301 (graphics device 300) failed") +
               ModuleHostLogContains("bcm-display: graphics driver 301 (graphics device 300) did not answer close") +
               ModuleHostLogContains("bcm-display: reading the answer to close from graphics driver 301 failed") +
               ModuleHostLogContains("bcm-display: graphics driver 301 (graphics device 300) refused the close") == 1U);
        ModuleHostDestroy(&device);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The worker.

static oserr_t
__ShowFirst(struct BcmDisplayDevice* device)
{
    static struct BcmDisplayImage         image = { .DeviceAddress = 0x10000000ULL };
    static struct DisplayImageDescription description = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U
    };
    const struct DisplayBackend* backend = ModuleHostDisplayBackend();
    struct DisplayScanout        scanout = { .ModeIndex = 0, .Storage = &image, .Description = &description };

    return backend->Ops->Apply(backend->Device, 0U, &scanout, 1U);
}

static void
__TestWorker(void)
{
    struct BcmDisplayDevice device;
    int                     taken;
    int                     progress;

    __SetUp(&device);

    // A held present wakes the worker, so its first check comes at once.
    __Sources()->PresentHeld(&device);
    assert(g_workerWakes == 1U);

    // While the render wait job works, the worker does not poll a held
    // present. After the job failed it polls, and never when nothing is held.
    assert(!BcmDisplayServiceNeedsPoll(&device));
    ModuleHostSetWaiting(true);
    assert(!BcmDisplayServiceNeedsPoll(&device));
    device.RenderWait.State = BcmDisplayRenderWaitFailed;
    assert(BcmDisplayServiceNeedsPoll(&device));
    ModuleHostSetWaiting(false);
    assert(!BcmDisplayServiceNeedsPoll(&device));
    device.RenderWait.State = BcmDisplayRenderWaitStopping;
    ModuleHostSetWaiting(true);
    assert(BcmDisplayServiceNeedsPoll(&device));
    ModuleHostSetWaiting(false);
    device.RenderWait.State = BcmDisplayRenderWaitIdle;

    // A list the scaler has not taken keeps the poll as before.
    ModuleHostSetActiveList(0U);
    assert(__ShowFirst(&device) == OS_EOK);
    assert(BcmDisplayServiceNeedsPoll(&device));

    // The step passes its time, and checks the held presents only after it
    // reported the list the scaler took.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_0);
    BcmDisplayServiceStep(&device, 5000000U);
    taken = ModuleHostFind(HostListTaken, 0);
    progress = ModuleHostFind(HostRenderProgress, 0);
    assert(taken >= 0 && progress > taken);
    assert(ModuleHostCount(HostRenderProgress, true, 5000000U) == 1U);
    assert(device.Output.PendingAction == BcmDisplayPendingNone);
    assert(!BcmDisplayServiceNeedsPoll(&device));

    // A held present that display-common gives in the step goes to the
    // scaler from the worker. The worker then polls for its list.
    g_workerWakes = 0;
    ModuleHostGiveOnProgress();
    BcmDisplayServiceStep(&device, 21000000U);
    assert(ModuleHostCount(HostRenderProgress, true, 21000000U) == 1U);
    assert(ModuleHostCount(HostHwPresent, false, 0) == 1U);
    assert(device.Output.PendingAction == BcmDisplayPendingScanout && device.Output.PendingSequence == 99U);
    assert(g_workerWakes == 1U);
    assert(BcmDisplayServiceNeedsPoll(&device));
    ModuleHostDestroy(&device);
}

/////////////////////////////////////////////////////////////////////////////
// The render wait job.

// The deadline display-common gives for the held presents of these tests.
#define __DEADLINE_NS UINT64_C(2005000000)

#define __WAKE_NOTE "bcm-display: render wait for image 1 of session 1, graphics device 300: " \
                    "a wake of the progress record ended the wait"
#define __FAIL_LINE "bcm-display: render wait for image 1 of session 1, graphics device 300: "

/** Sets up a device with one ready source, whose record has Changes 4. */
static struct BcmDisplayRenderSource*
__ReadySource(struct BcmDisplayDevice* device)
{
    __SetUp(device);
    assert(__Attach(device, 1U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(device));
    assert(ModuleHostLastReport()->Status == OS_EOK);
    atomic_store(&ModuleHostRecord()->Changes, 4U);
    return ModuleHostLastReport()->Source;
}

/** A step of the worker, under the module lock as the worker takes it. */
static void
__WorkerStep(struct BcmDisplayDevice* device, uint64_t now)
{
    usched_mtx_lock(device->ModuleLock);
    BcmDisplayServiceStep(device, now);
    usched_mtx_unlock(device->ModuleLock);
}

static void
__TestWaitRound(void)
{
    struct BcmDisplayDevice           device;
    struct BcmDisplayRenderSource*    source = __ReadySource(&device);
    const struct ModuleHostFutexWait* wait = ModuleHostLastFutexWait();

    // No present is held: a step leaves the job idle, and a look waits for
    // nothing.
    __WorkerStep(&device, 1000U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWait, false, 0) == 0U);

    // A step with a present held starts the job, and the worker does not
    // poll the present.
    ModuleHostSetHeld(source, 4U, __DEADLINE_NS);
    __WorkerStep(&device, 5000000U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking);
    assert(!BcmDisplayServiceNeedsPoll(&device));

    // The job waits on the record's Changes word, shared and asynchronous,
    // with display-common's value and deadline and without a lock. The wake
    // of the graphics service ends it, and the worker is woken.
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWait, true, (uint64_t)(uintptr_t)&ModuleHostRecord()->Changes) == 1U);
    assert(wait->Word == &ModuleHostRecord()->Changes && wait->Expected == 4);
    assert(wait->Deadline == __DEADLINE_NS && wait->Flags == FUTEX_FLAG_WAIT);
    assert(wait->Status == OS_EOK);
    assert(ModuleHostWaitFaults() == 0U);
    assert(g_workerWakes == 1U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle && device.RenderWait.Source == NULL);
    assert(ModuleHostLogContains(__WAKE_NOTE) == 1U);

    // A second wake logs nothing new.
    __WorkerStep(&device, 6000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(g_workerWakes == 2U && ModuleHostLogContains(__WAKE_NOTE) == 1U);

    // The deadline ends the wait and wakes the worker.
    ModuleHostSetFutexEnd(HostFutexDeadline, OS_EOK);
    __WorkerStep(&device, 7000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(wait->Status == OS_ETIMEOUT && g_workerWakes == 3U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);

    // A change after display-common's reading: the word no longer holds the
    // value, so the wait returns at once and the worker is woken.
    atomic_store(&ModuleHostRecord()->Changes, 5U);
    __WorkerStep(&device, 8000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(wait->Expected == 4 && wait->Status == OS_EINTERRUPTED && g_workerWakes == 4U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);

    // A present display-common has not seen yet wakes the worker at once,
    // without a wait.
    ModuleHostSetWaiting(true);
    __WorkerStep(&device, 9000000U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking);
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWait, false, 0) == 4U);
    assert(g_workerWakes == 5U && device.RenderWait.State == BcmDisplayRenderWaitIdle);

    // The present was given: a look finds nothing and the job idles.
    ModuleHostSetWaiting(false);
    device.RenderWait.State = BcmDisplayRenderWaitLooking;
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle && g_workerWakes == 5U);
    assert(ModuleHostCount(HostFutexWait, false, 0) == 4U);
    assert(ModuleHostLogContains(__FAIL_LINE "waiting") == 0U);

    __Sources()->Destroy(&device, source);
    ModuleHostDestroy(&device);
}

static void
__TestWaitFails(void)
{
    struct BcmDisplayDevice        device;
    struct BcmDisplayRenderSource* source = __ReadySource(&device);

    // A failed wait is logged once, wakes the worker and turns the poll of
    // held presents back on for good.
    ModuleHostSetHeld(source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexFailure, OS_EOOM);
    __WorkerStep(&device, 5000000U);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed);
    assert(g_workerWakes == 1U);
    assert(ModuleHostLogContains(__FAIL_LINE "waiting on the progress record failed") == 1U);
    assert(BcmDisplayServiceNeedsPoll(&device));

    // Later steps and looks change nothing and log nothing.
    __WorkerStep(&device, 6000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed);
    assert(ModuleHostCount(HostFutexWait, false, 0) == 1U);
    assert(ModuleHostLogContains("render wait for image") == 1U);
    __Sources()->Destroy(&device, source);
    ModuleHostDestroy(&device);

    // A wait refused before it was queued fails the same way.
    source = __ReadySource(&device);
    ModuleHostSetHeld(source, 4U, __DEADLINE_NS);
    ModuleHostFailCall(HostFutexWait, 1, OS_EINVALPARAMS);
    __WorkerStep(&device, 5000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed);
    assert(ModuleHostLogContains(__FAIL_LINE "waiting on the progress record failed") == 1U);
    assert(BcmDisplayServiceNeedsPoll(&device));
    __Sources()->Destroy(&device, source);
    ModuleHostDestroy(&device);
}

/** What an action during a wait works on. */
struct __DuringWait {
    struct BcmDisplayDevice*       Device;
    struct BcmDisplayRenderSource* Source;
    struct BcmDisplayRenderSource* Other;
};

// The worker steps while the job waits, and display-common now holds a
// present with another deadline, whose reading saw Changes 6.
static void
__StepWithNewPresent(void* context)
{
    struct __DuringWait* during = context;

    atomic_store(&ModuleHostRecord()->Changes, 6U);
    ModuleHostSetHeld(during->Source, 6U, __DEADLINE_NS + 1000U);
    __WorkerStep(during->Device, 20000000U);
}

// The worker steps while the job waits, with the same present held.
static void
__StepWithSamePresent(void* context)
{
    struct __DuringWait* during = context;

    __WorkerStep(during->Device, 20000000U);
}

// The worker steps while the job waits, and gives the held present.
static void
__StepGivesPresent(void* context)
{
    struct __DuringWait* during = context;

    ModuleHostSetWaiting(false);
    __WorkerStep(during->Device, 20000000U);
}

static void
__TestWaitStepped(void)
{
    struct BcmDisplayDevice        device;
    struct __DuringWait            during = { .Device = &device };

    // A step while the job waits for the same present leaves the wait alone,
    // and the wait ends at the deadline.
    during.Source = __ReadySource(&device);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexDeadline, OS_EOK);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__StepWithSamePresent, &during);
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 0U);
    assert(ModuleHostLastFutexWait()->Status == OS_ETIMEOUT);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);

    // A step that finds another present wakes the word, and the job looks
    // again at once, without the worker.
    __WorkerStep(&device, 6000000U);
    ModuleHostDuringFutexWait(__StepWithNewPresent, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWake, true, (uint64_t)(uintptr_t)&ModuleHostRecord()->Changes) == 1U);
    assert(ModuleHostLastFutexWait()->Status == OS_EOK);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking);
    assert(g_workerWakes == 0U && ModuleHostLogContains(__WAKE_NOTE) == 0U);
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostLastFutexWait()->Expected == 6 && ModuleHostLastFutexWait()->Deadline == __DEADLINE_NS + 1000U);
    assert(ModuleHostLastFutexWait()->Status == OS_ETIMEOUT);
    assert(g_workerWakes == 1U && device.RenderWait.State == BcmDisplayRenderWaitIdle);
    assert(ModuleHostWaitFaults() == 0U);

    // A step that gave the present wakes the word too, and the new look
    // finds nothing to wait for.
    __WorkerStep(&device, 7000000U);
    ModuleHostDuringFutexWait(__StepGivesPresent, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 2U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking && g_workerWakes == 0U);
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);

    // A failed wake of the step ends the futex wait for good. The job then
    // waits for its deadline, and wakes the worker, which polls.
    atomic_store(&ModuleHostRecord()->Changes, 4U);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostFailCall(HostFutexWake, 3, OS_EINVALPARAMS);
    ModuleHostDuringFutexWait(__StepWithNewPresent, &during);
    __WorkerStep(&device, 8000000U);
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed);
    assert(ModuleHostLastFutexWait()->Status == OS_ETIMEOUT);
    assert(ModuleHostLogContains(__FAIL_LINE "waking the job for a new look failed") == 1U);
    assert(g_workerWakes >= 1U && BcmDisplayServiceNeedsPoll(&device));
    __Sources()->Destroy(&device, during.Source);
    ModuleHostDestroy(&device);

    // The wake of the step fails, and then the wait itself fails too. Only
    // the first failure is logged.
    during.Source = __ReadySource(&device);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexFailure, OS_EOOM);
    ModuleHostFailCall(HostFutexWake, 1, OS_EINVALPARAMS);
    ModuleHostDuringFutexWait(__StepWithNewPresent, &during);
    __WorkerStep(&device, 5000000U);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostLastFutexWait()->Status == OS_EOOM);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed && g_workerWakes == 1U);
    assert(ModuleHostLogContains("render wait for image") == 1U);
    __Sources()->Destroy(&device, during.Source);
    ModuleHostDestroy(&device);
}

// display-common ends the source while the job waits on its record: the
// image was released and its last use ended.
static void
__DestroyDuringWait(void* context)
{
    struct __DuringWait* during = context;

    if (during->Other != NULL) {
        __Sources()->Destroy(during->Device, during->Other);
    }
    __Sources()->Destroy(during->Device, during->Source);
    ModuleHostSetWaiting(false);
}

static void
__TestWaitDestroyed(void)
{
    struct BcmDisplayDevice device;
    struct __DuringWait     during = { .Device = &device };
    int                     wake;
    int                     release;

    // The release of the record wakes the word while the record is still
    // mapped. The job forgets the source and looks again without the
    // worker, and finds no present.
    during.Source = __ReadySource(&device);
    assert(__Attach(&device, 2U) == OS_EOK);
    assert(BcmDisplayRenderSetupNext(&device));
    during.Other = ModuleHostLastReport()->Source;
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexDeadline, OS_EOK);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__DestroyDuringWait, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);

    // The other source's record is not the one the job waits on, so only
    // the second release wakes, and before its mapping goes.
    assert(ModuleHostCount(HostFutexWake, false, 0) == 1U);
    wake = ModuleHostFind(HostFutexWake, 0);
    release = ModuleHostFindLast(HostShmRelease);
    assert(wake >= 0 && release > wake && ModuleHostFind(HostShmRelease, (uint32_t)wake) == release);
    assert(ModuleHostRecordAttachments() == 0U);
    assert(ModuleHostLastFutexWait()->Status == OS_EOK);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking && device.RenderWait.Source == NULL);
    assert(g_workerWakes == 0U && ModuleHostLogContains(__WAKE_NOTE) == 0U);
    BcmDisplayRenderWaitNext(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitIdle);
    assert(ModuleHostCount(HostFutexWait, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // A release while the job does not wait wakes nothing.
    during.Source = __ReadySource(&device);
    __Sources()->Destroy(&device, during.Source);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // A failed wake of the release is logged, ends the futex wait for good
    // and still releases the record. The wait itself then fails as well,
    // which logs nothing more. The job wakes the worker, which polls.
    during.Source = __ReadySource(&device);
    during.Other = NULL;
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexFailure, OS_EOOM);
    ModuleHostFailCall(HostFutexWake, 1, OS_EINVALPARAMS);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__DestroyDuringWait, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostRecordAttachments() == 0U);
    assert(ModuleHostLogContains(__FAIL_LINE "waking the job before the record is released failed") == 1U);
    assert(ModuleHostLogContains("render wait for image") == 1U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitFailed && g_workerWakes == 1U);
    ModuleHostSetHeld(during.Other, 4U, __DEADLINE_NS);
    assert(BcmDisplayServiceNeedsPoll(&device));
    ModuleHostDestroy(&device);
}

// The unload stops the job while it waits.
static void
__StopDuringWait(void* context)
{
    struct __DuringWait* during = context;

    BcmDisplayRenderWaitStop(during->Device);
}

static void
__TestWaitStopped(void)
{
    struct BcmDisplayDevice device;
    struct __DuringWait     during = { .Device = &device };

    // The unload wakes the word, and the job ends without waking the worker.
    during.Source = __ReadySource(&device);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexDeadline, OS_EOK);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__StopDuringWait, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWake, true, (uint64_t)(uintptr_t)&ModuleHostRecord()->Changes) == 1U);
    assert(ModuleHostLastFutexWait()->Status == OS_EOK);
    assert(device.RenderWait.State == BcmDisplayRenderWaitStopping && g_workerWakes == 0U);
    assert(device.RenderWait.Source == NULL);

    // The job ends, and later steps and releases do nothing with it.
    BcmDisplayRenderWaitJob(&device, NULL);
    __WorkerStep(&device, 6000000U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitStopping);
    assert(BcmDisplayServiceNeedsPoll(&device));
    __Sources()->Destroy(&device, during.Source);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 1U);
    ModuleHostDestroy(&device);

    // An unload while the job sleeps wakes no word.
    __SetUp(&device);
    BcmDisplayRenderWaitStop(&device);
    assert(device.RenderWait.State == BcmDisplayRenderWaitStopping);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 0U);
    BcmDisplayRenderWaitJob(&device, NULL);
    ModuleHostDestroy(&device);
}

// The unload stops the job while it waits, and then display-common ends the
// source, whose wake fails.
static void
__StopThenDestroy(void* context)
{
    struct __DuringWait* during = context;

    BcmDisplayRenderWaitStop(during->Device);
    __Sources()->Destroy(during->Device, during->Source);
    ModuleHostSetWaiting(false);
}

/** Puts the job in its wait without the stand-in of the kernel, as in the
 *  window before the kernel queued the wait. */
static void
__WaitingOutsideKernel(struct BcmDisplayDevice* device, struct BcmDisplayRenderSource* source)
{
    device->RenderWait.State = BcmDisplayRenderWaitWaiting;
    device->RenderWait.Source = source;
    device->RenderWait.Deadline = __DEADLINE_NS;
}

static void
__TestWaitEdges(void)
{
    struct BcmDisplayDevice        device;
    struct __DuringWait            during = { .Device = &device };
    static int                     otherSource;

    // A failed wake after the unload stopped the job is logged once, and
    // the job keeps Stopping, so its loop ends and the join returns.
    during.Source = __ReadySource(&device);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexDeadline, OS_EOK);
    ModuleHostFailCall(HostFutexWake, 2, OS_EINVALPARAMS);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__StopThenDestroy, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 2U);
    assert(ModuleHostLogContains(__FAIL_LINE "waking the job before the record is released failed") == 1U);
    assert(ModuleHostLogContains("render wait for image") == 1U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitStopping && g_workerWakes == 0U);
    assert(ModuleHostRecordAttachments() == 0U);
    BcmDisplayRenderWaitJob(&device, NULL);
    ModuleHostDestroy(&device);

    // The kernel queued the wait late: the wake of the release finds no
    // waiter, the mapping is gone, and the wait ends with an error. The job
    // only looks again, and the futex path stays on.
    during.Source = __ReadySource(&device);
    during.Other = NULL;
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS);
    ModuleHostSetFutexEnd(HostFutexFailure, OS_ENOENT);
    ModuleHostFailCall(HostFutexWake, 1, OS_ENOENT);
    __WorkerStep(&device, 5000000U);
    ModuleHostDuringFutexWait(__DestroyDuringWait, &during);
    g_workerWakes = 0;
    BcmDisplayRenderWaitNext(&device);
    assert(ModuleHostLastFutexWait()->Status == OS_ENOENT);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking && device.RenderWait.Source == NULL);
    assert(g_workerWakes == 0U && ModuleHostLogContains("render wait for image") == 0U);
    ModuleHostSetHeld(&otherSource, 4U, __DEADLINE_NS);
    assert(!BcmDisplayServiceNeedsPoll(&device));
    ModuleHostDestroy(&device);

    // A wake of the step that finds no queued waiter is fine: the job looks
    // again and the futex path stays on.
    during.Source = __ReadySource(&device);
    __WaitingOutsideKernel(&device, during.Source);
    ModuleHostSetHeld(during.Source, 4U, __DEADLINE_NS + 1000U);
    __WorkerStep(&device, 5000000U);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 1U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking);
    assert(ModuleHostLogContains("render wait for image") == 0U);
    assert(!BcmDisplayServiceNeedsPoll(&device));

    // The same for the wake of a release.
    __WaitingOutsideKernel(&device, during.Source);
    __Sources()->Destroy(&device, during.Source);
    assert(ModuleHostCount(HostFutexWake, false, 0) == 2U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitWaiting && device.RenderWait.Source == NULL);
    assert(ModuleHostLogContains("render wait for image") == 0U);
    ModuleHostDestroy(&device);

    // Another present with the same deadline, as two presents get when the
    // worker sees them first in one step: the job must look again.
    during.Source = __ReadySource(&device);
    __WaitingOutsideKernel(&device, during.Source);
    ModuleHostSetHeld(&otherSource, 4U, __DEADLINE_NS);
    __WorkerStep(&device, 5000000U);
    assert(ModuleHostCount(HostFutexWake, true, (uint64_t)(uintptr_t)&ModuleHostRecord()->Changes) == 1U);
    assert(device.RenderWait.State == BcmDisplayRenderWaitLooking);
    device.RenderWait.Source = NULL;
    __Sources()->Destroy(&device, during.Source);
    ModuleHostDestroy(&device);
}

int
main(void)
{
    __TestAttachOnlyQueues();
    __TestSetupSucceeds();
    __TestSessionIsKept();
    __TestSessionAfterRestart();
    __TestImportFailures();
    __TestSetupFailures();
    __TestDeviceEventsAskedAgain();
    __TestImageGoneDuringSetup();
    __TestDisplayStopsAfterMapping();
    __TestStopDuringSetup();
    __TestLateDeviceEvent();
    __TestBrokenRecord();
    __TestCloseFailures();
    __TestWorker();
    __TestWaitRound();
    __TestWaitFails();
    __TestWaitStepped();
    __TestWaitDestroyed();
    __TestWaitStopped();
    __TestWaitEdges();
    printf("render_test: PASSED\n");
    return 0;
}
