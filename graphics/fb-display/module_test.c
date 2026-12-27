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
 * Framebuffer display tests: the module
 * - main.c with its worker, service.c, session_handle.c and the handle service, on the
 *   real display-common. Clients call display-common as the requests of the contract do.
 * - The start and each failure of it, the pace of the lists, the rows of the console
 *   image, clients that end, and the unload.
 * - The clock is a number (testing/syslogd/jobs.h), so no test depends on the time of the
 *   host.
 */

#include <string.h>

// The host build of libds has a lock type of the same name as that of libos, which
// main.c uses.
#define spinlock __HostDsSpinlock
#include <ds/shared.h>
#undef spinlock

#include "main.c"

#include "module_host.h"

#define __WIDTH        16U
#define __HEIGHT       12U
#define __STRIDE       (20U * 4U)
#define __IMAGE_STRIDE (17U * 4U)
#define __IMAGE_OFFSET 6U
#define __DEVICE_ID    33U
#define __MAX_SHOWN    1024U

// A second of the test's clock, and one that is far longer than every wait.
#define __SECOND_MS 1000U
#define __LONG_MS   (60U * __SECOND_MS)

/**
 * One client with a session and two images.
 * Pixels: The first byte of the memory of each image, as the client has it mapped.
 * Order: P for presented and R for released, in the order they came.
 * Shown: The time and the sequence of each presented, in nanoseconds.
 * PresentNext: Presents the other image as soon as one is on the screen, as a program
 *              that draws as fast as it can.
 */
struct __Client {
    struct DisplayCaller     Caller;
    struct DisplaySessionRef Session;
    uuid_t                   Handle;
    struct DisplayObjectRef  Images[2];
    uint8_t*                 Pixels[2];
    char                     Order[64];
    struct {
        uint64_t Time;
        uint64_t Sequence;
    }                        Shown[__MAX_SHOWN];
    uint32_t                 ShownCount;
    uint32_t                 LastImage;
    uint64_t                 RequestId;
    bool                     PresentNext;
};

static struct __Client g_console;
static struct __Client g_control;

/////////////////////////////////////////////////////////////////////////////
// Images and the screen.

// Fills rows of an image with pixels that differ for each row and each value.
static void
__Draw(
    _In_ const struct __Client* client,
    _In_ uint32_t               image,
    _In_ uint32_t               firstRow,
    _In_ uint32_t               rowCount,
    _In_ uint32_t               value)
{
    for (uint32_t y = firstRow; y < firstRow + rowCount; y++) {
        for (uint32_t x = 0; x < __WIDTH; x++) {
            uint32_t pixel = (value << 24) | (y << 16) | (x << 8) | (value ^ 0x55U);

            memcpy(client->Pixels[image] + __IMAGE_OFFSET + y * __IMAGE_STRIDE + x * 4U, &pixel, sizeof(pixel));
        }
    }
}

static const uint8_t*
__ScreenRow(
    _In_ uint32_t row)
{
    return g_memoryHost.Pixels + row * __STRIDE;
}

static bool
__RowIsFrom(
    _In_ const struct __Client* client,
    _In_ uint32_t               image,
    _In_ uint32_t               row)
{
    return memcmp(__ScreenRow(row), client->Pixels[image] + __IMAGE_OFFSET + row * __IMAGE_STRIDE, __WIDTH * 4U) == 0;
}

static bool
__ScreenIs(
    _In_ const struct __Client* client,
    _In_ uint32_t               image)
{
    for (uint32_t row = 0; row < __HEIGHT; row++) {
        if (!__RowIsFrom(client, image, row)) {
            return false;
        }
    }
    return true;
}

// Tells whether every byte of the pixels has this value, and that the bytes past them were
// never written.
static bool
__ScreenHas(
    _In_ uint8_t value)
{
    bool same = true;

    for (uint32_t row = 0; row < __HEIGHT; row++) {
        for (uint32_t i = 0; i < __STRIDE; i++) {
            if (i >= __WIDTH * 4U) {
                CHECK(__ScreenRow(row)[i] == MEMORY_HOST_UNTOUCHED);
            } else {
                same = same && __ScreenRow(row)[i] == value;
            }
        }
    }
    return same;
}

/////////////////////////////////////////////////////////////////////////////
// The event senders. protocol.c of display-common has the real ones.

static struct __Client*
__ClientOf(
    _In_ uint64_t endpoint)
{
    CHECK(endpoint == g_console.Caller.Endpoint || endpoint == g_control.Caller.Endpoint);
    return endpoint == g_console.Caller.Endpoint ? &g_console : &g_control;
}

static uint32_t
__ImageOf(
    _In_ const struct __Client*         client,
    _In_ const struct DisplayObjectRef* image)
{
    uint32_t index = memcmp(image, &client->Images[0], sizeof(*image)) == 0 ? 0 : 1;

    CHECK(memcmp(image, &client->Images[index], sizeof(*image)) == 0);
    return index;
}

static void
__AddEvent(
    _In_ struct __Client* client,
    _In_ char             kind)
{
    size_t length = strlen(&client->Order[0]);

    // The clients that present all the time only need the first ones.
    if (length + 1U < sizeof(client->Order)) {
        client->Order[length] = kind;
        client->Order[length + 1U] = '\0';
    }
}

