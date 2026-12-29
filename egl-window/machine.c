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
 * The machine behind the EGL platform tests. See machine.h.
 */

#include <assert.h>
#include <ddk/display/service.h>
#include <gracht/server.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <ctt_display_service_server.h>
#include <util/log.h>
#include <vali_clock.h>
#include <vali_display_internal.h>
#include "dri_frontend.h"
#include "machine.h"
#include "private.h"

#define __SESSION_GENERATION 77U
#define __HELD_RELEASES      16U

#define __NSEC_PER_SEC UINT64_C(1000000000)

// The clock of a machine starts at one hour.
#define __CLOCK_START_NS (UINT64_C(3600) * __NSEC_PER_SEC)

// Looks at the clock that a call which gets its answer never makes.
#define __CLOCK_LOOKS 20U

// More calls than any test makes.
#define __EVERY_CALL 1000000U

struct Machine g_machine;

/** The released events that were kept back, and the storage of each image. */
static struct {
    gracht_server_t*                 Server;
    gracht_conn_t                    Client;
    struct ctt_displayobjectref      Images[__HELD_RELEASES];
    const struct DisplayTestStorage* Storages[__HELD_RELEASES];
    uint32_t                         Count;
} g_held;

/////////////////////////////////////////////////////////////////////////////
// The clock.

int
__wrap_vali_clock_now(
    _Out_ uint64_t* now)
{
    *now = MachineNow();
    return 0;
}

/**
 * The clock of the display harness's transport (CMakeLists.txt). A hanging
 * driver answers nothing, so the transport only looks at the clock until the
 * deadline. Each look then lets one refresh pass. A call that waits like that
 * also ends when the driver runs again meanwhile, so many looks without a
 * refresh let one pass too.
 */
int
MachineClockGetTime(
    _In_  clockid_t        clock,
    _Out_ struct timespec* time)
{
    assert(clock == CLOCK_MONOTONIC);
    if (g_machine.Driver == MachineDisplayDriverHangs || ++g_machine.ClockLooks > __CLOCK_LOOKS) {
        MachineRefresh(1);
    }
    time->tv_sec = (time_t)(g_machine.Clock / __NSEC_PER_SEC);
    time->tv_nsec = (long)(g_machine.Clock % __NSEC_PER_SEC);
    return 0;
}

uint64_t
MachineNow(void)
{
    return g_machine.Clock;
}

/////////////////////////////////////////////////////////////////////////////
// The trace.

void
MachineTrace(
    _In_ enum MachineTrace step)
{
    assert(g_machine.TraceLength < MACHINE_TRACE_LENGTH - 1U);
    g_machine.Trace[g_machine.TraceLength++] = (char)step;
    g_machine.Trace[g_machine.TraceLength] = '\0';
}

void
MachineTraceClear(void)
{
    g_machine.TraceLength = 0;
    g_machine.Trace[0] = '\0';
}

/////////////////////////////////////////////////////////////////////////////
// The log.

/** Counts the warnings of EGL, and hands every line on (v3d_vali_log.c). */
void
__wrap_mesa_log(
    _In_ enum mesa_log_level level,
    _In_ const char*         tag,
    _In_ const char*         format,
    ...)
{
    va_list arguments;

    if (level == MESA_LOG_WARN && strcmp(tag, "MESA-EGL") == 0) {
        size_t length = strlen(&g_machine.EglWarning[0]);

        g_machine.EglWarnings++;
        va_start(arguments, format);
        vsnprintf(&g_machine.EglWarning[length], sizeof(g_machine.EglWarning) - length, format, arguments);
        va_end(arguments);
        length = strlen(&g_machine.EglWarning[0]);
        if (length + 1U < sizeof(g_machine.EglWarning)) {
            g_machine.EglWarning[length] = '\n';
            g_machine.EglWarning[length + 1U] = '\0';
        }
    }
    va_start(arguments, format);
    mesa_log_v(level, tag, format, arguments);
    va_end(arguments);
}

/////////////////////////////////////////////////////////////////////////////
// The graphics session.

