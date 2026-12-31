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
 * Board test service for the native Raspberry Pi 4 and 5 display driver.
 * Finds the display driver through deviced, opens a control session, creates
 * two XRGB8888 images of the size of the output's mode, paints image 0 red,
 * displays it, flips to image 1, verifies presented and released events, and
 * leaves image 1 visible on HDMI0.
 *
 * A service gets no command line, so the mode is built into the program as
 * the text DISPLAYTEST_ARGUMENTS (testing/sdtransfer_image.py --arguments):
 * - "" or "color-bars": the CPU paints SMPTE color bars into image 1.
 * - "color-bars-end": as color-bars, and the process ends 10 seconds later without
 *   close. The log of syslogd then comes back to the screen. For the run on QEMU
 *   (testing/fb_display_boot.py).
 * - "gpu-present": the program shares image 1 with the graphics service
 *   (share_image), and the V3D renders a square into it (gpu_present.c).
 *   The program waits for the GPU jobs itself, then presents image 1. That
 *   is stage 1 of docs/display-render-wait-design.md, where the display
 *   module does not wait for rendering yet.
 * - "gpu-render-wait": as gpu-present, but the display module waits for the
 *   GPU jobs (stage 4 of the render wait design). The program opens the
 *   display with version 2, checks feature bit 0, ties image 1 to the
 *   graphics device (attach_render_source) and waits for
 *   render_source_ready. It sends the jobs and presents image 1 at once with
 *   present_rendered and the newest request ID as the render point, without
 *   a wait of its own. Only after presented does it ask the driver whether
 *   the jobs ended and check the pixels.
 * - "session-end": the program starts a second process of itself, which
 *   takes the control session and ends without close, once by exit(0) and
 *   once by abort(). Each time the program must get control afterwards
 *   (session_end.c, E5 of docs/display-session-end-design.md).
 * - "graphics-end": the program shares image 1 and starts a second process
 *   of itself, which imports the image into a graphics session and ends
 *   without close, once by exit(0) and once by abort(). Each time the
 *   program must be able to import the image afterwards (graphics_end.c,
 *   stage 4 of the same document).
 * - "modes": the program shows every mode of the output for a few seconds, with a
 *   picture that tells the modes apart, and goes back to mode 0 (modes.c, S12 of
 *   docs/display-mode-setting-design.md).
 * - "hotplug": the program asks for the HDMI cable to be pulled and put back, and checks
 *   the events of the display module and the pictures around them (hotplug.c, HP11 of
 *   docs/display-hotplug-design.md).
 * - "console-back": the program lets the screen go back to the log of syslogd, first after
 *   its own session and then after a child process that crashed with its picture on the
 *   screen (console_back.c, stage 7c of docs/display-console-design.md).
 *
 * Every mode tries apply_state again while the display module answers that an earlier
 * list was not taken yet (apply.c).
 *
 * In every mode the program imports the session handle the reply of open
 * carries, and keeps it until it ends (docs/display-session-end-design.md).
 */

#include <ctt_display_service_client.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/services/process.h>
#include <os/shm.h>
#include <os/time.h>
#include <os/types/capabilities.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <stdlib.h>
#include <string.h>
#include <sys_process_service_client.h>

#include "../displayclient/device_search.h"
#include "../displayclient/display_session.h"
#include "apply.h"
#include "console_back.h"
#include "gpu_present.h"
#include "graphics_end.h"
#include "hotplug.h"
#include "modes.h"
#include "session_end.h"

#define __DISPLAY_VERSION 1U

// The stride of an image, rounded up to the alignment both display modules ask for
// (BCM_DISPLAY_STRIDE_ALIGNMENT). A row of 800 pixels has 3200 bytes, a row of 1366
// pixels 5464, which is no multiple of it.
#define __STRIDE_ALIGNMENT 64U
#define __ALIGN_UP(value, alignment) ((((value) + (alignment) - 1U) / (alignment)) * (alignment))
#define __EVENT_WAIT_SECONDS 5U

// How long the color-bars-end mode leaves the bars on the screen. The boot runner looks at
// the log a few times a second and stops the machine for its picture.
#define __BARS_HOLD_SECONDS 10U

// How long the gpu-present mode waits for the GPU jobs. The 16 clears of one
// tile each take far less. The driver's hang check resets a GPU that does
// not move for a second, so the jobs have ended either way within this time.
#define __GPU_WAIT_NS (UINT64_C(3) * 1000000000U)

// The longest summary line of the GPU part.
#define __SUMMARY_BYTES (V3D_TEST_REASON_BYTES + 64U)

// The contract version of the gpu-render-wait mode, the first with
// attach_render_source and present_rendered, and bit 0 of
// DisplayDeviceInfo.Features: the display can wait on rendering (display.gr).
#define __DISPLAY_RENDER_WAIT_VERSION 2U
#define __DISPLAY_FEATURE_RENDER_WAIT UINT64_C(1)

// The request ID of the present of image 1. apply_state of image 0 takes
// none.
#define __PRESENT_REQUEST_ID 1ULL

// The contract version of the session-end, the modes, the hotplug and the console-back
// mode, the newest one.
// Every version carries the token of the session handle in the reply of open.
#define __DISPLAY_NEWEST_VERSION 3U

// The path processd starts the program from (services/processd/services/
// discover.c), which the session-end, the graphics-end and the console-back mode
// start their child from as well.
#define __PROGRAM_PATH "/initfs/services/displaytest.dll"

// The longest command line the program reads, and the child's arguments.
#define __COMMAND_LINE_BYTES 256U

// The child_exited events that the modes with a child keep.
#define __CHILD_EXITS 4U

// The output_changed events that are kept until the hotplug mode takes them. A cable that
// bounces sends a few.
#define __OUTPUT_EVENTS 32U

// The mode, built in by testing/sdtransfer_image.py. A build without it runs
// the color bars.
#ifndef DISPLAYTEST_ARGUMENTS
#define DISPLAYTEST_ARGUMENTS ""
#endif

static_assert(sizeof(struct vali_link_message) <= sizeof(union V3dTestMessage),
              "union V3dTestMessage has no room for a Vali link message");

/** What the program shows on image 1, picked from DISPLAYTEST_ARGUMENTS. */
enum __Mode {
    __ModeUnknown = 0,
    __ModeColorBars,
    __ModeColorBarsEnd,
    __ModeGpuPresent,
    __ModeGpuRenderWait,
    __ModeSessionEnd,
    __ModeGraphicsEnd,
    __ModeModes,
    __ModeHotplug,
    __ModeConsoleBack,
    __ModeVirtioGpu
};

struct __DisplayEvents {
    struct usched_mtx        Lock;
    struct usched_cnd        Changed;
    uint32_t                 PresentedCount;
    struct ctt_displayobjectref LastPresented;
    uint64_t                 LastSequence;
    uint64_t                 LastPresentedTime;
    uint32_t                 ReleasedCount;
    struct ctt_displayobjectref LastReleased;
    uint32_t                 ReadyCount;
    struct ctt_displayobjectref LastReady;
    oserr_t                  LastReadyStatus;
};

struct __TestImage {
    struct ctt_displayobjectref Ref;
    OSHandle_t                  Handle;
    uint32_t*                   Pixels;
    uint64_t                    Size;
    uint32_t                    Width;
    uint32_t                    Height;
    uint32_t                    Stride;
};

/** Whether an entry of struct __ChildExits holds an event. */
enum __ChildExitState {
    __ChildExitFree = 0,
    __ChildExitReported
};

/**
 * The child_exited events of the session-end, the graphics-end and the console-back mode,
 * from the event handler, which runs on the job of the Gracht server. An event can come
 * before the answer to the spawn, so they are kept by process and looked up later.
 */
struct __ChildExits {
    struct usched_mtx Lock;
    struct usched_cnd Changed;
    struct {
        enum __ChildExitState          State;
        uuid_t                         Process;
        struct DisplaySessionEndReport Report;
    } Entries[__CHILD_EXITS];
};

/**
 * The output_changed events of the hotplug mode, from the event handler, which runs on
 * the job of the Gracht server.
 * Entries: A ring. The event with the number N is at N modulo __OUTPUT_EVENTS.
 * Added, Taken: How many events were put in and taken out.
 */
struct __OutputEvents {
    struct usched_mtx          Lock;
    struct usched_cnd          Changed;
    struct DisplayHotplugEvent Entries[__OUTPUT_EVENTS];
    uint32_t                   Added;
    uint32_t                   Taken;
};

// The searches for the two drivers, by index. The graphics driver is only looked for by the
// modes that use the GPU.
enum __Search {
    __SearchDisplay = 0,
    __SearchGraphics,
    __SearchCount
};

static struct DeviceSearch g_searches[__SearchCount] = {
    [__SearchDisplay] = { .ProtocolId = SERVICE_CTT_DISPLAY_ID },
    [__SearchGraphics] = { .ProtocolId = SERVICE_CTT_GRAPHICS_ID }
};

static struct __DisplayEvents g_events;
static struct __ChildExits    g_childExits;
static struct __OutputEvents  g_outputEvents;

// The run of the GPU part. It keeps the list image of a tile, so it lives
// here and not on the stack of the main job.
static struct DisplayGpuRun g_gpu;

// The graphics session of the graphics-end mode, of the program or of its
// child. Its table of held objects is too large for the stack as well.
static struct V3dTestRun g_graphicsEnd;

static void
__OnPresented(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const uint32_t                    output,
    _In_ const struct ctt_displayobjectref* image,
    _In_ const uint64_t                    sequence,
    _In_ const uint64_t                    time)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    _CRT_UNUSED(output);

    usched_mtx_lock(&g_events.Lock);
    g_events.PresentedCount++;
    g_events.LastPresented = *image;
    g_events.LastSequence = sequence;
    g_events.LastPresentedTime = time;
    usched_cnd_notify_all(&g_events.Changed);
    usched_mtx_unlock(&g_events.Lock);
}