// The picture is complete on the screen when a client hears of it.
static void
__OnPresented(
    _In_ uint64_t                       endpoint,
    _In_ uint32_t                       output,
    _In_ const struct DisplayObjectRef* image,
    _In_ uint64_t                       sequence,
    _In_ uint64_t                       time)
{
    struct __Client* client = __ClientOf(endpoint);

    CHECK(output == 0 && client->ShownCount < __MAX_SHOWN);
    client->LastImage = __ImageOf(client, image);
    CHECK(__ScreenIs(client, client->LastImage));
    client->Shown[client->ShownCount].Time = time;
    client->Shown[client->ShownCount].Sequence = sequence;
    client->ShownCount++;
    __AddEvent(client, 'P');
    JobsWake(client);
}

static void
__OnReleased(
    _In_ uint64_t                       endpoint,
    _In_ const struct DisplayObjectRef* image)
{
    struct __Client* client = __ClientOf(endpoint);

    (void)__ImageOf(client, image);
    __AddEvent(client, 'R');
}

static void
__OnOutputChanged(
    _In_ uint64_t                endpoint,
    _In_ uint32_t                output,
    _In_ enum DisplayOutputState state)
{
    (void)endpoint;
    (void)output;
    (void)state;
    CHECK(false);
}

static void
__OnRenderSourceReady(
    _In_ uint64_t                       endpoint,
    _In_ const struct DisplayObjectRef* image,
    _In_ oserr_t                        status)
{
    (void)endpoint;
    (void)image;
    (void)status;
    CHECK(false);
}

const struct DisplayEventOps*
DisplayProtocolEvents(void)
{
    static const struct DisplayEventOps events = {
        .Presented = __OnPresented,
        .Released = __OnReleased,
        .OutputChanged = __OnOutputChanged,
        .RenderSourceReady = __OnRenderSourceReady
    };

    return &events;
}

/////////////////////////////////////////////////////////////////////////////
// Requests, each under the module lock.

static oserr_t
__ApplyState(
    _In_ struct __Client*           client,
    _In_ const struct DisplayState* state)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = DisplayStateApply(g_device.Display, &client->Caller, &client->Session, 0, state);
    usched_mtx_unlock(&g_lock);
    return status;
}

static oserr_t
__Apply(
    _In_ struct __Client* client,
    _In_ uint32_t         image)
{
    struct DisplayState state = {
        .Kind = DisplayStateImage, .Mode = 0, .ListNumber = FB_DISPLAY_MODE_LIST, .Image = client->Images[image]
    };

    return __ApplyState(client, &state);
}

static oserr_t
__PresentImage(
    _In_ struct __Client* client,
    _In_ uint32_t         image)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = DisplayImagePresent(g_device.Display, &client->Caller, &client->Session, 0, &client->Images[image],
                                 client->RequestId + 1U);
    client->RequestId += status == OS_EOK;
    usched_mtx_unlock(&g_lock);
    return status;
}

static oserr_t
__NameRows(
    _In_ struct __Client* client,
    _In_ uint32_t         image,
    _In_ uint32_t         firstRow,
    _In_ uint32_t         rowCount)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = DisplayImageUpdateRows(g_device.Display, &client->Caller, &client->Session, &client->Images[image],
                                    firstRow, rowCount);
    usched_mtx_unlock(&g_lock);
    return status;
}

static oserr_t
__Close(
    _In_ struct __Client* client)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = DisplaySessionClose(g_device.Display, &client->Caller, &client->Session);
    usched_mtx_unlock(&g_lock);
    return status;
}

static uuid_t
__GroupOf(
    _In_ const struct __Client* client)
{
    return (uuid_t)client->Caller.Principal;
}

// The handle and the mappings of a client go with its process.
static void
__EndProcess(
    _In_ struct __Client* client)
{
    if (client->Handle != UUID_INVALID) {
        CHECK(GraphicsHandleHostClose(__GroupOf(client), client->Handle) == OS_EOK);
        client->Handle = UUID_INVALID;
    }
    for (uint32_t i = 0; i < 2; i++) {
        if (client->Pixels[i] != NULL) {
            MemoryHostDetach(client->Pixels[i]);
            client->Pixels[i] = NULL;
        }
    }
}

