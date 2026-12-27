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
 * Framebuffer display tests: the mode and the copy
 * - Every mode the module takes and refuses.
 * - The copy in both orders of the colors, with rows that are longer than their pixels.
 */

#include <stdlib.h>
#include <string.h>

#include "device.h"
#include "memory_host.h"

#define __WIDTH  5U
#define __HEIGHT 4U

static bool
__Refuses(
    _In_ const OSBootVideoDescriptor_t* video)
{
    struct FbDisplayFramebuffer framebuffer = { .Width = 77 };
    oserr_t                     status = FbDisplayFramebufferCheck(video, &framebuffer);

    // A refusal leaves the output alone and one line in the log.
    CHECK(status == OS_EOK || (status == OS_ENOTSUPPORTED && framebuffer.Width == 77));
    return status == OS_ENOTSUPPORTED;
}

static void
__TestModes(void)
{
    const OSBootVideoDescriptor_t good = MemoryHostMode(1024, 768, 4096);
    OSBootVideoDescriptor_t       video = good;
    struct FbDisplayFramebuffer   framebuffer = { 0 };
    uint32_t                      errors;

    CHECK(FbDisplayFramebufferCheck(&video, &framebuffer) == OS_EOK);
    CHECK(framebuffer.Width == 1024 && framebuffer.Height == 768 && framebuffer.Stride == 4096);
    CHECK(framebuffer.Pixels == FbDisplayPixelsXrgb && framebuffer.Address == NULL);

    // The BIOS loader stores 8 as the mask, and other firmware has red at the low end.
    video.Red.Mask = video.Green.Mask = video.Blue.Mask = 8;
    CHECK(!__Refuses(&video));
    video.Red.Position = 0;
    video.Blue.Position = 16;
    CHECK(FbDisplayFramebufferCheck(&video, &framebuffer) == OS_EOK && framebuffer.Pixels == FbDisplayPixelsXbgr);

    // No alpha, and rows longer than their pixels.
    video = good;
    video.Alpha = (VideoColorComponent_t) { 0 };
    video.BytesPerScanline = 5000;
    CHECK(!__Refuses(&video));
    CHECK(g_memoryHost.Errors == 0);

    // No framebuffer, and the text mode of a PC.
    errors = g_memoryHost.Errors;
    video = good;
    video.Type = OSBOOTVIDEO_NONE;
    CHECK(__Refuses(&video) && g_memoryHost.Errors == errors + 1);
    video.Type = OSBOOTVIDEO_TTY;
    CHECK(__Refuses(&video) && g_memoryHost.Errors == errors + 2);

    // The 16 bits of the Raspberry Pi 5 firmware, and 24.
    video = good;
    video.DepthBits = 16;
    CHECK(__Refuses(&video));
    video.DepthBits = 24;
    CHECK(__Refuses(&video));

    // A color with another number of bits: 10, 5, and 4, whose mask is 0xF and not 8.
    for (uint32_t color = 0; color < 3; color++) {
        static const uint32_t masks[] = { 0x3FF, 0x1F, 0xF, 0x7F, 0 };

        for (uint32_t i = 0; i < sizeof(masks) / sizeof(masks[0]); i++) {
            VideoColorComponent_t* component;

            video = good;
            component = color == 0 ? &video.Red : color == 1 ? &video.Green : &video.Blue;
            component->Mask = masks[i];
            CHECK(__Refuses(&video));
        }
    }

    // Colors at other places.
    video = good;
    video.Green.Position = 16;
    video.Red.Position = 8;
    CHECK(__Refuses(&video));
    video = good;
    video.Red.Position = 24;
    CHECK(__Refuses(&video));
    video = good;
    video.Blue.Position = 16;
    CHECK(__Refuses(&video));

    // Sizes: none, rows shorter than their pixels, and pictures larger than an image.
    video = good;
    video.Width = 0;
    CHECK(__Refuses(&video));
    video = good;
    video.Height = 0;
    CHECK(__Refuses(&video));
    video = good;
    video.BytesPerScanline = 4095;
    CHECK(__Refuses(&video));
    video = MemoryHostMode(8192, 2048, 32768);
    CHECK(!__Refuses(&video));
    video.Height = 2049;
    CHECK(__Refuses(&video));

    // Rows may be longer than their pixels until the framebuffer is twice the largest
    // image. The last two lengths times the height do not fit into 32 and 64 bits.
    video = MemoryHostMode(8192, 2048, 65536);
    CHECK(!__Refuses(&video));
    video.BytesPerScanline = 65537;
    CHECK(__Refuses(&video));
    video = MemoryHostMode(640, 480, (128U * 1024U * 1024U) / 480U);
    CHECK(!__Refuses(&video));
    video.BytesPerScanline++;
    CHECK(__Refuses(&video));
    video.BytesPerScanline = (size_t)1U << 31;
    CHECK(__Refuses(&video));
    video = MemoryHostMode(16, 16, 0);
    video.BytesPerScanline = (size_t)1U << 60;
    CHECK(__Refuses(&video));

    // The bytes of such a row do not fit into 64 bits.
    video.Width = (size_t)1U << 62;
    video.Height = 1;
    CHECK(__Refuses(&video));
}