static void
__OnReleased(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const struct ctt_displayobjectref* image)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    usched_mtx_lock(&g_events.Lock);
    g_events.ReleasedCount++;
    g_events.LastReleased = *image;
    usched_cnd_notify_all(&g_events.Changed);
    usched_mtx_unlock(&g_events.Lock);
}

static void
__OnRenderSourceReady(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const struct ctt_displayobjectref* image,
    _In_ const oserr_t                     status)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    usched_mtx_lock(&g_events.Lock);
    g_events.ReadyCount++;
    g_events.LastReady = *image;
    g_events.LastReadyStatus = status;
    usched_cnd_notify_all(&g_events.Changed);
    usched_mtx_unlock(&g_events.Lock);
}

static enum DisplayHotplugState
__HotplugState(
    _In_ enum ctt_displayoutputstate state)
{
    switch (state) {
        case CTT_DISPLAYOUTPUTSTATE_CONNECTED: return DisplayHotplugConnected;
        case CTT_DISPLAYOUTPUTSTATE_DISCONNECTED: return DisplayHotplugDisconnected;
        case CTT_DISPLAYOUTPUTSTATE_UNKNOWN: break;
    }
    return DisplayHotplugUnknown;
}

static void
__OnOutputChanged(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const uint32_t                    output,
    _In_ const enum ctt_displayoutputstate state)
{
    OSTimestamp_t               now = { 0 };
    struct DisplayHotplugEvent* event;
    oserr_t                     status;

    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        ERROR("displaytest: reading the time of an output_changed event failed: %u", status);
    }
    if (output != 0U) {
        WARNING("displaytest: output_changed of output %u is not used", output);
        return;
    }

    usched_mtx_lock(&g_outputEvents.Lock);
    if (g_outputEvents.Added - g_outputEvents.Taken == __OUTPUT_EVENTS) {
        usched_mtx_unlock(&g_outputEvents.Lock);
        ERROR("displaytest: no room for an output_changed event");
        return;
    }
    event = &g_outputEvents.Entries[g_outputEvents.Added % __OUTPUT_EVENTS];
    event->State = __HotplugState(state);
    event->Time = (uint64_t)now.Seconds * 1000000000U + (uint64_t)now.Nanoseconds;
    g_outputEvents.Added++;
    usched_cnd_notify_all(&g_outputEvents.Changed);
    usched_mtx_unlock(&g_outputEvents.Lock);
}

static void
__OnChildExited(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     handle,
    _In_ const uint64_t   principal,
    _In_ const int        exitCode,
    _In_ const uint8_t    crashed)
{
    uint32_t i;

    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    _CRT_UNUSED(principal);

    usched_mtx_lock(&g_childExits.Lock);
    for (i = 0; i < __CHILD_EXITS; i++) {
        if (g_childExits.Entries[i].State == __ChildExitFree) {
            g_childExits.Entries[i].State = __ChildExitReported;
            g_childExits.Entries[i].Process = handle;
            g_childExits.Entries[i].Report.ExitCode = exitCode;
            g_childExits.Entries[i].Report.Ending = crashed ? DisplaySessionEndCrashed : DisplaySessionEndExited;
            usched_cnd_notify_all(&g_childExits.Changed);
            break;
        }
    }
    usched_mtx_unlock(&g_childExits.Lock);
    if (i == __CHILD_EXITS) {
        ERROR("displaytest: no room for the child_exited event of process %u", handle);
    }
}

static const struct sys_process_client_events g_processEvents = {
    .child_exited = __OnChildExited
};

static const struct ctt_display_client_events g_displayEvents = {
    .presented = __OnPresented,
    .released = __OnReleased,
    .output_changed = __OnOutputChanged,
    .render_source_ready = __OnRenderSourceReady
};

static bool
__SameObject(
    _In_ const struct ctt_displayobjectref* a,
    _In_ const struct ctt_displayobjectref* b)
{
    return a->Slot == b->Slot && a->Generation == b->Generation && a->Type == b->Type;
}

static oserr_t
__DeadlineAfterSeconds(
    _In_  uint32_t         seconds,
    _Out_ struct timespec* deadlineOut)
{
    OSTimestamp_t now;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        return status;
    }
    deadlineOut->tv_sec = (time_t)(now.Seconds + (int64_t)seconds);
    deadlineOut->tv_nsec = (long)now.Nanoseconds;
    return OS_EOK;
}

/**
 * @brief Subscribes to the device events of deviced. Called once, before the first search.
 */
static oserr_t
__SubscribeToDevices(void)
{
    oserr_t status = DeviceSearchSubscribe();

    if (status != OS_EOK) {
        ERROR("displaytest: FAIL subscribing to the device events of deviced: %u", status);
    }
    return status;
}

/** Finds the first device of a search. A failure is logged with the name of the device. */
static oserr_t
__FindDriver(
    _In_  enum __Search search,
    _In_  const char*   name,
    _Out_ uuid_t*       deviceIdOut,
    _Out_ uuid_t*       driverIdOut)
{
    oserr_t status = DeviceSearchFind(&g_searches[search], deviceIdOut, driverIdOut);

    if (status == OS_ETIMEOUT) {
        ERROR("displaytest: FAIL no %s device found within %u s", name, DEVICE_SEARCH_WAIT_SECONDS);
    } else if (status != OS_EOK) {
        ERROR("displaytest: FAIL looking for the %s device: %u", name, status);
    }
    return status;
}

/**
 * @brief Drops the program's reference of an image (release_image). The display
 * module keeps the storage while the image is on the screen. A failure is logged.
 */
static void
__ReleaseImage(
    _In_ uuid_t                              driverId,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);
    oserr_t                  status;
    oserr_t                  answer = OS_EOK;
    int                      result;

    result = ctt_display_release_image(GetGrachtClient(), &msg.base, session, image);
    status = DisplayClientAwait(&msg, result, "release_image");
    if (status != OS_EOK) {
        ERROR("displaytest: the image in slot %u may not be released", image->Slot);
        return;
    }
    result = ctt_display_release_image_result(GetGrachtClient(), &msg.base, &answer);
    if (result != 0 || answer != OS_EOK) {
        ERROR("displaytest: releasing the image in slot %u failed: status=%u ipc=%i", image->Slot, answer, result);
    }
}

/**
 * @brief Attaches the token of an image and maps its storage for the CPU.
 */