static void
__Open(
    _Out_ struct __Client* client,
    _In_  uint64_t         principal,
    _In_  uint32_t         flags,
    _In_  Capabilities_t   capabilities)
{
    struct DisplayImageDescription description = {
        .Format = DisplayFormatXrgb8888, .Layout = DisplayLayoutLinear, .Width = __WIDTH, .Height = __HEIGHT,
        .Stride = __IMAGE_STRIDE, .Offset = __IMAGE_OFFSET
    };
    struct DisplayImageStorage storage;
    GrantToken_t               token;

    memset(client, 0, sizeof(*client));
    client->Caller = (struct DisplayCaller) {
        .Principal = principal, .Endpoint = principal + 100U, .Capabilities = capabilities
    };
    usched_mtx_lock(&g_lock);
    CHECK(DisplaySessionOpen(g_device.Display, &client->Caller, __DEVICE_ID, DISPLAY_COMMON_VERSION, flags,
                             &client->Session, &token) == OS_EOK);
    CHECK(GraphicsHandleHostImport(__GroupOf(client), &token, &client->Handle) == OS_EOK);
    for (uint32_t i = 0; i < 2; i++) {
        CHECK(DisplayImageCreate(g_device.Display, &client->Caller, &client->Session, i + 1U, &description,
                                 &client->Images[i], &storage) == OS_EOK);
        CHECK(MemoryHostAttach(&storage.Token, __GroupOf(client), &client->Pixels[i]) == OS_EOK);
        CHECK(storage.Size >= __IMAGE_OFFSET + __IMAGE_STRIDE * __HEIGHT);
    }
    usched_mtx_unlock(&g_lock);
}

static void
__OpenConsole(void)
{
    __Open(&g_console, 50, DISPLAY_OPEN_CONSOLE, CAPABILITY_DISPLAY_CONSOLE);
    __Draw(&g_console, 0, 0, __HEIGHT, 1);
    __Draw(&g_console, 1, 0, __HEIGHT, 2);
}

static void
__OpenControl(void)
{
    __Open(&g_control, 51, DISPLAY_OPEN_CONTROL, CAPABILITY_DISPLAY_CONTROL);
    __Draw(&g_control, 0, 0, __HEIGHT, 3);
    __Draw(&g_control, 1, 0, __HEIGHT, 4);
}

/////////////////////////////////////////////////////////////////////////////
// The module.

static void
__LoadJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)cancellationToken;
    *(oserr_t*)argument = OnLoad();
}

static void
__RegisterJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct sys_device description;

    (void)cancellationToken;
    sys_device_init(&description);
    description.content_type = SYS_DEVICE_CONTENT_BUS;
    description.content.bus.id = *(uuid_t*)argument;
    ctt_driver_register_device_invocation(NULL, &description);
}

static void
__UnloadJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
    OnUnload();
}

static OSBootVideoDescriptor_t
__Mode(void)
{
    return MemoryHostMode(__WIDTH, __HEIGHT, __STRIDE);
}

// Starts the system and loads the module, 100 ms after the clock began.
static void
__Load(
    _In_ const OSBootVideoDescriptor_t* video)
{
    oserr_t status = OS_EUNKNOWN;

    memset(&g_device, 0, sizeof(g_device));
    memset(&g_signal, 0, sizeof(g_signal));
    g_stage = __StageWaiting;
    g_sysLog = __SysLogDrawing;
    g_worker = UUID_INVALID;
    g_sessionCleanup = UUID_INVALID;
    ModuleHostStart(video);
    JobsRun(100);
    CHECK(usched_job_queue(__LoadJob, &status) != UUID_INVALID);
    JobsRun(1);
    CHECK(status == OS_EOK && g_worker != UUID_INVALID);
}

static void
__Register(
    _In_ uuid_t deviceId)
{
    CHECK(usched_job_queue(__RegisterJob, &deviceId) != UUID_INVALID);
    JobsRun(1);
}

static void
__Unload(void)
{
    CHECK(usched_job_queue(__UnloadJob, NULL) != UUID_INVALID);
    JobsRun(__SECOND_MS);
    CHECK(g_device.Display == NULL && g_stage == __StageStopped);
    CHECK(g_worker == UUID_INVALID && g_sessionCleanup == UUID_INVALID);
    CHECK(g_moduleHost.SysLogDraws);
}

static void
__SetUp(void)
{
    OSBootVideoDescriptor_t video = __Mode();

    memset(&g_console, 0, sizeof(g_console));
    memset(&g_control, 0, sizeof(g_control));
    __Load(&video);
    __Register(__DEVICE_ID);
    CHECK(g_stage == __StageServing && g_memoryHost.Errors == 0 && g_memoryHost.Warnings == 0);

    // The boot runner reads the size from this line (testing/console_picture.py).
    CHECK(MemoryHostLogged("fb-display 33: serving the 16x12 framebuffer of the firmware "
                           "(red in bits 16 to 23, 80 bytes for each row)") == 1);
}

static void
__TearDown(void)
{
    __Unload();
    __EndProcess(&g_console);
    __EndProcess(&g_control);
    ModuleHostStop();
}

// Brings the console on the screen.
static void
__ShowConsole(void)
{
    __OpenConsole();
    CHECK(__Apply(&g_console, 0) == OS_EOK);
    JobsRun(100);
    CHECK(__ScreenIs(&g_console, 0) && strcmp(&g_console.Order[0], "P") == 0);
}

// The time of a frame of the module, in nanoseconds.
static uint64_t
__FrameTime(
    _In_ uint64_t frame)
{
    return g_device.StartedAt + frame * NSEC_PER_SEC / 60U;
}

/////////////////////////////////////////////////////////////////////////////

/**
 * The start: syslogd is asked to stop as the last step before the announcement. Nothing is
 * drawn until a client shows an image.
 */
