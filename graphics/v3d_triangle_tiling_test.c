/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The tiled layout of the V3D board test (testing/target/v3dtest/tiling.c)
 * against Mesa's own tiling code (src/broadcom/common/v3d_tiling.c), which
 * v3d_triangle_tiling_mesa.c compiles for the host.
 *
 * For every pixel size Mesa knows and several image shapes (one column of
 * UIF blocks, several columns with a part column at the end, a padded height
 * above the image height), Mesa stores three images into the UIF layout
 * without XOR: one whose every byte holds the column x of its pixel, one
 * with the row y, and one with the byte's place in its pixel. Then every
 * byte that tiling.c places for (x, y) must hold x, y and the place in the
 * three images. Together the three name each byte exactly, so any byte in
 * the wrong place fails. The shape of the recorded triangle target is one of
 * the shapes. V3dTilingCheckUif is checked to accept these shapes, also with
 * a buffer of exactly the layout's size, and to refuse a pixel size Mesa does
 * not know, a padded height below the height or not of whole blocks, an
 * empty image and a buffer one byte too short.
 */
#include "v3d_triangle_tiling_mesa.h"
#include <tiling.h>
#include <triangle_job.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The largest image the test stores, and its tiled layout.
#define TEST_MAX_PIXEL_BYTES (160U * 96U * 16U)
#define TEST_MAX_TILED_BYTES (256U * 1024U)

/** What a byte of the stored image holds. */
enum __Holds {
    __HoldsColumn,
    __HoldsRow,
    __HoldsPlace
};

/** One image shape: pixel size, width, height and padded height. */
struct __Shape {
    uint32_t BytesPerPixel;
    uint32_t Width;
    uint32_t Height;
    uint32_t PaddedHeight;
};

static uint8_t g_pixels[TEST_MAX_PIXEL_BYTES];
static uint8_t g_tiled[TEST_MAX_TILED_BYTES];

/** The bytes of the whole layout: columns of 4 blocks over the padded height. */
static uint32_t
__LayoutBytes(
    _In_ const struct __Shape* shape)
{
    uint32_t blockWidth = 2U * v3d_triangle_mesa_utile_width(shape->BytesPerPixel);
    uint32_t blockHeight = 2U * v3d_triangle_mesa_utile_height(shape->BytesPerPixel);
    uint32_t columns = (shape->Width + 4U * blockWidth - 1U) / (4U * blockWidth);

    return columns * 4U * (shape->PaddedHeight / blockHeight) * 256U;
}

static uint8_t
__Value(
    _In_ enum __Holds holds,
    _In_ uint32_t     x,
    _In_ uint32_t     y,
    _In_ uint32_t     place)
{
    switch (holds) {
        case __HoldsColumn: return (uint8_t)x;
        case __HoldsRow:    return (uint8_t)y;
        case __HoldsPlace:  return (uint8_t)place;
    }
    return 0;
}

static void
__StoreAndRead(
    _In_ const struct __Shape* shape,
    _In_ enum __Holds          holds)
{
    uint32_t x;
    uint32_t y;
    uint32_t place;

    for (y = 0; y < shape->Height; y++) {
        for (x = 0; x < shape->Width; x++) {
            for (place = 0; place < shape->BytesPerPixel; place++) {
                g_pixels[(y * shape->Width + x) * shape->BytesPerPixel + place] = __Value(holds, x, y, place);
            }
        }
    }
    memset(g_tiled, 0xEE, sizeof(g_tiled));
    v3d_triangle_mesa_store_uif(g_tiled, g_pixels, shape->BytesPerPixel, shape->PaddedHeight, shape->Width,
                                shape->Height);

    for (y = 0; y < shape->Height; y++) {
        for (x = 0; x < shape->Width; x++) {
            uint32_t offset = V3dTilingUifOffset(shape->BytesPerPixel, shape->PaddedHeight, x, y);

            assert(offset + shape->BytesPerPixel <= __LayoutBytes(shape));
            for (place = 0; place < shape->BytesPerPixel; place++) {
                if (g_tiled[offset + place] != __Value(holds, x, y, place)) {
                    fprintf(stderr, "%u bytes a pixel, %u by %u padded to %u: byte %u of (%u,%u) at %u holds %u\n",
                            shape->BytesPerPixel, shape->Width, shape->Height, shape->PaddedHeight, place, x, y,
                            offset + place, g_tiled[offset + place]);
                    assert(0 && "the layout differs from Mesa's");
                }
            }
        }
    }
}

