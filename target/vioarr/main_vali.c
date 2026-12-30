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
 * Test entry of the Vioarr window manager. A test program, never part of the normal system.
 * Vioarr's CMake builds it in place of the server's own entry (VIOARR_SERVER_ENTRY).
 *
 * It starts the same server, shows two surfaces, moves one of them, and ends the server and the
 * process. The real server does not end by itself, so only this entry shows that the log comes
 * back to the screen. The surfaces are made with the calls that the requests of a client reach. Like
 * those requests, this file holds the state lock of the server for each group of calls.
 *
 * testing/vioarr/scene_picture.py reads the numbers below from this file and calculates the
 * picture from them. It stops when a definition has another form.
 */

#include <ddk/service/service.h>
#include <errno.h>
#include <os/convert/grants.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdlib.h>

#include "engine/vioarr_buffer.h"
#include "engine/vioarr_engine.h"
#include "engine/vioarr_manager.h"
#include "engine/vioarr_memory.h"
#include "engine/vioarr_objects.h"
#include "engine/vioarr_screen.h"
#include "engine/vioarr_state.h"
#include "engine/vioarr_surface.h"
#include "vioarr_server.h"

#define __PREFIX "vioarrtest"

// The scene. All sizes are in pixels. The colours are the red, green and blue byte.
#define __LEAST_WIDTH       640
#define __LEAST_HEIGHT      480
#define __BACKGROUND_COLOR  0x406080U
#define __BACKGROUND_SQUARE 64
#define __WINDOW_COLOR      0xE0E0E0U
#define __WINDOW_SQUARE     32
#define __WINDOW_WIDTH      400
#define __WINDOW_HEIGHT     240

// The first place of the window is this part of the screen away from the top left, and the
// second place is that much further.
#define __PLACE_DIVISOR 8
#define __MOVE_X        160
#define __MOVE_Y        96

// The squares in the corners tell apart a picture that is mirrored, upside down or shifted, or
// that has red and blue exchanged.
#define __TOP_LEFT     0xFF0000U
#define __TOP_RIGHT    0x00FF00U
#define __BOTTOM_LEFT  0x0000FFU
#define __BOTTOM_RIGHT 0xFFFF00U

// The shadow area starts this far from the window, and is this much larger than it.
#define __SHADOW_X      (-10)
#define __SHADOW_Y      (-10)
#define __SHADOW_WIDTH  20
#define __SHADOW_HEIGHT 20

#define __OPAQUE          0xFF000000U
#define __BYTES_PER_PIXEL 4

// How long the window stays at each place.
#define __PLACE_SECONDS 10U
#define __US_PER_SECOND 1000000U

// The client of the surfaces. No client has this number, so gracht sends its events to nobody.
#define __CLIENT (-1)

// The IDs that a client would choose.
#define __BACKGROUND_BUFFER_ID 2U
#define __WINDOW_BUFFER_ID     3U
#define __BACKGROUND_ID        4U
#define __WINDOW_ID            5U

// The ID that a client gets with the first object of the server, which is the screen.
#define __SCREEN_ID 0x80000000U

/** Everything the scene is made of. A member is NULL as long as it was not made. */
struct __Scene {
    OSHandle_t            Memory;
    vioarr_memory_pool_t* Pool;
    vioarr_buffer_t*      BackgroundBuffer;
    vioarr_buffer_t*      WindowBuffer;
    vioarr_surface_t*     Background;
    vioarr_surface_t*     Window;
};

static void
__Fill(
    _In_ uint32_t* pixels,
    _In_ int       stride,
    _In_ int       x,
    _In_ int       y,
    _In_ int       size,
    _In_ uint32_t  color)
{
    int row, column;

    for (row = y; row < y + size; row++) {
        for (column = x; column < x + size; column++) {
            pixels[(size_t)row * (size_t)stride + (size_t)column] = __OPAQUE | color;
        }
    }
}

/** Paints one colour with a square in each corner. */
static void
__Paint(
    _In_ uint32_t* pixels,
    _In_ int       width,
    _In_ int       height,
    _In_ uint32_t  color,
    _In_ int       square)
{
    size_t count = (size_t)width * (size_t)height;
    size_t i;

    for (i = 0; i < count; i++) {
        pixels[i] = __OPAQUE | color;
    }
    __Fill(pixels, width, 0, 0, square, __TOP_LEFT);
    __Fill(pixels, width, width - square, 0, square, __TOP_RIGHT);
    __Fill(pixels, width, 0, height - square, square, __BOTTOM_LEFT);
    __Fill(pixels, width, width - square, height - square, square, __BOTTOM_RIGHT);
}

/**
 * Hands the memory to the server as a pool. The server takes it by a token, as it takes the memory of
 * a client.
 */