static void
__TestStart(void)
{
    OSBootVideoDescriptor_t video = __Mode();

    __Load(&video);
    ctt_driver_get_device_protocols_invocation(&(struct gracht_message) { 0 }, __DEVICE_ID);
    CHECK(g_moduleHost.Answers == 0 && g_moduleHost.Order[0] == '\0');
    __Register(__DEVICE_ID);
    CHECK(strcmp(&g_moduleHost.Order[0], "QMHAIP") == 0);
    CHECK(!g_moduleHost.SysLogDraws && g_stage == __StageServing);
    CHECK(__ScreenHas(MEMORY_HOST_UNTOUCHED) && g_memoryHost.Errors == 0);

    ctt_driver_get_device_protocols_invocation(&(struct gracht_message) { 0 }, __DEVICE_ID);
    CHECK(g_moduleHost.Answers == 1);
    ctt_driver_get_device_protocols_invocation(&(struct gracht_message) { 0 }, __DEVICE_ID + 1U);
    CHECK(g_moduleHost.Answers == 1);
    ctt_driver_ioctl_invocation(NULL, __DEVICE_ID, 0, NULL, 0);
    CHECK(OnEvent(NULL) == OS_ENOENT);
    CHECK(OnDeviceRemove(__DEVICE_ID, (enum DeviceRemoveReason)0) == OS_ENOTSUPPORTED);

    // There is one framebuffer. A second device changes nothing.
    __Register(__DEVICE_ID + 1U);
    CHECK(strcmp(&g_moduleHost.Order[0], "QMHAIP") == 0 && g_device.DeviceId == __DEVICE_ID);
    CHECK(g_memoryHost.Warnings == 1);
    __Unload();
    CHECK(strcmp(&g_moduleHost.Order[0], "QMHAIPU") == 0);
    ModuleHostStop();

    // A module that never got a device.
    __Load(&video);
    __Unload();
    CHECK(g_moduleHost.Order[0] == '\0');
    ModuleHostStop();
}

/** What a client sees of the display: one output that never changes, with one mode. */
static void
__TestDevice(void)
{
    struct DisplayDeviceInfo info;
    struct DisplayOutputInfo output;
    struct DisplayMode       mode;

    __SetUp();
    __OpenControl();
    DisplayServiceDescribe(g_device.Display, &info);
    CHECK(info.DeviceId == __DEVICE_ID && info.DeviceGeneration == g_device.StartedAt);
    CHECK(info.Backend == DisplayBackendFirmware && info.Features == DISPLAY_FEATURE_UPDATE_ROWS);
    CHECK(info.OutputCount == 1 && info.MaxImageBytes == FB_DISPLAY_MAX_IMAGE_BYTES);
    usched_mtx_lock(&g_lock);
    CHECK(DisplayOutputQuery(g_device.Display, &g_control.Caller, &g_control.Session, 0, &output) == OS_EOK);
    CHECK(output.State == DisplayOutputConnected && output.ModeCount == 1 && output.ListNumber != 0);
    CHECK(DisplayModeQuery(g_device.Display, &g_control.Caller, &g_control.Session, 0, 0, &mode) == OS_EOK);
    CHECK(mode.Width == __WIDTH && mode.Height == __HEIGHT && mode.RefreshRate == 60000);
    CHECK(mode.Flags == DISPLAY_MODE_PREFERRED);
    CHECK(DisplayModeQuery(g_device.Display, &g_control.Caller, &g_control.Session, 0, 1, &mode) == OS_ENOENT);
    usched_mtx_unlock(&g_lock);
    __TearDown();
}

enum __StartFailure {
    __FailQuery,
    __FailMode,
    __FailMap,
    __FailClock,
    __FailQueue,
    __FailRegistration,
    __FailCleanupJob,
    __FailAttach,
    __FailNoSysLog,
    __FailInhibitSend,
    __FailInhibitAnswer,
    __FailInhibitResult,
    __FailInhibitRefused,
    __FailAnnounce,
    __StartFailures
};

// Makes one step of the start fail. Returns the steps that must have run by then.
static const char*
__MakeFail(
    _In_ enum __StartFailure failure)
{
    switch (failure) {
        case __FailQuery:
            g_memoryHost.QueryStatus = OS_EUNKNOWN;
            return "Q";
        case __FailMode:
            g_memoryHost.Video.DepthBits = 16;
            return "Q";
        case __FailMap:
            g_memoryHost.NoMapping = true;
            return "QM";
        case __FailClock:
            g_moduleHost.FailClock = 1;
            return "";
        case __FailQueue:
            g_moduleHost.FailQueue = OS_EOOM;
            return "QM";
        case __FailRegistration:
            g_moduleHost.FailRegister = OS_EOOM;
            return "QMH";
        case __FailCleanupJob:
            // The load, the worker and the registration come before it.
            g_moduleHost.FailJobAt = 4;
            return "QMH";
        case __FailAttach:
            g_moduleHost.FailAttach = OS_EUNKNOWN;
            return "QMH";
        case __FailNoSysLog:
            g_moduleHost.Inhibit = ModuleHostInhibitNoService;
            return "QMHA";
        case __FailInhibitSend:
            g_moduleHost.Inhibit = ModuleHostInhibitNotSent;
            return "QMHAI";
        case __FailInhibitAnswer:
            g_moduleHost.Inhibit = ModuleHostInhibitNoAnswer;
            return "QMHAIU";
        case __FailInhibitResult:
            g_moduleHost.Inhibit = ModuleHostInhibitBadAnswer;
            return "QMHAIU";
        case __FailInhibitRefused:
            g_moduleHost.Inhibit = ModuleHostInhibitRefused;
            return "QMHAIU";
        case __FailAnnounce:
            g_moduleHost.FailAnnounce = true;
            return "QMHAIPU";
        default:
            CHECK(false);
            return NULL;
    }
}