static oserr_t
__MapImage(
    _In_  const struct sys_grant_token* wireToken,
    _In_  uint64_t                      size,
    _Out_ OSHandle_t*                   handleOut)
{
    GrantToken_t token = { 0 };
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        ERROR("displaytest: converting image grant token failed: %u", status);
        return status;
    }
    status = SHMAttachToken(&token, handleOut);
    if (status != OS_EOK) {
        ERROR("displaytest: SHMAttachToken of an image failed: %u", status);
        return status;
    }
    status = SHMMap(handleOut, 0U, (size_t)size, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) {
        ERROR("displaytest: SHMMap of an image failed: %u", status);
        SHMRelease(handleOut);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief Creates an image of a size and maps it. Every failure is logged, and leaves
 * no image. The caller decides whether it ends the test.
 */
static oserr_t
__CreateImage(
    _In_  uuid_t                              driverId,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint64_t                            creationId,
    _In_  uint32_t                            width,
    _In_  uint32_t                            height,
    _Out_ struct __TestImage*                 imageOut)
{
    struct vali_link_message           msg = VALI_MSG_INIT_HANDLE(driverId);
    struct ctt_displayimagedescription desc = { 0 };
    struct ctt_displayobjectref        ref = { 0 };
    struct sys_grant_token             wireToken = { 0 };
    OSHandle_t                         handle = { 0 };
    uint64_t                           size = 0;
    oserr_t                            status = OS_EOK;
    int                                result;

    desc.Format = CTT_DISPLAYFORMAT_XRGB8888;
    desc.Layout = CTT_DISPLAYLAYOUT_LINEAR;
    desc.Width = width;
    desc.Height = height;
    desc.Stride = __ALIGN_UP(width * 4U, __STRIDE_ALIGNMENT);
    desc.Offset = 0U;

    result = ctt_display_create_image(GetGrachtClient(), &msg.base, session, creationId, &desc);
    status = DisplayClientAwait(&msg, result, "create_image");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_create_image_result(GetGrachtClient(), &msg.base, &status, &ref, &wireToken, &size);
    if (result != 0) {
        ERROR("displaytest: reading the answer of create_image failed: %i", result);
        return OS_EPROTOCOL;
    }
    if (status != OS_EOK) {
        ERROR("displaytest: create_image of %ux%u pixels returned %u", width, height, status);
        return status;
    }

    status = __MapImage(&wireToken, size, &handle);
    if (status != OS_EOK) {
        __ReleaseImage(driverId, session, &ref);
        return status;
    }

    imageOut->Ref = ref;
    imageOut->Handle = handle;
    imageOut->Pixels = SHMBuffer(&handle);
    imageOut->Size = size;
    imageOut->Width = width;
    imageOut->Height = height;
    imageOut->Stride = desc.Stride;
    return OS_EOK;
}

static void
__PaintSolid(
    _In_ struct __TestImage* image,
    _In_ uint32_t            color)
{
    uint32_t rowPixels = image->Stride / 4U;

    for (uint32_t y = 0; y < image->Height; y++) {
        uint32_t* row = image->Pixels + (size_t)y * rowPixels;

        for (uint32_t x = 0; x < image->Width; x++) {
            row[x] = color;
        }
    }
}

static void
__PaintColorBars(
    _In_ struct __TestImage* image)
{
    static const uint32_t bars[8] = {
        0x00FFFFFFU, // White
        0x00FFFF00U, // Yellow
        0x0000FFFFU, // Cyan
        0x0000FF00U, // Green
        0x00FF00FFU, // Magenta
        0x00FF0000U, // Red
        0x000000FFU, // Blue
        0x00000000U  // Black
    };
    uint32_t rowPixels = image->Stride / 4U;

    for (uint32_t y = 0; y < image->Height; y++) {
        uint32_t* row = image->Pixels + (size_t)y * rowPixels;

        for (uint32_t x = 0; x < image->Width; x++) {
            uint32_t bar = (x * 8U) / image->Width;

            row[x] = bars[bar < 8U ? bar : 7U];
        }
    }
}

/**
 * @brief Waits until an image is on the screen.
 * @param expectedCount How many presented events must have come. An event that came
 *        before the image was sent does not count then.
 * @return OS_EOK, or OS_ETIMEOUT. An event of another image does not end the wait. It can
 *         come first, when the list before was only taken while apply_state was tried
 *         again.
 */
static oserr_t
__WaitForPresented(
    _In_ uint32_t                          expectedCount,
    _In_ const struct ctt_displayobjectref* expectedImage)
{
    struct timespec deadline;
    oserr_t         status;

    status = __DeadlineAfterSeconds(__EVENT_WAIT_SECONDS, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&g_events.Lock);
    while (g_events.PresentedCount < expectedCount || !__SameObject(&g_events.LastPresented, expectedImage)) {
        if (usched_cnd_timedwait(&g_events.Changed, &g_events.Lock, &deadline) != 0) {
            break;
        }
    }
    if (g_events.PresentedCount < expectedCount || !__SameObject(&g_events.LastPresented, expectedImage)) {
        usched_mtx_unlock(&g_events.Lock);
        return OS_ETIMEOUT;
    }
    usched_mtx_unlock(&g_events.Lock);
    return OS_EOK;
}

static oserr_t
__WaitForReleased(
    _In_ uint32_t                          expectedCount,
    _In_ const struct ctt_displayobjectref* expectedImage)
{
    struct timespec deadline;
    oserr_t         status;

    status = __DeadlineAfterSeconds(__EVENT_WAIT_SECONDS, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&g_events.Lock);
    while (g_events.ReleasedCount < expectedCount) {
        if (usched_cnd_timedwait(&g_events.Changed, &g_events.Lock, &deadline) != 0) {
            break;
        }
    }
    if (g_events.ReleasedCount < expectedCount || !__SameObject(&g_events.LastReleased, expectedImage)) {
        usched_mtx_unlock(&g_events.Lock);
        return OS_ETIMEOUT;
    }
    usched_mtx_unlock(&g_events.Lock);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The transport of the GPU part: the process client, with every call
// addressed to the IPC handle of the graphics driver.

static void
__GraphicsPrepare(
    _In_  void*                 context,
    _Out_ union V3dTestMessage* message)
{
    uuid_t*                  driver = context;
    struct vali_link_message link = VALI_MSG_INIT_HANDLE(*driver);

    memcpy(message->Bytes, &link, sizeof(link));
}

static oserr_t
__GraphicsAwait(
    _In_ void*                          context,
    _In_ struct gracht_message_context* message)
{
    _CRT_UNUSED(context);

    // The asynchronous wait lets the Gracht server job receive the reply on
    // the process client while this job waits.
    if (gracht_client_await(GetGrachtClient(), message, GRACHT_AWAIT_ASYNC) != 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static uint64_t
__GraphicsNow(
    _In_ void* context)
{
    OSTimestamp_t now;
    _CRT_UNUSED(context);

    // A failed read gives a deadline of 0 plus the wait, which has passed:
    // the driver then answers the wait at once with a timeout.
    if (OSGetTime(OSTimeSource_MONOTONIC, &now) != OS_EOK) {
        ERROR("displaytest: reading the monotonic clock failed");
        return 0;
    }
    return (uint64_t)now.Seconds * 1000000000U + (uint64_t)now.Nanoseconds;
}

/**
 * @brief Finds the graphics driver and fills the transport that reaches it.
 * driverIdOut is the context of the transport, so it must stay valid as long
 * as the transport is used.
 */
static oserr_t
__FindGraphics(
    _Out_ uuid_t*                  deviceIdOut,
    _Out_ uuid_t*                  driverIdOut,
    _Out_ struct V3dTestTransport* transportOut)
{
    oserr_t status;

    status = __FindDriver(__SearchGraphics, "graphics", deviceIdOut, driverIdOut);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("displaytest: found graphics device %u on driver %u", *deviceIdOut, *driverIdOut);
    transportOut->Client = GetGrachtClient();
    transportOut->Context = driverIdOut;
    transportOut->Prepare = __GraphicsPrepare;
    transportOut->Await = __GraphicsAwait;
    transportOut->Now = __GraphicsNow;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The steps of both modes.

/**
 * The display session and what the program learned about output 0.
 * Session: The control session, with the driver it belongs to and its handle.
 * ModeCount, ListNumber: The number of modes of output 0, and the number of
 *                        their list, which apply_state names.
 * Mode: Mode 0 of the output.
 * NextCreationId: The creation ID of the next image of the session.
 */
struct __Display {
    struct DisplayClientSession Session;
    uint32_t                    ModeCount;
    uint32_t                    ListNumber;
    struct ctt_displaymode      Mode;
    uint64_t                    NextCreationId;
};

static enum __Mode
__ParseMode(
    _In_ const char* arguments)
{
    if (strcmp(arguments, "") == 0 || strcmp(arguments, "color-bars") == 0) {
        return __ModeColorBars;
    }
    if (strcmp(arguments, "color-bars-end") == 0) {
        return __ModeColorBarsEnd;
    }
    if (strcmp(arguments, "gpu-present") == 0) {
        return __ModeGpuPresent;
    }
    if (strcmp(arguments, "gpu-render-wait") == 0) {
        return __ModeGpuRenderWait;
    }
    if (strcmp(arguments, "session-end") == 0) {
        return __ModeSessionEnd;
    }
    if (strcmp(arguments, "graphics-end") == 0) {
        return __ModeGraphicsEnd;
    }
    if (strcmp(arguments, "modes") == 0) {
        return __ModeModes;
    }
    if (strcmp(arguments, "hotplug") == 0) {
        return __ModeHotplug;
    }
    if (strcmp(arguments, "console-back") == 0) {
        return __ModeConsoleBack;
    }
    if (strcmp(arguments, "virtio-gpu") == 0) {
        return __ModeVirtioGpu;
    }
    return __ModeUnknown;
}

/**
 * @brief Finds the display driver and subscribes to its events.
 */
static oserr_t
__FindDisplay(
    _Out_ struct __Display* display)
{
    struct vali_link_message msg;
    oserr_t                  status;
    int                      result;

    memset(display, 0, sizeof(*display));
    status = __FindDriver(__SearchDisplay, "display", &display->Session.DeviceId, &display->Session.DriverId);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("displaytest: found device %u on driver %u", display->Session.DeviceId, display->Session.DriverId);

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_subscribe(GetGrachtClient(), &msg.base);
    if (result != 0) {
        ERROR("displaytest: FAIL ctt_display_subscribe: %i", result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Reads output 0 (get_output) and keeps its count of modes and its list number,
 * which the next apply_state sends.
 * @return As DisplayClientGetOutput. The caller logs the status.
 */
static oserr_t
__ReadOutput(
    _In_  struct __Display*             display,
    _Out_ struct ctt_displayoutputinfo* infoOut)
{
    oserr_t status = DisplayClientGetOutput(&display->Session, infoOut);

    if (status != OS_EOK) {
        return status;
    }
    display->ModeCount = infoOut->ModeCount;
    display->ListNumber = infoOut->ListNumber;
    return OS_EOK;
}

/**
 * @brief Opens a control session with the contract version given, imports
 * its session handle and reads mode 0 of output 0.
 * @return OS_EOK, the status of open, or another failure (logged). An
 *         OS_EBUSY of open is logged only with quiet set to false.
 */
static oserr_t
__OpenControl(
    _In_ struct __Display* display,
    _In_ uint32_t          version,
    _In_ bool              quiet)
{
    struct ctt_displayoutputinfo outputInfo = { 0 };
    oserr_t                      status;

    status = DisplayClientOpen(&display->Session, version, DISPLAY_CLIENT_CONTROL);
    if (status != OS_EOK) {
        if (!quiet || status != OS_EBUSY) {
            ERROR("displaytest: FAIL open returned status=%u", status);
        }
        return status;
    }
    NOTICE("displaytest: session handle %u imported, the session ends with this process", display->Session.Handle.ID);
    display->NextCreationId = 1ULL;

    status = __ReadOutput(display, &outputInfo);
    if (status != OS_EOK || outputInfo.ModeCount == 0U) {
        ERROR("displaytest: FAIL get_output status=%u modes=%u", status, outputInfo.ModeCount);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    status = DisplayClientGetMode(&display->Session, 0U, &display->Mode);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL get_mode status=%u", status);
        return status;
    }
    NOTICE("displaytest: output 0 mode 0 is %ux%u @ %u mHz",
           display->Mode.Width, display->Mode.Height, display->Mode.RefreshRate);
    return OS_EOK;
}

/**
 * @brief Finds the display driver, subscribes to its events, opens a control
 * session with the contract version given and reads mode 0 of output 0.
 */
static oserr_t
__OpenDisplay(
    _In_  uint32_t          version,
    _Out_ struct __Display* display)
{
    oserr_t status;

    status = __FindDisplay(display);
    if (status != OS_EOK) {
        return status;
    }
    return __OpenControl(display, version, false);
}

/** The state that __ApplyImage applies to output 0. */
struct __ApplyContext {
    const struct __Display* Display;
    struct ctt_displaystate State;
};

/**
 * @brief Sends apply_state once.
 * @return OS_EOK, the status the display module answered, or OS_EPROTOCOL when
 *         the call failed (logged).
 */
static oserr_t
__ApplyOnce(
    _In_ void* context)
{
    struct __ApplyContext*   apply = context;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(apply->Display->Session.DriverId);
    oserr_t                  status = OS_EOK;
    int                      result;

    result = ctt_display_apply_state(GetGrachtClient(), &msg.base, &apply->Display->Session.Reference, 0U,
                                     &apply->State);
    status = DisplayClientAwait(&msg, result, "apply_state");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_apply_state_result(GetGrachtClient(), &msg.base, &status);
    if (result != 0) {
        ERROR("displaytest: reading the answer of apply_state failed: %i", result);
        return OS_EPROTOCOL;
    }
    return status;
}

static void
__ApplySleep(
    _In_ void*    context,
    _In_ uint64_t nanoseconds)
{
    _CRT_UNUSED(context);
    if (usched_job_sleep_us(nanoseconds / 1000U) != 0) {
        ERROR("displaytest: sleeping between two tries of apply_state failed: %i", errno);
    }
}

/**
 * @brief Shows an image on output 0 in one mode of its list (apply_state). Tries again
 * while an earlier list is not taken yet (apply.h).
 * @param refreshMillihertz The refresh rate of the mode.
 * @return OS_EOK, the status the display module answered, or another failure of
 *         DisplayApplyRun. The caller logs the status.
 */
static oserr_t
__ApplyImage(
    _In_ const struct __Display*   display,
    _In_ uint32_t                  mode,
    _In_ uint32_t                  refreshMillihertz,
    _In_ const struct __TestImage* image)
{
    struct __ApplyContext    context = {
        .Display = display,
        .State = {
            .Kind = CTT_DISPLAYSTATEKIND_IMAGE,
            .Mode = mode,
            .ListNumber = display->ListNumber,
            .Image = image->Ref
        }
    };
    struct DisplayApplyCalls calls = {
        .Context = &context,
        .Apply = __ApplyOnce,
        .Now = __GraphicsNow,
        .Sleep = __ApplySleep
    };

    return DisplayApplyRun(&calls, refreshMillihertz);
}

/**
 * @brief Creates both images, paints image 0 red and shows it with
 * apply_state. The output then runs on the module's own lists.
 */
static oserr_t
__ShowFirstImage(
    _In_  const struct __Display* display,
    _Out_ struct __TestImage*     images)
{
    oserr_t status;

    status = __CreateImage(display->Session.DriverId, &display->Session.Reference, 1ULL, display->Mode.Width,
                           display->Mode.Height, &images[0]);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL creating image 0: %u", status);
        return status;
    }
    status = __CreateImage(display->Session.DriverId, &display->Session.Reference, 2ULL, display->Mode.Width,
                           display->Mode.Height, &images[1]);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL creating image 1: %u", status);
        return status;
    }
    __PaintSolid(&images[0], 0x00FF0000U);

    status = __ApplyImage(display, 0U, display->Mode.RefreshRate, &images[0]);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL apply_state status=%u", status);
        return status;
    }

    status = __WaitForPresented(1U, &images[0].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for presented event of image 0: %u", status);
        return status;
    }
    NOTICE("displaytest: image 0 (solid red) presented");
    return OS_EOK;
}

/**
 * @brief Presents image 1 and waits until the hardware shows it and let go
 * of image 0.
 */
static oserr_t
__FlipToSecondImage(
    _In_ const struct __Display*  display,
    _In_ const struct __TestImage* images)
{
    struct vali_link_message msg;
    oserr_t                  status = OS_EOK;
    int                      result;

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_present(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, &images[1].Ref, 1ULL);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_present_result(GetGrachtClient(), &msg.base, &status) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL present status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    status = __WaitForPresented(2U, &images[1].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for presented event of image 1: %u", status);
        return status;
    }
    status = __WaitForReleased(1U, &images[0].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for released event of image 0: %u", status);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief Asks the display module for the shared token of an image
 * (share_image), which the graphics service can attach.
 */
static oserr_t
__ShareImage(
    _In_  const struct __Display*  display,
    _In_  const struct __TestImage* image,
    _Out_ struct sys_grant_token*  tokenOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    oserr_t                  status = OS_EOK;
    int                      result;

    result = ctt_display_share_image(GetGrachtClient(), &msg.base, &display->Session.Reference, &image->Ref);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_share_image_result(GetGrachtClient(), &msg.base, &status, tokenOut) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL share_image status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }
    NOTICE("displaytest: image 1 shared, token export %u", tokenOut->export_id);
    return OS_EOK;
}

/**
 * @brief Shows image 0 in red and then the color bars.
 * @return OS_EOK after the PASS line. A failure is logged.
 */
static oserr_t
__RunColorBars(
    _In_ const struct __Display* display)
{
    struct __TestImage images[2];
    oserr_t            status;

    memset(images, 0, sizeof(images));
    status = __ShowFirstImage(display, images);
    if (status != OS_EOK) {
        return status;
    }
    __PaintColorBars(&images[1]);
    status = __FlipToSecondImage(display, images);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("displaytest: PASS color bars active on HDMI0");
    return OS_EOK;
}

/**
 * @brief Runs the color-bars mode, leaves the bars on the screen for a while and ends the
 * process without close. A run that failed does not end it, as in the color-bars mode.
 */
static void
__RunColorBarsEnd(
    _In_ const struct __Display* display)
{
    if (__RunColorBars(display) != OS_EOK) {
        return;
    }
    if (usched_job_sleep_us((uint64_t)__BARS_HOLD_SECONDS * 1000000U) != 0) {
        ERROR("displaytest: FAIL color-bars-end: sleeping while the color bars are shown failed: %i", errno);
        return;
    }

    // syslogd draws the debug level, but not the level of NOTICE. So this line is on the
    // screen when the log is back, and an old frame of the log does not have it.
    DEBUG("displaytest: color-bars-end: ending without close, the log should come back to the screen");
    exit(0);
}

static oserr_t
__RunVirtioGpuCursor(
    _In_ const struct __Display* display,
    _In_ uint64_t                creationId)
{
    struct vali_link_message           msg;
    struct ctt_displayimagedescription desc = {
        .Format = CTT_DISPLAYFORMAT_ARGB8888,
        .Layout = CTT_DISPLAYLAYOUT_LINEAR,
        .Width = 64U,
        .Height = 64U,
        .Stride = 256U,
        .Offset = 0U
    };
    struct ctt_displayobjectref        ref = { 0 };
    struct sys_grant_token             wireToken = { 0 };
    struct ctt_displaycursorstate      cursor = { 0 };
    OSHandle_t                         handle = { 0 };
    uint32_t*                          pixels;
    uint64_t                           size = 0;
    oserr_t                            status = OS_EOK;
    int                                result;

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_create_image(GetGrachtClient(), &msg.base, &display->Session.Reference, creationId, &desc);
    status = DisplayClientAwait(&msg, result, "create_image");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_create_image_result(GetGrachtClient(), &msg.base, &status, &ref, &wireToken, &size);
    if (result != 0 || status != OS_EOK) {
        ERROR("displaytest: FAIL cursor create_image status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    status = __MapImage(&wireToken, size, &handle);
    if (status != OS_EOK) {
        __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &ref);
        return status;
    }
    pixels = SHMBuffer(&handle);
    for (uint32_t i = 0; i < 64U * 64U; i++) {
        pixels[i] = 0xFFFF0000U;
    }

    cursor.Kind = CTT_DISPLAYCURSORKIND_IMAGE;
    cursor.Image = ref;
    cursor.X = 40;
    cursor.Y = 30;
    cursor.HotX = 2U;
    cursor.HotY = 2U;
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_set_cursor(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, &cursor);
    status = DisplayClientAwait(&msg, result, "set_cursor");
    if (status == OS_EOK) {
        result = ctt_display_set_cursor_result(GetGrachtClient(), &msg.base, &status);
    }
    if (result != 0 || status != OS_EOK) {
        ERROR("displaytest: FAIL set_cursor(IMAGE) status=%u ipc=%i", status, result);
        SHMRelease(&handle);
        __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &ref);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_move_cursor(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, 120, 90);
    status = DisplayClientAwait(&msg, result, "move_cursor");
    if (status == OS_EOK) {
        result = ctt_display_move_cursor_result(GetGrachtClient(), &msg.base, &status);
    }
    if (result != 0 || status != OS_EOK) {
        ERROR("displaytest: FAIL move_cursor status=%u ipc=%i", status, result);
        SHMRelease(&handle);
        __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &ref);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    cursor = (struct ctt_displaycursorstate) { .Kind = CTT_DISPLAYCURSORKIND_OFF };
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    result = ctt_display_set_cursor(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, &cursor);
    status = DisplayClientAwait(&msg, result, "set_cursor");
    if (status == OS_EOK) {
        result = ctt_display_set_cursor_result(GetGrachtClient(), &msg.base, &status);
    }
    if (result != 0 || status != OS_EOK) {
        ERROR("displaytest: FAIL set_cursor(OFF) status=%u ipc=%i", status, result);
        SHMRelease(&handle);
        __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &ref);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    SHMRelease(&handle);
    __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &ref);
    NOTICE("displaytest: PASS virtio-gpu cursor plane");
    return OS_EOK;
}

static void
__RunVirtioGpu(
    _In_ const struct __Display* display)
{
    struct vali_link_message     msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    struct ctt_displaydeviceinfo info = { 0 };
    struct ctt_displaymode       altMode = { 0 };
    struct __TestImage           images[2];
    struct __TestImage           altImage = { 0 };
    uint64_t                     nextCreationId = 3ULL;
    oserr_t                      status = OS_EOK;
    int                          result;

    memset(images, 0, sizeof(images));
    result = ctt_display_get_device(GetGrachtClient(), &msg.base, 0U);
    status = DisplayClientAwait(&msg, result, "get_device");
    if (status != OS_EOK) {
        return;
    }
    result = ctt_display_get_device_result(GetGrachtClient(), &msg.base, &status, &info);
    if (result != 0 || status != OS_EOK) {
        ERROR("displaytest: FAIL get_device status=%u ipc=%i", status, result);
        return;
    }
    NOTICE("displaytest: device backend=%u features=0x%llx modes=%u",
           (unsigned int)info.Backend, (unsigned long long)info.Features, display->ModeCount);
    if (info.Backend != CTT_DISPLAYBACKEND_VIRTIO_GPU) {
        ERROR("displaytest: FAIL expected virtio-gpu backend, got %u", (unsigned int)info.Backend);
        return;
    }
    if ((info.Features & (1ULL << 2)) == 0ULL) {
        ERROR("displaytest: FAIL virtio-gpu missing cursor feature bit");
        return;
    }

    status = __ShowFirstImage(display, images);
    if (status != OS_EOK) {
        return;
    }
    __PaintColorBars(&images[1]);
    status = __FlipToSecondImage(display, images);
    if (status != OS_EOK) {
        return;
    }

    if (display->ModeCount > 1U) {
        status = DisplayClientGetMode(&display->Session, 1U, &altMode);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL get_mode(1) status=%u", status);
            return;
        }
        status = __CreateImage(display->Session.DriverId, &display->Session.Reference, nextCreationId++,
                               altMode.Width, altMode.Height, &altImage);
        if (status != OS_EOK) {
            return;
        }
        __PaintSolid(&altImage, 0x000000FFU);
        status = __ApplyImage(display, 1U, altMode.RefreshRate, &altImage);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL apply_state mode 1 status=%u", status);
            return;
        }
        status = __WaitForPresented(3U, &altImage.Ref);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL waiting for mode 1 presented: %u", status);
            return;
        }
        NOTICE("displaytest: PASS virtio-gpu mode switch to %ux%u", altMode.Width, altMode.Height);

        status = __ApplyImage(display, 0U, display->Mode.RefreshRate, &images[1]);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL apply_state mode 0 status=%u", status);
            return;
        }
        status = __WaitForPresented(4U, &images[1].Ref);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL waiting for mode 0 presented: %u", status);
            return;
        }
        SHMRelease(&altImage.Handle);
        __ReleaseImage(display->Session.DriverId, &display->Session.Reference, &altImage.Ref);
    }

    if (__RunVirtioGpuCursor(display, nextCreationId++) != OS_EOK) {
        return;
    }
    NOTICE("displaytest: PASS color bars active on HDMI0");
    if (usched_job_sleep_us((uint64_t)__BARS_HOLD_SECONDS * 1000000U) != 0) {
        ERROR("displaytest: FAIL virtio-gpu: sleeping while color bars are shown failed: %i", errno);
        return;
    }
    DEBUG("displaytest: virtio-gpu: ending without close, the log should come back to the screen");
    exit(0);
}

/**
 * @brief The gpu-present mode. Image 1 gets its background from the CPU and
 * a square from the V3D. The GPU part waits for its jobs before it returns,
 * so the image is complete when it is presented.
 */
static void
__RunGpuPresent(
    _In_ const struct __Display* display)
{
    struct __TestImage      images[2];
    struct sys_grant_token  token = { 0 };
    struct V3dTestTransport transport = { 0 };
    struct DisplayGpuImage  gpuImage = { 0 };
    char                    summary[__SUMMARY_BYTES];
    uuid_t                  graphicsDeviceId = UUID_INVALID;
    uuid_t                  graphicsDriverId = UUID_INVALID;

    memset(images, 0, sizeof(images));
    if (__ShowFirstImage(display, images) != OS_EOK) {
        return;
    }
    gpuImage.Token = &token;
    gpuImage.Width = images[1].Width;
    gpuImage.Height = images[1].Height;
    gpuImage.Stride = images[1].Stride;
    gpuImage.Pixels = images[1].Pixels;
    DisplayGpuPaintBackground(&gpuImage);
    if (__ShareImage(display, &images[1], &token) != OS_EOK) {
        return;
    }

    if (__FindGraphics(&graphicsDeviceId, &graphicsDriverId, &transport) != OS_EOK) {
        return;
    }

    DisplayGpuRender(&g_gpu, &transport, &gpuImage, __GPU_WAIT_NS);
    V3dTestSummary(&g_gpu.Run.Result, summary, sizeof(summary));
    if (g_gpu.Run.Result.Verdict != V3dTestPassed) {
        ERROR("%s", summary);
        ERROR("displaytest: FAIL gpu-present: the GPU did not render image 1");
        return;
    }
    NOTICE("%s", summary);

    if (__FlipToSecondImage(display, images) != OS_EOK) {
        return;
    }
    NOTICE("displaytest: PASS gpu-present image rendered by the V3D active on HDMI0");
}

/**
 * @brief Checks that the display device can wait on rendering: contract
 * version 2 or later and feature bit 0 (get_device).
 */
static oserr_t
__CheckRenderWait(
    _In_ const struct __Display* display)
{
    struct vali_link_message     msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    struct ctt_displaydeviceinfo info = { 0 };
    oserr_t                      status = OS_EOK;
    int                          result;

    result = ctt_display_get_device(GetGrachtClient(), &msg.base, 0U);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_get_device_result(GetGrachtClient(), &msg.base, &status, &info) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL get_device status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }
    if (info.CommonVersion < __DISPLAY_RENDER_WAIT_VERSION || (info.Features & __DISPLAY_FEATURE_RENDER_WAIT) == 0) {
        ERROR("displaytest: FAIL the display cannot wait on rendering: version %u, features 0x%llx",
              info.CommonVersion, (unsigned long long)info.Features);
        return OS_ENOTSUPPORTED;
    }
    NOTICE("displaytest: the display waits on rendering: version %u, features 0x%llx", info.CommonVersion,
           (unsigned long long)info.Features);
    return OS_EOK;
}