static int
__SharePool(
    _In_ struct __Scene* scene,
    _In_ size_t          size)
{
    GrantTokenOptions_t    options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID,
        .Scope = GrantTokenScopeRead,
        .Data.SHM.Length = (uint32_t)size,
        .Flags = GrantTokenFlagsSingleUse
    };
    GrantToken_t           token;
    struct sys_grant_token wireToken;
    oserr_t                status;
    int                    error;

    status = OSGrantTokenCreate(scene->Memory.ID, &options, &token);
    if (status != OS_EOK) {
        ERROR("%s: the token of the memory could not be made: %u", __PREFIX, status);
        return -1;
    }

    status = __ToSysGrantToken(&token, &wireToken);
    if (status == OS_EOK) {
        error = vioarr_memory_create_pool(&wireToken, NULL, &scene->Pool);
        if (error != 0) {
            scene->Pool = NULL;
            ERROR("%s: the server did not take the memory: %i", __PREFIX, error);
        }
    } else {
        ERROR("%s: the token of the memory could not be converted: %u", __PREFIX, status);
    }

    // The pool keeps its attachment without the token.
    status = OSGrantTokenRevoke(token.ControlHandleID);
    if (status != OS_EOK) {
        ERROR("%s: the token of the memory could not be revoked: %u", __PREFIX, status);
        return -1;
    }
    return scene->Pool != NULL ? 0 : -1;
}

/** Makes the memory with the pixels of both surfaces, the pool, and a buffer for each surface. */
static int
__CreatePool(
    _In_ struct __Scene* scene,
    _In_ int             width,
    _In_ int             height)
{
    size_t  background = (size_t)width * (size_t)height * __BYTES_PER_PIXEL;
    size_t  window = (size_t)__WINDOW_WIDTH * __WINDOW_HEIGHT * __BYTES_PER_PIXEL;
    size_t  pageSize = MemoryPageSize();
    SHM_t   shm = {
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        // A token covers whole pages.
        .Size = (background + window + pageSize - 1) / pageSize * pageSize
    };
    uint8_t* pixels;
    oserr_t  status;

    status = SHMCreate(&shm, &scene->Memory);
    if (status != OS_EOK) {
        scene->Memory.ID = UUID_INVALID;
        ERROR("%s: %llu bytes of shared memory could not be made: %u", __PREFIX,
              (unsigned long long)shm.Size, status);
        return -1;
    }
    pixels = SHMBuffer(&scene->Memory);
    __Paint((uint32_t*)pixels, width, height, __BACKGROUND_COLOR, __BACKGROUND_SQUARE);
    __Paint((uint32_t*)(pixels + background), __WINDOW_WIDTH, __WINDOW_HEIGHT, __WINDOW_COLOR, __WINDOW_SQUARE);

    if (__SharePool(scene, shm.Size) != 0) {
        return -1;
    }

    if (vioarr_buffer_create(__BACKGROUND_BUFFER_ID, scene->Pool, 0, width, height, width * __BYTES_PER_PIXEL,
                             WM_PIXEL_FORMAT_X8R8G8B8, 0, &scene->BackgroundBuffer) != 0) {
        scene->BackgroundBuffer = NULL;
        ERROR("%s: the buffer of the background could not be made", __PREFIX);
        return -1;
    }
    if (vioarr_buffer_create(__WINDOW_BUFFER_ID, scene->Pool, (int)background, __WINDOW_WIDTH, __WINDOW_HEIGHT,
                             __WINDOW_WIDTH * __BYTES_PER_PIXEL, WM_PIXEL_FORMAT_A8R8G8B8, 0,
                             &scene->WindowBuffer) != 0) {
        scene->WindowBuffer = NULL;
        ERROR("%s: the buffer of the window could not be made", __PREFIX);
        return -1;
    }
    return 0;
}

static int
__CreateSurfaces(
    _In_ struct __Scene* scene,
    _In_ int             width,
    _In_ int             height)
{
    vioarr_screen_t* screen = vioarr_objects_find_server_object(__SCREEN_ID, WM_OBJECT_TYPE_SCREEN);

    if (screen == NULL) {
        ERROR("%s: the server has no screen", __PREFIX);
        return -1;
    }

    if (vioarr_surface_create(__CLIENT, __BACKGROUND_ID, screen, 0, 0, width, height, &scene->Background) != 0) {
        scene->Background = NULL;
        ERROR("%s: the background could not be made", __PREFIX);
        return -1;
    }
    vioarr_manager_register_surface(scene->Background);
    vioarr_manager_change_level(scene->Background, 0);
    vioarr_surface_set_buffer(scene->Background, scene->BackgroundBuffer);
    vioarr_surface_commit(scene->Background);

    // A new surface has level 1 already.
    if (vioarr_surface_create(__CLIENT, __WINDOW_ID, screen, width / __PLACE_DIVISOR, height / __PLACE_DIVISOR,
                              __WINDOW_WIDTH, __WINDOW_HEIGHT, &scene->Window) != 0) {
        scene->Window = NULL;
        ERROR("%s: the window could not be made", __PREFIX);
        return -1;
    }
    vioarr_manager_register_surface(scene->Window);
    vioarr_surface_set_drop_shadow(scene->Window, __SHADOW_X, __SHADOW_Y, __SHADOW_WIDTH, __SHADOW_HEIGHT);
    vioarr_surface_set_buffer(scene->Window, scene->WindowBuffer);
    vioarr_surface_commit(scene->Window);
    return 0;
}