/**
 * Each step of the start fails once. syslogd draws on, nobody finds the display, the
 * framebuffer is untouched, and the module unloads and leaves nothing.
 */
static void
__TestStartFails(
    _In_ enum __StartFailure failure)
{
    OSBootVideoDescriptor_t video = __Mode();
    const char*             steps;

    __Load(&video);
    steps = __MakeFail(failure);
    __Register(__DEVICE_ID);
    CHECK(strcmp(&g_moduleHost.Order[0], steps) == 0);
    CHECK(g_stage == __StageStopped && g_moduleHost.SysLogDraws && !g_moduleHost.Attached);
    CHECK(MemoryHostLogged("the start failed") == 1 && g_memoryHost.Errors >= 2);
    ctt_driver_get_device_protocols_invocation(&(struct gracht_message) { 0 }, __DEVICE_ID);
    CHECK(g_moduleHost.Answers == 0);
    JobsRun(__SECOND_MS);
    CHECK(__ScreenHas(MEMORY_HOST_UNTOUCHED) && g_moduleHost.WriteCount == 0);
    __Unload();
    CHECK(strcmp(&g_moduleHost.Order[0], steps) == 0);
    ModuleHostStop();
}

/**
 * The module cannot start its worker.
 */
static void
__TestNoWorker(void)
{
    OSBootVideoDescriptor_t video = __Mode();
    oserr_t                 status = OS_EOK;

    ModuleHostStart(&video);
    memset(&g_device, 0, sizeof(g_device));
    g_stage = __StageWaiting;
    g_worker = UUID_INVALID;
    g_moduleHost.FailJobAt = 2;
    CHECK(usched_job_queue(__LoadJob, &status) != UUID_INVALID);
    JobsRun(1);
    CHECK(status == OS_EOOM);
    __Unload();
    ModuleHostStop();
}

/**
 * A list waits for the next frame of the clock, also when it comes exactly at one. The
 * copy is complete when the client hears of it, and the time in the event is that of the
 * end of the copy.
 */
static void
__TestListWaitsForFrame(void)
{
    __SetUp();
    __OpenConsole();
    g_moduleHost.CopyUs = 2000;

    // The registration ran 1 ms after the start, so this is 50 ms or 3 frames after it.
    JobsRun(49);
    CHECK(JobsNowUs() * 1000U == __FrameTime(3));
    CHECK(__Apply(&g_console, 0) == OS_EOK);
    CHECK(g_moduleHost.WriteCount == 0);
    JobsRun(16);
    CHECK(g_moduleHost.WriteCount == 0 && g_console.ShownCount == 0 && __ScreenHas(MEMORY_HOST_UNTOUCHED));
    JobsRun(1);
    CHECK(g_moduleHost.WriteCount == 1 && g_console.ShownCount == 1);
    CHECK(g_moduleHost.Writes[0].FirstRow == 0 && g_moduleHost.Writes[0].RowCount == __HEIGHT);
    CHECK(g_moduleHost.Writes[0].Time == (__FrameTime(4) + 999U) / 1000U);
    CHECK(g_console.Shown[0].Time == (g_moduleHost.Writes[0].Time + 2000U) * 1000U);
    CHECK(__ScreenIs(&g_console, 0));
    (void)__ScreenHas(0);

    // The same image again is a list of its own.
    CHECK(__Apply(&g_console, 0) == OS_EOK);
    JobsRun(100);
    CHECK(g_console.ShownCount == 2 && g_console.Shown[1].Sequence == g_console.Shown[0].Sequence + 1U);
    __TearDown();
}

// Presents one image after the other for as long as the client wants to.
static void
__PresentJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Client* client = argument;

    (void)cancellationToken;
    while (client->PresentNext) {
        CHECK(__PresentImage(client, client->LastImage ^ 1U) == OS_EOK);

        // While one waits, there is no room for another.
        CHECK(__PresentImage(client, client->LastImage) == OS_EBUSY);
        JobsWait(client);
    }
}

/**
 * A client that presents as fast as it can gets 60 pictures each second, and none in less
 * than a frame. With a copy that takes longer than a frame it gets every second one.
 */