/**
 * @brief Ties image 1 to the graphics device (attach_render_source) and
 * waits for render_source_ready with EOK.
 */
static oserr_t
__AttachRenderSource(
    _In_ const struct __Display*   display,
    _In_ const struct __TestImage* image,
    _In_ uuid_t                    graphicsDeviceId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    struct timespec          deadline;
    oserr_t                  status = OS_EOK;
    int                      result;

    result = ctt_display_attach_render_source(GetGrachtClient(), &msg.base, &display->Session.Reference, &image->Ref,
                                              graphicsDeviceId);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_attach_render_source_result(GetGrachtClient(), &msg.base, &status) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL attach_render_source status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }

    status = __DeadlineAfterSeconds(__EVENT_WAIT_SECONDS, &deadline);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL reading monotonic clock: %u", status);
        return status;
    }
    usched_mtx_lock(&g_events.Lock);
    while (g_events.ReadyCount == 0) {
        if (usched_cnd_timedwait(&g_events.Changed, &g_events.Lock, &deadline) != 0) {
            break;
        }
    }
    if (g_events.ReadyCount == 0) {
        usched_mtx_unlock(&g_events.Lock);
        ERROR("displaytest: FAIL no render_source_ready within %u s", __EVENT_WAIT_SECONDS);
        return OS_ETIMEOUT;
    }
    status = g_events.LastReadyStatus;
    if (!__SameObject(&g_events.LastReady, &image->Ref) || status != OS_EOK) {
        usched_mtx_unlock(&g_events.Lock);
        ERROR("displaytest: FAIL render_source_ready for image slot %u returned %u", g_events.LastReady.Slot, status);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }
    usched_mtx_unlock(&g_events.Lock);
    NOTICE("displaytest: image 1 follows the jobs of graphics device %u", graphicsDeviceId);
    return OS_EOK;
}

