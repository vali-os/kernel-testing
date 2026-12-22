/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Import of a grant token in Mesa's V3D driver against the real service: the
 * handle type WINSYS_HANDLE_TYPE_VALI_GRANT_TOKEN of v3d_resource_from_handle,
 * v3d_bo_open_grant_token, and the resource parameters for the render point
 * and the device ID. The driver's own v3d_resource.c and v3d_bufmgr.c run on
 * the device layer. See v3d_vali_driver.h.
 *
 * The sharer is a process of its own security group, as the display module is
 * with share_image.
 *
 * - An import gives a raster resource with the row length of the handle, the
 *   size of the token and the GPU address of the layer. Its contents count as
 *   written, and its BO is never kept for reuse. A CPU mapping shows the
 *   sharer's bytes, and a write reaches the sharer. The release closes the
 *   buffer, and the token imports again.
 * - An image that ends at the last byte of the memory is taken, also with an
 *   offset. So is an image whose rows have no unused bytes.
 * - Refusals, each with nothing left behind: a layout other than raster order,
 *   a row shorter than the width, a row that is no whole number of pixels, an
 *   image longer than the memory, also with an offset, and an image whose
 *   length does not fit in 32 bits.
 * - A second import of a token fails, and the first keeps working.
 * - An import whose GPU address cannot be read closes its buffer.
 * - The render point is 0 before a job and all 64 bits of the newest request
 *   ID afterwards. The device ID is that of get_device.
 */
#include "shm_host.h"
#include "v3d_vali_driver.h"
#include "v3d_vali_fixture.h"

#include <drm-uapi/drm_fourcc.h>
#include <drm-uapi/v3d_drm.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <v3d_vali.h>
#include <v3d_vali_device.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// Security group of the sharer. Far from the client group (the PID) and from
// GRAPHICS_SHM_HOST_SERVICE_GROUP.
#define TEST_SHARER_GROUP 0x4400U
#define TEST_SHARED_BYTE  0x5aU

// An image that fills one page: 32 rows of 128 bytes. 24 pixels of 4 bytes
// leave 32 unused bytes at the end of each row.
#define TEST_PAGE_BYTES 4096U
#define TEST_WIDTH      24U
#define TEST_HEIGHT     32U
#define TEST_STRIDE     128U

/** Storage of the sharer, one page, and the token it shares. */
struct __Share {
    OSHandle_t   Handle;
    GrantToken_t Token;
};

/** What the service and the kernel model hold. Compared before and after a request. */
struct __Counts {
    uint32_t Buffers;
    uint32_t Mappings;
    uint32_t Attachments;
};

/** An import the driver must refuse. Calls: Calls the refusal sends to the service. */
struct __Refusal {
    const char* Name;
    uint64_t    Modifier;
    uint32_t    Width;
    uint32_t    Height;
    uint32_t    Stride;
    uint32_t    Offset;
    uint32_t    Calls;
};

// The request that fails once before it reaches the layer, or 0 for none.
static unsigned long g_failRequest;

int
__real_v3d_vali_ioctl(
    _In_ int           fd,
    _In_ unsigned long request,
    _In_ void*         argument);

int
__wrap_v3d_vali_ioctl(
    _In_ int           fd,
    _In_ unsigned long request,
    _In_ void*         argument);

int
__wrap_v3d_vali_ioctl(
    _In_ int           fd,
    _In_ unsigned long request,
    _In_ void*         argument)
{
    if (g_failRequest != 0 && request == g_failRequest) {
        g_failRequest = 0;
        errno = EIO;
        return -1;
    }
    return __real_v3d_vali_ioctl(fd, request, argument);
}

static struct __Counts
__CountsNow(void)
{
    struct __Counts counts = {
        .Buffers = g_graphicsShmHost.LiveBuffers,
        .Mappings = V3DTestBackend()->Gpu.LiveMappings,
        .Attachments = g_graphicsShmHost.LiveTokenAttachments
    };
    return counts;
}

static void
__ExpectCounts(
    _In_ struct __Counts expected)
{
    struct __Counts now = __CountsNow();

    assert(now.Buffers == expected.Buffers);
    assert(now.Mappings == expected.Mappings);
    assert(now.Attachments == expected.Attachments);
}

