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
 * A stand-in for gallium_dri.dll in the EGL platform tests. See
 * dri_frontend.h.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "dri_util.h"
#include "dri_screen.h"
#include "mesa_interface.h"
#include "pipe/p_screen.h"
#include "util/format/u_format.h"
#include "egl_dri2.h"

#include "dri_frontend.h"
#include "machine.h"

/**
 * Held, HeldDrawable: The last image that the context drew into, and the number
 *     of its drawable. Mesa keeps the framebuffer of a drawable with its
 *     images in the context (winsys_buffers in st_manager.c). When the
 *     drawable is gone, the context drops them when it is made current again
 *     (st_framebuffers_purge), or when it is destroyed.
 */
struct dri_context {
    struct dri_screen*   Screen;
    struct dri_drawable* Draw;
    struct __Image*      Held;
    uint32_t             HeldDrawable;
};

/**
 * Stamp, SeenStamp: They differ after dri_invalidate_drawable, until the next
 *                   draw asked the loader for its buffers.
 * Back: The image that drawing goes to.
 * Unsent: Something was drawn since the last flush.
 */
struct dri_drawable {
    uint32_t           Number;
    struct dri_screen* Screen;
    void*              LoaderPrivate;
    uint32_t           Stamp;
    uint32_t           SeenStamp;
    struct __Image*    Back;
    bool               Unsent;
    uint64_t           LastFrame;
};

/**
 * Base: What EGL sees. It must be first.
 * Storage, Token: What the image was imported from. Storage is NULL for an
 *                 image that the driver made itself.
 * LastRequest: The newest job that was sent for the image.
 * References: One for EGL until dri2_destroy_image, and one for the context
 *             that holds the image.
 */
struct __Image {
    struct dri_image           Base;
    uint32_t                   References;
    struct DisplayTestStorage* Storage;
    GrantToken_t               Token;
    struct DriFrontendTarget   Target;
    uint64_t                   LastRequest;
    struct __Image*            Next;
};

struct __Screen {
    struct dri_screen                Base;
    struct pipe_screen               Pipe;
    const __DRIimageLoaderExtension* Loader;
    // Set for the software screen only.
    const __DRIswrastLoaderExtension* SoftwareLoader;
};

enum DriFrontendFault g_driFrontendFault;

static struct __Image*     g_images;
static struct dri_context* g_current;
static uint32_t            g_screens;
static uint32_t            g_contexts;
static uint32_t            g_drawables;
static uint32_t            g_nextDrawable;
static uint32_t            g_liveDrawable;

static bool
__TakeFault(
    _In_ enum DriFrontendFault fault)
{
    if (g_driFrontendFault != fault) {
        return false;
    }
    g_driFrontendFault = DriFrontendFaultNone;
    return true;
}

void
DriFrontendCheckReleased(void)
{
    assert(g_images == NULL && g_screens == 0 && g_contexts == 0 && g_drawables == 0);
    assert(g_driFrontendFault == DriFrontendFaultNone);
}

/////////////////////////////////////////////////////////////////////////////
// The screen and its configurations.

static bool
__IsFormatSupported(
    struct pipe_screen*      screen,
    enum pipe_format         format,
    enum pipe_texture_target target,
    unsigned                 samples,
    unsigned                 storageSamples,
    unsigned                 bindings)
{
    (void)screen;
    (void)format;
    (void)target;
    (void)samples;
    (void)storageSamples;
    (void)bindings;
    return true;
}

/** The configurations of the V3D driver that matter: other formats, single and
 * double buffers, sRGB, depth and multisampling. */