/** Writes the progress into every render source, as the graphics service does. */
static void
__PublishProgress(void)
{
    uint32_t i;

    for (i = 0; i < g_machine.Fixture.Backend.SourceCount; i++) {
        if (g_machine.Fixture.Backend.Sources[i].State == DisplayTestSourceLive) {
            DisplayTestSourceSet(&g_machine.Fixture.Backend.Sources[i], g_machine.Accepted, g_machine.Ended);
        }
    }
}

static void
__EndJobs(void)
{
    while (g_machine.Ended < g_machine.Accepted &&
           g_machine.EndsAt[(g_machine.Ended + 1U) % 64U] <= g_machine.Refreshes) {
        g_machine.Ended++;
    }
    __PublishProgress();
}

uint64_t
MachineSubmit(void)
{
    uint64_t start = g_machine.Refreshes;

    assert(g_machine.Accepted - g_machine.Ended < 63U);
    // The jobs of a session run one after another.
    if (g_machine.Accepted > g_machine.Ended && g_machine.EndsAt[g_machine.Accepted % 64U] > start) {
        start = g_machine.EndsAt[g_machine.Accepted % 64U];
    }
    g_machine.Accepted++;
    g_machine.EndsAt[g_machine.Accepted % 64U] = start + g_machine.JobRefreshes;
    __EndJobs();
    return g_machine.Accepted;
}

void
MachineFinishJobs(void)
{
    while (g_machine.Ended < g_machine.Accepted) {
        MachineRefresh(1);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The refreshes.

/**
 * The module's setup job: it asks the graphics service which session imported
 * the shared token of the image. The service knows only live imports.
 */
static void
__ReportAttaches(void)
{
    struct DisplayRenderSourceRequest* request = &g_machine.Fixture.Backend.LastAttach;
    struct DisplayTestSource*          source = NULL;
    oserr_t                            status = g_machine.AttachStatus;

    if (g_machine.Fixture.Backend.AttachCalls == g_machine.AttachesReported) {
        return;
    }
    assert(g_machine.Fixture.Backend.AttachCalls == g_machine.AttachesReported + 1U);
    g_machine.AttachesReported++;
    if (status == OS_EOK &&
        (request->GraphicsDeviceId != MACHINE_GRAPHICS_DEVICE || !DriFrontendHasImport(&request->SharedToken))) {
        status = OS_ENOENT;
    }
    if (status == OS_EOK) {
        source = DisplayTestNewSource(&g_machine.Fixture.Backend, __SESSION_GENERATION);
        DisplayTestSourceSet(source, g_machine.Accepted, g_machine.Ended);
    }
    assert(DisplayServiceRenderSourceDone(g_machine.Fixture.Service, &request->Image, source, __SESSION_GENERATION,
                                          status) == OS_EOK);
}

/** The worker of the module: it shows a held present whose jobs have ended. */
static void
__RunWorker(void)
{
    __ReportAttaches();
    // An error of the backend drops the held present. The service logs it.
    (void)DisplayServiceRenderProgress(g_machine.Fixture.Service, MachineNow());
}

/** The time of one refresh in the mode of the newest list of output 0, in nanoseconds. */
static uint64_t
__RefreshTime(void)
{
    const struct DisplayTestList* newest = DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0);
    uint32_t                      mode = newest != NULL && newest->Storage != NULL ? newest->ModeIndex : 0;
    uint64_t                      rate = g_machine.Fixture.Backend.Modes[0][mode].RefreshRate;

    return (UINT64_C(1000) * __NSEC_PER_SEC + rate / 2U) / rate;
}

void
MachineRefresh(
    _In_ uint32_t count)
{
    const struct DisplayTestList* newest;
    uint32_t                      i;

    for (i = 0; i < count; i++) {
        g_machine.Refreshes++;
        g_machine.ClockLooks = 0;
        g_machine.Clock += __RefreshTime();
        if (g_machine.Driver != MachineDisplayDriverRuns) {
            // The jobs of the GPU end without the display driver.
            __EndJobs();
            if (g_machine.HangRefreshes != 0 && --g_machine.HangRefreshes == 0) {
                MachineSetDriver(MachineDisplayDriverRuns);
            }
            continue;
        }
        if (g_machine.ScalerStopRefreshes != 0 && --g_machine.ScalerStopRefreshes == 0) {
            g_machine.Scaler = MachineScalerRuns;
        }
        newest = DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0);
        if (g_machine.Scaler == MachineScalerRuns && newest != NULL &&
            newest->Sequence > g_machine.Fixture.Backend.Hardware[0].TakenSequence) {
            (void)DisplayTestTakeNewest(&g_machine.Fixture, 0, MachineNow());
        }
        __EndJobs();
        __RunWorker();
    }
}