/** Makes everything of the scene, as if the requests of a client had come in. */
static int
__CreateScene(
    _In_ struct __Scene* scene,
    _In_ int             width,
    _In_ int             height)
{
    int status;

    vioarr_state_lock();
    status = __CreatePool(scene, width, height);
    if (status == 0) {
        status = __CreateSurfaces(scene, width, height);
    }
    vioarr_state_unlock();
    return status;
}

/**
 * Waits until the window is on the screen at its place, and lets it stay there. Only this job
 * sleeps, so the message loop and the draw job go on.
 */
static int
__ShowPlace(
    _In_ int number,
    _In_ int x,
    _In_ int y)
{
    if (vioarr_engine_sync() != 0) {
        ERROR("%s: the screen was lost before place %i", __PREFIX, number);
        return -1;
    }
    DEBUG("%s: place %i, the window is at %i, %i", __PREFIX, number, x, y);
    if (usched_job_sleep_us((uint64_t)__PLACE_SECONDS * __US_PER_SECOND) != 0) {
        ERROR("%s: the wait at place %i failed: %i", __PREFIX, number, errno);
        return -1;
    }
    return 0;
}

static int
__ShowScene(
    _In_ struct __Scene* scene)
{
    int width = vioarr_engine_x_maximum();
    int height = vioarr_engine_y_maximum();
    int x = width / __PLACE_DIVISOR;
    int y = height / __PLACE_DIVISOR;

    DEBUG("%s: the screen is %i x %i, the window %i x %i", __PREFIX, width, height, __WINDOW_WIDTH, __WINDOW_HEIGHT);
    if (width < __LEAST_WIDTH || height < __LEAST_HEIGHT) {
        ERROR("%s: the screen is smaller than %i x %i", __PREFIX, __LEAST_WIDTH, __LEAST_HEIGHT);
        return -1;
    }

    if (__CreateScene(scene, width, height) != 0 || __ShowPlace(1, x, y) != 0) {
        return -1;
    }

    vioarr_state_lock();
    vioarr_surface_set_position(scene->Window, x + __MOVE_X, y + __MOVE_Y);
    vioarr_state_unlock();
    return __ShowPlace(2, x + __MOVE_X, y + __MOVE_Y);
}

/**
 * Frees the scene. The surfaces come first, and are gone when their wait is over. Only the draw
 * job can free their textures, so this must happen while the engine runs. If the screen is lost,
 * the engine has freed the textures itself, and the surfaces are freed without it.
 */
static void
__DestroyScene(
    _In_ struct __Scene* scene)
{
    oserr_t status;

    vioarr_state_lock();
    vioarr_surface_destroy(scene->Window);
    vioarr_surface_destroy(scene->Background);
    vioarr_state_unlock();
    if (vioarr_engine_sync() != 0) {
        // Surfaces that the draw job already had are gone when the engine has ended.
        (void)vioarr_server_wait();
    }

    vioarr_state_lock();
    vioarr_buffer_destroy(scene->WindowBuffer);
    vioarr_buffer_destroy(scene->BackgroundBuffer);
    vioarr_state_unlock();
    if (scene->Pool != NULL) {
        vioarr_memory_destroy_pool(scene->Pool);
    }
    if (scene->Memory.ID != UUID_INVALID) {
        status = SHMRelease(&scene->Memory);
        if (status != OS_EOK) {
            ERROR("%s: the shared memory could not be released: %u", __PREFIX, status);
        }
    }
}

static const char*
__Describe(
    _In_ enum vioarr_engine_result result)
{
    switch (result) {
        case VIOARR_ENGINE_STOPPED:      return "the server was stopped";
        case VIOARR_ENGINE_SCREEN_LOST:  return "the screen was lost";
        case VIOARR_ENGINE_START_FAILED: return "the server did not start";
    }
    return "the server ended for an unknown reason";
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Scene            scene = { .Memory = { .ID = UUID_INVALID } };
    enum vioarr_engine_result result;
    int                       shown = -1;
    _CRT_UNUSED(cancellationToken);

    if (vioarr_server_start(argument) == 0) {
        shown = __ShowScene(&scene);
        DEBUG("%s: stopping", __PREFIX);
        __DestroyScene(&scene);
    }

    // The log is back on the screen after this, so the last line can be read there.
    result = vioarr_server_stop();
    if (shown != 0 || result != VIOARR_ENGINE_STOPPED) {
        ERROR("%s: FAIL after %u frames, %s", __PREFIX, vioarr_engine_frame_count(), __Describe(result));
        exit(EXIT_FAILURE);
    }
    DEBUG("%s: PASS after %u frames, %s", __PREFIX, vioarr_engine_frame_count(), __Describe(result));
    exit(EXIT_SUCCESS);
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    // ServiceInitialize must return quickly, so the test runs in its own job. The options are gone
    // when it returns, but the gracht server is not.
    if (usched_job_queue(__TestMain, startupOptions->Server) == UUID_INVALID) {
        ERROR("%s: FAIL, the test job could not be queued", __PREFIX);
        exit(EXIT_FAILURE);
    }
}