static const struct dri_config**
__MakeConfigs(void)
{
    static const struct {
        enum pipe_format Format;
        int              Red, Green, Blue, Alpha;
        int              Srgb;
    } formats[] = {
        { PIPE_FORMAT_BGRA8888_UNORM, 8, 8, 8, 8, 0 },
        { PIPE_FORMAT_BGRX8888_UNORM, 8, 8, 8, 0, 0 },
        { PIPE_FORMAT_BGRX8888_SRGB, 8, 8, 8, 0, 1 },
        { PIPE_FORMAT_B5G6R5_UNORM, 5, 6, 5, 0, 0 }
    };
    const struct dri_config** configs = calloc(4U * 2U * 2U * 2U + 1U, sizeof(*configs));
    uint32_t                  count = 0;
    uint32_t                  i;

    assert(configs != NULL);
    for (i = 0; i < 4U * 2U * 2U * 2U; i++) {
        struct dri_config* config = calloc(1, sizeof(*config));

        assert(config != NULL);
        config->modes.color_format = formats[i / 8U].Format;
        config->modes.redBits = formats[i / 8U].Red;
        config->modes.greenBits = formats[i / 8U].Green;
        config->modes.blueBits = formats[i / 8U].Blue;
        config->modes.alphaBits = formats[i / 8U].Alpha;
        config->modes.rgbBits = config->modes.redBits + config->modes.greenBits + config->modes.blueBits +
                                config->modes.alphaBits;
        config->modes.sRGBCapable = formats[i / 8U].Srgb;
        config->modes.doubleBufferMode = (i & 1U) != 0;
        config->modes.zs_format = (i & 2U) != 0 ? PIPE_FORMAT_Z24_UNORM_S8_UINT : PIPE_FORMAT_NONE;
        config->modes.depthBits = (i & 2U) != 0 ? 24 : 0;
        config->modes.stencilBits = (i & 2U) != 0 ? 8 : 0;
        config->modes.samples = (i & 4U) != 0 ? 4 : 0;
        configs[count++] = config;
    }
    return configs;
}

struct dri_screen*
driCreateNewScreen3(
    int                         number,
    int                         fd,
    const __DRIextension**      loaderExtensions,
    enum dri_screen_type        type,
    const struct dri_config***  configsOut,
    bool                        driverNameIsInferred,
    bool                        hasMultibuffer,
    void*                       loaderPrivate)
{
    struct __Screen* screen;
    uint32_t         i;

    (void)number;
    (void)driverNameIsInferred;
    (void)hasMultibuffer;
    assert(fd == -1 && (type == DRI_SCREEN_DRI3 || type == DRI_SCREEN_SWRAST));
    // The real call does not get the name of the driver. EGL keeps it beside the screen, and
    // tells it to the application (eglGetDisplayDriverName).
    assert(strcmp(dri2_egl_display(loaderPrivate)->driver_name, type == DRI_SCREEN_SWRAST ? "swrast" : "v3d") == 0);
    if (type == DRI_SCREEN_SWRAST) {
        g_machine.SoftwareCreates++;
        if (g_machine.Software == MachineSoftwareMissing || g_machine.GraphicsFound) {
            return NULL;
        }
    } else {
        // The V3D driver on Vali opens the graphics service itself.
        g_machine.ScreenCreates++;
        g_machine.GraphicsFound |= g_machine.Graphics != OS_ENOENT;
        if (g_machine.Graphics != OS_EOK) {
            return NULL;
        }
    }

    screen = calloc(1, sizeof(*screen));
    assert(screen != NULL);
    for (i = 0; loaderExtensions[i] != NULL; i++) {
        if (strcmp(loaderExtensions[i]->name, __DRI_IMAGE_LOADER) == 0) {
            screen->Loader = (const __DRIimageLoaderExtension*)loaderExtensions[i];
        } else if (strcmp(loaderExtensions[i]->name, __DRI_SWRAST_LOADER) == 0) {
            screen->SoftwareLoader = (const __DRIswrastLoaderExtension*)loaderExtensions[i];
        }
    }
    if (type == DRI_SCREEN_SWRAST) {
        assert(screen->SoftwareLoader != NULL && screen->SoftwareLoader->getDrawableInfo != NULL);
        assert(screen->SoftwareLoader->putImage != NULL && screen->SoftwareLoader->getImage != NULL);
    } else {
        assert(screen->SoftwareLoader == NULL && screen->Loader != NULL && screen->Loader->getBuffers != NULL);
    }
    screen->Pipe.is_format_supported = __IsFormatSupported;
    screen->Base.base.screen = &screen->Pipe;
    screen->Base.loaderPrivate = loaderPrivate;
    screen->Base.api_mask = (1U << __DRI_API_GLES2) | (1U << __DRI_API_GLES3);
    *configsOut = __MakeConfigs();
    g_screens++;
    return &screen->Base;
}

void
driDestroyScreen(
    struct dri_screen* screen)
{
    MachineTrace(MachineTraceScreen);
    g_screens--;
    free(screen);
}

struct pipe_screen*
dri_get_pipe_screen(
    struct dri_screen* screen)
{
    return screen->base.screen;
}