static void
__CompareShape(
    _In_ const struct __Shape* shape)
{
    uint32_t bytes = __LayoutBytes(shape);

    assert(shape->Width * shape->Height * shape->BytesPerPixel <= TEST_MAX_PIXEL_BYTES);
    assert(bytes <= TEST_MAX_TILED_BYTES);
    assert(V3dTilingCheckUif(shape->BytesPerPixel, shape->Width, shape->Height, shape->PaddedHeight, bytes) ==
           OS_EOK);
    assert(V3dTilingCheckUif(shape->BytesPerPixel, shape->Width, shape->Height, shape->PaddedHeight, bytes - 1U) ==
           OS_EINVALPARAMS);
    __StoreAndRead(shape, __HoldsColumn);
    __StoreAndRead(shape, __HoldsRow);
    __StoreAndRead(shape, __HoldsPlace);
}

/** Shapes of every pixel size, in block units of that size. */
static void
__AllShapes(void)
{
    static const uint32_t sizes[] = { 1, 2, 4, 8, 16 };
    uint32_t              i;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        uint32_t       blockWidth = 2U * v3d_triangle_mesa_utile_width(sizes[i]);
        uint32_t       blockHeight = 2U * v3d_triangle_mesa_utile_height(sizes[i]);
        struct __Shape shapes[] = {
            // One column of blocks, one block row.
            { sizes[i], 4U * blockWidth, blockHeight, blockHeight },
            // Two and a half columns, five block rows, padded by three more.
            { sizes[i], 10U * blockWidth, 5U * blockHeight, 8U * blockHeight },
            // An image that ends inside a block, in both directions.
            { sizes[i], 6U * blockWidth - 1U, 3U * blockHeight - 1U, 3U * blockHeight },
        };
        uint32_t       j;

        for (j = 0; j < sizeof(shapes) / sizeof(shapes[0]); j++) {
            __CompareShape(&shapes[j]);
        }
    }
}

/** The target of each recorded job, read the same way. */
static void
__RecordedTargets(void)
{
    const struct V3dTriangleJob* jobs[] = { &g_v3dTriangle42, &g_v3dTriangle71 };
    uint32_t                     i;

    for (i = 0; i < 2; i++) {
        const struct V3dTriangleTarget* target = &jobs[i]->Target;
        struct __Shape                  shape = {
            target->BytesPerPixel, target->Width, target->Height, target->PaddedHeight
        };

        assert(target->Tiling == V3dTriangleTilingUifNoXor);
        __CompareShape(&shape);
    }
}

static void
__Refusals(void)
{
    // 4 bytes a pixel: blocks of 8 by 8 pixels, 256 bytes.
    assert(V3dTilingCheckUif(4, 64, 64, 64, 16384) == OS_EOK);
    assert(V3dTilingCheckUif(3, 64, 64, 64, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(0, 64, 64, 64, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(4, 64, 64, 56, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(4, 64, 60, 60, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(4, 0, 64, 64, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(4, 64, 0, 64, 16384) == OS_EINVALPARAMS);
    assert(V3dTilingCheckUif(4, 64, 64, 64, 16383) == OS_EINVALPARAMS);
    // A part column takes the room of a whole one.
    assert(V3dTilingCheckUif(4, 40, 8, 8, 2 * 1024) == OS_EOK);
    assert(V3dTilingCheckUif(4, 40, 8, 8, 2 * 1024 - 1) == OS_EINVALPARAMS);
}

int
main(void)
{
    __Refusals();
    __AllShapes();
    __RecordedTargets();
    puts("graphics v3d triangle tiling: the board program places every byte of the UIF layout without XOR where "
         "Mesa's v3d_tiling.c stores it, for 1 to 16 bytes a pixel and the recorded targets");
    return 0;
}
