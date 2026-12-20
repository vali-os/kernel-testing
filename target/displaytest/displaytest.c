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
 * two 1920x1080 XRGB8888 images, paints red on image 0 and SMPTE color bars
 * on image 1, displays image 0, flips to image 1, verifies presented and
 * released events, and leaves the color bars visible on HDMI0.
 */

#include <ctt_display_service_client.h>
#include <ddk/service.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/services/lookup.h>
#include <os/shm.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <string.h>
#include <sys_device_service_client.h>

#define __DISPLAY_PROTOCOL_ID  ((uint8_t)(SERVICE_CTT_DISPLAY_ID & 0xFF))
#define __DISPLAY_VERSION      1U
#define __DISPLAY_OPEN_CONTROL 1U
#define __DEVICED_WAIT_MS      10000U
#define __DEVICE_WAIT_SECONDS  10U
#define __EVENT_WAIT_SECONDS   5U

enum __SearchState {
    __SearchWaiting = 0,
    __SearchFound
};

struct __DeviceSearch {
    struct usched_mtx  Lock;
    struct usched_cnd  Changed;
    enum __SearchState State;
    uuid_t             DeviceId;
    uuid_t             DriverId;
};

struct __DisplayEvents {
    struct usched_mtx        Lock;
    struct usched_cnd        Changed;
    uint32_t                 PresentedCount;
    struct ctt_displayobjectref LastPresented;
    uint64_t                 LastSequence;
    uint32_t                 ReleasedCount;
    struct ctt_displayobjectref LastReleased;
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

static struct __DeviceSearch  g_search;
static struct __DisplayEvents g_events;

static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint8_t    protocolId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    if (protocolId != __DISPLAY_PROTOCOL_ID) {
        return;
    }

    usched_mtx_lock(&g_search.Lock);
    if (g_search.State == __SearchWaiting) {
        g_search.DeviceId = deviceId;
        g_search.DriverId = driverId;
        g_search.State = __SearchFound;
        usched_cnd_notify_all(&g_search.Changed);
    }
    usched_mtx_unlock(&g_search.Lock);
}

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
    _CRT_UNUSED(time);

    usched_mtx_lock(&g_events.Lock);
    g_events.PresentedCount++;
    g_events.LastPresented = *image;
    g_events.LastSequence = sequence;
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

static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice
};

static const struct ctt_display_client_events g_displayEvents = {
    .presented = __OnPresented,
    .released = __OnReleased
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

static oserr_t
__FindDisplayDriver(
    _Out_ uuid_t* deviceIdOut,
    _Out_ uuid_t* driverIdOut)
{
    struct vali_link_message msg;
    struct timespec          deadline;
    oserr_t                  status;
    int                      result;

    status = OSServiceWaitForDevice(__DEVICED_WAIT_MS);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for deviced: %u", status);
        return status;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    result = sys_device_subscribe(GetGrachtClient(), &msg.base);
    if (result != 0) {
        ERROR("displaytest: FAIL sys_device_subscribe: %i", result);
        return OS_EPROTOCOL;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, __DISPLAY_PROTOCOL_ID);
    if (result != 0) {
        ERROR("displaytest: FAIL sys_device_get_devices_by_protocol: %i", result);
        return OS_EPROTOCOL;
    }

    status = __DeadlineAfterSeconds(__DEVICE_WAIT_SECONDS, &deadline);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL reading monotonic clock: %u", status);
        return status;
    }

    usched_mtx_lock(&g_search.Lock);
    while (g_search.State == __SearchWaiting) {
        if (usched_cnd_timedwait(&g_search.Changed, &g_search.Lock, &deadline) != 0) {
            break;
        }
    }
    if (g_search.State != __SearchFound) {
        usched_mtx_unlock(&g_search.Lock);
        ERROR("displaytest: FAIL no display device found within %u s", __DEVICE_WAIT_SECONDS);
        return OS_ETIMEOUT;
    }
    *deviceIdOut = g_search.DeviceId;
    *driverIdOut = g_search.DriverId;
    usched_mtx_unlock(&g_search.Lock);
    return OS_EOK;
}