/** The attributes EGL reads, with the meaning driGetConfigAttribIndex gives them. */
int
driIndexConfigAttrib(
    const struct dri_config* config,
    int                      index,
    unsigned int*            attrib,
    unsigned int*            value)
{
    const struct gl_config* modes = &config->modes;

    *attrib = (unsigned int)index + 1U;
    *value = 0;
    switch (*attrib) {
        case __DRI_ATTRIB_BUFFER_SIZE:              *value = modes->rgbBits; break;
        case __DRI_ATTRIB_RED_SIZE:                 *value = modes->redBits; break;
        case __DRI_ATTRIB_GREEN_SIZE:               *value = modes->greenBits; break;
        case __DRI_ATTRIB_BLUE_SIZE:                *value = modes->blueBits; break;
        case __DRI_ATTRIB_ALPHA_SIZE:               *value = modes->alphaBits; break;
        case __DRI_ATTRIB_DEPTH_SIZE:               *value = modes->depthBits; break;
        case __DRI_ATTRIB_STENCIL_SIZE:             *value = modes->stencilBits; break;
        case __DRI_ATTRIB_SAMPLE_BUFFERS:           *value = modes->samples != 0; break;
        case __DRI_ATTRIB_SAMPLES:                  *value = modes->samples; break;
        case __DRI_ATTRIB_RENDER_TYPE:              *value = __DRI_ATTRIB_RGBA_BIT; break;
        case __DRI_ATTRIB_CONFORMANT:               *value = 1; break;
        case __DRI_ATTRIB_DOUBLE_BUFFER:            *value = modes->doubleBufferMode; break;
        case __DRI_ATTRIB_BIND_TO_TEXTURE_RGB:      *value = 1; break;
        case __DRI_ATTRIB_YINVERTED:                *value = 1; break;
        case __DRI_ATTRIB_FRAMEBUFFER_SRGB_CAPABLE: *value = modes->sRGBCapable; break;
        default:                                    return *attrib < __DRI_ATTRIB_MAX;
    }
    return 1;
}

/////////////////////////////////////////////////////////////////////////////
// Contexts and drawables.

struct dri_context*
driCreateContextAttribs(
    struct dri_screen*       screen,
    int                      api,
    const struct dri_config* config,
    struct dri_context*      shared,
    unsigned                 attribCount,
    const uint32_t*          attribs,
    unsigned*                error,
    void*                    data,
    bool                     threadSafe)
{
    struct dri_context* context = calloc(1, sizeof(*context));

    (void)config;
    (void)shared;
    (void)attribCount;
    (void)attribs;
    (void)data;
    (void)threadSafe;
    assert(context != NULL && (api == __DRI_API_GLES2 || api == __DRI_API_GLES3));
    context->Screen = screen;
    *error = __DRI_CTX_ERROR_SUCCESS;
    g_contexts++;
    return context;
}

static void
__DropImage(
    _In_ struct __Image* image)
{
    struct __Image** link = &g_images;

    if (--image->References != 0) {
        return;
    }
    while (*link != image) {
        assert(*link != NULL);
        link = &(*link)->Next;
    }
    *link = image->Next;
    free(image->Target.Pixels);
    free(image);
}

static void
__HoldImage(
    _In_ struct dri_context* context,
    _In_ struct __Image*     image,
    _In_ uint32_t            drawable)
{
    if (image != NULL) {
        image->References++;
    }
    if (context->Held != NULL) {
        __DropImage(context->Held);
    }
    context->Held = image;
    context->HeldDrawable = drawable;
}

void
driDestroyContext(
    struct dri_context* context)
{
    assert(g_current != context);
    __HoldImage(context, NULL, 0);
    g_contexts--;
    free(context);
}

int
driBindContext(
    struct dri_context*  context,
    struct dri_drawable* draw,
    struct dri_drawable* read)
{
    (void)read;
    if (context == NULL) {
        return 0;
    }
    if (context->HeldDrawable != g_liveDrawable) {
        __HoldImage(context, NULL, 0);
    }
    context->Draw = draw;
    g_current = context;
    return 1;
}

int
driUnbindContext(
    struct dri_context* context)
{
    if (context == NULL) {
        return 0;
    }
    context->Draw = NULL;
    g_current = NULL;
    return 1;
}

struct dri_drawable*
dri_create_drawable(
    struct dri_screen*       screen,
    const struct dri_config* config,
    bool                     isPixmap,
    void*                    loaderPrivate)
{
    struct dri_drawable* drawable = calloc(1, sizeof(*drawable));

    // A window that is shown needs a back buffer in the format of the display.
    assert(drawable != NULL && !isPixmap);
    assert(config->modes.color_format == PIPE_FORMAT_BGRX8888_UNORM);
    assert(config->modes.doubleBufferMode && config->modes.samples == 0);
    drawable->Screen = screen;
    drawable->LoaderPrivate = loaderPrivate;
    drawable->Stamp = 1;
    // Only one window exists at a time.
    assert(g_liveDrawable == 0);
    drawable->Number = ++g_nextDrawable;
    g_liveDrawable = drawable->Number;
    g_drawables++;
    return drawable;
}