// A pixel whose four bytes all differ, and differ for each place.
static uint32_t
__PixelAt(
    _In_ uint32_t x,
    _In_ uint32_t y)
{
    return 0xA0102030U + (y << 28) + (x << 16) + (y << 9) + x;
}

static uint32_t
__Exchanged(
    _In_ uint32_t pixel)
{
    return (pixel & 0xFF00FF00U) | ((pixel & 0x00FF0000U) >> 16) | ((pixel & 0x000000FFU) << 16);
}

/**
 * Writes some rows of a picture and looks at every byte of the framebuffer. The first
 * pixel of the image is at an odd address, as the contract allows any offset.
 */
static void
__TestWrite(
    _In_ enum FbDisplayPixels order,
    _In_ uint32_t             firstRow,
    _In_ uint32_t             rowCount,
    _In_ bool                 black)
{
    const uint32_t              imageStride = 7U * 4U;
    const uint32_t              stride = 6U * 4U + 3U;
    OSBootVideoDescriptor_t     video = MemoryHostMode(__WIDTH, __HEIGHT, stride);
    struct FbDisplayFramebuffer framebuffer;
    struct FbDisplayPicture     picture = { 0 };
    uint8_t*                    image = malloc(1U + (__HEIGHT - 1U) * imageStride + __WIDTH * 4U);
    uint32_t                    expected;
    uint32_t                    pixel;

    CHECK(image != NULL);
    MemoryHostStart(&video);
    CHECK(FbDisplayFramebufferCheck(&video, &framebuffer) == OS_EOK);
    framebuffer.Address = g_memoryHost.Pixels;
    framebuffer.Pixels = order;
    for (uint32_t y = 0; y < __HEIGHT; y++) {
        for (uint32_t x = 0; x < __WIDTH; x++) {
            pixel = __PixelAt(x, y);
            memcpy(image + 1U + y * imageStride + x * 4U, &pixel, sizeof(pixel));
        }
    }
    if (!black) {
        picture = (struct FbDisplayPicture) { .Pixels = image + 1U, .Stride = imageStride };
    }
    FbDisplayFramebufferWrite(&framebuffer, &picture, firstRow, rowCount);

    for (uint32_t y = 0; y < __HEIGHT; y++) {
        const uint8_t* row = g_memoryHost.Pixels + y * stride;
        bool           written = y >= firstRow && y < firstRow + rowCount;

        for (uint32_t x = 0; x < __WIDTH; x++) {
            expected = order == FbDisplayPixelsXrgb ? __PixelAt(x, y) : __Exchanged(__PixelAt(x, y));
            if (black) {
                expected = 0;
            }
            if (!written) {
                expected = MEMORY_HOST_UNTOUCHED * 0x01010101U;
            }
            memcpy(&pixel, row + x * 4U, sizeof(pixel));
            CHECK(pixel == expected);
        }

        // The bytes past the pixels belong to nobody.
        for (uint32_t i = __WIDTH * 4U; i < stride; i++) {
            CHECK(row[i] == MEMORY_HOST_UNTOUCHED);
        }
    }
    MemoryHostStop();
    free(image);
}

int
main(void)
{
    OSBootVideoDescriptor_t video = MemoryHostMode(1, 1, 4);

    MemoryHostStart(&video);
    __TestModes();
    MemoryHostStop();
    for (enum FbDisplayPixels order = FbDisplayPixelsXrgb; order <= FbDisplayPixelsXbgr; order++) {
        __TestWrite(order, 0, __HEIGHT, false);
        __TestWrite(order, 1, 2, false);
        __TestWrite(order, __HEIGHT - 1U, 1, false);
        __TestWrite(order, 0, __HEIGHT, true);
        __TestWrite(order, 2, 1, true);
    }
    printf("fb-display framebuffer tests passed\n");
    return 0;
}
