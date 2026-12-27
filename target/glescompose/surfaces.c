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
 * GLES compose test: the pixels of the surfaces and their textures.
 *
 * The pixels of each surface lie in shared memory of its own, as the pixels of a client of
 * the server do. Here the program itself is the client, so nothing is shared with another
 * process. The pixels reach the canvas through vioarr_texture_update.
 */

#include <os/shm.h>
#include <string.h>

#include "glescompose.h"

#define __BYTES_PER_PIXEL 4

static size_t
__PictureBytes(
    _In_ const struct GlesComposeSurfaceShape* shape)
{
    return (size_t)shape->Width * (size_t)shape->Height * __BYTES_PER_PIXEL;
}

/** The first pixel of a picture. */
static uint32_t*
__Picture(
    _In_ struct GlesComposeSurface* surface,
    _In_ uint32_t                   picture)
{
    return (uint32_t*)((uint8_t*)SHMBuffer(&surface->Memory) + picture * __PictureBytes(&surface->Shape));
}

/** Paints all pictures of a surface. */
static void
__Paint(
    _In_ struct GlesComposeSurface* surface,
    _In_ uint32_t                   index)
{
    uint32_t* pixels;
    uint32_t  picture;
    int       x;
    int       y;

    for (picture = 0; picture < surface->Shape.Pictures; picture++) {
        pixels = __Picture(surface, picture);
        for (y = 0; y < surface->Shape.Height; y++) {
            for (x = 0; x < surface->Shape.Width; x++) {
                *pixels++ = GlesComposePixel(index, picture, x, y);
            }
        }
    }
}

static bool
__CreateSurface(
    _In_    vioarr_canvas_t*           canvas,
    _InOut_ struct GlesComposeSurface* surface,
    _In_    uint32_t                   index,
    _InOut_ struct GlesComposeResult*  result)
{
    enum wm_pixel_format     format;
    struct GlesComposeUpload whole = {
        .Surface = index,
        .Width = surface->Shape.Width,
        .Height = surface->Shape.Height
    };
    SHM_t                    shm = {
        .Flags = SHM_COMMIT,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = __PictureBytes(&surface->Shape) * surface->Shape.Pictures
    };
    oserr_t                  status;

    status = SHMCreate(&shm, &surface->Memory);
    if (status != OS_EOK) {
        surface->Memory.ID = UUID_INVALID;
        GlesComposeFail(result, "surfaces", "%llu bytes of shared memory for surface %u: %u",
                        (unsigned long long)shm.Size, index, status);
        return false;
    }
    __Paint(surface, index);

    format = surface->Shape.HasAlpha ? WM_PIXEL_FORMAT_A8R8G8B8 : WM_PIXEL_FORMAT_X8R8G8B8;
    surface->Texture = vioarr_texture_create(canvas, surface->Shape.Width, surface->Shape.Height, format, 0);
    if (surface->Texture == NULL) {
        GlesComposeFail(result, "surfaces", "the canvas made no texture for surface %u of %dx%d", index,
                        surface->Shape.Width, surface->Shape.Height);
        return false;
    }
    if (GlesComposeSurfaceUpload(surface, &whole) != 0) {
        GlesComposeFail(result, "surfaces", "the first upload of surface %u failed", index);
        return false;
    }
    return true;
}

bool
GlesComposeSurfacesCreate(
    _In_    vioarr_canvas_t*          canvas,
    _In_    int                       screenWidth,
    _In_    int                       screenHeight,
    _Out_   struct GlesComposeSurface surfaces[GLES_COMPOSE_SURFACES],
    _InOut_ struct GlesComposeResult* result)
{
    uint32_t i;

    // Every surface gets a state that the release understands before the first one is made.
    memset(surfaces, 0, sizeof(struct GlesComposeSurface) * GLES_COMPOSE_SURFACES);
    for (i = 0; i < GLES_COMPOSE_SURFACES; i++) {
        surfaces[i].Memory.ID = UUID_INVALID;
        surfaces[i].Shape = GlesComposeShape(i, screenWidth, screenHeight);
    }
    for (i = 0; i < GLES_COMPOSE_SURFACES; i++) {
        if (!__CreateSurface(canvas, &surfaces[i], i, result)) {
            return false;
        }
    }
    return true;
}

int
GlesComposeSurfaceUpload(
    _InOut_ struct GlesComposeSurface*      surface,
    _In_    const struct GlesComposeUpload* upload)
{
    vioarr_rect_t rectangle = {
        .x = upload->X,
        .y = upload->Y,
        .width = upload->Width,
        .height = upload->Height
    };

    return vioarr_texture_update(surface->Texture, &rectangle, __Picture(surface, upload->Picture),
                                 surface->Shape.Width * __BYTES_PER_PIXEL);
}

void
GlesComposeSurfacesDestroy(
    _In_    vioarr_canvas_t*          canvas,
    _InOut_ struct GlesComposeSurface surfaces[GLES_COMPOSE_SURFACES],
    _InOut_ struct GlesComposeResult* result)
{
    oserr_t  status;
    uint32_t i;

    for (i = 0; i < GLES_COMPOSE_SURFACES; i++) {
        vioarr_texture_destroy(canvas, surfaces[i].Texture);
        surfaces[i].Texture = NULL;
        if (surfaces[i].Memory.ID == UUID_INVALID) {
            continue;
        }
        status = SHMRelease(&surfaces[i].Memory);
        if (status != OS_EOK) {
            GlesComposeFail(result, "release", "the shared memory of surface %u was not released: %u", i, status);
            continue;
        }
        surfaces[i].Memory.ID = UUID_INVALID;
    }
}