void
driDestroyDrawable(
    struct dri_drawable* drawable)
{
    g_drawables--;
    g_liveDrawable = 0;
    if (((const struct __Screen*)drawable->Screen)->SoftwareLoader != NULL && drawable->Back != NULL) {
        __DropImage(drawable->Back);
    }
    free(drawable);
}

void
dri_invalidate_drawable(
    struct dri_drawable* drawable)
{
    MachineTrace(MachineTraceInvalidate);
    drawable->Stamp++;
}

static struct __Image*
__NewImage(
    _In_ struct dri_screen* screen,
    _In_ int                width,
    _In_ int                height);

/** The buffer of the software driver: one for the drawable, in the size the loader names. */
static void
__ValidateSoftware(
    _In_ struct dri_drawable* drawable)
{
    const struct __Screen* screen = (const struct __Screen*)drawable->Screen;
    int                    x;
    int                    y;
    int                    width;
    int                    height;

    // drisw_allocate_textures would take the buffers of an image loader. For a window those
    // are images of the display.
    assert(screen->Loader == NULL);
    screen->SoftwareLoader->getDrawableInfo(drawable, &x, &y, &width, &height, drawable->LoaderPrivate);
    if (drawable->Back == NULL) {
        assert(width > 0 && height > 0);
        drawable->Back = __NewImage(drawable->Screen, width, height);
    }
    assert(drawable->Back->Target.Width == (uint32_t)width && drawable->Back->Target.Height == (uint32_t)height);
}

/** Asks the loader for the back buffer, as dri_st_framebuffer_validate does. */
static void
__Validate(
    _In_ struct dri_drawable* drawable)
{
    const struct __Screen* screen = (const struct __Screen*)drawable->Screen;
    struct __DRIimageList  images;
    uint32_t               stamp = drawable->Stamp;

    if (screen->SoftwareLoader != NULL) {
        __ValidateSoftware(drawable);
        return;
    }
    if (drawable->Stamp == drawable->SeenStamp) {
        return;
    }
    memset(&images, 0xCC, sizeof(images));
    if (screen->Loader->getBuffers(drawable, PIPE_FORMAT_BGRX8888_UNORM, &stamp, drawable->LoaderPrivate,
                                   __DRI_IMAGE_BUFFER_BACK, &images)) {
        assert(images.image_mask == __DRI_IMAGE_BUFFER_BACK && images.back != NULL);
        drawable->Back = (struct __Image*)images.back;
    }
    drawable->SeenStamp = drawable->Stamp;
}

struct DriFrontendTarget*
DriFrontendDraw(void)
{
    struct dri_drawable* drawable = g_current != NULL ? g_current->Draw : NULL;

    if (drawable == NULL) {
        return NULL;
    }
    __Validate(drawable);
    assert(drawable->Back != NULL);
    __HoldImage(g_current, drawable->Back, drawable->Number);
    if (drawable->Back->Storage != NULL && MachineIsShown(drawable->Back->Storage)) {
        g_machine.WrongDraws++;
    }
    drawable->Unsent = true;
    return &drawable->Back->Target;
}

/** Sends the job of what was drawn. */
static void
__Send(
    _In_ struct dri_drawable* drawable)
{
    if (!drawable->Unsent) {
        return;
    }
    drawable->Unsent = false;
    if (((const struct __Screen*)drawable->Screen)->SoftwareLoader != NULL) {
        return;
    }
    if (g_machine.Graphics != OS_EOK || __TakeFault(DriFrontendFaultSubmitLost)) {
        // The device layer notes the ID of a job whose answer was lost, also
        // when the service never got the job (rule 14 of v3d_vali_submit.c).
        drawable->Back->LastRequest = g_machine.Accepted + 1U;
        return;
    }
    drawable->Back->LastRequest = MachineSubmit();
}

struct DriFrontendTarget*
DriFrontendRead(void)
{
    struct dri_drawable* drawable = g_current != NULL ? g_current->Draw : NULL;

    if (drawable == NULL) {
        return NULL;
    }
    __Validate(drawable);
    __Send(drawable);
    MachineFinishJobs();
    return &drawable->Back->Target;
}

