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
 * Display client of Mesa test
 * - The display client of Mesa for Vali (librt/mesa/src/vali, W2 of
 *   docs/mesa-egl-window-design.md), built unchanged except its Vali link,
 *   against the real display-common service with the test backend, over a
 *   socket (mesa_transport.h). Its libos calls reach the stand-in of
 *   os_host.h.
 * - The open sequence and each of its failures, the session handle, images
 *   with their stride and CPU mapping, share and attach, apply_state and
 *   present_rendered with the order of the events, a present while one is
 *   pending, events while a reply is awaited, the deadlines, a lost reply of
 *   each call, close while a list is pending, and the release of an image.
 * - apply_state while an earlier list is pending and after the list of modes
 *   changed, and the mode of the next window.
 * - The backend refuses a list while the one before is pending, as
 *   bcm-display does, and the server sends no event to a connection that
 *   did not subscribe, as on Vali.
 */

#include <assert.h>
#include <os/types/grants.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <vali_display.h>
#include <vali_display_private.h>
#include <vali_display_internal.h>
#include "fixture.h"
#include "mesa_transport.h"
#include "os_host.h"

// Errors the display client logged (testing/graphics/v3d_vali_log.c).
extern unsigned int g_v3dValiLogErrors;

#define __NSEC_PER_MSEC UINT64_C(1000000)

// The deadline of a call that is expected to be answered. Long enough never
// to pass on a loaded machine.
#define __ANSWER_NS (UINT64_C(5000) * __NSEC_PER_MSEC)

// The deadline of a wait that is expected to end at it, and the most it may
// take beyond.
#define __SHORT_NS (UINT64_C(100) * __NSEC_PER_MSEC)
#define __SLACK_NS (UINT64_C(2000) * __NSEC_PER_MSEC)

// The graphics device the images are attached to, the generation of the
// fake importing session, and the render point of the tests.
#define __GRAPHICS_DEVICE 5U
#define __SESSION_GENERATION 77U
#define __RENDER_POINT 3U

// The test mode of output 0 has rows of 64 pixels: 256 bytes, a multiple of
// the alignment of 64. A mode 100 pixels wide has rows of 400 bytes, which
// round up to 448.
#define __ODD_WIDTH 100U
#define __ODD_HEIGHT 20U
#define __ODD_STRIDE 448U

// A list number other than that of a new test backend.
#define __OTHER_LIST_NUMBER 40U

/** Whether the get_device reply is changed into that of an older module. */
enum __DeviceReply {
    __DeviceReplyAsSent,
    __DeviceReplyVersion2,
    __DeviceReplyNoAlignment
};

static enum __DeviceReply g_deviceReply;

int __real_ctt_display_get_device_response(struct gracht_message* message, const oserr_t status,
    const struct ctt_displaydeviceinfo* info);

/**
 * Stands between the service and the wire: a module of contract version 2
 * answers as display-common does, with CommonVersion 2, and a broken module
 * reports a stride alignment of 0, which display.gr forbids.
 * DisplayServiceCreate refuses that alignment, so only a reply fault makes it.
 */
int
__wrap_ctt_display_get_device_response(
    _In_ struct gracht_message*              message,
    _In_ const oserr_t                       status,
    _In_ const struct ctt_displaydeviceinfo* info)
{
    struct ctt_displaydeviceinfo older = *info;

    if (g_deviceReply == __DeviceReplyVersion2) {
        older.CommonVersion = 2;
    }
    if (g_deviceReply == __DeviceReplyNoAlignment) {
        older.StrideAlignment = 0;
    }
    return __real_ctt_display_get_device_response(message, status, &older);
}

static uint64_t
__After(
    _In_ uint64_t nanoseconds)
{
    return DisplayMesaNow() + nanoseconds;
}

static void
__Start(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite)
{
    DisplayTestStart(fixture, suite);
    fixture->Backend.PendingRule = DisplayTestPendingRefused;
    DisplayOsHostStart(fixture);
    g_deviceReply = __DeviceReplyAsSent;
    g_v3dValiLogErrors = 0;
}

/**
 * Starts a display that cannot wait on rendering and shows a copy of the images, as
 * fb-display does. Its Features have bit 1 alone.
 */
static void
__StartPlain(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite)
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    DisplayTestStartCopying(fixture, suite, &info);
    fixture->Backend.PendingRule = DisplayTestPendingRefused;
    DisplayOsHostStart(fixture);
    g_deviceReply = __DeviceReplyAsSent;
    g_v3dValiLogErrors = 0;
}

/** Opens the display, which must succeed. */
static struct vali_display*
__Open(
    _In_ struct DisplayTestFixture* fixture)
{
    struct vali_display_transport transport = DisplayMesaTransportStart(fixture);
    struct vali_display*          display = NULL;

    assert(vali_display_open_transport(&transport, __After(__ANSWER_NS), &display) == OS_EOK);
    assert(display != NULL);
    return display;
}

/** Opens the display, which must fail with expected and leave nothing behind. */
static void
__OpenFails(
    _In_ struct DisplayTestFixture* fixture,
    _In_ oserr_t                    expected)
{
    struct vali_display_transport transport = DisplayMesaTransportStart(fixture);
    struct vali_display*          display = NULL;
    unsigned int                  errors = g_v3dValiLogErrors;

    assert(vali_display_open_transport(&transport, __After(__ANSWER_NS), &display) == expected);
    assert(display == NULL);
    assert(g_displayMesa.Closes == 1);
    assert(g_displayMesa.Connection != DisplayMesaConnected);
    assert(g_v3dValiLogErrors > errors);
    DisplayOsHostCheckReleased();
    assert(g_displayOsHost.Imports == g_displayOsHost.Releases);
}

/**
 * Closes the display, which must succeed. The session ends before its
 * handle, so the ID the kernel reports names no session.
 */
static void
__Close(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct vali_display*       display)
{
    uint32_t releases = g_displayOsHost.Releases;

    assert(vali_display_close(display, __After(__ANSWER_NS)) == OS_EOK);
    assert(g_displayOsHost.Releases == releases + 1);
    assert(DisplayTestDeliverReported(fixture, OS_ENOENT) == 1);
    assert(g_displayMesa.Closes == 1 && g_displayMesa.Connection == DisplayMesaClosed);
    DisplayOsHostCheckReleased();
}

static void
__Stop(
    _In_ struct DisplayTestFixture* fixture)
{
    DisplayOsHostCheckReleased();
    DisplayTestStop(fixture);
}

/** Tells whether a peer can take control, and closes its session again. */
static bool
__ControlIsFree(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    oserr_t                      status;

    DisplayTestConnect(fixture, &peer);
    status = DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session);
    if (status == OS_EOK) {
        assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    }
    DisplayTestDisconnect(fixture, &peer);
    // The peer never imported its token, so close let go of its resource.
    (void)DisplayTestDeliverReported(fixture, OS_ENOENT);
    return status == OS_EOK;
}

/** The test storage of the newest image: the backend makes them in order. */
static struct DisplayTestStorage*
__NewestStorage(
    _In_ struct DisplayTestFixture* fixture)
{
    assert(fixture->Backend.StorageCount != 0);
    return &fixture->Backend.Storages[fixture->Backend.StorageCount - 1];
}

/** Creates an image, which must succeed. */
static uint32_t
__Create(
    _In_  struct vali_display*            display,
    _Out_ struct vali_display_image_info* info)
{
    uint32_t image = 0;

    assert(vali_display_create_image(display, __After(__ANSWER_NS), &image, info) == OS_EOK);
    assert(image != 0 && image <= VALI_DISPLAY_IMAGES);
    return image;
}

/** Applies an image, which the service must accept. */
static void
__Apply(
    _In_ struct vali_display* display,
    _In_ uint32_t             image)
{
    enum vali_display_taken taken;

    assert(vali_display_apply_state(display, image, __After(__ANSWER_NS), &taken) == OS_EOK);
    assert(taken == VALI_DISPLAY_TAKEN);
}

/////////////////////////////////////////////////////////////////////////////
// Hooks: what the module and the scaler do while the client waits.

/** Lets the scaler take the newest list of output 0, when it has not yet. */
static void
__TakeList(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    const struct DisplayTestList* newest = DisplayTestBackendNewest(&fixture->Backend, 0);

    (void)context;
    if (newest != NULL && newest->Sequence > fixture->Backend.Hardware[0].TakenSequence) {
        (void)DisplayTestTakeNewest(fixture, 0, DisplayMesaNow());
    }
}