void
MachineSetDriver(
    _In_ enum MachineDisplayDriver driver)
{
    g_machine.Driver = driver;
    g_displayMesa.LateCalls = driver == MachineDisplayDriverHangs ? __EVERY_CALL : 0;
    g_displayMesa.FailPrepares = driver == MachineDisplayDriverGone ? __EVERY_CALL : 0;
}

/** Notes a call of the client, and lets the driver hang from it on when asked to. */
static void
__TraceCall(
    _In_ enum MachineTrace step)
{
    MachineTrace(step);
    if (g_machine.HangAt == (char)step) {
        g_machine.HangAt = 0;
        MachineSetDriver(MachineDisplayDriverHangs);
    }
}

/** What passes while the client waits for a message: one refresh. */
static void
__OnReceive(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    (void)fixture;
    (void)context;
    MachineRefresh(1);
}

/////////////////////////////////////////////////////////////////////////////
// The display client.

oserr_t __real_vali_display_read_event(struct vali_display* display, uint64_t deadline,
    struct vali_display_event* event);
oserr_t __real_vali_display_create_image(struct vali_display* display, uint64_t deadline, uint32_t* image,
    struct vali_display_image_info* info);
oserr_t __real_vali_display_share_image(struct vali_display* display, uint32_t image, uint64_t deadline,
    const struct GrantToken** token);
oserr_t __real_vali_display_attach_render_source(struct vali_display* display, uint32_t image,
    uint32_t graphicsDevice, uint64_t deadline);
oserr_t __real_vali_display_apply_state(struct vali_display* display, uint32_t image, uint64_t deadline,
    enum vali_display_taken* taken);
oserr_t __real_vali_display_present_rendered(struct vali_display* display, uint32_t image, uint64_t renderPoint,
    uint64_t deadline);
oserr_t __real_vali_display_present(struct vali_display* display, uint32_t image, uint64_t deadline);
oserr_t __real_vali_display_release_image(struct vali_display* display, uint32_t image, uint64_t deadline);
oserr_t __real_vali_display_close(struct vali_display* display, uint64_t deadline);

/** Only a wait lets time pass. A look at what arrived does not. */
oserr_t
__wrap_vali_display_read_event(
    _In_  struct vali_display*       display,
    _In_  uint64_t                   deadline,
    _Out_ struct vali_display_event* event)
{
    oserr_t status;
    bool    waits = deadline > MachineNow();

    MachineTrace(waits ? MachineTraceWait : MachineTracePoll);
    g_displayMesa.OnReceive = waits ? __OnReceive : NULL;
    status = __real_vali_display_read_event(display, deadline, event);
    g_displayMesa.OnReceive = NULL;
    return status;
}

/** New memory of the display holds anything, so it is filled with a pattern. */
oserr_t
__wrap_vali_display_create_image(
    _In_  struct vali_display*            display,
    _In_  uint64_t                        deadline,
    _Out_ uint32_t*                       image,
    _Out_ struct vali_display_image_info* info)
{
    oserr_t status;

    __TraceCall(MachineTraceCreate);
    g_machine.Creates++;
    if (g_machine.Creates == g_machine.FailCreateAt) {
        g_machine.Fixture.Backend.FailCreate = OS_EOOM;
    }
    status = __real_vali_display_create_image(display, deadline, image, info);
    if (status == OS_EOK) {
        memset(info->pixels, 0xCC, info->size);
    }
    return status;
}

oserr_t
__wrap_vali_display_share_image(
    _In_  struct vali_display*      display,
    _In_  uint32_t                  image,
    _In_  uint64_t                  deadline,
    _Out_ const struct GrantToken** token)
{
    __TraceCall(MachineTraceShare);
    return __real_vali_display_share_image(display, image, deadline, token);
}