void
dri_flush(
    struct dri_context*       context,
    struct dri_drawable*      drawable,
    unsigned                  flags,
    enum __DRI2throttleReason reason)
{
    MachineTrace(MachineTraceFlush);
    assert(context == g_current && context->Draw == drawable);
    if ((flags & __DRI2_FLUSH_DRAWABLE) == 0) {
        return;
    }
    __Send(drawable);
    if (reason == __DRI2_THROTTLE_SWAPBUFFER || reason == __DRI2_THROTTLE_FLUSHFRONT) {
        if (g_machine.Ended < drawable->LastFrame) {
            g_machine.ClientWaits++;
        }
        while (g_machine.Ended < drawable->LastFrame) {
            MachineRefresh(1);
        }
        drawable->LastFrame = g_machine.Accepted;
    }
}

/////////////////////////////////////////////////////////////////////////////
// The swap of the software driver.

/**
 * The first word of every row of the images that the display uses. A copy into one of
 * them changes it, as each frame of the tests differs from the ones before.
 */
static uint64_t
__SumOfShown(void)
{
    uint64_t sum = 0;
    uint32_t i;
    uint32_t word;

    for (i = 0; i < g_machine.Fixture.Backend.StorageCount; i++) {
        const struct DisplayTestStorage* storage = &g_machine.Fixture.Backend.Storages[i];
        const uint32_t*                  pixels;

        if (storage->State != DisplayTestStorageLive || !MachineIsShown(storage)) {
            continue;
        }
        pixels = MachinePixels(storage);
        for (word = 0; pixels != NULL && word < storage->Size / 4U; word += 256U) {
            sum = sum * 31U + pixels[word];
        }
    }
    return sum;
}

void
driSwapBuffers(
    struct dri_drawable* drawable)
{
    const struct __Screen* screen = (const struct __Screen*)drawable->Screen;
    uint64_t               before;
    uint32_t               width;
    uint32_t               height;
    uint32_t*              rows;
    uint32_t               y;

    MachineTrace(MachineTraceSoftwareSwap);
    assert(screen->SoftwareLoader != NULL);
    if (g_current == NULL || drawable->Back == NULL || __TakeFault(DriFrontendFaultNoFrame)) {
        return;
    }
    drawable->Unsent = false;

    // The memory holds exactly what the call names. A read past it is an error of ASan.
    width = (uint32_t)((int32_t)drawable->Back->Target.Width + g_machine.RowPixels);
    height = (uint32_t)((int32_t)drawable->Back->Target.Height + g_machine.Rows);
    rows = malloc((size_t)width * height * 4U);
    assert(rows != NULL);
    memset(rows, 0xEE, (size_t)width * height * 4U);
    for (y = 0; y < height && y < drawable->Back->Target.Height; y++) {
        memcpy(rows + (size_t)y * width, drawable->Back->Target.Pixels + (size_t)y * drawable->Back->Target.Width,
               (width < drawable->Back->Target.Width ? width : drawable->Back->Target.Width) * 4U);
    }
    before = __SumOfShown();
    screen->SoftwareLoader->putImage(drawable, __DRI_SWRAST_IMAGE_OP_SWAP, 0, 0, (int)width, (int)height, (char*)rows,
                                     drawable->LoaderPrivate);
    if (__SumOfShown() != before) {
        g_machine.WrongDraws++;
    }
    free(rows);
}

const __DRIswrastLoaderExtension*
DriFrontendSoftwareLoader(
    _Out_ struct dri_drawable** drawableOut,
    _Out_ void**                privateOut)
{
    assert(g_current != NULL && g_current->Draw != NULL);
    *drawableOut = g_current->Draw;
    *privateOut = g_current->Draw->LoaderPrivate;
    return ((const struct __Screen*)g_current->Draw->Screen)->SoftwareLoader;
}

/////////////////////////////////////////////////////////////////////////////
// Images.

bool
DriFrontendHasImport(
    _In_ const GrantToken_t* token)
{
    const struct __Image* image;

    for (image = g_images; image != NULL; image = image->Next) {
        if (image->Storage != NULL && image->Token.ExportGlobalHandleID == token->ExportGlobalHandleID) {
            return true;
        }
    }
    return false;
}

uint32_t
DriFrontendImports(void)
{
    const struct __Image* image;
    uint32_t              count = 0;

    for (image = g_images; image != NULL; image = image->Next) {
        count += image->Storage != NULL;
    }
    return count;
}