/**
 * The module's report of an attach, once for each attach the backend got.
 * Status: The status of the report. A success comes with a new fake source.
 * Reported: The attaches reported so far.
 * Source: The source of the last success.
 */
struct __AttachReport {
    oserr_t                   Status;
    uint32_t                  Reported;
    struct DisplayTestSource* Source;
};

static void
__ReportAttach(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    struct __AttachReport* report = context;
    void*                  source = NULL;

    if (fixture->Backend.AttachCalls == report->Reported) {
        return;
    }
    report->Reported = fixture->Backend.AttachCalls;
    if (report->Status == OS_EOK) {
        report->Source = DisplayTestNewSource(&fixture->Backend, __SESSION_GENERATION);
        DisplayTestSourceSet(report->Source, __RENDER_POINT, __RENDER_POINT);
        source = report->Source;
    }
    assert(DisplayServiceRenderSourceDone(fixture->Service, &fixture->Backend.LastAttach.Image, source,
        __SESSION_GENERATION, report->Status) == OS_EOK);
}

/** Shares an image and attaches it to __GRAPHICS_DEVICE, which must succeed. */
static void
__ShareAndAttach(
    _In_ struct vali_display* display,
    _In_ uint32_t             image)
{
    struct __AttachReport   report = { .Status = OS_EOK };
    const struct GrantToken* token = NULL;

    report.Reported = g_displayMesa.Fixture->Backend.AttachCalls;
    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);
    g_displayMesa.OnReceive = __ReportAttach;
    g_displayMesa.OnReceiveContext = &report;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EOK);
    g_displayMesa.OnReceive = NULL;
    g_displayMesa.OnReceiveContext = NULL;
}

/** Reads the next event, which must be there already and of this kind and image. */
static void
__ExpectEvent(
    _In_ struct vali_display*         display,
    _In_ enum vali_display_event_kind kind,
    _In_ uint32_t                     image)
{
    struct vali_display_event event;

    assert(vali_display_read_event(display, 0, &event) == OS_EOK);
    assert(event.kind == kind && event.image == image);
}

/** No event waits. */
static void
__ExpectNoEvent(
    _In_ struct vali_display* display)
{
    struct vali_display_event event;

    assert(vali_display_read_event(display, 0, &event) == OS_ETIMEOUT);
}

/**
 * One image shown with apply_state, and taken, and one more image ready to
 * be presented. Both are shared and attached.
 */
struct __Shown {
    uint32_t First;
    uint32_t Second;
};

static struct __Shown
__ShowFirst(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct vali_display*       display)
{
    struct vali_display_image_info info;
    struct __Shown                 shown;

    shown.First = __Create(display, &info);
    shown.Second = __Create(display, &info);
    __ShareAndAttach(display, shown.First);
    __ShareAndAttach(display, shown.Second);
    __Apply(display, shown.First);
    __TakeList(fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);
    __ExpectNoEvent(display);
    return shown;
}

/////////////////////////////////////////////////////////////////////////////
// Open and close.

/**
 * The open sequence: subscribe first, then get_device, open, the import of
 * the session handle, get_output and get_mode. The handle is kept while the
 * display is open, and destroyed at close, after the session ended.
 */
static void
__TestOpenAndClose(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct vali_display_mode  mode;
    struct DisplayTestHandle* handle;

    __Start(&fixture, "mesa-open");
    display = __Open(&fixture);
    assert(g_displayMesa.Subscribes == 1 && g_displayMesa.Awaits == 4);
    vali_display_get_mode(display, &mode);
    assert(mode.width == 64 && mode.height == 32 && mode.refresh_mhz == 60000);

    // The token of the session handle is imported for the client's group,
    // and its reference is held.
    assert(fixture.Handles.Count == 1 && g_displayOsHost.Imports == 1);
    handle = &fixture.Handles.Handles[0];
    assert(handle->Token == DisplayTestTokenImported && handle->Resource == DisplayTestResourceLive);
    assert(handle->Principal == (uint64_t)getpid() && handle->References == 1);
    assert(!__ControlIsFree(&fixture));

    __Close(&fixture, display);
    assert(handle->Resource == DisplayTestResourceReported && handle->Token == DisplayTestTokenFreed);
    assert(g_displayMesa.Unsubscribes == 1);
    assert(g_v3dValiLogErrors == 0);
    assert(__ControlIsFree(&fixture));
    __Stop(&fixture);
}

/**
 * A display module that cannot wait on rendering is opened too, and the client tells
 * it apart from one that can. Bit 1 of Features is another feature and says nothing
 * about it. The two calls of the wait are refused by the service.
 */
static void
__TestOpenWithoutRenderWait(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    const struct GrantToken*       token = NULL;
    uint32_t                       image;

    __Start(&fixture, "mesa-render");
    display = __Open(&fixture);
    assert(vali_display_can_wait_on_rendering(display));
    __Close(&fixture, display);
    __Stop(&fixture);

    __StartPlain(&fixture, "mesa-no-render");
    display = __Open(&fixture);
    assert(display->features == DISPLAY_FEATURE_UPDATE_ROWS);
    assert(!vali_display_can_wait_on_rendering(display));
    assert(vali_display_device_id(display) == DisplayTestDeviceInfo().DeviceId);
    assert(g_v3dValiLogErrors == 0);

    image = __Create(display, &info);
    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_ENOTSUPPORTED);
    __Apply(display, image);
    __TakeList(&fixture, NULL);
    assert(vali_display_present_rendered(display, image, 0, __After(__ANSWER_NS)) == OS_ENOTSUPPORTED);
    assert(fixture.Backend.PresentCalls == 0);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** A display module of contract version 2: open sends no open. */
static void
__TestOpenOlderVersion(void)
{
    struct DisplayTestFixture fixture;

    __Start(&fixture, "mesa-older");
    g_deviceReply = __DeviceReplyVersion2;
    __OpenFails(&fixture, OS_ENOTSUPPORTED);
    assert(fixture.Handles.CreateCalls == 0);
    g_deviceReply = __DeviceReplyAsSent;
    __Stop(&fixture);
}

/**
 * A display module that reports a stride alignment of 0: open fails with
 * OS_EPROTOCOL before an image could divide by it, and sends no open.
 */
static void
__TestOpenNoStrideAlignment(void)
{
    struct DisplayTestFixture fixture;

    __Start(&fixture, "mesa-alignment");
    g_deviceReply = __DeviceReplyNoAlignment;
    __OpenFails(&fixture, OS_EPROTOCOL);
    assert(fixture.Handles.CreateCalls == 0);
    g_deviceReply = __DeviceReplyAsSent;
    __Stop(&fixture);
}

/**
 * Another client controls the display: open answers OS_EBUSY unchanged.
 * That client never subscribed, so the server sends it no event, as on Vali.
 */
static void
__TestOpenControlHeld(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displaystate      state;
    struct ctt_displayobjectref  image;
    unsigned int                 errors;

    __Start(&fixture, "mesa-busy");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);

    errors = g_v3dValiLogErrors;
    __OpenFails(&fixture, OS_EBUSY);
    assert(g_v3dValiLogErrors == errors + 1);
    assert(fixture.Handles.CreateCalls == 1);

    // The stand-in of the Vali link refuses events to a client that did not
    // subscribe.
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    state = DisplayTestShowState(0, &image);
    assert(DisplayTestApplyState(&fixture, &peer, &session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 0, 1);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.PresentedCount == 0 && g_displayMesa.RefusedEvents == 1);

    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);
    __Stop(&fixture);
}

/**
 * The token of the session handle cannot be imported: open closes the
 * session again, so it does not stay without an end. The token is revoked
 * and control is free.
 */
static void
__TestOpenImportFails(void)
{
    struct DisplayTestFixture fixture;

    __Start(&fixture, "mesa-import");
    g_displayOsHost.FailImport = OS_EPERMISSIONS;
    __OpenFails(&fixture, OS_EPERMISSIONS);
    assert(fixture.Handles.Count == 1);
    assert(fixture.Handles.Handles[0].Token == DisplayTestTokenRevoked);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);
    assert(__ControlIsFree(&fixture));
    __Stop(&fixture);
}