/**
 * @brief Presents image 1 with present_rendered and renderPoint, without a
 * wait for the jobs, and waits until the hardware shows it and let go of
 * image 0. Logs how long after the answer the image was shown.
 */
static oserr_t
__PresentRendered(
    _In_ const struct __Display*   display,
    _In_ const struct __TestImage* images,
    _In_ uint64_t                  renderPoint)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    uint64_t                 answeredAt;
    uint64_t                 presentedAt;
    oserr_t                  status = OS_EOK;
    int                      result;

    result = ctt_display_present_rendered(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, &images[1].Ref,
                                          __PRESENT_REQUEST_ID, renderPoint);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_present_rendered_result(GetGrachtClient(), &msg.base, &status) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL present_rendered status=%u ipc=%i", status, result);
        return status != OS_EOK ? status : OS_EPROTOCOL;
    }
    answeredAt = __GraphicsNow(NULL);

    status = __WaitForPresented(2U, &images[1].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for presented event of image 1: %u", status);
        return status;
    }
    usched_mtx_lock(&g_events.Lock);
    presentedAt = g_events.LastPresentedTime;
    usched_mtx_unlock(&g_events.Lock);
    NOTICE("displaytest: image 1 presented with render point %llu, %lld us after present_rendered answered",
           (unsigned long long)renderPoint, ((long long)presentedAt - (long long)answeredAt) / 1000);

    status = __WaitForReleased(1U, &images[0].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for released event of image 0: %u", status);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief The steps of the gpu-render-wait mode between the GPU part's
 * preparation and its release. Each step logs its failure.
 */
static oserr_t
__RenderWaitSteps(
    _In_ const struct __Display*       display,
    _In_ const struct __TestImage*     images,
    _In_ const struct DisplayGpuImage* gpuImage,
    _In_ uuid_t                        graphicsDeviceId)
{
    uint64_t newest = 0;
    oserr_t  status;

    status = __AttachRenderSource(display, &images[1], graphicsDeviceId);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayGpuSubmit(&g_gpu, &newest);
    if (status != OS_EOK) {
        return status;
    }

    // No wait of the program between the jobs and the present: the display
    // module holds the present until the jobs ended.
    status = __PresentRendered(display, images, newest);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayGpuCheckEnded(&g_gpu);
    if (status != OS_EOK) {
        return status;
    }
    return DisplayGpuCompare(&g_gpu, gpuImage);
}

/**
 * @brief The gpu-render-wait mode. As gpu-present, but the display module
 * waits for the jobs, not the program.
 */
static void
__RunGpuRenderWait(
    _In_ const struct __Display* display)
{
    struct __TestImage      images[2];
    struct sys_grant_token  token = { 0 };
    struct V3dTestTransport transport = { 0 };
    struct DisplayGpuImage  gpuImage = { 0 };
    char                    summary[__SUMMARY_BYTES];
    uuid_t                  graphicsDeviceId = UUID_INVALID;
    uuid_t                  graphicsDriverId = UUID_INVALID;
    oserr_t                 status;

    memset(images, 0, sizeof(images));
    if (__CheckRenderWait(display) != OS_EOK) {
        return;
    }
    if (__ShowFirstImage(display, images) != OS_EOK) {
        return;
    }
    gpuImage.Token = &token;
    gpuImage.Width = images[1].Width;
    gpuImage.Height = images[1].Height;
    gpuImage.Stride = images[1].Stride;
    gpuImage.Pixels = images[1].Pixels;
    DisplayGpuPaintBackground(&gpuImage);
    if (__ShareImage(display, &images[1], &token) != OS_EOK) {
        return;
    }

    if (__FindGraphics(&graphicsDeviceId, &graphicsDriverId, &transport) != OS_EOK) {
        return;
    }

    // The session that imports the image stays open until the image was
    // shown, so its progress record keeps telling about the jobs.
    status = DisplayGpuPrepare(&g_gpu, &transport, &gpuImage, __GPU_WAIT_NS);
    if (status == OS_EOK) {
        status = __RenderWaitSteps(display, images, &gpuImage, graphicsDeviceId);
    }
    DisplayGpuRelease(&g_gpu);
    V3dTestSummary(&g_gpu.Run.Result, summary, sizeof(summary));
    if (status != OS_EOK || g_gpu.Run.Result.Verdict != V3dTestPassed) {
        ERROR("%s", summary);
        ERROR("displaytest: FAIL gpu-render-wait: the display module did not show the finished image 1");
        return;
    }
    NOTICE("%s", summary);
    NOTICE("displaytest: PASS gpu-render-wait image shown by the display module after the V3D jobs ended");
}

/////////////////////////////////////////////////////////////////////////////
// The calls of the session-end mode on Vali (session_end.h). Their context
// is the struct __Display of the process.

/**
 * @brief Starts the program again as a child with these arguments and
 * capabilities, and asks processd for its child_exited event.
 */
static oserr_t
__SpawnChild(
    _In_  const char*    arguments,
    _In_  Capabilities_t capabilities,
    _Out_ uuid_t*        childOut)
{
    OSProcessIdentity_t identity;
    OSProcessOptions_t* options;
    oserr_t             status;

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("displaytest: no memory for the options of the child");
        return OS_EOOM;
    }

    OSProcessOptionsSetArguments(options, arguments);
    OSProcessOptionsSetCapabilities(options, capabilities);
    OSProcessOptionsSetExitEvent(options, true);
    status = OSProcessSpawn(__PROGRAM_PATH, options, &identity);
    OSProcessOptionsDelete(options);
    if (status != OS_EOK) {
        ERROR("displaytest: starting %s with \"%s\" failed: %u", __PROGRAM_PATH, arguments, status);
        return status;
    }
    NOTICE("displaytest: started the child as process %u, group %llu", identity.Process,
           (unsigned long long)identity.Principal);
    *childOut = identity.Process;
    return OS_EOK;
}