oserr_t
__wrap_vali_display_attach_render_source(
    _In_ struct vali_display* display,
    _In_ uint32_t             image,
    _In_ uint32_t             graphicsDevice,
    _In_ uint64_t             deadline)
{
    oserr_t status;

    __TraceCall(MachineTraceAttach);
    g_displayMesa.OnReceive = __OnReceive;
    status = __real_vali_display_attach_render_source(display, image, graphicsDevice, deadline);
    g_displayMesa.OnReceive = NULL;
    return status;
}

const uint32_t*
MachinePixels(
    _In_ const struct DisplayTestStorage* storage)
{
    uint32_t i;

    for (i = 0; i < DISPLAY_OS_HOST_ATTACHMENTS; i++) {
        const struct DisplayOsHostAttachment* attachment = &g_displayOsHost.Attachments[i];

        if (attachment->State == DisplayOsHostAttachmentMapped && attachment->Storage == storage) {
            return (const uint32_t*)attachment->Bytes;
        }
    }
    return NULL;
}

/** Looks at the picture of a list as the scaler would: every byte of the rows. */
static uint32_t
__IsBlack(
    _In_ const struct DisplayTestList* list)
{
    const struct DisplayMode* mode = &g_machine.Fixture.Backend.Modes[0][list->ModeIndex];
    size_t                    length = (size_t)mode->Width * 4U * mode->Height;
    uint32_t                  i;
    size_t                    j;

    for (i = 0; i < DISPLAY_OS_HOST_ATTACHMENTS; i++) {
        const struct DisplayOsHostAttachment* attachment = &g_displayOsHost.Attachments[i];

        if (attachment->State != DisplayOsHostAttachmentMapped || attachment->Storage != list->Storage) {
            continue;
        }
        for (j = 0; j < length && attachment->Bytes[j] == 0; j++) {
        }
        return j == length ? 1U : 0U;
    }
    return 0;
}

/**
 * The display sets the mode before it answers. The client does not wait past its
 * deadline, so it does not see an answer that comes later.
 */
static void
__SetMode(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    const uint64_t* deadline = context;

    (void)fixture;
    MachineRefresh(g_machine.SwitchRefreshes);
    if (MachineNow() >= *deadline) {
        g_displayMesa.LateCalls = 1;
    }
}

oserr_t
__wrap_vali_display_apply_state(
    _In_  struct vali_display*     display,
    _In_  uint32_t                 image,
    _In_  uint64_t                 deadline,
    _Out_ enum vali_display_taken* taken)
{
    oserr_t status;

    __TraceCall(MachineTraceApply);
    if (g_machine.SwitchRefreshes != 0) {
        g_displayMesa.BeforeServe = __SetMode;
        g_displayMesa.BeforeServeContext = &deadline;
    }
    g_displayMesa.OnReceive = __OnReceive;
    status = __real_vali_display_apply_state(display, image, deadline, taken);
    g_displayMesa.OnReceive = NULL;
    if (status == OS_EOK) {
        g_machine.FirstPictureBlack = __IsBlack(DisplayTestBackendNewest(&g_machine.Fixture.Backend, 0));
    }
    return status;
}

oserr_t
__wrap_vali_display_present_rendered(
    _In_ struct vali_display* display,
    _In_ uint32_t             image,
    _In_ uint64_t             renderPoint,
    _In_ uint64_t             deadline)
{
    oserr_t status;

    __TraceCall(MachineTracePresent);
    status = __real_vali_display_present_rendered(display, image, renderPoint, deadline);
    if (status != OS_EOK) {
        return status;
    }
    g_machine.Presents++;
    if (g_machine.Presents == g_machine.DropAt) {
        g_machine.Fixture.Backend.FailPresent = OS_EUNKNOWN;
    }
    if (g_machine.StallEvery != 0 && g_machine.Presents % g_machine.StallEvery == 0) {
        MachineRefresh(g_machine.StallRefreshes);
    }
    return status;
}

oserr_t
__wrap_vali_display_present(
    _In_ struct vali_display* display,
    _In_ uint32_t             image,
    _In_ uint64_t             deadline)
{
    __TraceCall(MachineTracePlainPresent);
    return __real_vali_display_present(display, image, deadline);
}