/** The transport fails at the first message: nothing is sent, nothing stays. */
static void
__TestOpenTransportFails(void)
{
    struct DisplayTestFixture     fixture;
    struct vali_display_transport transport;
    struct vali_display*          display = NULL;

    __Start(&fixture, "mesa-transport");
    transport = DisplayMesaTransportStart(&fixture);
    g_displayMesa.FailPrepares = 1;
    assert(vali_display_open_transport(&transport, __After(__ANSWER_NS), &display) == OS_ECONNABORTED);
    assert(display == NULL && g_displayMesa.Closes == 1 && g_displayMesa.Awaits == 0);
    assert(g_displayMesa.Subscribes == 0 && fixture.Handles.CreateCalls == 0);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// Images.

/**
 * An image has the mode's size, and its row length is rounded up to the
 * stride alignment. Its storage is mapped for the CPU through the token of
 * create_image, for the whole token. A released image's number is given
 * out again.
 */
static void
__TestImages(void)
{
    struct DisplayTestFixture       fixture;
    struct vali_display*            display;
    struct vali_display_image_info  info;
    struct vali_display_image_info  second;
    struct DisplayTestStorage*      storage;
    struct DisplayOsHostAttachment* attachment;
    uint32_t                        image;
    uint32_t                        other;

    __Start(&fixture, "mesa-images");
    fixture.Backend.Modes[0][0] = (struct DisplayMode) { .Width = __ODD_WIDTH, .Height = __ODD_HEIGHT,
                                                         .RefreshRate = 60000 };
    display = __Open(&fixture);

    image = __Create(display, &info);
    storage = __NewestStorage(&fixture);
    assert(info.width == __ODD_WIDTH && info.height == __ODD_HEIGHT && info.stride == __ODD_STRIDE);
    assert(info.size == storage->Size && info.size >= (uint64_t)__ODD_STRIDE * __ODD_HEIGHT);
    assert(storage->Receiver == (uint64_t)getpid());

    // The mapping is the attachment of exactly that storage's token, for
    // reading and writing over its whole length.
    attachment = DisplayOsHostFindAttachment(DISPLAY_OS_HOST_ATTACHMENT_BASE);
    assert(attachment != NULL && attachment->Storage == storage);
    assert(attachment->State == DisplayOsHostAttachmentMapped && attachment->Length == storage->Size);
    assert(info.pixels == attachment->Bytes);
    memset(info.pixels, 0xA5, (size_t)info.size);

    other = __Create(display, &second);
    assert(other != image && second.pixels != info.pixels && g_displayOsHost.LiveAttachments == 2);

    assert(vali_display_release_image(display, image, __After(__ANSWER_NS)) == OS_EOK);
    assert(storage->State == DisplayTestStorageFreed && g_displayOsHost.LiveAttachments == 1);
    assert(vali_display_release_image(display, image, __After(__ANSWER_NS)) == OS_EINVALPARAMS);
    assert(__Create(display, &info) == image);
    assert(fixture.Backend.CreateCalls == 3);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/** A failed attach or map of the token gives the image back to the service. */
static void
__TestImageMapFails(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    uint32_t                       image = 0;

    __Start(&fixture, "mesa-map");
    display = __Open(&fixture);

    g_displayOsHost.FailAttach = OS_EOOM;
    assert(vali_display_create_image(display, __After(__ANSWER_NS), &image, &info) == OS_EOOM);
    assert(__NewestStorage(&fixture)->State == DisplayTestStorageFreed);
    g_displayOsHost.FailMap = OS_EOOM;
    assert(vali_display_create_image(display, __After(__ANSWER_NS), &image, &info) == OS_EOOM);
    assert(__NewestStorage(&fixture)->State == DisplayTestStorageFreed);
    assert(g_displayOsHost.LiveAttachments == 0 && image == 0);

    // The creation IDs of both creates were used, so the next is new.
    image = __Create(display, &info);
    assert(fixture.Backend.StorageCount == 3);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// Share and attach.

/**
 * share_image gives the shared token of the backend, once. The attach waits
 * for render_source_ready, and a second attach for the same device returns
 * at once.
 */
static void
__TestShareAndAttach(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __AttachReport          report = { .Status = OS_EOK };
    const struct GrantToken*       token = NULL;
    const struct GrantToken*       again = NULL;
    struct DisplayTestStorage*     storage;
    uint32_t                       image;
    uint32_t                       receives;

    __Start(&fixture, "mesa-share");
    display = __Open(&fixture);
    image = __Create(display, &info);
    storage = __NewestStorage(&fixture);

    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);
    assert(memcmp(token, &storage->SharedToken, sizeof(GrantToken_t)) == 0);
    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &again) == OS_EOK);
    assert(again == token && storage->ShareCalls == 1);

    g_displayMesa.OnReceive = __ReportAttach;
    g_displayMesa.OnReceiveContext = &report;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EOK);
    assert(fixture.Backend.AttachCalls == 1 && fixture.Backend.LastAttach.GraphicsDeviceId == __GRAPHICS_DEVICE);
    assert(memcmp(&fixture.Backend.LastAttach.SharedToken, token, sizeof(GrantToken_t)) == 0);
    assert(g_displayMesa.Receives > 0);

    receives = g_displayMesa.Receives;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EOK);
    assert(fixture.Backend.AttachCalls == 1 && g_displayMesa.Receives == receives);
    g_displayMesa.OnReceive = NULL;
    __ExpectNoEvent(display);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * The failures of an attach: the call answers OS_EINVALPARAMS for an image
 * that was not shared, the event reports a failure, and no event comes
 * before the deadline. Each status reaches the caller unchanged.
 */
static void
__TestAttachFailures(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __AttachReport          report = { .Status = OS_ENOENT };
    const struct GrantToken*       token = NULL;
    uint32_t                       image;
    uint64_t                       started;

    __Start(&fixture, "mesa-attach");
    display = __Open(&fixture);
    image = __Create(display, &info);

    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EINVALPARAMS);
    assert(fixture.Backend.AttachCalls == 0);

    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);
    g_displayMesa.OnReceive = __ReportAttach;
    g_displayMesa.OnReceiveContext = &report;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_ENOENT);
    g_displayMesa.OnReceive = NULL;

    // After a failure a new attach starts. Nobody reports it here.
    started = DisplayMesaNow();
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__SHORT_NS)) ==
           OS_ETIMEOUT);
    assert(DisplayMesaNow() - started >= __SHORT_NS && DisplayMesaNow() - started < __SHORT_NS + __SLACK_NS);
    assert(fixture.Backend.AttachCalls == 2);

    // The report comes late. The next call for the same device waits for it.
    report.Status = OS_EOK;
    g_displayMesa.OnReceive = __ReportAttach;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EOK);
    g_displayMesa.OnReceive = NULL;
    assert(fixture.Backend.AttachCalls == 2);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * The reply of an attach is lost, and the attach fails before the repeat
 * arrives. The repeat starts a new attach: the caller gets the failure of
 * the first, and the success of the second, which comes while no attach
 * waits, still sets the state. A later attach returns at once, as the
 * service would send no second event.
 */
static void
__TestAttachRepeatAfterFailure(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct vali_display_event      event;
    struct __AttachReport          report = { .Status = OS_ENOENT };
    const struct GrantToken*       token = NULL;
    uint32_t                       image;
    uint32_t                       awaits;

    __Start(&fixture, "mesa-attach-repeat");
    display = __Open(&fixture);
    image = __Create(display, &info);
    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);

    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    g_displayMesa.BeforeServe = __ReportAttach;
    g_displayMesa.BeforeServeContext = &report;
    g_displayMesa.BeforeServeAt = g_displayMesa.Awaits + 2;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_ENOENT);
    assert(fixture.Backend.AttachCalls == 2 && g_displayMesa.BeforeServe == NULL);

    report.Status = OS_EOK;
    __ReportAttach(&fixture, &report);
    assert(vali_display_read_event(display, 0, &event) == OS_ETIMEOUT);

    awaits = g_displayMesa.Awaits;
    assert(vali_display_attach_render_source(display, image, __GRAPHICS_DEVICE, __After(__SHORT_NS)) == OS_EOK);
    assert(g_displayMesa.Awaits == awaits && fixture.Backend.AttachCalls == 2);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// Showing.

/**
 * apply_state, then present_rendered: presented comes before the released of
 * the image it replaced, and the sequence grows by one.
 */