static oserr_t
__SessionEndSpawnChild(
    _In_  void*                      context,
    _In_  enum DisplaySessionEndCase which,
    _Out_ uuid_t*                    childOut)
{
    char    arguments[__COMMAND_LINE_BYTES];
    oserr_t status;

    _CRT_UNUSED(context);
    status = DisplaySessionEndChildArguments(which, arguments, sizeof(arguments));
    if (status != OS_EOK) {
        ERROR("displaytest: the arguments of the child do not fit: %u", status);
        return status;
    }

    // The child needs display-control for its control session. processd
    // gives a capability only to a spawner that holds grant-control
    // (PmAuthorizeSpawn in services/processd/process.c), which the manifest
    // of this mode gives the program (displaytest-session-end.yaml).
    return __SpawnChild(arguments, CAPABILITY_DISPLAY_CONTROL, childOut);
}

/** Takes the child_exited event of child. Requires g_childExits.Lock. */
static bool
__TakeChildExit(
    _In_  uuid_t                          child,
    _Out_ struct DisplaySessionEndReport* reportOut)
{
    for (uint32_t i = 0; i < __CHILD_EXITS; i++) {
        if (g_childExits.Entries[i].State == __ChildExitReported && g_childExits.Entries[i].Process == child) {
            *reportOut = g_childExits.Entries[i].Report;
            g_childExits.Entries[i].State = __ChildExitFree;
            return true;
        }
    }
    return false;
}

static oserr_t
__SessionEndWaitChild(
    _In_  void*                           context,
    _In_  uuid_t                          child,
    _In_  uint64_t                        deadline,
    _Out_ struct DisplaySessionEndReport* reportOut)
{
    struct timespec until;
    bool            found;

    _CRT_UNUSED(context);
    until.tv_sec = (time_t)(deadline / 1000000000U);
    until.tv_nsec = (long)(deadline % 1000000000U);

    usched_mtx_lock(&g_childExits.Lock);
    found = __TakeChildExit(child, reportOut);
    while (!found) {
        if (usched_cnd_timedwait(&g_childExits.Changed, &g_childExits.Lock, &until) != 0) {
            found = __TakeChildExit(child, reportOut);
            break;
        }
        found = __TakeChildExit(child, reportOut);
    }
    usched_mtx_unlock(&g_childExits.Lock);
    return found ? OS_EOK : OS_ETIMEOUT;
}

static oserr_t
__SessionEndOpenControl(
    _In_ void* context)
{
    // An open that finds the child's session answers OS_EBUSY, which the
    // program tries again. session_end.c logs every other answer.
    return __OpenControl(context, __DISPLAY_NEWEST_VERSION, true);
}

static oserr_t
__SessionEndShowColor(
    _In_ void*    context,
    _In_ uint32_t color)
{
    struct __Display*  display = context;
    struct __TestImage image;
    uint32_t           presented;
    oserr_t            status;
    oserr_t            releaseStatus;

    status = __CreateImage(display->Session.DriverId, &display->Session.Reference, display->NextCreationId,
                           display->Mode.Width, display->Mode.Height, &image);
    if (status != OS_EOK) {
        return status;
    }
    display->NextCreationId++;
    __PaintSolid(&image, color);

    usched_mtx_lock(&g_events.Lock);
    presented = g_events.PresentedCount;
    usched_mtx_unlock(&g_events.Lock);
    status = __ApplyImage(display, 0U, display->Mode.RefreshRate, &image);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL apply_state of the picture 0x%08x: status=%u", color, status);
    } else {
        status = __WaitForPresented(presented + 1U, &image.Ref);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL waiting for the presented event of the picture 0x%08x: %u", color, status);
        } else {
            NOTICE("displaytest: picture 0x%08x presented", color);
        }
    }

    // The program draws nothing more into the image. The display module
    // keeps its storage while the image is shown.
    releaseStatus = SHMRelease(&image.Handle);
    if (releaseStatus != OS_EOK) {
        ERROR("displaytest: releasing the mapping of the picture 0x%08x failed: %u", color, releaseStatus);
    }
    return status;
}

static oserr_t
__SessionEndCloseControl(
    _In_ void* context)
{
    struct __Display* display = context;
    oserr_t           status;

    status = DisplayClientClose(&display->Session);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL closing the control session and its handle: %u", status);
        return status;
    }
    NOTICE("displaytest: control session closed, and its handle");
    return OS_EOK;
}

static void
__SessionEndEndProcess(
    _In_ void*                        context,
    _In_ enum DisplaySessionEndEnding how,
    _In_ int                          exitCode)
{
    _CRT_UNUSED(context);
    if (how == DisplaySessionEndCrashed) {
        abort();
    }
    exit(exitCode);
}

static uint64_t
__SessionEndNow(
    _In_ void* context)
{
    return __GraphicsNow(context);
}

static void
__SessionEndSleep(
    _In_ void*    context,
    _In_ uint64_t nanoseconds)
{
    _CRT_UNUSED(context);
    if (usched_job_sleep_us(nanoseconds / 1000U) != 0) {
        ERROR("displaytest: sleeping between two opens failed: %i", errno);
    }
}

static struct DisplaySessionEndCalls
__SessionEndCalls(
    _In_ struct __Display* display)
{
    struct DisplaySessionEndCalls calls = {
        .Context = display,
        .SpawnChild = __SessionEndSpawnChild,
        .WaitChildExit = __SessionEndWaitChild,
        .OpenControl = __SessionEndOpenControl,
        .ShowColor = __SessionEndShowColor,
        .CloseControl = __SessionEndCloseControl,
        .EndProcess = __SessionEndEndProcess,
        .Now = __SessionEndNow,
        .Sleep = __SessionEndSleep
    };
    return calls;
}

/**
 * @brief Registers for the child_exited events. processd sends the event to
 * the client that sent the spawn, which is this one
 * (OSProcessOptionsSetExitEvent).
 */