oserr_t
__wrap_vali_display_release_image(
    _In_ struct vali_display* display,
    _In_ uint32_t             image,
    _In_ uint64_t             deadline)
{
    __TraceCall(MachineTraceRelease);
    return __real_vali_display_release_image(display, image, deadline);
}

/**
 * The module's cleanup job gets the ID of the session handle once the client
 * closed it. After a close that worked, no session has that ID.
 */
oserr_t
__wrap_vali_display_close(
    _In_ struct vali_display* display,
    _In_ uint64_t             deadline)
{
    oserr_t status;

    __TraceCall(MachineTraceClose);
    g_displayMesa.OnReceive = __OnReceive;
    status = __real_vali_display_close(display, deadline);
    g_displayMesa.OnReceive = NULL;
    g_machine.Client = NULL;
    // The cleanup job runs once the driver does. A driver that is gone has
    // none, and its sessions went with it (MachineStop).
    if (g_machine.Driver == MachineDisplayDriverHangs) {
        MachineSetDriver(MachineDisplayDriverRuns);
    }
    if (g_machine.Driver == MachineDisplayDriverRuns) {
        (void)DisplayTestDeliverReported(&g_machine.Fixture, status == OS_EOK ? OS_ENOENT : g_machine.CloseAnswer);
    }
    return status;
}

/** vali_display_open of vali_display_link.c, which needs the Vali IPC link. */
oserr_t
vali_display_open(
    _In_  uint64_t              deadline,
    _Out_ struct vali_display** display)
{
    struct vali_display_transport transport;
    oserr_t                       status;

    if (g_machine.DisplayDriver != OS_EOK) {
        return g_machine.DisplayDriver;
    }
    transport = DisplayMesaTransportStart(&g_machine.Fixture);
    status = vali_display_open_transport(&transport, deadline, display);
    g_machine.Client = status == OS_EOK ? *display : NULL;
    return status;
}

/////////////////////////////////////////////////////////////////////////////
// The released events.

int __real_ctt_display_event_released_single(gracht_server_t* server, const gracht_conn_t client,
    const struct ctt_displayobjectref* image);

/** The storage of a held image of the service, by its reference. */
static const struct DisplayTestStorage*
__StorageOf(
    _In_ const struct ctt_displayobjectref* image)
{
    struct DisplayService* service = g_machine.Fixture.Service;
    uint32_t               i;
    uint32_t               j;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        for (j = 0; j < service->Info.MaxImagesPerSession; j++) {
            struct DisplaySessionSlot* session = &service->Sessions[i];
            struct DisplayObjectRef    reference;

            if (session->Images[j].State != DisplayImageHeld) {
                continue;
            }
            DisplayImageReference(session, &session->Images[j], &reference);
            if (reference.Slot == image->Slot && reference.Generation == image->Generation) {
                return session->Images[j].Storage.Storage;
            }
        }
    }
    assert(false);
    return NULL;
}

int
__wrap_ctt_display_event_released_single(
    _In_ gracht_server_t*                   server,
    _In_ const gracht_conn_t                client,
    _In_ const struct ctt_displayobjectref* image)
{
    if (g_machine.Releases == MachineReleasesSent) {
        return __real_ctt_display_event_released_single(server, client, image);
    }
    assert(g_held.Count < __HELD_RELEASES);
    g_held.Server = server;
    g_held.Client = client;
    g_held.Storages[g_held.Count] = __StorageOf(image);
    g_held.Images[g_held.Count++] = *image;
    return 0;
}

void
MachineSendReleases(void)
{
    uint32_t i;

    g_machine.Releases = MachineReleasesSent;
    for (i = 0; i < g_held.Count; i++) {
        assert(__real_ctt_display_event_released_single(g_held.Server, g_held.Client, &g_held.Images[i]) == 0);
    }
    g_held.Count = 0;
}

/////////////////////////////////////////////////////////////////////////////
// Start, stop and questions.