static void
__TestPresentOrder(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct vali_display_event event;
    struct __Shown            shown;
    uint64_t                  sequence;

    __Start(&fixture, "mesa-present");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    sequence = fixture.Backend.Hardware[0].TakenSequence;

    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 1);
    __ExpectNoEvent(display);
    __TakeList(&fixture, NULL);

    assert(vali_display_read_event(display, __After(__ANSWER_NS), &event) == OS_EOK);
    assert(event.kind == VALI_DISPLAY_EVENT_PRESENTED && event.image == shown.Second);
    assert(event.sequence == sequence + 1 && event.time != 0);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);
    __ExpectNoEvent(display);

    // The first image is free again and is presented in its turn.
    assert(vali_display_present_rendered(display, shown.First, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.Second);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * A present while the one before is pending answers OS_EBUSY unchanged, as
 * does a render point above the accepted jobs answer OS_EINVALPARAMS. A
 * refused present uses no request ID, so the next one is taken.
 */
static void
__TestPresentRefused(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;
    unsigned int              errors;

    __Start(&fixture, "mesa-refused");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);

    errors = g_v3dValiLogErrors;
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT + 1, __After(__ANSWER_NS)) ==
           OS_EINVALPARAMS);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    assert(vali_display_present_rendered(display, shown.First, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EBUSY);
    assert(g_v3dValiLogErrors == errors + 2);
    assert(fixture.Backend.PresentCalls == 1);

    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);
    assert(vali_display_present_rendered(display, shown.First, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 2);

    __TakeList(&fixture, NULL);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** Two images without a token or a render source. The first one is on the screen. */
static struct __Shown
__ShowFirstPlain(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct vali_display*       display)
{
    struct vali_display_image_info info;
    struct __Shown                 shown;

    shown.First = __Create(display, &info);
    shown.Second = __Create(display, &info);
    __Apply(display, shown.First);
    __TakeList(fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);
    __ExpectNoEvent(display);
    return shown;
}

/**
 * The plain present shows an image that was never shared or attached, on a display that
 * cannot wait on rendering. The events are those of present_rendered.
 */
static void
__TestPlainPresentOrder(void)
{
    struct DisplayTestFixture     fixture;
    struct vali_display*          display;
    struct vali_display_event     event;
    const struct DisplayTestList* list;
    struct __Shown                shown;
    uint64_t                      sequence;

    __StartPlain(&fixture, "mesa-plain");
    display = __Open(&fixture);
    shown = __ShowFirstPlain(&fixture, display);
    sequence = fixture.Backend.Hardware[0].TakenSequence;

    assert(vali_display_present(display, shown.Second, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 1);
    assert(fixture.Backend.AttachCalls == 0 && __NewestStorage(&fixture)->ShareCalls == 0);
    list = DisplayTestBackendNewest(&fixture.Backend, 0);
    assert(list != NULL && list->Storage == __NewestStorage(&fixture));
    __ExpectNoEvent(display);
    __TakeList(&fixture, NULL);

    assert(vali_display_read_event(display, __After(__ANSWER_NS), &event) == OS_EOK);
    assert(event.kind == VALI_DISPLAY_EVENT_PRESENTED && event.image == shown.Second);
    assert(event.sequence == sequence + 1 && event.time != 0);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);
    __ExpectNoEvent(display);

    // The first image is free again and is presented in its turn.
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.Second);
    assert(display->next_request_id == 3 && g_v3dValiLogErrors == 0);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * Every answer of the service reaches the caller unchanged, with one error line. A refused
 * present uses no request ID.
 */
static void
__TestPlainPresentRefused(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Shown                 shown;
    uint32_t                       prepares;
    uint32_t                       image;

    __StartPlain(&fixture, "mesa-plain-no");
    display = __Open(&fixture);

    // A number that names no image is not sent.
    prepares = g_displayMesa.Prepares;
    assert(vali_display_present(display, 0, __After(__ANSWER_NS)) == OS_EINVALPARAMS);
    assert(vali_display_present(display, 1, __After(__ANSWER_NS)) == OS_EINVALPARAMS);
    assert(g_displayMesa.Prepares == prepares && g_v3dValiLogErrors == 2);

    // The output is off. The service refuses that, as it needs an apply_state first.
    image = __Create(display, &info);
    assert(vali_display_present(display, image, __After(__ANSWER_NS)) != OS_EOK);
    assert(g_v3dValiLogErrors == 3 && display->next_request_id == 1);
    assert(vali_display_release_image(display, image, __After(__ANSWER_NS)) == OS_EOK);

    // The list before is pending.
    shown = __ShowFirstPlain(&fixture, display);
    assert(vali_display_present(display, shown.Second, __After(__ANSWER_NS)) == OS_EOK);
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EBUSY);
    assert(g_v3dValiLogErrors == 4 && fixture.Backend.PresentCalls == 1 && display->next_request_id == 2);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);

    // The hardware refuses the list.
    fixture.Backend.FailPresent = OS_EDEVFAULT;
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EDEVFAULT);
    fixture.Backend.FailPresent = OS_EOK;
    assert(g_v3dValiLogErrors == 5 && display->next_request_id == 2);
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * An answer that does not come. A lost one is asked for again with the same request ID, which
 * shows nothing more. After two lost ones, and after a late one, the ID is not used again, and
 * the events tell whether the service took the present.
 */
static void
__TestPlainPresentUnanswered(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;
    uint32_t                  awaits;
    uint32_t                  prepares;

    __StartPlain(&fixture, "mesa-plain-lost");
    display = __Open(&fixture);
    shown = __ShowFirstPlain(&fixture, display);

    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    assert(vali_display_present(display, shown.Second, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 1 && display->next_request_id == 2);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);

    g_displayMesa.LostAwaits = (UINT64_C(1) << (g_displayMesa.Awaits + 1)) |
                               (UINT64_C(1) << (g_displayMesa.Awaits + 2));
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_ECONNABORTED);
    assert(fixture.Backend.PresentCalls == 2 && display->next_request_id == 3);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.First);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.Second);

    // Late: one attempt, and the service carries it out afterwards.
    awaits = g_displayMesa.Awaits;
    g_displayMesa.LateCalls = 1;
    assert(vali_display_present(display, shown.Second, __After(__SHORT_NS)) == OS_ETIMEOUT);
    assert(g_displayMesa.Awaits == awaits + 1 && display->next_request_id == 4);
    DisplayMesaPumpServer(0);
    assert(fixture.Backend.PresentCalls == 3);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);

    // A deadline that has passed: the call is not sent.
    prepares = g_displayMesa.Prepares;
    assert(vali_display_present(display, shown.First, 0) == OS_ETIMEOUT);
    assert(g_displayMesa.Prepares == prepares);

    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 4);
    __TakeList(&fixture, NULL);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** Both presents on one display take their request IDs from one sequence. */