/** Share one filled page for reading and writing by any receiver, as share_image does. */
static void
__SharePage(
    _Out_ struct __Share* shareOut)
{
    SHM_t parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = TEST_PAGE_BYTES
    };
    GrantTokenOptions_t options = { 0 };
    uuid_t              previous = GraphicsShmHostSwitchGroup(TEST_SHARER_GROUP);

    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeAny;
    options.TargetGlobalHandleID = UUID_INVALID;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Length = TEST_PAGE_BYTES;

    assert(MemoryPageSize() == TEST_PAGE_BYTES);
    memset(shareOut, 0, sizeof(*shareOut));
    assert(SHMCreate(&parameters, &shareOut->Handle) == OS_EOK);
    memset(SHMBuffer(&shareOut->Handle), TEST_SHARED_BYTE, TEST_PAGE_BYTES);
    assert(OSGrantTokenCreate(shareOut->Handle.ID, &options, &shareOut->Token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/** Revoke the token and release the sharer's storage. */
static void
__DropShare(
    _InOut_ struct __Share* share)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_SHARER_GROUP);

    assert(OSGrantTokenRevoke(share->Token.ControlHandleID) == OS_EOK);
    assert(SHMRelease(&share->Handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/** The image that fills the page of a share. */
static struct V3DDriverImport
__PageImage(
    _In_ const struct __Share* share)
{
    struct V3DDriverImport import = {
        .Token = &share->Token,
        .Modifier = DRM_FORMAT_MOD_LINEAR,
        .Width = TEST_WIDTH,
        .Height = TEST_HEIGHT,
        .Stride = TEST_STRIDE,
        .Offset = 0
    };
    return import;
}

static struct pipe_resource*
__ImportOrAbort(
    _In_ struct V3DDriverScreen* screen,
    _In_ const struct __Share*   share)
{
    struct V3DDriverImport import = __PageImage(share);
    struct pipe_resource*  resource = V3DDriverImportImage(screen, &import);

    assert(resource != NULL);
    return resource;
}

/** Import a token, and release it again. */
static void
__ExpectImportable(
    _In_ struct V3DDriverScreen* screen,
    _In_ const struct __Share*   share)
{
    V3DDriverRelease(__ImportOrAbort(screen, share));
}

/**
 * The first import of a session makes its progress record, which stays until
 * the session closes. The later cases count from there on.
 */
static void
__FirstImport(
    _In_ struct V3DDriverScreen* screen)
{
    struct __Share share;

    __SharePage(&share);
    __ExpectImportable(screen, &share);
    __DropShare(&share);
}

/** The usual import: what the driver keeps, the CPU mapping, and the release. */
static void
__ImportAndMap(
    _In_ struct V3DTestDevice*   device,
    _In_ struct V3DDriverScreen* screen)
{
    struct drm_v3d_get_bo_offset get = { 0 };
    struct V3DDriverImport       import;
    struct V3DDriverImage        image;
    struct pipe_resource*        resource;
    struct __Counts              before;
    struct __Share               share;
    uint8_t*                     sharer;
    uint8_t*                     view;
    uint32_t                     i;

    __SharePage(&share);
    sharer = SHMBuffer(&share.Handle);
    before = __CountsNow();

    resource = __ImportOrAbort(screen, &share);
    V3DDriverDescribe(resource, &image);
    assert(image.Handle != 0 && image.Size == TEST_PAGE_BYTES);
    assert(image.Layout == V3DDriverLayoutRaster);
    assert(image.Stride == TEST_STRIDE && image.Offset == 0);
    assert(image.Writes != 0 && !image.CanBeCached);
    get.handle = image.Handle;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_GET_BO_OFFSET, &get) == 0);
    assert(get.offset != 0 && image.GpuAddress == get.offset);

    // The mapping is the sharer's memory, in both directions.
    view = V3DDriverMap(resource);
    for (i = 0; i < TEST_PAGE_BYTES; i++) {
        assert(view[i] == TEST_SHARED_BYTE);
    }
    view[TEST_PAGE_BYTES - 1U] = 0xc3;
    assert(sharer[TEST_PAGE_BYTES - 1U] == 0xc3);
    sharer[0] = 0x3c;
    assert(view[0] == 0x3c);

    // The release lets go of the memory and leaves it as it is.
    V3DDriverRelease(resource);
    __ExpectCounts(before);
    assert(sharer[TEST_PAGE_BYTES - 1U] == 0xc3);

    // One row less at an offset of one row ends at the same last byte.
    import = __PageImage(&share);
    import.Height = TEST_HEIGHT - 1U;
    import.Offset = TEST_STRIDE;
    resource = V3DDriverImportImage(screen, &import);
    assert(resource != NULL);
    V3DDriverDescribe(resource, &image);
    assert(image.Offset == TEST_STRIDE && image.Stride == TEST_STRIDE);
    V3DDriverRelease(resource);
    __ExpectCounts(before);

    // Rows without unused bytes, as the images of the display have them: 32
    // pixels of 4 bytes fill the 128 bytes of a row.
    import = __PageImage(&share);
    import.Width = TEST_STRIDE / 4U;
    resource = V3DDriverImportImage(screen, &import);
    assert(resource != NULL);
    V3DDriverDescribe(resource, &image);
    assert(image.Stride == TEST_STRIDE && image.Offset == 0);
    V3DDriverRelease(resource);
    __ExpectCounts(before);
    __DropShare(&share);
}

/** Images the driver refuses. A good image of the same token imports after each. */
static void
__LayoutRefusals(
    _In_ struct V3DDriverScreen* screen)
{
    // The layout and the row are checked first. The length of the memory is
    // known only after the import, which sends import_buffer and
    // create_mapping. The close sends the two releases.
    static const struct __Refusal refusals[] = {
        { "tiled layout", DRM_FORMAT_MOD_BROADCOM_UIF, TEST_WIDTH, TEST_HEIGHT, TEST_STRIDE, 0, 0 },
        { "column layout", DRM_FORMAT_MOD_BROADCOM_SAND128, TEST_WIDTH, TEST_HEIGHT, TEST_STRIDE, 0, 0 },
        { "no layout named", DRM_FORMAT_MOD_INVALID, TEST_WIDTH, TEST_HEIGHT, TEST_STRIDE, 0, 0 },
        { "row one pixel short", DRM_FORMAT_MOD_LINEAR, TEST_STRIDE / 4U + 1U, 1, TEST_STRIDE, 0, 0 },
        { "no row length", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, TEST_HEIGHT, 0, 0, 0 },
        { "row of half a pixel", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, 1, TEST_STRIDE + 2U, 0, 0 },
        { "one row too many", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, TEST_HEIGHT + 1U, TEST_STRIDE, 0, 4 },
        { "offset past the end", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, TEST_HEIGHT, TEST_STRIDE, 4, 4 },
        // The end is at 4 GiB, which is 0 in 32 bits.
        { "offset near 4 GiB", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, TEST_HEIGHT, TEST_STRIDE, 0xfffff000U, 4 },
        // 64 rows of 64 MiB are 4 GiB, which is 0 in 32 bits.
        { "length of 4 GiB", DRM_FORMAT_MOD_LINEAR, TEST_WIDTH, 64, 0x04000000U, 0, 4 },
    };
    struct __Counts before;
    struct __Share  share;
    size_t          i;

    __SharePage(&share);
    before = __CountsNow();
    for (i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
        const struct __Refusal* refusal = &refusals[i];
        struct V3DDriverImport  import = {
            .Token = &share.Token,
            .Modifier = refusal->Modifier,
            .Width = refusal->Width,
            .Height = refusal->Height,
            .Stride = refusal->Stride,
            .Offset = refusal->Offset
        };
        unsigned int errors = g_v3dValiLogErrors;

        printf("refusal: %s\n", refusal->Name);
        fflush(stdout);
        V3DTestResetCounts();
        assert(V3DDriverImportImage(screen, &import) == NULL);
        assert(g_v3dTest.Calls == refusal->Calls);
        assert(g_v3dValiLogErrors == errors + 1U);
        __ExpectCounts(before);
        __ExpectImportable(screen, &share);
    }
    __DropShare(&share);
}

/** One import per token: the second fails, and the first keeps working. */
static void
__SecondImport(
    _In_ struct V3DDriverScreen* screen)
{
    struct V3DDriverImport import;
    struct pipe_resource*  resource;
    struct __Counts        before;
    struct __Share         share;

    __SharePage(&share);
    import = __PageImage(&share);
    resource = __ImportOrAbort(screen, &share);
    before = __CountsNow();
    assert(V3DDriverImportImage(screen, &import) == NULL);
    __ExpectCounts(before);
    assert(V3DDriverMap(resource)[0] == TEST_SHARED_BYTE);

    V3DDriverRelease(resource);
    __ExpectImportable(screen, &share);
    __DropShare(&share);
}

/** The layer imports the token, and the driver cannot read the GPU address. */
static void
__AddressFailure(
    _In_ struct V3DDriverScreen* screen)
{
    struct V3DDriverImport import;
    struct __Counts        before;
    struct __Share         share;

    __SharePage(&share);
    import = __PageImage(&share);
    before = __CountsNow();
    g_failRequest = DRM_IOCTL_V3D_GET_BO_OFFSET;
    assert(V3DDriverImportImage(screen, &import) == NULL);
    assert(g_failRequest == 0);
    __ExpectCounts(before);
    __ExpectImportable(screen, &share);
    __DropShare(&share);
}

/** The render point and the device ID of an image that a job renders into. */
static void
__RenderPoint(
    _In_ struct V3DTestDevice*   device,
    _In_ struct V3DDriverScreen* screen)
{
    struct drm_v3d_submit_cl submit;
    struct v3d_vali_device*  layer;
    struct V3DDriverImage    image;
    struct pipe_resource*    resource;
    struct V3DTestScene      scene;
    struct __Share           share;
    uint64_t                 value = UINT64_MAX;

    // The render target of the scene is the imported image.
    V3DTestCreateScene(device->Fd, &scene);
    V3DTestCloseBuffer(device->Fd, scene.Target);
    __SharePage(&share);
    resource = __ImportOrAbort(screen, &share);
    V3DDriverDescribe(resource, &image);
    scene.Target = image.Handle;
    scene.Handles[3] = image.Handle;
    scene.Addresses[3] = image.GpuAddress;

    assert(V3DDriverRenderPoint(resource, &value) && value == 0);
    assert(V3DDriverDeviceId(resource, &value) && value == V3D_TEST_DEVICE_ID);

    // Request IDs only have to grow, so the layer may continue above 32 bits.
    layer = v3d_vali_device_lock(device->Fd);
    assert(layer != NULL);
    layer->last_request_id = UINT64_C(0x500000000);
    v3d_vali_device_unlock(layer);
    V3DTestSceneJob(&scene, &submit);
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);
    assert(g_v3dTest.Submits.RequestId == UINT64_C(0x500000001));
    assert(V3DDriverRenderPoint(resource, &value) && value == g_v3dTest.Submits.RequestId);
    V3DTestSettle();

    V3DDriverRelease(resource);
    V3DTestCloseBuffer(device->Fd, scene.Lists);
    V3DTestCloseBuffer(device->Fd, scene.TileAllocation);
    V3DTestCloseBuffer(device->Fd, scene.TileState);
    __DropShare(&share);
}

int
main(void)
{
    struct V3DDriverScreen* screen;
    struct V3DTestDevice    device;

    V3DTestStart("resource");
    V3DTestOpenOrAbort(&device);
    screen = V3DDriverScreenCreate(device.Fd);
    __FirstImport(screen);
    __ImportAndMap(&device, screen);
    __LayoutRefusals(screen);
    __SecondImport(screen);
    __AddressFailure(screen);
    V3DDriverScreenDestroy(screen);
    V3DTestClose(&device);
    V3DTestStop();

    V3DTestStartService("resource-render", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    screen = V3DDriverScreenCreate(device.Fd);
    __RenderPoint(&device, screen);
    V3DDriverScreenDestroy(screen);
    V3DTestClose(&device);
    V3DTestStop();
    puts("v3d vali resource: import of a grant token as a raster resource, the CPU mapping, refused layouts, one "
         "import per token, a failed address, the render point and the device ID passed");
    return 0;
}
