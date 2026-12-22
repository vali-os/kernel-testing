/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_VALI_DRIVER_H__
#define __GRAPHICS_V3D_VALI_DRIVER_H__

/**
 * The buffer and resource code of Mesa's V3D driver (v3d_bufmgr.c and
 * v3d_resource.c of src/gallium/drivers/v3d), compiled for the host as if for
 * Vali, behind plain C types. Mesa's headers and the Vali headers do not mix,
 * so the test sees neither the driver's types nor Mesa's.
 *
 * The code runs on the V3D device layer of the fixture (v3d_vali_fixture.h).
 * Only the import of a grant token, the release, the CPU mapping and the
 * parameters of a resource are reached. The rest of the driver is not built.
 */
#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

struct GrantToken;
struct V3DDriverScreen;
struct pipe_resource;

/**
 * The image to import, as the DRI frontend describes it in a winsys_handle.
 * The format is always PIPE_FORMAT_B8G8R8X8_UNORM.
 * Stride: Length of a row in bytes.
 * Offset: Offset of the first row in the shared memory.
 */
struct V3DDriverImport {
    const struct GrantToken* Token;
    uint64_t                 Modifier;
    uint32_t                 Width;
    uint32_t                 Height;
    uint32_t                 Stride;
    uint32_t                 Offset;
};

/** Memory layout of a resource, as the driver chose it. */
enum V3DDriverLayout {
    V3DDriverLayoutRaster,
    V3DDriverLayoutOther
};

/**
 * What the driver keeps of an imported image.
 * Handle, GpuAddress, Size: Buffer handle, GPU address and size of the BO.
 * Layout, Stride, Offset: Layout of the first level.
 * Writes: Write count of the resource. 0 lets the driver treat the contents
 *         as undefined.
 * CanBeCached: Whether the driver may keep the BO for reuse after the release.
 */
struct V3DDriverImage {
    uint32_t             Handle;
    uint32_t             GpuAddress;
    uint32_t             Size;
    enum V3DDriverLayout Layout;
    uint32_t             Stride;
    uint32_t             Offset;
    uint64_t             Writes;
    bool                 CanBeCached;
};

/** @brief Make the part of a V3D screen that the buffer code uses. Failures abort the test. */
struct V3DDriverScreen*
V3DDriverScreenCreate(
    _In_ int fd);

/** @brief Check that the screen has no BO left, and free it. The device stays open. */
void
V3DDriverScreenDestroy(
    _In_ struct V3DDriverScreen* screen);

/** @brief Call the screen's resource_from_handle. Returns NULL when the driver refuses. */
struct pipe_resource*
V3DDriverImportImage(
    _In_ struct V3DDriverScreen*       screen,
    _In_ const struct V3DDriverImport* import);

/** @brief Drop the last reference of a resource, as dri2_destroy_image does. */
void
V3DDriverRelease(
    _In_ struct pipe_resource* resource);

/** @brief Read what the driver keeps of a resource. */
void
V3DDriverDescribe(
    _In_  struct pipe_resource*  resource,
    _Out_ struct V3DDriverImage* imageOut);

/** @brief Map a resource for the CPU with v3d_bo_map. Aborts the test on failure, as the driver does. */
uint8_t*
V3DDriverMap(
    _In_ struct pipe_resource* resource);

/** @brief Ask the screen's resource_get_param for PIPE_RESOURCE_PARAM_VALI_RENDER_POINT. */
bool
V3DDriverRenderPoint(
    _In_  struct pipe_resource* resource,
    _Out_ uint64_t*             valueOut);

/** @brief Ask the screen's resource_get_param for PIPE_RESOURCE_PARAM_VALI_DEVICE_ID. */
bool
V3DDriverDeviceId(
    _In_  struct pipe_resource* resource,
    _Out_ uint64_t*             valueOut);

#endif