static void
__TestPace(
    _In_ uint64_t copyUs,
    _In_ uint32_t framesPerPicture)
{
    uint32_t first;
    uint32_t count;

    __SetUp();
    __OpenControl();
    g_moduleHost.CopyUs = copyUs;
    CHECK(__Apply(&g_control, 0) == OS_EOK);
    JobsRun(100);
    CHECK(g_control.ShownCount == 1);
    g_control.PresentNext = true;
    CHECK(usched_job_queue(__PresentJob, &g_control) != UUID_INVALID);
    JobsRun(100);
    first = g_control.ShownCount;
    JobsRun(10U * __SECOND_MS);
    count = g_control.ShownCount - first;
    CHECK(count >= 600U / framesPerPicture - 1U && count <= 600U / framesPerPicture + 1U);

    for (uint32_t i = 2; i < g_control.ShownCount; i++) {
        uint64_t started = g_moduleHost.Writes[i].Time * 1000U;
        uint64_t frame = (started - g_device.StartedAt) * 60U / NSEC_PER_SEC;

        // The microseconds of the test clock are the only distance to the frame.
        CHECK(started - __FrameTime(frame) < 1000U);
        CHECK(g_control.Shown[i].Time == started + copyUs * 1000U);
        CHECK(g_control.Shown[i].Sequence == g_control.Shown[i - 1U].Sequence + 1U);
        CHECK(g_moduleHost.Writes[i].Time - g_moduleHost.Writes[i - 1U].Time >= framesPerPicture * 16666U);
    }
    CHECK(g_moduleHost.WriteCount == g_control.ShownCount);
    CHECK(g_memoryHost.Errors == 0 && g_memoryHost.Warnings == 0);
    g_control.PresentNext = false;
    JobsRun(100);
    __TearDown();
}

/**
 * The backend takes one list at a time. A client that closes while its list waits is told
 * so. The console comes back after the list was shown.
 */
static void
__TestCloseWhileListWaits(void)
{
    uint64_t back;

    // The copy ends after the next frame has begun.
    __SetUp();
    __ShowConsole();
    __OpenControl();
    g_moduleHost.CopyUs = 20000;
    CHECK(__Apply(&g_control, 0) == OS_EOK);
    CHECK(__Close(&g_control) == OS_EBUSY);
    JobsRun(200);
    CHECK(strcmp(&g_console.Order[0], "PRP") == 0 && __ScreenIs(&g_console, 0));
    CHECK(g_moduleHost.WriteCount == 3 && g_console.Shown[1].Sequence == g_console.Shown[0].Sequence + 2U);

    // The step that showed the list gave the next one. That waits for a frame as well.
    back = g_moduleHost.Writes[2].Time * 1000U;
    CHECK(back - __FrameTime((back - g_device.StartedAt) * 60U / NSEC_PER_SEC) < 1000U);
    CHECK(back >= g_console.Shown[0].Time);

    // Its images are gone.
    __EndProcess(&g_control);
    CHECK(g_memoryHost.LiveBuffers == 2);
    __TearDown();
}

/**
 * Rows that the console names are copied by the worker, once, and no others are. The
 * requests of a burst make one range.
 */
static void
__TestNamedRows(void)
{
    uint32_t writes;

    __SetUp();
    __ShowConsole();
    writes = g_moduleHost.WriteCount;

    // Drawn and not named.
    __Draw(&g_console, 0, 0, 1, 9);
    JobsRun(100);
    CHECK(!__RowIsFrom(&g_console, 0, 0) && g_moduleHost.WriteCount == writes);

    __Draw(&g_console, 0, 4, 2, 9);
    CHECK(__NameRows(&g_console, 0, 4, 2) == OS_EOK);
    CHECK(g_moduleHost.WriteCount == writes);
    JobsRun(1);
    CHECK(g_moduleHost.WriteCount == writes + 1U);
    CHECK(g_moduleHost.Writes[writes].FirstRow == 4 && g_moduleHost.Writes[writes].RowCount == 2);
    CHECK(__RowIsFrom(&g_console, 0, 4) && __RowIsFrom(&g_console, 0, 5) && !__RowIsFrom(&g_console, 0, 0));

    // Another range later does not copy the first one again.
    __Draw(&g_console, 0, 4, 1, 10);
    CHECK(__NameRows(&g_console, 0, 11, 1) == OS_EOK);
    JobsRun(1);
    CHECK(g_moduleHost.Writes[writes + 1U].FirstRow == 11 && g_moduleHost.Writes[writes + 1U].RowCount == 1);
    CHECK(!__RowIsFrom(&g_console, 0, 4));

    // A burst, before the worker runs: above, below and inside of what waits already.
    __Draw(&g_console, 0, 0, __HEIGHT, 11);
    CHECK(__NameRows(&g_console, 0, 5, 2) == OS_EOK);
    CHECK(__NameRows(&g_console, 0, 2, 1) == OS_EOK);
    CHECK(__NameRows(&g_console, 0, 8, 2) == OS_EOK);
    CHECK(__NameRows(&g_console, 0, 6, 1) == OS_EOK);
    JobsRun(1);
    CHECK(g_moduleHost.WriteCount == writes + 3U);
    CHECK(g_moduleHost.Writes[writes + 2U].FirstRow == 2 && g_moduleHost.Writes[writes + 2U].RowCount == 8);
    for (uint32_t row = 0; row < __HEIGHT; row++) {
        CHECK(__RowIsFrom(&g_console, 0, row) == (row >= 2 && row < 10));
    }

    // display-common refuses what the contract does not allow.
    CHECK(__NameRows(&g_console, 0, 11, 2) == OS_EINVALPARAMS);
    CHECK(__NameRows(&g_console, 1, 0, 1) == OS_ENOENT);
    JobsRun(100);
    CHECK(g_moduleHost.WriteCount == writes + 3U);

    // The other image takes the place of the first one, and its rows are copied then.
    CHECK(__Apply(&g_console, 1) == OS_EOK);
    JobsRun(100);
    __Draw(&g_console, 1, 7, 1, 12);
    CHECK(__NameRows(&g_console, 1, 7, 1) == OS_EOK);
    JobsRun(1);
    CHECK(__ScreenIs(&g_console, 1));
    CHECK(__NameRows(&g_console, 0, 7, 1) == OS_ENOENT);
    CHECK(g_memoryHost.Errors == 0 && g_memoryHost.Warnings == 0);
    __TearDown();
}

