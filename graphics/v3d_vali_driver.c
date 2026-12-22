/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The interface of v3d_vali_driver.h, on Mesa's own driver code.
 *
 * v3d_bufmgr.c and v3d_resource.c are included, because the functions under
 * test are static. DETECT_OS_VALI is set for this file only, so they take
 * their Vali paths on the host.
 *
 * v3d_context.h includes the shader compiler's header, which needs headers
 * that Mesa's build generates with a Python module the harness does not ask
 * for. The code here uses one type of it, by size only, so the header is
 * left out and the type is declared below.
 *
 * The two files also name functions of the driver and of gallium that the
 * tests never reach. The harness points each of those names at
 * V3DDriverUnreached (see CMakeLists.txt), which ends the test.
 */
#define V3D_COMPILER_H
struct v3d_double_buffer_score {
    unsigned int unused;
};

#include "util/log.h"
#include "v3d_bufmgr.c"
#include "v3d_resource.c"

// Mesa's names end here. The Vali macros of the interface header start.
#include "v3d_vali_driver.h"

struct V3DDriverScreen {
    struct v3d_screen Base;
};

void
V3DDriverUnreached(void);

static bool
__BufferTableIsEmpty(
    _In_ struct v3d_screen* screen)
{
    return _mesa_hash_table_num_entries(screen->bo_handles) == 0;
}

struct V3DDriverScreen*
V3DDriverScreenCreate(
    _In_ int fd)
{
    struct V3DDriverScreen* screen = calloc(1, sizeof(*screen));

    assert(screen != NULL);
    // The fields v3d_screen_create sets for the buffer code, in its order.
    screen->Base.fd = fd;
    list_inithead(&screen->Base.bo_cache.time_list);
    assert(mtx_init(&screen->Base.bo_cache.lock, mtx_plain) == thrd_success);
    assert(mtx_init(&screen->Base.bo_handles_mutex, mtx_plain) == thrd_success);
    screen->Base.bo_handles = util_hash_table_create_ptr_keys();
    assert(screen->Base.bo_handles != NULL);

    // The hooks v3d_resource_screen_init sets. It wraps the destroy hook in
    // the transfer helper, which hands a colour resource on unchanged.
    screen->Base.base.resource_from_handle = v3d_resource_from_handle;
    screen->Base.base.resource_get_param = v3d_resource_get_param;
    screen->Base.base.resource_destroy = v3d_resource_destroy;
    return screen;
}

void
V3DDriverScreenDestroy(
    _In_ struct V3DDriverScreen* screen)
{
    assert(screen->Base.bo_count == 0 && screen->Base.bo_size == 0);
    assert(__BufferTableIsEmpty(&screen->Base));
    _mesa_hash_table_destroy(screen->Base.bo_handles, NULL);
    mtx_destroy(&screen->Base.bo_handles_mutex);
    mtx_destroy(&screen->Base.bo_cache.lock);
    free(screen);
}

struct pipe_resource*
V3DDriverImportImage(
    _In_ struct V3DDriverScreen*       screen,
    _In_ const struct V3DDriverImport* import)
{
    // The template dri_create_image_from_winsys makes.
    const struct pipe_resource template = {
        .target = PIPE_TEXTURE_2D,
        .format = PIPE_FORMAT_B8G8R8X8_UNORM,
        .width0 = import->Width,
        .height0 = import->Height,
        .depth0 = 1,
        .array_size = 1,
        .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW
    };
    struct winsys_handle handle = {
        .type = WINSYS_HANDLE_TYPE_VALI_GRANT_TOKEN,
        .stride = import->Stride,
        .offset = import->Offset,
        .format = PIPE_FORMAT_B8G8R8X8_UNORM,
        .modifier = import->Modifier,
        .grant_token = import->Token
    };
    struct pipe_screen* base = &screen->Base.base;

    return base->resource_from_handle(base, &template, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
}

void
V3DDriverRelease(
    _In_ struct pipe_resource* resource)
{
    pipe_resource_reference(&resource, NULL);
}

void
V3DDriverDescribe(
    _In_  struct pipe_resource*  resource,
    _Out_ struct V3DDriverImage* imageOut)
{
    const struct v3d_resource*       rsc = v3d_resource(resource);
    const struct v3d_resource_slice* slice = &rsc->slices[0];

    imageOut->Handle = rsc->bo->handle;
    imageOut->GpuAddress = rsc->bo->offset;
    imageOut->Size = rsc->bo->size;
    imageOut->Layout = !rsc->tiled && slice->tiling == V3D_TILING_RASTER ?
        V3DDriverLayoutRaster : V3DDriverLayoutOther;
    imageOut->Stride = slice->stride;
    imageOut->Offset = slice->offset;
    imageOut->Writes = rsc->writes;
    imageOut->CanBeCached = rsc->bo->private;
}

uint8_t*
V3DDriverMap(
    _In_ struct pipe_resource* resource)
{
    return v3d_bo_map(v3d_resource(resource)->bo);
}

static bool
__Param(
    _In_  struct pipe_resource*    resource,
    _In_  enum pipe_resource_param param,
    _Out_ uint64_t*                valueOut)
{
    struct pipe_screen* screen = resource->screen;

    return screen->resource_get_param(screen, NULL, resource, 0, 0, 0, param, 0, valueOut);
}

bool
V3DDriverRenderPoint(
    _In_  struct pipe_resource* resource,
    _Out_ uint64_t*             valueOut)
{
    return __Param(resource, PIPE_RESOURCE_PARAM_VALI_RENDER_POINT, valueOut);
}

bool
V3DDriverDeviceId(
    _In_  struct pipe_resource* resource,
    _Out_ uint64_t*             valueOut)
{
    return __Param(resource, PIPE_RESOURCE_PARAM_VALI_DEVICE_ID, valueOut);
}

// The driver's debug options (V3D_DEBUG), all off.
uint32_t v3d_mesa_debug;

void
V3DDriverUnreached(void)
{
    mesa_loge("the test reached a function that it does not build");
    abort();
}

// Block size and name are all the import reads of a format.
const struct util_format_description*
util_format_description(
    enum pipe_format format)
{
    static const struct util_format_description description = {
        .format = PIPE_FORMAT_B8G8R8X8_UNORM,
        .name = "PIPE_FORMAT_B8G8R8X8_UNORM",
        .short_name = "b8g8r8x8_unorm",
        .block = { .width = 1, .height = 1, .depth = 1, .bits = 32 }
    };

    assert(format == PIPE_FORMAT_B8G8R8X8_UNORM);
    return &description;
}