static void
__TestBothPresents(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;

    __Start(&fixture, "mesa-both");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    assert(vali_display_present(display, shown.First, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);
    assert(fixture.Backend.PresentCalls == 3 && display->next_request_id == 4 && g_v3dValiLogErrors == 0);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * The scaler takes the list while the client waits for the reply of another
 * call: the events reach the client first and are kept, in order.
 */
static void
__TestEventsDuringReply(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Shown                 shown;
    uint32_t                       third;

    __Start(&fixture, "mesa-during");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);

    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    g_displayMesa.BeforeServe = __TakeList;
    third = __Create(display, &info);
    assert(g_displayMesa.BeforeServe == NULL);

    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, shown.First);
    __ExpectNoEvent(display);
    assert(third != shown.First && third != shown.Second);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * A wait for an event ends at its deadline. A deadline that has passed reads
 * only what arrived, without a wait.
 */
static void
__TestEventDeadline(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct vali_display_event event;
    uint64_t                  started;
    uint64_t                  elapsed;

    __Start(&fixture, "mesa-deadline");
    display = __Open(&fixture);

    started = DisplayMesaNow();
    assert(vali_display_read_event(display, __After(__SHORT_NS), &event) == OS_ETIMEOUT);
    elapsed = DisplayMesaNow() - started;
    assert(elapsed >= __SHORT_NS && elapsed < __SHORT_NS + __SLACK_NS);

    started = DisplayMesaNow();
    assert(vali_display_read_event(display, 0, &event) == OS_ETIMEOUT);
    assert(DisplayMesaNow() - started < __SHORT_NS);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * Events the caller does not take: once VALI_DISPLAY_EVENTS are kept, the
 * next one is lost and every read reports it.
 */
static void
__TestEventsLost(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct vali_display_event event;
    struct __Shown            shown;
    uint32_t                  image;
    uint32_t                  presents;

    __Start(&fixture, "mesa-lost");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);

    // Each present gives two events once taken. The client reads them while
    // it waits for the reply of the next present, and keeps them. The events
    // of 16 presents fill the room, and the next ones are lost.
    image = shown.Second;
    for (presents = 0; presents < VALI_DISPLAY_EVENTS / 2 + 2; presents++) {
        assert(vali_display_present_rendered(display, image, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
        __TakeList(&fixture, NULL);
        image = image == shown.Second ? shown.First : shown.Second;
    }
    assert(vali_display_read_event(display, __After(__ANSWER_NS), &event) == OS_EBUFFER);
    assert(vali_display_read_event(display, 0, &event) == OS_EBUFFER);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * More events over the life of one display than the ring holds: each is
 * read right after it came, so the ring wraps on both its keep and its take
 * side, and every event must still come out right.
 */
static void
__TestEventsWrap(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct vali_display_event event;
    struct __Shown            shown;
    uint32_t                  shownImage;
    uint32_t                  image;
    uint32_t                  presents;
    uint64_t                  sequence;

    __Start(&fixture, "mesa-wrap");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    sequence = fixture.Backend.Hardware[0].TakenSequence;

    // 20 presents give 40 events, and one more was taken by __ShowFirst.
    shownImage = shown.First;
    image = shown.Second;
    for (presents = 0; presents < VALI_DISPLAY_EVENTS / 2 + 4; presents++) {
        assert(vali_display_present_rendered(display, image, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
        __TakeList(&fixture, NULL);
        sequence++;
        assert(vali_display_read_event(display, __After(__ANSWER_NS), &event) == OS_EOK);
        assert(event.kind == VALI_DISPLAY_EVENT_PRESENTED && event.image == image && event.sequence == sequence);
        assert(vali_display_read_event(display, __After(__ANSWER_NS), &event) == OS_EOK);
        assert(event.kind == VALI_DISPLAY_EVENT_RELEASED && event.image == shownImage);
        __ExpectNoEvent(display);
        shownImage = image;
        image = image == shown.Second ? shown.First : shown.Second;
    }
    assert(display->events.first != 0 && presents * 2 + 1 > VALI_DISPLAY_EVENTS);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * A presented event of another output does not reach the caller, whose
 * window is output 0. The display client never shows an image on output 1,
 * so the test gives display-common that list itself, as the client's
 * session: the same call apply_state makes, with the caller identity the
 * transport reports for the client's connection. display-common then sends
 * presented for the output of the list, to that connection.
 */
static void
__TestOtherOutputDropped(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct DisplayCaller           caller;
    struct DisplaySessionRef       session;
    struct DisplayState            state;
    const struct ctt_displayobjectref* image;
    uint32_t                       number;
    uint32_t                       sent;

    __Start(&fixture, "mesa-other-output");
    display = __Open(&fixture);
    number = __Create(display, &info);
    image = &display->images[number - 1].ref;

    caller = (struct DisplayCaller) {
        .Principal = (uint64_t)getpid(),
        .Endpoint = (uint64_t)g_displayMesa.Endpoint,
        .Capabilities = 0
    };
    session = (struct DisplaySessionRef) {
        .DeviceGeneration = display->session.DeviceGeneration,
        .Slot = display->session.Slot,
        .Generation = display->session.Generation
    };
    state = (struct DisplayState) {
        .Kind = DisplayStateImage,
        .Mode = 0,
        .ListNumber = DISPLAY_TEST_LIST_NUMBER(1),
        .Image = { .Slot = image->Slot, .Generation = image->Generation, .Type = image->Type }
    };
    assert(DisplayStateApply(fixture.Service, &caller, &session, 1, &state) == OS_EOK);
    sent = g_displayMesa.SentEvents;
    (void)DisplayTestTakeNewest(&fixture, 1, DisplayMesaNow());
    assert(g_displayMesa.SentEvents == sent + 1);
    __ExpectNoEvent(display);

    // The same image on output 0 is reported.
    __Apply(display, number);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, number);
    __ExpectNoEvent(display);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * An event that names an older generation of a slot the display holds is
 * dropped (rule 3 of vali_display_event.c). display-common cannot send one
 * in order: it sends presented only for a held image (DisplayServiceListTaken
 * in state.c), an image's slot stays in use while a list may read it
 * (ScanoutUses in image.c), and the client reads every event sent before
 * the reply of its release_image. So the test gives the event table of the
 * display such events itself, as Gracht would hand them over.
 */
static void
__TestOldGenerationDropped(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct ctt_displayobjectref    stale;
    uint32_t                       number;

    __Start(&fixture, "mesa-generation");
    display = __Open(&fixture);
    number = __Create(display, &info);
    __Apply(display, number);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, number);

    stale = display->images[number - 1].ref;
    stale.Generation--;
    vali_display_event_table.presented(display->client, display, 0, &stale, 99, 1);
    vali_display_event_table.released(display->client, display, &stale);
    __ExpectNoEvent(display);

    // The same reference with its own generation is kept.
    stale.Generation++;
    vali_display_event_table.released(display->client, display, &stale);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, number);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// Lost replies and late answers.

/** The open survives a lost reply of each of its four calls. */
static void
__TestOpenLostReplies(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    uint32_t                  await;

    for (await = 1; await <= 4; await++) {
        __Start(&fixture, "mesa-open-lost");
        {
            struct vali_display_transport transport = DisplayMesaTransportStart(&fixture);

            g_displayMesa.LostAwaits = UINT64_C(1) << await;
            assert(vali_display_open_transport(&transport, __After(__ANSWER_NS), &display) == OS_EOK);
        }
        assert(g_displayMesa.Awaits == 5);
        // A repeated open returns the same session and token: one handle.
        assert(fixture.Handles.CreateCalls == 1 && g_displayOsHost.Imports == 1);
        __Close(&fixture, display);
        __Stop(&fixture);
    }

    // Both attempts of open are lost: open fails and closes nothing it
    // does not know. The session stays until the service stops.
    __Start(&fixture, "mesa-open-lost-twice");
    {
        struct vali_display_transport transport = DisplayMesaTransportStart(&fixture);

        g_displayMesa.LostAwaits = (UINT64_C(1) << 2) | (UINT64_C(1) << 3);
        assert(vali_display_open_transport(&transport, __After(__ANSWER_NS), &display) == OS_ECONNABORTED);
        assert(g_displayMesa.Closes == 1);
    }
    __Stop(&fixture);
}

/**
 * A lost reply of each call after open. The repeated calls are carried out
 * once. apply_state is not repeated.
 */
static void
__TestCallLostReplies(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __AttachReport          report = { .Status = OS_EOK };
    const struct GrantToken*       token = NULL;
    enum vali_display_taken        taken;
    uint32_t                       first;
    uint32_t                       second;

    __Start(&fixture, "mesa-call-lost");
    display = __Open(&fixture);

    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    first = __Create(display, &info);
    assert(fixture.Backend.CreateCalls == 1 && fixture.Backend.StorageCount == 1);

    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    assert(vali_display_share_image(display, first, __After(__ANSWER_NS), &token) == OS_EOK);
    assert(fixture.Backend.Storages[0].ShareCalls == 1);

    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    g_displayMesa.OnReceive = __ReportAttach;
    g_displayMesa.OnReceiveContext = &report;
    assert(vali_display_attach_render_source(display, first, __GRAPHICS_DEVICE, __After(__ANSWER_NS)) ==
           OS_EOK);
    g_displayMesa.OnReceive = NULL;
    assert(fixture.Backend.AttachCalls == 1);

    // apply_state is sent once: its outcome is not known to the client.
    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    assert(vali_display_apply_state(display, first, __After(__ANSWER_NS), &taken) == OS_ECONNABORTED);
    assert(taken == VALI_DISPLAY_MAYBE_TAKEN);
    assert(fixture.Backend.ApplyCalls == 1);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, first);

    second = __Create(display, &info);
    __ShareAndAttach(display, second);
    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    assert(vali_display_present_rendered(display, second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 1);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, first);

    // Both attempts of a present are lost. The service took it, so its
    // request ID is used: the next present takes a new one, and is not
    // refused as a changed repeat.
    g_displayMesa.LostAwaits = (UINT64_C(1) << (g_displayMesa.Awaits + 1)) |
                               (UINT64_C(1) << (g_displayMesa.Awaits + 2));
    assert(vali_display_present_rendered(display, first, __RENDER_POINT, __After(__ANSWER_NS)) ==
           OS_ECONNABORTED);
    assert(fixture.Backend.PresentCalls == 2);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, first);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, second);
    assert(vali_display_present_rendered(display, second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 3);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, second);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, first);

    // A repeated release finds the image gone, which counts as done.
    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    assert(vali_display_release_image(display, first, __After(__ANSWER_NS)) == OS_EOK);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageFreed);

    // Both attempts of a create are lost. The image was made, so its
    // creation ID is used: the next create makes another image.
    g_displayMesa.LostAwaits = (UINT64_C(1) << (g_displayMesa.Awaits + 1)) |
                               (UINT64_C(1) << (g_displayMesa.Awaits + 2));
    assert(vali_display_create_image(display, __After(__ANSWER_NS), &first, &info) == OS_ECONNABORTED);
    assert(fixture.Backend.StorageCount == 3);
    first = __Create(display, &info);
    assert(fixture.Backend.StorageCount == 4);

    // A repeated close finds the session gone, which counts as done.
    g_displayMesa.LostAwaits = UINT64_C(1) << (g_displayMesa.Awaits + 1);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * The service answers after the deadline: the call fails with OS_ETIMEOUT
 * and is not repeated, and its late reply is dropped. A call whose deadline
 * has passed is not sent.
 */
static void
__TestLateAnswer(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    const struct GrantToken*       token = NULL;
    enum vali_display_taken        taken;
    uint32_t                       image;
    uint32_t                       awaits;
    uint32_t                       prepares;

    __Start(&fixture, "mesa-late");
    display = __Open(&fixture);
    image = __Create(display, &info);

    awaits = g_displayMesa.Awaits;
    g_displayMesa.LateCalls = 1;
    assert(vali_display_share_image(display, image, __After(__SHORT_NS), &token) == OS_ETIMEOUT);
    assert(g_displayMesa.Awaits == awaits + 1);

    prepares = g_displayMesa.Prepares;
    assert(vali_display_share_image(display, image, 0, &token) == OS_ETIMEOUT);
    assert(g_displayMesa.Prepares == prepares);

    // The late request is carried out first, and its reply dropped. The
    // repeat is answered with the same token.
    assert(vali_display_share_image(display, image, __After(__ANSWER_NS), &token) == OS_EOK);
    assert(memcmp(token, &__NewestStorage(&fixture)->SharedToken, sizeof(GrantToken_t)) == 0);
    assert(__NewestStorage(&fixture)->ShareCalls == 1);

    // A late apply_state, which is never repeated, fails at the deadline as
    // well. The service carries it out later: the list is pending then.
    g_displayMesa.LateCalls = 1;
    assert(vali_display_apply_state(display, image, __After(__SHORT_NS), &taken) == OS_ETIMEOUT);
    assert(taken == VALI_DISPLAY_MAYBE_TAKEN);
    DisplayMesaPumpServer(0);
    assert(fixture.Backend.ApplyCalls == 1);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, image);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// Close while a list is pending, and the release of a shown image.

/**
 * close while the scaler has not taken the last list: the backend refuses
 * the list that turns the output off, close answers OS_EBUSY, and the client
 * tries again after the presented event, until close is taken.
 */
static void
__TestCloseWhilePending(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;

    __Start(&fixture, "mesa-close-pending");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);

    g_displayMesa.OnReceive = __TakeList;
    __Close(&fixture, display);
    assert(fixture.Backend.BusyRefusals == 1);
    assert(__ControlIsFree(&fixture));
    __Stop(&fixture);
}

/**
 * close is still refused at the deadline: it fails with OS_ETIMEOUT, and the
 * client destroys the session handle all the same. The module ends the
 * session from the handle once the scaler took the list.
 */
static void
__TestCloseDeadline(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;
    uint64_t                  started;
    uint64_t                  elapsed;

    __Start(&fixture, "mesa-close-deadline");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);

    started = DisplayMesaNow();
    assert(vali_display_close(display, __After(__SHORT_NS)) == OS_ETIMEOUT);
    elapsed = DisplayMesaNow() - started;
    assert(elapsed >= __SHORT_NS && elapsed < __SHORT_NS + __SLACK_NS);
    assert(fixture.Backend.BusyRefusals >= 2);
    assert(g_displayOsHost.Releases == 1 && g_displayMesa.Closes == 1);
    DisplayOsHostCheckReleased();

    // The session stays closing and keeps control until the list is taken.
    assert(DisplayTestDeliverReported(&fixture, OS_EBUSY) == 1);
    assert(!__ControlIsFree(&fixture));
    __TakeList(&fixture, NULL);
    assert(DisplayServiceCollect(fixture.Service) == OS_EOK);
    assert(__ControlIsFree(&fixture));
    __Stop(&fixture);
}