/**
 * Rows are named while the list of a client waits. They are copied at once, as the console
 * is still on the screen. Rows that are named right before the list is shown must not land
 * on the picture of the client.
 */
static void
__TestNamedRowsBeforeList(void)
{
    uint32_t writes;

    __SetUp();
    __ShowConsole();
    __OpenControl();
    writes = g_moduleHost.WriteCount;
    CHECK(__Apply(&g_control, 0) == OS_EOK);
    __Draw(&g_console, 0, 3, 1, 9);
    CHECK(__NameRows(&g_console, 0, 3, 1) == OS_EOK);
    JobsRun(1);
    CHECK(g_moduleHost.WriteCount == writes + 1U && __RowIsFrom(&g_console, 0, 3) && g_control.ShownCount == 0);

    // The worker is due and waits for the lock, which a request has.
    usched_mtx_lock(&g_lock);
    JobsRun(100);
    CHECK(DisplayImageUpdateRows(g_device.Display, &g_console.Caller, &g_console.Session, &g_console.Images[0],
                                 5, 1) == OS_EOK);
    usched_mtx_unlock(&g_lock);
    JobsRun(1);
    CHECK(g_control.ShownCount == 1 && __ScreenIs(&g_control, 0));
    CHECK(g_moduleHost.WriteCount == writes + 2U);
    JobsRun(100);
    CHECK(g_moduleHost.WriteCount == writes + 2U && __ScreenIs(&g_control, 0));
    CHECK(__NameRows(&g_console, 0, 0, 1) == OS_ENOENT);
    __TearDown();
}

/** Nothing runs while nothing waits, with the console on the screen and behind a client. */
static void
__TestWorkerSleeps(void)
{
    uint32_t reads;

    __SetUp();
    reads = g_moduleHost.ClockReads;
    JobsRun(__LONG_MS);
    CHECK(g_moduleHost.ClockReads == reads);
    __ShowConsole();
    reads = g_moduleHost.ClockReads;
    JobsRun(__LONG_MS);
    CHECK(g_moduleHost.ClockReads == reads);
    CHECK(__NameRows(&g_console, 0, 0, 1) == OS_EOK);
    JobsRun(100);
    reads = g_moduleHost.ClockReads;
    JobsRun(__LONG_MS);
    CHECK(g_moduleHost.ClockReads == reads);
    __TearDown();
}

/**
 * A client takes the screen, presents, releases the shown image and dies. Its memory stays
 * until the console is back, and the console gets its events.
 */
static void
__TestClientDies(void)
{
    __SetUp();
    __ShowConsole();
    __OpenControl();
    CHECK(__Apply(&g_control, 0) == OS_EOK);
    JobsRun(100);
    CHECK(__PresentImage(&g_control, 1) == OS_EOK);
    JobsRun(100);
    CHECK(__ScreenIs(&g_control, 1) && strcmp(&g_control.Order[0], "PPR") == 0);
    CHECK(strcmp(&g_console.Order[0], "PR") == 0);

    usched_mtx_lock(&g_lock);
    CHECK(DisplayImageRelease(g_device.Display, &g_control.Caller, &g_control.Session, &g_control.Images[1]) ==
          OS_EOK);
    usched_mtx_unlock(&g_lock);
    CHECK(g_memoryHost.LiveTokens == 4);
    __EndProcess(&g_control);
    JobsRun(1);
    CHECK(g_memoryHost.LiveBuffers == 3);
    JobsRun(100);
    CHECK(g_memoryHost.LiveBuffers == 2 && g_memoryHost.LiveTokens == 2);
    CHECK(strcmp(&g_console.Order[0], "PRP") == 0 && __ScreenIs(&g_console, 0));
    CHECK(g_memoryHost.Errors == 0);
    __TearDown();
}

/** The console ends. The screen is black then, and its margin is untouched. */
static void
__TestBlack(void)
{
    __SetUp();
    __ShowConsole();
    CHECK(__Close(&g_console) == OS_EOK);
    CHECK(__ScreenIs(&g_console, 0));
    JobsRun(100);
    CHECK(__ScreenHas(0) && g_memoryHost.LiveTokens == 0);

    // The next session starts from black.
    __EndProcess(&g_console);
    __ShowConsole();
    __TearDown();
}