static oserr_t
__RegisterForChildExits(void)
{
    int result;

    result = sys_process_client_register(GetGrachtClient(), &g_processEvents);
    if (result != 0) {
        ERROR("displaytest: FAIL sys_process_client_register: %i", result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief The session-end mode of the program. It found the display and has
 * no session: the child takes control first.
 */
static void
__RunSessionEnd(
    _In_ struct __Display* display)
{
    struct DisplaySessionEndCalls calls = __SessionEndCalls(display);

    if (__RegisterForChildExits() != OS_EOK) {
        return;
    }
    (void)DisplaySessionEndRun(&calls);
}

/////////////////////////////////////////////////////////////////////////////
// The graphics-end mode (graphics_end.h).

static oserr_t
__GraphicsEndSpawnChild(
    _In_  void*                         context,
    _In_  enum DisplaySessionEndCase    which,
    _In_  const struct sys_grant_token* image,
    _Out_ uuid_t*                       childOut)
{
    char    arguments[__COMMAND_LINE_BYTES];
    oserr_t status;

    _CRT_UNUSED(context);
    status = DisplayGraphicsEndChildArguments(which, image, arguments, sizeof(arguments));
    if (status != OS_EOK) {
        ERROR("displaytest: the arguments of the child do not fit: %u", status);
        return status;
    }

    // The child talks to deviced and to the graphics driver only, which need
    // no capability. So the program needs none to start it.
    return __SpawnChild(arguments, 0, childOut);
}

/** The calls of the graphics-end mode. Their context is not used. */
static struct DisplayGraphicsEndCalls
__GraphicsEndCalls(
    _In_ const struct V3dTestTransport* transport)
{
    struct DisplayGraphicsEndCalls calls = {
        .Context = NULL,
        .Transport = transport,
        .SpawnChild = __GraphicsEndSpawnChild,
        .WaitChildExit = __SessionEndWaitChild,
        .EndProcess = __SessionEndEndProcess,
        .Now = __SessionEndNow,
        .Sleep = __SessionEndSleep
    };
    return calls;
}

/**
 * @brief The graphics-end mode of the program. Image 0 is shown red, and the
 * children import image 1. After both cases passed the program shows image 1,
 * which is green.
 */
static void
__RunGraphicsEnd(
    _In_ const struct __Display* display)
{
    struct __TestImage             images[2];
    struct sys_grant_token         token = { 0 };
    struct V3dTestTransport        transport = { 0 };
    struct DisplayGraphicsEndCalls calls;
    uuid_t                         graphicsDeviceId = UUID_INVALID;
    uuid_t                         graphicsDriverId = UUID_INVALID;

    memset(images, 0, sizeof(images));
    if (__ShowFirstImage(display, images) != OS_EOK) {
        return;
    }
    __PaintSolid(&images[1], DISPLAY_SESSION_END_PARENT_COLOR);
    if (__ShareImage(display, &images[1], &token) != OS_EOK) {
        return;
    }
    if (__FindGraphics(&graphicsDeviceId, &graphicsDriverId, &transport) != OS_EOK) {
        return;
    }
    if (__RegisterForChildExits() != OS_EOK) {
        return;
    }
    calls = __GraphicsEndCalls(&transport);
    if (DisplayGraphicsEndRun(&calls, &g_graphicsEnd, &token) != OS_EOK) {
        return;
    }
    if (__FlipToSecondImage(display, images) != OS_EOK) {
        ERROR("displaytest: showing image 1 after graphics-end failed");
        return;
    }
    NOTICE("displaytest: image 1 (solid green) presented");
}

/////////////////////////////////////////////////////////////////////////////
// The calls of the modes mode on Vali (modes.h).

/**
 * The context of the calls, which the hotplug mode uses as well.
 * Images: The image of each slot.
 * PresentedBefore: The presented events that came before the last apply_state or
 *                  present.
 * LastRequestId: The request ID of the last present.
 */
struct __ModesContext {
    struct __Display*  Display;
    struct __TestImage Images[DISPLAY_MODES_SLOTS];
    uint32_t           PresentedBefore;
    uint64_t           LastRequestId;
};

static oserr_t
__ModesReadMode(
    _In_  void*                    context,
    _In_  uint32_t                 index,
    _Out_ struct DisplayModesMode* modeOut)
{
    struct __ModesContext* modes = context;
    struct ctt_displaymode mode = { 0 };
    oserr_t                status;

    status = DisplayClientGetMode(&modes->Display->Session, index, &mode);
    if (status != OS_EOK) {
        return status;
    }
    modeOut->Width = mode.Width;
    modeOut->Height = mode.Height;
    modeOut->RefreshMillihertz = mode.RefreshRate;
    modeOut->Preferred = (mode.Flags & DISPLAY_CLIENT_MODE_PREFERRED) != 0;
    return OS_EOK;
}

static oserr_t
__ModesMakeImage(
    _In_  void*                     context,
    _In_  uint32_t                  slot,
    _In_  uint32_t                  width,
    _In_  uint32_t                  height,
    _Out_ struct DisplayModesImage* imageOut)
{
    struct __ModesContext* modes = context;
    struct __Display*      display = modes->Display;
    struct __TestImage*    image = &modes->Images[slot];
    oserr_t                status;

    status = __CreateImage(display->Session.DriverId, &display->Session.Reference, display->NextCreationId, width,
                           height, image);

    // An ID that made an image, also one that was released since, is used up.
    display->NextCreationId++;
    if (status != OS_EOK) {
        return status;
    }
    imageOut->Pixels = image->Pixels;
    imageOut->Width = image->Width;
    imageOut->Height = image->Height;
    imageOut->Stride = image->Stride;
    return OS_EOK;
}

// Notes how many presented events came, before a request that causes the next one.
static void
__ModesNotePresented(
    _In_ struct __ModesContext* modes)
{
    usched_mtx_lock(&g_events.Lock);
    modes->PresentedBefore = g_events.PresentedCount;
    usched_mtx_unlock(&g_events.Lock);
}

static oserr_t
__ModesApply(
    _In_ void*    context,
    _In_ uint32_t slot,
    _In_ uint32_t mode,
    _In_ uint32_t refreshMillihertz)
{
    struct __ModesContext* modes = context;

    __ModesNotePresented(modes);
    return __ApplyImage(modes->Display, mode, refreshMillihertz, &modes->Images[slot]);
}

static oserr_t
__ModesWaitShown(
    _In_ void*    context,
    _In_ uint32_t slot)
{
    struct __ModesContext* modes = context;

    return __WaitForPresented(modes->PresentedBefore + 1U, &modes->Images[slot].Ref);
}

static void
__ModesDropImage(
    _In_ void*    context,
    _In_ uint32_t slot)
{
    struct __ModesContext* modes = context;
    struct __TestImage*    image = &modes->Images[slot];
    oserr_t                status;

    status = SHMRelease(&image->Handle);
    if (status != OS_EOK) {
        ERROR("displaytest: releasing the mapping of the image in slot %u failed: %u", image->Ref.Slot, status);
    }
    __ReleaseImage(modes->Display->Session.DriverId, &modes->Display->Session.Reference, &image->Ref);
}

static uint64_t
__ModesNow(
    _In_ void* context)
{
    return __GraphicsNow(context);
}

static void
__ModesSleep(
    _In_ void*    context,
    _In_ uint64_t nanoseconds)
{
    _CRT_UNUSED(context);
    if (usched_job_sleep_us(nanoseconds / 1000U) != 0) {
        ERROR("displaytest: sleeping while a mode is shown failed: %i", errno);
    }
}

static struct DisplayModesCalls
__ModesCalls(
    _In_ struct __ModesContext* context)
{
    struct DisplayModesCalls calls = {
        .Context = context,
        .ReadMode = __ModesReadMode,
        .MakeImage = __ModesMakeImage,
        .Apply = __ModesApply,
        .WaitShown = __ModesWaitShown,
        .DropImage = __ModesDropImage,
        .Now = __ModesNow,
        .Sleep = __ModesSleep
    };
    return calls;
}

/**
 * @brief The modes mode of the program. The last picture stays on the screen.
 */
static void
__RunModes(
    _In_ struct __Display* display)
{
    struct __ModesContext    context = { .Display = display };
    struct DisplayModesCalls calls = __ModesCalls(&context);

    (void)DisplayModesRun(&calls, display->ModeCount);
}

/////////////////////////////////////////////////////////////////////////////
// The calls of the hotplug mode on Vali (hotplug.h). Their context is the one of the
// modes mode.

static oserr_t
__HotplugReadOutput(
    _In_  void*                        context,
    _Out_ struct DisplayHotplugOutput* outputOut)
{
    struct __ModesContext*       modes = context;
    struct ctt_displayoutputinfo info = { 0 };
    oserr_t                      status;

    status = __ReadOutput(modes->Display, &info);
    if (status != OS_EOK) {
        return status;
    }
    outputOut->State = __HotplugState(info.State);
    outputOut->ListNumber = info.ListNumber;
    outputOut->ModeCount = info.ModeCount;
    return OS_EOK;
}

static oserr_t
__HotplugPresent(
    _In_ void*    context,
    _In_ uint32_t slot)
{
    struct __ModesContext*   modes = context;
    const struct __Display*  display = modes->Display;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(display->Session.DriverId);
    oserr_t                  status = OS_EOK;

    __ModesNotePresented(modes);
    modes->LastRequestId++;
    if (ctt_display_present(GetGrachtClient(), &msg.base, &display->Session.Reference, 0U, &modes->Images[slot].Ref,
                            modes->LastRequestId) != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_present_result(GetGrachtClient(), &msg.base, &status) != 0) {
        ERROR("displaytest: the call present failed");
        return OS_EPROTOCOL;
    }
    return status;
}

static oserr_t
__HotplugWaitEvent(
    _In_  void*                       context,
    _In_  uint64_t                    deadline,
    _Out_ struct DisplayHotplugEvent* eventOut)
{
    struct timespec until = {
        .tv_sec = (time_t)(deadline / 1000000000U),
        .tv_nsec = (long)(deadline % 1000000000U)
    };
    oserr_t         status = OS_ETIMEOUT;

    _CRT_UNUSED(context);
    usched_mtx_lock(&g_outputEvents.Lock);
    while (g_outputEvents.Added == g_outputEvents.Taken && deadline != 0) {
        if (usched_cnd_timedwait(&g_outputEvents.Changed, &g_outputEvents.Lock, &until) != 0) {
            break;
        }
    }
    if (g_outputEvents.Added != g_outputEvents.Taken) {
        *eventOut = g_outputEvents.Entries[g_outputEvents.Taken % __OUTPUT_EVENTS];
        g_outputEvents.Taken++;
        status = OS_EOK;
    }
    usched_mtx_unlock(&g_outputEvents.Lock);
    return status;
}

/**
 * @brief The hotplug mode of the program. The last picture stays on the screen.
 */
static void
__RunHotplug(
    _In_ struct __Display* display)
{
    struct __ModesContext      context = { .Display = display };
    struct DisplayHotplugCalls calls = {
        .Context = &context,
        .Modes = __ModesCalls(&context),
        .ReadOutput = __HotplugReadOutput,
        .Present = __HotplugPresent,
        .WaitEvent = __HotplugWaitEvent
    };

    (void)DisplayHotplugRun(&calls);
}

/////////////////////////////////////////////////////////////////////////////
// The calls of the console-back mode on Vali (console_back.h). Their context is the one of
// the modes mode, and the session and the child are handled as in the session-end mode.

static oserr_t
__ConsoleBackOpen(
    _In_  void*     context,
    _Out_ uint32_t* modeCountOut)
{
    struct __ModesContext* modes = context;
    oserr_t                status;

    status = __SessionEndOpenControl(modes->Display);
    if (status != OS_EOK) {
        return status;
    }
    *modeCountOut = modes->Display->ModeCount;
    return OS_EOK;
}

static oserr_t
__ConsoleBackClose(
    _In_ void* context)
{
    struct __ModesContext* modes = context;

    return __SessionEndCloseControl(modes->Display);
}

static oserr_t
__ConsoleBackSpawnChild(
    _In_  void*   context,
    _Out_ uuid_t* childOut)
{
    _CRT_UNUSED(context);

    // As in the session-end mode, the child gets display-control and the manifest of the
    // program gives grant-control (displaytest-session-end.yaml).
    return __SpawnChild(DISPLAY_CONSOLE_BACK_CHILD_ARGUMENTS, CAPABILITY_DISPLAY_CONTROL, childOut);
}

static struct DisplayConsoleBackCalls
__ConsoleBackCalls(
    _In_ struct __ModesContext* context)
{
    struct DisplayConsoleBackCalls calls = {
        .Context = context,
        .Modes = __ModesCalls(context),
        .Open = __ConsoleBackOpen,
        .Close = __ConsoleBackClose,
        .SpawnChild = __ConsoleBackSpawnChild,
        .WaitChildExit = __SessionEndWaitChild,
        .EndProcess = __SessionEndEndProcess
    };
    return calls;
}

/**
 * @brief The console-back mode of the program. It found the display and has no session: the
 * log is on the screen first.
 */
static void
__RunConsoleBack(
    _In_ struct __Display* display)
{
    struct __ModesContext          context = { .Display = display };
    struct DisplayConsoleBackCalls calls = __ConsoleBackCalls(&context);

    if (__RegisterForChildExits() != OS_EOK) {
        return;
    }
    (void)DisplayConsoleBackRun(&calls);
}

// The case of the child, and the token of the image for a child of the
// graphics-end mode, read from its command line by ServiceInitialize.
static enum DisplaySessionEndCase g_childCase;
static struct sys_grant_token     g_childImage;

/**
 * @brief The main job of the child of the session-end mode. A child that
 * cannot find the display ends with exit(1), which the program sees.
 */
static void
__DisplayTestChildMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Display              display;
    struct DisplaySessionEndCalls calls = __SessionEndCalls(&display);

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    if (__SubscribeToDevices() != OS_EOK || __FindDisplay(&display) != OS_EOK) {
        ERROR("displaytest-child: FAIL case %s: the display was not found", DisplaySessionEndCaseName(g_childCase));
        exit(1);
    }
    DisplaySessionEndChildRun(&calls, g_childCase);
}

/**
 * @brief The main job of the child of the graphics-end mode. A child that
 * cannot find the graphics driver ends with exit(1), which the program sees.
 */
static void
__DisplayTestGraphicsChildMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct V3dTestTransport        transport = { 0 };
    struct DisplayGraphicsEndCalls calls;
    uuid_t                         graphicsDeviceId = UUID_INVALID;
    uuid_t                         graphicsDriverId = UUID_INVALID;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    if (__SubscribeToDevices() != OS_EOK ||
        __FindGraphics(&graphicsDeviceId, &graphicsDriverId, &transport) != OS_EOK) {
        ERROR("displaytest-graphics-child: FAIL case %s: the graphics driver was not found",
              DisplaySessionEndCaseName(g_childCase));
        exit(1);
    }
    calls = __GraphicsEndCalls(&transport);
    DisplayGraphicsEndChildRun(&calls, &g_graphicsEnd, g_childCase, &g_childImage);
}

/**
 * @brief The main job of the child of the console-back mode. A child that cannot find the
 * display ends with exit(1), which the program sees.
 */
static void
__DisplayTestConsoleBackChildMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Display               display;
    struct __ModesContext          context = { .Display = &display };
    struct DisplayConsoleBackCalls calls = __ConsoleBackCalls(&context);

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    if (__SubscribeToDevices() != OS_EOK || __FindDisplay(&display) != OS_EOK) {
        ERROR("displaytest-child: FAIL console-back: the display was not found");
        exit(1);
    }
    DisplayConsoleBackChildRun(&calls);
}