/**
 * close fails with another answer than OS_EBUSY: the backend refuses the
 * list that turns the output off. The failure reaches the caller, and the
 * session handle is destroyed all the same, so the module ends the closing
 * session from it.
 */
static void
__TestCloseFails(void)
{
    struct DisplayTestFixture fixture;
    struct vali_display*      display;
    struct __Shown            shown;

    __Start(&fixture, "mesa-close-fails");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    (void)shown;

    fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(vali_display_close(display, __After(__ANSWER_NS)) == OS_EDEVFAULT);
    assert(g_displayOsHost.Releases == 1 && g_displayMesa.Closes == 1);
    DisplayOsHostCheckReleased();

    // The session stayed closing. Its handle ends it now.
    assert(DisplayTestDeliverReported(&fixture, OS_EOK) == 1);
    assert(__ControlIsFree(&fixture));
    __Stop(&fixture);
}

/**
 * An image released while its events wait: they are dropped, and its
 * number names the next image without old events.
 */
static void
__TestReleaseDropsEvents(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Shown                 shown;
    uint32_t                       again;

    __Start(&fixture, "mesa-release");
    display = __Open(&fixture);
    shown = __ShowFirst(&fixture, display);
    assert(vali_display_present_rendered(display, shown.Second, __RENDER_POINT, __After(__ANSWER_NS)) == OS_EOK);
    __TakeList(&fixture, NULL);

    // Both events wait. The first image is released before they are read.
    assert(vali_display_release_image(display, shown.First, __After(__ANSWER_NS)) == OS_EOK);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, shown.Second);
    __ExpectNoEvent(display);
    again = __Create(display, &info);
    assert(again == shown.First);
    __ExpectNoEvent(display);

    __Close(&fixture, display);
    __Stop(&fixture);
}

/////////////////////////////////////////////////////////////////////////////
// apply_state while an earlier list is pending, and after the list of modes
// changed.

/** The pause between two tries of apply_state: half a frame of a mode, in nanoseconds. */
#define __HALF_FRAME_NS(refresh) (UINT64_C(500000000000) / (refresh))

/**
 * Watches the waits between two tries, and lets the scaler take the pending list.
 * TakeAt: From this time on the scaler takes lists. UINT64_MAX for never.
 * FailApply: The answer of the backend to the next list after that, or OS_EOK.
 * LongestWait: The longest time a receive could take.
 */
struct __Retry {
    uint64_t TakeAt;
    oserr_t  FailApply;
    uint64_t LongestWait;
};

static void
__WatchRetry(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    struct __Retry* retry = context;
    uint64_t        now = DisplayMesaNow();

    if (g_displayMesa.ReceiveDeadline > now && g_displayMesa.ReceiveDeadline - now > retry->LongestWait) {
        retry->LongestWait = g_displayMesa.ReceiveDeadline - now;
    }
    if (now >= retry->TakeAt) {
        fixture->Backend.FailApply = retry->FailApply;
        __TakeList(fixture, NULL);
    }
}

/** What an apply_state did. Calls: The calls of the service that it made. */
struct __Applied {
    oserr_t                 Status;
    enum vali_display_taken Taken;
    uint32_t                Calls;
    uint64_t                Elapsed;
};