/** share_image gives a second token for the same memory, which ends with the image. */
static void
__TestShare(void)
{
    GrantToken_t token;
    uint8_t*     pixels;

    __SetUp();
    __OpenControl();
    usched_mtx_lock(&g_lock);
    CHECK(DisplayImageShare(g_device.Display, &g_control.Caller, &g_control.Session, &g_control.Images[0], &token) ==
          OS_EOK);
    CHECK(MemoryHostAttach(&token, 99, &pixels) == OS_EOK && pixels == g_control.Pixels[0]);
    MemoryHostDetach(pixels);
    CHECK(DisplayImageRelease(g_device.Display, &g_control.Caller, &g_control.Session, &g_control.Images[0]) ==
          OS_EOK);
    usched_mtx_unlock(&g_lock);
    CHECK(MemoryHostAttach(&token, 99, &pixels) == OS_EINVALPARAMS && g_memoryHost.LiveTokens == 1);
    __TearDown();
}

/** Framebuffers with red at the low end get the colors in their own order. */
static void
__TestOtherOrder(void)
{
    OSBootVideoDescriptor_t video = __Mode();
    uint8_t                 pixel[4];

    memset(&g_control, 0, sizeof(g_control));
    video.Red.Position = 0;
    video.Blue.Position = 16;
    __Load(&video);
    __Register(__DEVICE_ID);
    CHECK(g_stage == __StageServing && g_device.Framebuffer.Pixels == FbDisplayPixelsXbgr);
    CHECK(MemoryHostLogged("(red in bits 0 to 7, 80 bytes for each row)") == 1);
    __Open(&g_console, 50, DISPLAY_OPEN_CONSOLE, CAPABILITY_DISPLAY_CONSOLE);
    CHECK(__Apply(&g_console, 0) == OS_EOK);
    JobsRun(100);
    memcpy(&pixel[0], (uint8_t[4]) { 0x11, 0x22, 0x33, 0x44 }, 4);
    memcpy(g_console.Pixels[0] + __IMAGE_OFFSET + 2U * __IMAGE_STRIDE, &pixel[0], 4);
    CHECK(__NameRows(&g_console, 0, 2, 1) == OS_EOK);
    JobsRun(1);
    CHECK(memcmp(__ScreenRow(2), (uint8_t[4]) { 0x33, 0x22, 0x11, 0x44 }, 4) == 0);
    __TearDown();
}

/**
 * The clock cannot be read for a while. The worker tries again by itself, and the list is
 * shown. When only the reading after a copy fails, the time of the step takes its place.
 */
static void
__TestClockFails(void)
{
    __SetUp();
    __OpenConsole();
    g_moduleHost.FailClock = 5;
    CHECK(__Apply(&g_console, 0) == OS_EOK);
    JobsRun(300);
    CHECK(g_moduleHost.FailClock == 0 && g_console.ShownCount == 1 && __ScreenIs(&g_console, 0));

    g_moduleHost.CopyUs = 3000;
    CHECK(__Apply(&g_console, 1) == OS_EOK);
    JobsRun(1);
    g_moduleHost.ClockWorks = 1;
    g_moduleHost.FailClock = 1;
    JobsRun(100);
    CHECK(g_moduleHost.FailClock == 0 && g_console.ShownCount == 2 && __ScreenIs(&g_console, 1));
    CHECK(g_console.Shown[1].Time == g_moduleHost.Writes[1].Time * 1000U);
    CHECK(g_memoryHost.Warnings == 2 && g_memoryHost.Errors == 0);
    __TearDown();
}

/**
 * The module unloads with both sessions open, the picture of a client on the screen and
 * another list waiting. The clients keep their memory, and syslogd may draw again.
 */
static void
__TestUnload(void)
{
    __SetUp();
    __ShowConsole();
    __OpenControl();
    CHECK(__Apply(&g_control, 0) == OS_EOK);
    JobsRun(100);
    CHECK(__PresentImage(&g_control, 1) == OS_EOK);
    __Unload();
    CHECK(__ScreenHas(0) && g_memoryHost.LiveTokens == 0 && g_memoryHost.LiveBuffers == 4);
    CHECK(strcmp(&g_moduleHost.Order[0], "QMHAIPU") == 0);

    // Registering a device now starts nothing.
    __Register(__DEVICE_ID);
    CHECK(strcmp(&g_moduleHost.Order[0], "QMHAIPU") == 0);
    __EndProcess(&g_console);
    __EndProcess(&g_control);
    ModuleHostStop();
}

int
main(void)
{
    __TestStart();
    __TestDevice();
    for (enum __StartFailure failure = 0; failure < __StartFailures; failure++) {
        __TestStartFails(failure);
    }
    __TestNoWorker();
    __TestListWaitsForFrame();
    __TestPace(0, 1);
    __TestPace(3000, 1);
    __TestPace(20000, 2);
    __TestCloseWhileListWaits();
    __TestNamedRows();
    __TestNamedRowsBeforeList();
    __TestWorkerSleeps();
    __TestClientDies();
    __TestBlack();
    __TestShare();
    __TestOtherOrder();
    __TestClockFails();
    __TestUnload();
    printf("fb-display module tests passed\n");
    return 0;
}