uint32_t
DriFrontendBackImage(void)
{
    assert(g_current != NULL && g_current->Draw != NULL && g_current->Draw->Back != NULL);
    return MachineImageNumber(g_current->Draw->Back->Storage);
}

static struct __Image*
__NewImage(
    _In_ struct dri_screen* screen,
    _In_ int                width,
    _In_ int                height)
{
    struct __Image* image = calloc(1, sizeof(*image));

    assert(image != NULL);
    image->Base.screen = screen;
    image->References = 1;
    image->Target.Width = (uint32_t)width;
    image->Target.Height = (uint32_t)height;
    image->Target.Pixels = malloc((size_t)width * (size_t)height * 4U);
    assert(image->Target.Pixels != NULL);
    memset(image->Target.Pixels, 0xCC, (size_t)width * (size_t)height * 4U);
    image->Next = g_images;
    g_images = image;
    return image;
}

/** An image of the driver's own memory. It fails without a graphics driver. */
struct dri_image*
dri_create_image(
    struct dri_screen* screen,
    int                width,
    int                height,
    int                format,
    const uint64_t*    modifiers,
    const unsigned     count,
    unsigned int       use,
    void*              loaderPrivate)
{
    (void)modifiers;
    (void)count;
    (void)use;
    (void)loaderPrivate;
    MachineTrace(MachineTraceSpare);
    assert(format == PIPE_FORMAT_BGRX8888_UNORM && width > 0 && height > 0);
    if (g_machine.Graphics != OS_EOK) {
        return NULL;
    }
    return &__NewImage(screen, width, height)->Base;
}

struct dri_image*
dri2_from_grant_token(
    struct dri_screen*       screen,
    int                      width,
    int                      height,
    int                      fourcc,
    int                      stride,
    const struct GrantToken* token,
    unsigned*                error,
    void*                    loaderPrivate)
{
    struct DisplayTestStorage* storage;
    struct __Image*            image;

    (void)loaderPrivate;
    MachineTrace(MachineTraceImport);
    if (token == NULL || stride <= 0 || width <= 0 || height <= 0) {
        *error = __DRI_IMAGE_ERROR_BAD_PARAMETER;
        return NULL;
    }
    if (fourcc != DRM_FORMAT_XRGB8888) {
        *error = __DRI_IMAGE_ERROR_BAD_MATCH;
        return NULL;
    }
    // A token that can be used once is refused by the device layer, and a
    // token that is imported already by the graphics service.
    *error = __DRI_IMAGE_ERROR_BAD_ALLOC;
    storage = MachineFindShared(token);
    if (g_machine.Graphics != OS_EOK || __TakeFault(DriFrontendFaultImport) || storage == NULL ||
        DriFrontendHasImport(token) ||
        (token->Options.Flags & GrantTokenFlagsSingleUse) != 0 || stride < width * 4 || stride % 4 != 0 ||
        (uint64_t)stride * (uint64_t)height > storage->Size) {
        return NULL;
    }

    image = __NewImage(screen, width, height);
    image->Storage = storage;
    image->Token = *token;
    *error = __DRI_IMAGE_ERROR_SUCCESS;
    return &image->Base;
}

void
dri2_destroy_image(
    struct dri_image* base)
{
    MachineTrace(MachineTraceDestroy);
    __DropImage((struct __Image*)base);
}

bool
dri2_query_render_point(
    struct dri_image* base,
    uint64_t*         renderPoint,
    uint32_t*         deviceId)
{
    MachineTrace(MachineTraceRenderPoint);
    if (__TakeFault(DriFrontendFaultRenderPoint)) {
        return false;
    }
    *renderPoint = ((const struct __Image*)base)->LastRequest;
    *deviceId = MACHINE_GRAPHICS_DEVICE;
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// What EGL asks at the start and the end, and what no test reaches.

unsigned
dri_fence_get_caps(
    struct dri_screen* screen)
{
    (void)screen;
    // The V3D driver offers no native fences on Vali.
    return 0;
}

/** The surfaceless platform only asks whether a color has 16 bits. No format here does. */
const struct util_format_description*
util_format_description(
    enum pipe_format format)
{
    static const struct util_format_description eightBits = {
        .nr_channels = 1,
        .channel = { { .type = UTIL_FORMAT_TYPE_UNSIGNED, .normalized = 1, .size = 8 } }
    };

    (void)format;
    return &eightBits;
}

void
DriFrontendUnreached(void)
{
    fprintf(stderr, "a function of the DRI frontend that has no stand-in was called\n");
    abort();
}