static oserr_t
__CreateImage(
    _In_  uuid_t                        driverId,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint64_t                      creationId,
    _In_  uint32_t                      width,
    _In_  uint32_t                      height,
    _Out_ struct __TestImage*           imageOut)
{
    struct vali_link_message             msg = VALI_MSG_INIT_HANDLE(driverId);
    struct ctt_displayimagedescription   desc = { 0 };
    struct ctt_displayobjectref          ref = { 0 };
    struct sys_grant_token               wireToken = { 0 };
    GrantToken_t                         token = { 0 };
    OSHandle_t                           handle = { 0 };
    uint64_t                             size = 0;
    oserr_t                              status = OS_EOK;
    int                                  result;

    desc.Format = CTT_DISPLAYFORMAT_XRGB8888;
    desc.Layout = CTT_DISPLAYLAYOUT_LINEAR;
    desc.Width = width;
    desc.Height = height;
    desc.Stride = width * 4U;
    desc.Offset = 0U;

    result = ctt_display_create_image(GetGrachtClient(), &msg.base, session, creationId, &desc);
    if (result != 0) {
        ERROR("displaytest: FAIL sending create_image: %i", result);
        return OS_EPROTOCOL;
    }
    result = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (result != 0) {
        ERROR("displaytest: FAIL awaiting create_image: %i", result);
        return OS_EPROTOCOL;
    }
    result = ctt_display_create_image_result(GetGrachtClient(), &msg.base, &status, &ref, &wireToken, &size);
    if (result != 0) {
        ERROR("displaytest: FAIL reading create_image result: %i", result);
        return OS_EPROTOCOL;
    }
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL create_image returned %u", status);
        return status;
    }

    status = __FromSysGrantToken(&wireToken, &token);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL converting image grant token: %u", status);
        return status;
    }
    status = SHMAttachToken(&token, &handle);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL SHMAttachToken: %u", status);
        return status;
    }
    status = SHMMap(&handle, 0U, (size_t)size, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL SHMMap: %u", status);
        SHMRelease(&handle);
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
    while (g_events.PresentedCount < expectedCount) {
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

static void
__DisplayTestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct vali_link_message    msg;
    struct ctt_displaysessionref session = { 0 };
    struct ctt_displayoutputinfo outputInfo = { 0 };
    struct ctt_displaymode      mode = { 0 };
    struct ctt_displaystate     state = { 0 };
    struct __TestImage          images[2];
    uuid_t                      deviceId = UUID_INVALID;
    uuid_t                      driverId = UUID_INVALID;
    oserr_t                     status = OS_EOK;
    int                         result;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    memset(images, 0, sizeof(images));

    NOTICE("displaytest: starting");
    status = __FindDisplayDriver(&deviceId, &driverId);
    if (status != OS_EOK) {
        return;
    }
    NOTICE("displaytest: found device %u on driver %u", deviceId, driverId);

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_subscribe(GetGrachtClient(), &msg.base);
    if (result != 0) {
        ERROR("displaytest: FAIL ctt_display_subscribe: %i", result);
        return;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_open(GetGrachtClient(), &msg.base, deviceId, __DISPLAY_VERSION, __DISPLAY_OPEN_CONTROL);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_open_result(GetGrachtClient(), &msg.base, &status, &session) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL open returned status=%u ipc=%i", status, result);
        return;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_get_output(GetGrachtClient(), &msg.base, &session, 0U);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_get_output_result(GetGrachtClient(), &msg.base, &status, &outputInfo) != 0 ||
        status != OS_EOK || outputInfo.ModeCount == 0U) {
        ERROR("displaytest: FAIL get_output status=%u modes=%u", status, outputInfo.ModeCount);
        return;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_get_mode(GetGrachtClient(), &msg.base, &session, 0U, 0U);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_get_mode_result(GetGrachtClient(), &msg.base, &status, &mode) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL get_mode status=%u", status);
        return;
    }
    NOTICE("displaytest: output 0 mode 0 is %ux%u @ %u mHz",
           mode.Width, mode.Height, mode.RefreshRate);

    status = __CreateImage(driverId, &session, 1ULL, mode.Width, mode.Height, &images[0]);
    if (status != OS_EOK) {
        return;
    }
    status = __CreateImage(driverId, &session, 2ULL, mode.Width, mode.Height, &images[1]);
    if (status != OS_EOK) {
        return;
    }

    __PaintSolid(&images[0], 0x00FF0000U);
    __PaintColorBars(&images[1]);

    state.Kind = CTT_DISPLAYSTATEKIND_IMAGE;
    state.Mode = 0U;
    state.Image = images[0].Ref;
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_apply_state(GetGrachtClient(), &msg.base, &session, 0U, &state);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_apply_state_result(GetGrachtClient(), &msg.base, &status) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL apply_state status=%u ipc=%i", status, result);
        return;
    }

    status = __WaitForPresented(1U, &images[0].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for presented event of image 0: %u", status);
        return;
    }
    NOTICE("displaytest: image 0 (solid red) presented");

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(driverId);
    result = ctt_display_present(GetGrachtClient(), &msg.base, &session, 0U, &images[1].Ref, 1ULL);
    if (result != 0 ||
        gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC) != 0 ||
        ctt_display_present_result(GetGrachtClient(), &msg.base, &status) != 0 ||
        status != OS_EOK) {
        ERROR("displaytest: FAIL present status=%u ipc=%i", status, result);
        return;
    }

    status = __WaitForPresented(2U, &images[1].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for presented event of image 1: %u", status);
        return;
    }
    status = __WaitForReleased(1U, &images[0].Ref);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL waiting for released event of image 0: %u", status);
        return;
    }

    NOTICE("displaytest: PASS color bars active on HDMI0");
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    int result;

    _CRT_UNUSED(startupOptions);
    usched_mtx_init(&g_search.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_search.Changed);
    g_search.State = __SearchWaiting;
    usched_mtx_init(&g_events.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_events.Changed);

    result = sys_device_client_register(GetGrachtClient(), &g_deviceEvents);
    if (result != 0) {
        ERROR("displaytest: FAIL sys_device_client_register: %i", result);
        return;
    }
    result = ctt_display_client_register(GetGrachtClient(), &g_displayEvents);
    if (result != 0) {
        ERROR("displaytest: FAIL ctt_display_client_register: %i", result);
        return;
    }
    if (usched_job_queue(__DisplayTestMain, NULL) == UUID_INVALID) {
        ERROR("displaytest: FAIL queueing worker job");
    }
}