static struct __Applied
__ApplyWatched(
    _In_    struct vali_display* display,
    _In_    uint32_t             image,
    _In_    uint64_t             limit,
    _InOut_ struct __Retry*      retry)
{
    struct __Applied applied;
    uint32_t         awaits = g_displayMesa.Awaits;
    uint64_t         start = DisplayMesaNow();

    g_displayMesa.OnReceive = __WatchRetry;
    g_displayMesa.OnReceiveContext = retry;
    applied.Status = vali_display_apply_state(display, image, start + limit, &applied.Taken);
    applied.Elapsed = DisplayMesaNow() - start;
    applied.Calls = g_displayMesa.Awaits - awaits;
    g_displayMesa.OnReceive = NULL;
    g_displayMesa.OnReceiveContext = NULL;
    return applied;
}

/**
 * A display in a mode with a refresh rate, with two images. The list of the first
 * image is pending.
 */
static struct vali_display*
__OpenWithPendingList(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite,
    _In_  uint32_t                   refreshRate,
    _Out_ struct __Shown*            images)
{
    struct vali_display_image_info info;
    struct vali_display*           display;

    __Start(fixture, suite);
    fixture->Backend.Modes[0][0].RefreshRate = refreshRate;
    display = __Open(fixture);
    images->First = __Create(display, &info);
    images->Second = __Create(display, &info);
    __Apply(display, images->First);
    return display;
}

/**
 * The scaler takes the earlier list while the client waits. The second try is
 * accepted. The events that came during the wait are kept in their order.
 */
static void
__TestApplyBusyOnce(void)
{
    static const uint32_t rates[] = { 60000U, 30000U, 5000U };
    uint32_t              i;

    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        struct DisplayTestFixture fixture;
        struct __Retry            retry = { .FailApply = OS_EOK };
        struct __Shown            images;
        struct __Applied          applied;
        struct vali_display*      display;

        display = __OpenWithPendingList(&fixture, "mesa-busy-once", rates[i], &images);
        applied = __ApplyWatched(display, images.Second, __ANSWER_NS, &retry);
        assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN);
        assert(applied.Calls == 2 && fixture.Backend.ApplyCalls == 2);

        // The wait has the length of the mode, also with an event in it.
        assert(applied.Elapsed >= __HALF_FRAME_NS(rates[i]));
        assert(retry.LongestWait <= __HALF_FRAME_NS(rates[i]));
        assert(g_v3dValiLogErrors == 0);

        __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, images.First);
        __ExpectNoEvent(display);
        __TakeList(&fixture, NULL);
        __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, images.Second);
        __ExpectEvent(display, VALI_DISPLAY_EVENT_RELEASED, images.First);
        __Close(&fixture, display);
        __Stop(&fixture);
    }
}

/** The earlier list stays for 100 ms. The tries keep their distance. */
static void
__TestApplyBusyForAWhile(void)
{
    struct DisplayTestFixture fixture;
    struct __Retry            retry = { .FailApply = OS_EOK };
    struct __Shown            images;
    struct __Applied          applied;
    struct vali_display*      display;

    display = __OpenWithPendingList(&fixture, "mesa-busy-while", 60000U, &images);
    retry.TakeAt = __After(__SHORT_NS);
    applied = __ApplyWatched(display, images.Second, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN);
    assert(applied.Calls >= 2 && applied.Calls <= applied.Elapsed / __HALF_FRAME_NS(60000U) + 1U);
    assert(retry.LongestWait <= __HALF_FRAME_NS(60000U));
    __TakeList(&fixture, NULL);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * The earlier list stays until the deadline. The call ends there with
 * OS_ETIMEOUT, sends nothing after it, and the display does not have the image.
 */
static void
__TestApplyBusyUntilDeadline(void)
{
    // Half a frame of the second mode is longer than the time the caller gives.
    static const uint32_t rates[] = { 60000U, 1000U };
    uint32_t              i;

    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        struct DisplayTestFixture fixture;
        struct __Retry            retry = { .TakeAt = UINT64_MAX };
        struct __Shown            images;
        struct __Applied          applied;
        struct vali_display*      display;

        display = __OpenWithPendingList(&fixture, "mesa-busy-limit", rates[i], &images);
        applied = __ApplyWatched(display, images.Second, __SHORT_NS, &retry);
        assert(applied.Status == OS_ETIMEOUT && applied.Taken == VALI_DISPLAY_NOT_TAKEN);
        assert(applied.Elapsed >= __SHORT_NS && applied.Elapsed < __SHORT_NS + __SLACK_NS);
        assert(retry.LongestWait <= __SHORT_NS);
        assert(rates[i] != 1000U || applied.Calls == 1);
        assert(fixture.Backend.ApplyCalls == 1 && g_v3dValiLogErrors == 1);

        __TakeList(&fixture, NULL);
        __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, images.First);
        __Apply(display, images.Second);
        __TakeList(&fixture, NULL);
        __Close(&fixture, display);
        __Stop(&fixture);
    }
}

/** Every other answer is the result at once, also after OS_EBUSY. */
static void
__TestApplyOtherFailure(void)
{
    struct DisplayTestFixture fixture;
    struct __Retry            retry = { .FailApply = OS_EDEVFAULT };
    struct __Shown            images;
    struct __Applied          applied;
    struct vali_display*      display;

    display = __OpenWithPendingList(&fixture, "mesa-apply-fails", 60000U, &images);
    applied = __ApplyWatched(display, images.Second, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EDEVFAULT && applied.Taken == VALI_DISPLAY_NOT_TAKEN);
    assert(applied.Calls == 2 && g_v3dValiLogErrors == 1);

    fixture.Backend.FailApply = OS_EINVALPARAMS;
    applied = __ApplyWatched(display, images.Second, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EINVALPARAMS && applied.Taken == VALI_DISPLAY_NOT_TAKEN);
    assert(applied.Calls == 1 && g_v3dValiLogErrors == 2);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** Gives output 0 a new list with two modes. */
static void
__ChangeList(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayMode         first,
    _In_ struct DisplayMode         second)
{
    fixture->Backend.Modes[0][0] = first;
    fixture->Backend.Modes[0][1] = second;
    fixture->Backend.Outputs[0].ModeCount = 2;
    fixture->Backend.Outputs[0].ListNumber++;
}

/** The list changes once more, right before the service handles a call. */
static void
__ChangeNumber(
    _In_ struct DisplayTestFixture* fixture,
    _In_ void*                      context)
{
    (void)context;
    fixture->Backend.Outputs[0].ListNumber++;
}

static const struct DisplayMode g_windowMode = { .Width = 64, .Height = 32, .RefreshRate = 60000 };
static const struct DisplayMode g_otherRate = { .Width = 64, .Height = 32, .RefreshRate = 50000 };
static const struct DisplayMode g_preferredRate = {
    .Width = 64, .Height = 32, .RefreshRate = 50000, .Flags = DISPLAY_MODE_PREFERRED
};
static const struct DisplayMode g_otherWidth = { .Width = 32, .Height = 32, .RefreshRate = 60000 };
static const struct DisplayMode g_otherHeight = { .Width = 64, .Height = 16, .RefreshRate = 60000 };

/**
 * The list changed after the display read it, and the new one has the mode of the
 * images, at its old place or at another. The client reads the output and the
 * modes, and the second try has the new number and the new index.
 */
static void
__TestListChanged(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Retry                 retry = { 0 };
    struct __Applied               applied;
    uint32_t                       image;

    __Start(&fixture, "mesa-list");
    fixture.Backend.Outputs[0].ListNumber = __OTHER_LIST_NUMBER;
    display = __Open(&fixture);
    image = __Create(display, &info);

    // apply_state, get_output, get_mode of mode 0, apply_state.
    __ChangeList(&fixture, g_windowMode, g_otherRate);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN && applied.Calls == 4);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 0);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, image);

    __ChangeList(&fixture, g_otherRate, g_windowMode);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN && applied.Calls == 5);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 1);
    __TakeList(&fixture, NULL);

    // The mode of the images counts here, also when the monitor prefers another one.
    __ChangeList(&fixture, g_windowMode, g_preferredRate);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN && applied.Calls == 4);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 0);
    __TakeList(&fixture, NULL);

    // The number and the index are kept, so the next call is accepted at once.
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Calls == 1);
    assert(g_v3dValiLogErrors == 0);
    __TakeList(&fixture, NULL);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** The new list has no mode of the same width, height and refresh rate. */