/** The start of a machine, up to the fixture. The two kinds of display differ in the start of that. */
static void
__Start(
    _In_ const char* suite,
    _In_ void        (*start)(struct DisplayTestFixture*, const char*, const struct DisplayDeviceInfo*))
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    memset(&g_machine, 0, sizeof(g_machine));
    memset(&g_held, 0, sizeof(g_held));
    g_machine.Clock = __CLOCK_START_NS;
    g_machine.CloseAnswer = OS_EBUSY;
    info.MaxImagesPerSession = VALI_DISPLAY_IMAGES;
    start(&g_machine.Fixture, suite, &info);
    g_machine.Fixture.Backend.PendingRule = DisplayTestPendingRefused;
    g_machine.Fixture.Backend.Modes[0][0].Width = MACHINE_WIDTH;
    g_machine.Fixture.Backend.Modes[0][0].Height = MACHINE_HEIGHT;
    DisplayOsHostStart(&g_machine.Fixture);
}

void
MachineStart(
    _In_ const char* suite)
{
    __Start(suite, DisplayTestStartWith);
}

void
MachineStartCopying(
    _In_ const char* suite)
{
    __Start(suite, DisplayTestStartCopying);
}

void
MachineChangeMode(
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t refreshRate)
{
    g_machine.Fixture.Backend.Modes[0][0] = (struct DisplayMode) {
        .Width = width, .Height = height, .RefreshRate = refreshRate, .Flags = DISPLAY_MODE_PREFERRED
    };
    g_machine.Fixture.Backend.Outputs[0].ModeCount = 1;
    g_machine.Fixture.Backend.Outputs[0].ListNumber++;
}

void
MachineStop(void)
{
    // The scaler takes a list that waits, also when nobody asked for the event.
    MachineSetDriver(MachineDisplayDriverRuns);
    MachineRefresh(1);
    DisplayOsHostCheckReleased();
    DriFrontendCheckReleased();
    DisplayTestStop(&g_machine.Fixture);
}

void
MachineRestartGraphics(void)
{
    g_machine.Graphics = OS_EOK;
    g_machine.Accepted = 0;
    g_machine.Ended = 0;
}

struct DisplayTestStorage*
MachineFindShared(
    _In_ const GrantToken_t* token)
{
    uint32_t i;

    for (i = 0; i < g_machine.Fixture.Backend.StorageCount; i++) {
        struct DisplayTestStorage* storage = &g_machine.Fixture.Backend.Storages[i];

        if (storage->State == DisplayTestStorageLive && storage->Share == DisplayTestShared &&
            storage->SharedToken.ControlHandleID == token->ControlHandleID &&
            storage->SharedToken.ExportGlobalHandleID == token->ExportGlobalHandleID &&
            memcmp(storage->SharedToken.Secret, token->Secret, sizeof(token->Secret)) == 0) {
            return storage;
        }
    }
    return NULL;
}

bool
MachineIsShown(
    _In_ const struct DisplayTestStorage* storage)
{
    const struct DisplayOutputSlot* output = &g_machine.Fixture.Service->Outputs[0];
    uint32_t                        i;

    for (i = 0; i < output->ListCount; i++) {
        if (output->Lists[i].Image != NULL && output->Lists[i].Image->Storage.Storage == storage) {
            return true;
        }
    }
    for (i = 0; i < g_held.Count; i++) {
        if (g_held.Storages[i] == storage) {
            return true;
        }
    }
    return false;
}

uint32_t
MachineImageNumber(
    _In_ const struct DisplayTestStorage* storage)
{
    uint32_t i;

    // The client numbers its images by their place in its table.
    for (i = 0; i < VALI_DISPLAY_IMAGES; i++) {
        if (g_machine.Client->images[i].state == VALI_DISPLAY_IMAGE_HELD &&
            __StorageOf(&g_machine.Client->images[i].ref) == storage) {
            return i + 1U;
        }
    }
    assert(false);
    return 0;
}

const struct DisplayTestStorage*
MachineOnScreen(void)
{
    const struct DisplayTestOutput* output = &g_machine.Fixture.Backend.Hardware[0];

    if (output->ListCount == 0 || output->Lists[0].Sequence != output->TakenSequence) {
        return NULL;
    }
    return output->Lists[0].Storage;
}

uint32_t
MachineLiveImages(void)
{
    return DisplayTestLiveStorages(&g_machine.Fixture.Backend);
}