static void
__DisplayTestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Display display;
    enum __Mode      mode = __ParseMode(DISPLAYTEST_ARGUMENTS);
    uint32_t         version = __DISPLAY_VERSION;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    NOTICE("displaytest: starting, arguments \"%s\"", DISPLAYTEST_ARGUMENTS);
    if (mode == __ModeUnknown) {
        ERROR("displaytest: FAIL unknown mode \"%s\", use color-bars, color-bars-end, gpu-present, gpu-render-wait, "
              "session-end, graphics-end, modes, hotplug or console-back", DISPLAYTEST_ARGUMENTS);
        return;
    }
    if (__SubscribeToDevices() != OS_EOK) {
        return;
    }

    // The child of the session-end mode opens the control session first.
    if (mode == __ModeSessionEnd) {
        if (__FindDisplay(&display) == OS_EOK) {
            __RunSessionEnd(&display);
        }
        return;
    }

    // The log has the screen first in the console-back mode, so it opens no session yet.
    if (mode == __ModeConsoleBack) {
        if (__FindDisplay(&display) == OS_EOK) {
            __RunConsoleBack(&display);
        }
        return;
    }
    if (mode == __ModeGpuRenderWait) {
        version = __DISPLAY_RENDER_WAIT_VERSION;
    } else if (mode == __ModeModes || mode == __ModeHotplug || mode == __ModeVirtioGpu) {
        version = __DISPLAY_NEWEST_VERSION;
    }
    if (__OpenDisplay(version, &display) != OS_EOK) {
        return;
    }
    if (mode == __ModeColorBars) {
        (void)__RunColorBars(&display);
    } else if (mode == __ModeColorBarsEnd) {
        __RunColorBarsEnd(&display);
    } else if (mode == __ModeVirtioGpu) {
        __RunVirtioGpu(&display);
    } else if (mode == __ModeGpuPresent) {
        __RunGpuPresent(&display);
    } else if (mode == __ModeGraphicsEnd) {
        __RunGraphicsEnd(&display);
    } else if (mode == __ModeModes) {
        __RunModes(&display);
    } else if (mode == __ModeHotplug) {
        __RunHotplug(&display);
    } else {
        __RunGpuRenderWait(&display);
    }
}

/**
 * @brief Picks the main job of this process from its command line: the
 * program's own, or that of a child of the session-end, the graphics-end or the
 * console-back mode. The options of the first two go to g_childCase and
 * g_childImage.
 */
static usched_task_fn
__PickMainJob(void)
{
    char    commandLine[__COMMAND_LINE_BYTES] = { 0 };
    size_t  length = sizeof(commandLine) - 1U;
    oserr_t status;

    status = OSProcessCommandLine(commandLine, &length);
    if (status != OS_EOK) {
        ERROR("displaytest: reading the command line failed: %u", status);
        return __DisplayTestMain;
    }
    commandLine[sizeof(commandLine) - 1U] = '\0';
    if (DisplayConsoleBackIsChild(commandLine)) {
        return __DisplayTestConsoleBackChildMain;
    }
    status = DisplaySessionEndChildCase(commandLine, &g_childCase);
    if (status == OS_EINVALPARAMS) {
        ERROR("displaytest-child: FAIL unknown case in \"%s\"", commandLine);
        exit(1);
    }
    if (status == OS_EOK) {
        return __DisplayTestChildMain;
    }
    status = DisplayGraphicsEndChildOptions(commandLine, &g_childCase, &g_childImage);
    if (status == OS_EINVALPARAMS) {
        ERROR("displaytest-graphics-child: FAIL unknown case or token in \"%s\"", commandLine);
        exit(1);
    }
    return status == OS_EOK ? __DisplayTestGraphicsChildMain : __DisplayTestMain;
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    usched_task_fn job;
    oserr_t        status;
    int            result;

    _CRT_UNUSED(startupOptions);
    usched_mtx_init(&g_events.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_events.Changed);
    usched_mtx_init(&g_childExits.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_childExits.Changed);
    usched_mtx_init(&g_outputEvents.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_outputEvents.Changed);
    job = __PickMainJob();

    status = DeviceSearchStart(g_searches, __SearchCount);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL starting the search for the drivers: %u", status);
        return;
    }
    result = ctt_display_client_register(GetGrachtClient(), &g_displayEvents);
    if (result != 0) {
        ERROR("displaytest: FAIL ctt_display_client_register: %i", result);
        return;
    }
    if (usched_job_queue(job, NULL) == UUID_INVALID) {
        ERROR("displaytest: FAIL queueing worker job");
    }
}