static void
__TestListWithoutMode(void)
{
    static const struct DisplayMode* const others[] = { &g_otherRate, &g_otherWidth, &g_otherHeight };
    uint32_t                               i;

    for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        struct DisplayTestFixture      fixture;
        struct vali_display*           display;
        struct vali_display_image_info info;
        struct __Retry                 retry = { 0 };
        struct __Applied               applied;
        uint32_t                       image;

        __Start(&fixture, "mesa-list-other");
        display = __Open(&fixture);
        image = __Create(display, &info);
        __ChangeList(&fixture, *others[i], *others[i]);
        applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
        assert(applied.Status == OS_ENOENT && applied.Taken == VALI_DISPLAY_NOT_TAKEN);
        assert(applied.Calls == 4 && fixture.Backend.ApplyCalls == 0 && g_v3dValiLogErrors == 1);
        __Close(&fixture, display);
        __Stop(&fixture);
    }
}

/** The list changes again before the second try. The answer is the result. */
static void
__TestListChangedTwice(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Retry                 retry = { 0 };
    struct __Applied               applied;
    uint32_t                       image;

    __Start(&fixture, "mesa-list-twice");
    display = __Open(&fixture);
    image = __Create(display, &info);
    __ChangeList(&fixture, g_windowMode, g_otherRate);
    g_displayMesa.BeforeServe = __ChangeNumber;
    g_displayMesa.BeforeServeAt = g_displayMesa.Awaits + 4;
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_ENOENT && applied.Taken == VALI_DISPLAY_NOT_TAKEN);
    assert(applied.Calls == 4 && fixture.Backend.ApplyCalls == 0 && g_v3dValiLogErrors == 1);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** Both at once: the number is old, and the list before is still pending. */
static void
__TestListChangedWhileBusy(void)
{
    struct DisplayTestFixture fixture;
    struct __Retry            retry = { .FailApply = OS_EOK };
    struct __Shown            images;
    struct __Applied          applied;
    struct vali_display*      display;

    display = __OpenWithPendingList(&fixture, "mesa-list-busy", 60000U, &images);
    __ChangeList(&fixture, g_otherRate, g_windowMode);
    applied = __ApplyWatched(display, images.Second, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Taken == VALI_DISPLAY_TAKEN);
    assert(applied.Calls == 6 && fixture.Backend.ApplyCalls == 2);
    __TakeList(&fixture, NULL);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/**
 * vali_display_read_mode reads the list that the output has now. This one has no
 * preferred mode, so the display takes mode 0. The next image has its size, and
 * apply_state is accepted at the first try.
 */
static void
__TestReadModeAgain(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct vali_display_mode       mode;
    struct __Retry                 retry = { 0 };
    struct __Applied               applied;
    uint32_t                       image;

    __Start(&fixture, "mesa-read-mode");
    display = __Open(&fixture);
    __ChangeList(&fixture, g_otherRate, g_windowMode);
    image = __Create(display, &info);
    __Apply(display, image);
    __TakeList(&fixture, NULL);
    __ExpectEvent(display, VALI_DISPLAY_EVENT_PRESENTED, image);

    // The display has mode 1 now. The next window gets mode 0 again.
    __ChangeList(&fixture, g_otherWidth, g_windowMode);
    assert(vali_display_read_mode(display, __After(__ANSWER_NS)) == OS_EOK);
    vali_display_get_mode(display, &mode);
    assert(mode.width == 32 && mode.height == 32 && mode.refresh_mhz == 60000);
    image = __Create(display, &info);
    assert(info.width == 32 && info.height == 32);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Calls == 1);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 0);
    __TakeList(&fixture, NULL);

    // An output without a mode, and a mode without a refresh rate. The display
    // keeps the mode it had.
    fixture.Backend.Outputs[0].ModeCount = 0;
    assert(vali_display_read_mode(display, __After(__ANSWER_NS)) == OS_ENOENT);
    __ChangeList(&fixture, g_windowMode, g_windowMode);
    fixture.Backend.Modes[0][0].RefreshRate = 0;
    assert(vali_display_read_mode(display, __After(__ANSWER_NS)) == OS_EPROTOCOL);
    vali_display_get_mode(display, &mode);
    assert(mode.width == 32 && mode.height == 32 && mode.refresh_mhz == 60000);
    __Close(&fixture, display);
    __Stop(&fixture);
}

/** Reads the mode again. Returns the calls that it made. */
static uint32_t
__ReadModeCalls(
    _In_ struct vali_display* display,
    _In_ oserr_t              expected)
{
    uint32_t awaits = g_displayMesa.Awaits;

    assert(vali_display_read_mode(display, __After(__ANSWER_NS)) == expected);
    return g_displayMesa.Awaits - awaits;
}

/** The display has the size of the window mode and a refresh rate. */
static void
__ExpectRate(
    _In_ const struct vali_display* display,
    _In_ uint32_t                   refreshRate)
{
    struct vali_display_mode mode;

    vali_display_get_mode(display, &mode);
    assert(mode.width == 64 && mode.height == 32 && mode.refresh_mhz == refreshRate);
}

/**
 * The monitor prefers a mode that is not the first of the list. The display takes it at
 * the open and when it reads the list again, with its index and the number of the list.
 */
static void
__TestPreferredMode(void)
{
    struct DisplayTestFixture      fixture;
    struct vali_display*           display;
    struct vali_display_image_info info;
    struct __Retry                 retry = { 0 };
    struct __Applied               applied;
    uint32_t                       image;

    __Start(&fixture, "mesa-preferred");
    __ChangeList(&fixture, g_windowMode, g_preferredRate);
    display = __Open(&fixture);
    // get_device, open, get_output and get_mode of both modes.
    assert(g_displayMesa.Awaits == 5);
    __ExpectRate(display, 50000);
    image = __Create(display, &info);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Calls == 1);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 1);
    __TakeList(&fixture, NULL);

    // No mode is preferred: every mode is read once, and mode 0 is taken.
    __ChangeList(&fixture, g_windowMode, g_otherRate);
    assert(__ReadModeCalls(display, OS_EOK) == 3);
    __ExpectRate(display, 60000);

    __ChangeList(&fixture, g_windowMode, g_preferredRate);
    assert(__ReadModeCalls(display, OS_EOK) == 3);
    __ExpectRate(display, 50000);
    applied = __ApplyWatched(display, image, __ANSWER_NS, &retry);
    assert(applied.Status == OS_EOK && applied.Calls == 1);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->ModeIndex == 1);
    __TakeList(&fixture, NULL);

    // The search ends at the preferred mode.
    __ChangeList(&fixture, g_preferredRate, g_windowMode);
    assert(__ReadModeCalls(display, OS_EOK) == 2);
    __ExpectRate(display, 50000);

    // The preferred mode is no usable mode. The display keeps the mode it had.
    __ChangeList(&fixture, g_windowMode, g_preferredRate);
    fixture.Backend.Modes[0][1].RefreshRate = 0;
    assert(__ReadModeCalls(display, OS_EPROTOCOL) == 3);
    __ExpectRate(display, 50000);
    assert(g_v3dValiLogErrors == 1);

    __Close(&fixture, display);
    __Stop(&fixture);
}

int
main(void)
{
    __TestOpenAndClose();
    __TestOpenWithoutRenderWait();
    __TestOpenOlderVersion();
    __TestOpenNoStrideAlignment();
    __TestOpenControlHeld();
    __TestOpenImportFails();
    __TestOpenTransportFails();
    __TestImages();
    __TestImageMapFails();
    __TestShareAndAttach();
    __TestAttachFailures();
    __TestAttachRepeatAfterFailure();
    __TestPresentOrder();
    __TestPresentRefused();
    __TestPlainPresentOrder();
    __TestPlainPresentRefused();
    __TestPlainPresentUnanswered();
    __TestBothPresents();
    __TestEventsDuringReply();
    __TestEventDeadline();
    __TestEventsLost();
    __TestEventsWrap();
    __TestOtherOutputDropped();
    __TestOldGenerationDropped();
    __TestOpenLostReplies();
    __TestCallLostReplies();
    __TestLateAnswer();
    __TestCloseWhilePending();
    __TestCloseDeadline();
    __TestCloseFails();
    __TestReleaseDropsEvents();
    __TestApplyBusyOnce();
    __TestApplyBusyForAWhile();
    __TestApplyBusyUntilDeadline();
    __TestApplyOtherFailure();
    __TestListChanged();
    __TestListWithoutMode();
    __TestListChangedTwice();
    __TestListChangedWhileBusy();
    __TestReadModeAgain();
    __TestPreferredMode();
    puts("display mesa client: open, images, attach, presents, events, lost replies, deadlines and close passed");
    return 0;
}
