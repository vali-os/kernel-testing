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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 *
 * Checks the requests of clients to the Vioarr server on a Linux host, for objects_test.py.
 *
 * The handlers of all requests, the sessions with their objects, the surfaces, the buffers, the pools
 * of Vali, the input devices, the window list, the renderer and the state lock are the real files.
 * requests_host.h stands in for the rest.
 *
 * Each case is a run of its own. The name of the case is the only argument.
 */
#include "requests_host.h"

// Every request that names an object of the client. The handler gets the ID in the place of the object
// and valid values for the rest.
#define SURFACE_REQUESTS(call) \
    call(wm_surface_get_formats_invocation, id) \
    call(wm_surface_set_buffer_invocation, id, 0) \
    call(wm_surface_invalidate_invocation, id, 0, 0, 1, 1) \
    call(wm_surface_set_drop_shadow_invocation, id, 0, 0, 1, 1) \
    call(wm_surface_set_input_region_invocation, id, 0, 0, 1, 1) \
    call(wm_surface_resize_subsurface_invocation, id, 5, 5) \
    call(wm_surface_move_subsurface_invocation, id, 5, 5) \
    call(wm_surface_request_fullscreen_mode_invocation, id, WM_FULLSCREEN_MODE_FULL) \
    call(wm_surface_request_level_invocation, id, 0) \
    call(wm_surface_request_frame_invocation, id) \
    call(wm_surface_request_focus_invocation, id) \
    call(wm_surface_commit_invocation, id) \
    call(wm_surface_destroy_invocation, id)

#define POOL_REQUESTS(call) \
    call(wm_memory_pool_create_buffer_invocation, id, NOTHING, 0, 16, 16, 64, WM_PIXEL_FORMAT_A8R8G8B8, 0) \
    call(wm_memory_pool_destroy_invocation, id)

#define REFUSED(handler, ...) \
    REQUEST(client, handler, __VA_ARGS__); \
    EXPECT_ERROR(client, id, ENOENT);

/** No request of the client may reach an object with these IDs. */
static void
ExpectNothingFound(int client, uint32_t surface, uint32_t buffer, uint32_t pool)
{
    uint32_t id = surface;
    SURFACE_REQUESTS(REFUSED)

    id = pool;
    POOL_REQUESTS(REFUSED)

    id = buffer;
    REFUSED(wm_buffer_destroy_invocation, id)
}

// ---------------------------------------------------------------------------------------------
// The cases

static void
TestForeignObjects(void)
{
    StartServer();
    OpenSession(ALICE);
    OpenSession(BOB);
    CreateWindow(ALICE);
    CreateSurface(ALICE, CHILD);
    DrawFrame();
    CHECK(g_draws == 1);

    ExpectNothingFound(BOB, WINDOW, BUFFER, POOL);

    // two objects in one request, of which one is his own
    CreateSurface(BOB, NOTHING);
    REQUEST(BOB, wm_surface_set_buffer_invocation, NOTHING, BUFFER);
    EXPECT_ERROR(BOB, BUFFER, ENOENT);
    REQUEST(BOB, wm_surface_add_subsurface_invocation, NOTHING, CHILD, 0, 0);
    EXPECT_ERROR(BOB, CHILD, ENOENT);
    REQUEST(BOB, wm_surface_add_subsurface_invocation, WINDOW, NOTHING, 0, 0);
    EXPECT_ERROR(BOB, WINDOW, ENOENT);

    // the window of the other client is as it was
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 1 && g_attachments == 1);

    EndSession(BOB);
    EndSession(ALICE);
    StopServer();
}

static void
TestSameIDs(void)
{
    StartServer();
    OpenSession(ALICE);
    OpenSession(BOB);
    CreateWindow(ALICE);
    CreateWindow(BOB);
    DrawFrame();
    CHECK(g_draws == 2 && g_attachments == 2);

    REQUEST(BOB, wm_surface_destroy_invocation, WINDOW);
    CHECK(CountEvents(EVENT_ERROR) == 0);
    REQUEST(BOB, wm_surface_commit_invocation, WINDOW);
    EXPECT_ERROR(BOB, WINDOW, ENOENT);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 1);

    EndSession(ALICE);
    EndSession(BOB);
    StopServer();
}

static void
TestOtherTypes(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);

    // every ID exists, but as another kind of object
    ExpectNothingFound(ALICE, BUFFER, POOL, WINDOW);
    ExpectNothingFound(ALICE, POOL, WINDOW, BUFFER);

    // the objects of the server are none of a client
    ExpectNothingFound(ALICE, g_screenID, g_screenID, g_screenID);
    REQUEST(ALICE, wm_screen_get_properties_invocation, WINDOW);
    EXPECT_ERROR(ALICE, WINDOW, ENOENT);
    REQUEST(ALICE, wm_pointer_grab_invocation, g_screenID, WINDOW);
    EXPECT_ERROR(ALICE, g_screenID, ENOENT);
    REQUEST(ALICE, wm_surface_move_invocation, WINDOW, WINDOW);
    EXPECT_ERROR(ALICE, WINDOW, ENOENT);

    DrawFrame();
    CHECK(g_draws == 1);
    EndSession(ALICE);
    StopServer();
}

static void
TestDestroyedObjects(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    DrawFrame();

    // the memory stays until the picture was read
    REQUEST(ALICE, wm_surface_set_buffer_invocation, WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    REQUEST(ALICE, wm_memory_pool_destroy_invocation, POOL);
    EXPECT_NO_ERROR();
    REQUEST(ALICE, wm_buffer_destroy_invocation, BUFFER);
    EXPECT_NO_ERROR();
    CHECK(g_attachments == 1);
    DrawFrame();
    CHECK(g_draws == 1 && g_attachments == 0);

    REQUEST(ALICE, wm_surface_destroy_invocation, WINDOW);
    EXPECT_NO_ERROR();
    ExpectNothingFound(ALICE, WINDOW, BUFFER, POOL);
    DrawFrame();
    CHECK(g_draws == 0 && g_attachments == 0 && g_textures == 0);

    // all IDs can be used again, also for another kind of object
    CreatePool(ALICE, WINDOW);
    CreateBuffer(ALICE, WINDOW, POOL);
    CreateSurface(ALICE, BUFFER);
    EndSession(ALICE);
    StopServer();
}

static void
TestIDs(void)
{
    static const struct { uint32_t ID; int Error; } refused[] = {
        { 0, EINVAL }, { 0x80000000U, EINVAL }, { 0x80000001U, EINVAL }, { UINT32_MAX, EINVAL },
        { POOL, EEXIST }, { BUFFER, EEXIST }, { WINDOW, EEXIST }
    };
    struct sys_grant_token token;

    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    token = CreateToken();
    for (size_t i = 0; i < COUNT_OF(refused); i++) {
        uint32_t id = refused[i].ID;

        REQUEST(ALICE, wm_memory_create_pool_invocation, id, &token);
        EXPECT_ERROR(ALICE, id, refused[i].Error);
        REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, id, 0, 1, 1, 4, WM_PIXEL_FORMAT_A8R8G8B8, 0);
        EXPECT_ERROR(ALICE, id, refused[i].Error);
        REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, id, 0, 0, 1, 1);
        EXPECT_ERROR(ALICE, id, refused[i].Error);
    }

    // the token was not used up, and the highest ID is a good one
    REQUEST(ALICE, wm_memory_create_pool_invocation, 0x7FFFFFFFU, &token);
    EXPECT_OBJECT(ALICE, 0x7FFFFFFFU, WM_OBJECT_TYPE_MEMORY_POOL);
    REQUEST(ALICE, wm_memory_create_pool_invocation, NOTHING, &token);
    EXPECT_ERROR(ALICE, NOTHING, ECANCELED);
    EndSession(ALICE);
    StopServer();
}

static void
TestNoSession(void)
{
    vioarr_session_t* session;

    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);

    // nobody is told, as the server does not know the sender
    REQUEST(BOB, wm_core_sync_invocation, 7);
    CHECK(g_eventCount == 0);
    REQUEST(BOB, wm_core_get_objects_invocation);
    CHECK(g_eventCount == 0);
    REQUEST(BOB, wm_surface_destroy_invocation, WINDOW);
    CHECK(g_eventCount == 0);
    REQUEST(BOB, wm_screen_set_scale_invocation, g_screenID, 2);
    CHECK(g_eventCount == 0);

    // two clients of one process have nothing in common
    g_principal = PRINCIPAL(ALICE);
    REQUEST(BOB, wm_core_get_objects_invocation);
    CHECK(g_eventCount == 0);

    // the number of the client is right, and the process is another one
    g_principal = PRINCIPAL(BOB);
    REQUEST(ALICE, wm_surface_destroy_invocation, WINDOW);
    CHECK(g_eventCount == 0);
    g_principal = 0;

    vioarr_state_lock();
    CHECK(vioarr_session_create(ALICE, PRINCIPAL(BOB), &session) == EEXIST);
    vioarr_state_unlock();

    DrawFrame();
    CHECK(g_draws == 1);
    EndSession(ALICE);
    StopServer();
}

static void
TestSessionEnds(void)
{
    StartServer();
    OpenSession(ALICE);
    OpenSession(BOB);
    CreateWindow(ALICE);
    CreateSurface(ALICE, CHILD);
    REQUEST(ALICE, wm_surface_set_buffer_invocation, CHILD, BUFFER);
    REQUEST(ALICE, wm_surface_commit_invocation, CHILD);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, CHILD, 5, 5);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    CreateWindow(BOB);
    DrawFrame();
    CHECK(g_draws == 3 && g_attachments == 2);

    EndSession(ALICE);
    DrawFrame();
    CHECK(g_draws == 1 && g_attachments == 1 && g_textures == 1);
    REQUEST(ALICE, wm_core_sync_invocation, 1);
    CHECK(g_eventCount == 0);

    // the same client can come back, and finds nothing of before
    OpenSession(ALICE);
    ExpectNothingFound(ALICE, WINDOW, BUFFER, POOL);
    EndSession(ALICE);
    EndSession(BOB);
    StopServer();
}

/** The client destroys what the draw job works with, and ends. */
static void*
LeaveThread(void* argument)
{
    struct gracht_message message = { .client = ALICE };

    (void)argument;
    wm_buffer_destroy_invocation(&message, BUFFER);
    wm_memory_pool_destroy_invocation(&message, POOL);
    EndSession(ALICE);
    return NULL;
}

/** Runs while the draw job copies the pixels of the window. */
static void
LeaveInUpload(void)
{
    pthread_t thread;

    // a request does not wait for the frame, or this would hang
    CHECK(pthread_create(&thread, NULL, LeaveThread, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
}

static void
TestLeavesInFrame(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    DrawFrame();
    CHECK(CountEvents(EVENT_RELEASE) == 1);

    // the pixels are still read, and nobody is told
    REQUEST(ALICE, wm_surface_set_buffer_invocation, WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_request_frame_invocation, WINDOW);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    g_onUpload = LeaveInUpload;
    DrawFrame();
    CHECK(g_draws == 1 && CountEvents(EVENT_RELEASE) == 0 && CountEvents(EVENT_FRAME) == 0);

    // the memory went with the upload, and not with the surface
    CHECK(g_attachments == 0);
    DrawFrame();
    CHECK(g_draws == 0 && g_textures == 0);
    StopServer();
}

static void
TestServerObjects(void)
{
    StartServer();
    OpenSession(ALICE);
    OpenSession(BOB);

    REQUEST(ALICE, wm_core_get_objects_invocation);
    EXPECT_OBJECT(ALICE, g_screenID, WM_OBJECT_TYPE_SCREEN);
    REQUEST(ALICE, wm_core_sync_invocation, 7);
    ExpectOne(__LINE__, EVENT_SYNC, ALICE, 7, 0);
    REQUEST(ALICE, wm_screen_get_modes_invocation, g_screenID);
    EXPECT_NO_ERROR();

    REQUEST(ALICE, wm_screen_set_scale_invocation, g_screenID, 2);
    EXPECT_ERROR(ALICE, g_screenID, EPERM);
    REQUEST(ALICE, wm_screen_set_transform_invocation, g_screenID, WM_TRANSFORM_ROTATE_90);
    EXPECT_ERROR(ALICE, g_screenID, EPERM);

    // every client hears of a device that comes and goes
    g_eventCount = 0;
    vioarr_state_lock();
    vioarr_input_register(5, VIOARR_INPUT_KEYBOARD);
    CHECK(g_eventCount == 2 && CountEvents(EVENT_OBJECT) == 2);
    CHECK(g_events[0].Client == ALICE && g_events[1].Client == BOB && g_events[0].ID == g_screenID + 1);
    vioarr_input_unregister(5);
    CHECK(g_eventCount == 4 && CountEvents(EVENT_DESTROY) == 2 && g_events[3].ID == g_screenID + 1);
    vioarr_state_unlock();

    EndSession(ALICE);
    EndSession(BOB);
    StopServer();
}

static void
TestSubsurfaces(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    for (uint32_t id = 10; id < 14; id++) {
        CreateSurface(ALICE, id);
        REQUEST(ALICE, wm_surface_set_buffer_invocation, id, BUFFER);
        REQUEST(ALICE, wm_surface_commit_invocation, id);
    }

    // window > 10 > 11, and nothing can be inside itself
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, WINDOW, 0, 0);
    EXPECT_ERROR(ALICE, WINDOW, EINVAL);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, 10, 0, 0);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, 10, 11, 0, 0);
    EXPECT_NO_ERROR();
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, 11, WINDOW, 0, 0);
    EXPECT_ERROR(ALICE, WINDOW, EINVAL);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, 12, 11, 0, 0);
    EXPECT_ERROR(ALICE, 11, EINVAL);

    // a refused surface stays a window: the window, 12 and 13 are drawn, 10 and 11 wait for a commit
    DrawFrame();
    CHECK(g_draws == 3);
    REQUEST(ALICE, wm_surface_commit_invocation, 10);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_draws == 5);

    // a child that was never committed goes before its parent
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, 13, 12, 0, 0);
    REQUEST(ALICE, wm_surface_destroy_invocation, 12);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 4);

    // a parent goes before its child, which is not drawn any more and can get another parent
    REQUEST(ALICE, wm_surface_destroy_invocation, 10);
    DrawFrame();
    CHECK(g_draws == 2);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, 11, 0, 0);
    EXPECT_NO_ERROR();
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_draws == 3);

    // the one in the middle of a list goes
    CreateSurface(ALICE, 10);
    REQUEST(ALICE, wm_surface_set_buffer_invocation, 10, BUFFER);
    REQUEST(ALICE, wm_surface_commit_invocation, 10);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, 10, 0, 0);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, 13, 0, 0);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    REQUEST(ALICE, wm_surface_destroy_invocation, 10);
    DrawFrame();
    CHECK(g_draws == 3);
    EndSession(ALICE);
    StopServer();
}

static void
TestSurfaceRequests(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    DrawFrame();

    REQUEST(ALICE, wm_surface_get_formats_invocation, WINDOW);
    CHECK(g_eventCount == 6 && CountEvents(EVENT_FORMAT) == 6);
    CHECK(g_events[0].Value == WM_PIXEL_FORMAT_A8R8G8B8 && g_events[1].Value == WM_PIXEL_FORMAT_X8R8G8B8);

    // an unknown buffer changes nothing, and none hides the window
    REQUEST(ALICE, wm_surface_set_buffer_invocation, WINDOW, NOTHING);
    EXPECT_ERROR(ALICE, NOTHING, ENOENT);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_draws == 1);
    REQUEST(ALICE, wm_surface_set_buffer_invocation, WINDOW, 0);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 0 && g_textures == 0);

    // the level of the cursor is not for a client
    REQUEST(ALICE, wm_surface_request_level_invocation, WINDOW, SURFACE_LEVELS - 1);
    EXPECT_ERROR(ALICE, WINDOW, ERANGE);
    REQUEST(ALICE, wm_surface_request_level_invocation, WINDOW, -1);
    EXPECT_ERROR(ALICE, WINDOW, ERANGE);
    REQUEST(ALICE, wm_surface_request_level_invocation, WINDOW, SURFACE_LEVELS - 2);
    EXPECT_NO_ERROR();

    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, NOTHING, 0, 0, 0, 5);
    EXPECT_ERROR(ALICE, NOTHING, EINVAL);
    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, NOTHING, 0, 0, 5, -5);
    EXPECT_ERROR(ALICE, NOTHING, EINVAL);
    REQUEST(ALICE, wm_screen_create_surface_invocation, NOTHING, NOTHING, 0, 0, 5, 5);
    EXPECT_ERROR(ALICE, NOTHING, ENOENT);
    REQUEST(ALICE, wm_surface_resize_subsurface_invocation, WINDOW, 0, 5);
    EXPECT_ERROR(ALICE, WINDOW, EINVAL);
    REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, NOTHING, 0, 16, 16, 60, WM_PIXEL_FORMAT_A8R8G8B8, 0);
    EXPECT_ERROR(ALICE, NOTHING, EINVAL);

    // places at the limits
    REQUEST(ALICE, wm_surface_set_buffer_invocation, WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_resize_subsurface_invocation, WINDOW, INT_MAX, INT_MAX);
    REQUEST(ALICE, wm_surface_set_drop_shadow_invocation, WINDOW, INT_MAX, INT_MAX, INT_MAX, INT_MAX);
    REQUEST(ALICE, wm_surface_move_subsurface_invocation, WINDOW, 5, 5);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_draws == 1);
    EndSession(ALICE);
    StopServer();
}

/** Returns whether the window of the client takes input at this place in it. */
static int
TakesInput(int x, int y)
{
    vioarr_session_t* session;
    int               result;

    vioarr_state_lock();
    session = vioarr_session_find(ALICE, PRINCIPAL(ALICE));
    result = vioarr_surface_supports_input(vioarr_objects_find(session, WINDOW, WM_OBJECT_TYPE_SURFACE), x, y);
    vioarr_state_unlock();
    return result;
}

static void
TestSurfaceRegions(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);

    // a shadow to the right and below keeps its place, which the window has at 10, 10
    REQUEST(ALICE, wm_surface_set_drop_shadow_invocation, WINDOW, 7, 9, 30, 20);
    REQUEST(ALICE, wm_surface_set_input_region_invocation, WINDOW, 40, 50, 10, 5);
    DrawFrame();
    CHECK(g_shadows == 0 && !TakesInput(40, 50));
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_shadows == 1 && g_lastShadow.x == 17 && g_lastShadow.y == 19);
    CHECK(g_lastShadow.width == 130 && g_lastShadow.height == 100);
    CHECK(TakesInput(40, 50) && TakesInput(49, 54) && !TakesInput(0, 0) && !TakesInput(50, 50));

    // the next one takes its place, and nothing of the first is left
    REQUEST(ALICE, wm_surface_set_drop_shadow_invocation, WINDOW, -4, -5, -30, -20);
    REQUEST(ALICE, wm_surface_set_input_region_invocation, WINDOW, 1, 2, 3, 4);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_shadows == 1 && g_lastShadow.x == 6 && g_lastShadow.y == 5);
    CHECK(g_lastShadow.width == 100 && g_lastShadow.height == 80);
    CHECK(TakesInput(1, 2) && !TakesInput(40, 50));

    // a shadow with neither a place nor a size is none
    REQUEST(ALICE, wm_surface_set_drop_shadow_invocation, WINDOW, 0, 0, 0, 0);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    DrawFrame();
    CHECK(g_shadows == 0 && g_draws == 1);
    EndSession(ALICE);
    StopServer();
}

static void
TestMaximize(void)
{
    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);

    // the second request must not take the size of the screen as the one to go back to
    for (int i = 0; i < 2; i++) {
        REQUEST(ALICE, wm_surface_request_fullscreen_mode_invocation, WINDOW, WM_FULLSCREEN_MODE_FULL);
        ExpectOne(__LINE__, EVENT_RESIZE, ALICE, WINDOW, SCREEN_WIDTH * 10000 + SCREEN_HEIGHT);
    }
    REQUEST(ALICE, wm_surface_move_subsurface_invocation, WINDOW, 30, 30);
    CHECK(vioarr_region_x(g_screen.Region) == 0 && vioarr_region_width(g_screen.Region) == SCREEN_WIDTH);
    REQUEST(ALICE, wm_surface_request_fullscreen_mode_invocation, WINDOW, WM_FULLSCREEN_MODE_EXIT);
    ExpectOne(__LINE__, EVENT_RESIZE, ALICE, WINDOW, 100 * 10000 + 80);
    REQUEST(ALICE, wm_surface_request_fullscreen_mode_invocation, WINDOW, (enum wm_fullscreen_mode)7);
    EXPECT_ERROR(ALICE, WINDOW, EINVAL);

    REQUEST(ALICE, wm_surface_request_fullscreen_mode_invocation, WINDOW, WM_FULLSCREEN_MODE_NORMAL);
    REQUEST(ALICE, wm_surface_request_fullscreen_mode_invocation, WINDOW, WM_FULLSCREEN_MODE_NORMAL);
    EndSession(ALICE);
    StopServer();
}

static void
TestInputDevices(void)
{
    // the IDs that follow the one of the screen
    uint32_t pointer = 0x80000001U;
    uint32_t keyboard = 0x80000002U;

    StartServer();
    OpenSession(ALICE);
    CreateWindow(ALICE);
    CreateSurface(ALICE, CHILD);
    REQUEST(ALICE, wm_surface_set_buffer_invocation, CHILD, BUFFER);
    REQUEST(ALICE, wm_surface_commit_invocation, CHILD);
    vioarr_state_lock();
    vioarr_input_register(5, VIOARR_INPUT_POINTER);
    vioarr_input_register(6, VIOARR_INPUT_KEYBOARD);
    vioarr_state_unlock();

    // a pointer is no keyboard
    REQUEST(ALICE, wm_keyboard_hook_invocation, pointer, WINDOW);
    EXPECT_ERROR(ALICE, pointer, ENOENT);
    REQUEST(ALICE, wm_pointer_grab_invocation, keyboard, WINDOW);
    EXPECT_ERROR(ALICE, keyboard, ENOENT);

    // the picture of the pointer and a hook go with their surface
    REQUEST(ALICE, wm_pointer_set_surface_invocation, pointer, CHILD, 0, 0);
    REQUEST(ALICE, wm_keyboard_hook_invocation, keyboard, CHILD);
    REQUEST(ALICE, wm_keyboard_hook_invocation, keyboard, WINDOW);
    REQUEST(ALICE, wm_keyboard_unhook_invocation, keyboard, WINDOW);
    EXPECT_NO_ERROR();
    DrawFrame();
    REQUEST(ALICE, wm_surface_destroy_invocation, CHILD);
    DrawFrame();
    vioarr_state_lock();
    vioarr_input_axis_event(5, 3, 3);
    vioarr_input_button_event(6, 0, 0, 1);
    vioarr_state_unlock();

    // a device goes with a hook that is left
    REQUEST(ALICE, wm_keyboard_hook_invocation, keyboard, WINDOW);
    vioarr_state_lock();
    vioarr_input_unregister(6);
    vioarr_input_unregister(5);
    vioarr_state_unlock();
    REQUEST(ALICE, wm_keyboard_hook_invocation, keyboard, WINDOW);
    EXPECT_ERROR(ALICE, keyboard, ENOENT);
    EndSession(ALICE);
    StopServer();
}

static void
TestNoMemory(void)
{
    struct sys_grant_token token;
    vioarr_session_t*      session;

    StartServer();
    vioarr_state_lock();
    g_allocations = 0;
    CHECK(vioarr_session_create(ALICE, PRINCIPAL(ALICE), &session) == ENOMEM);
    CHECK(vioarr_objects_create_server_object(&g_screen, WM_OBJECT_TYPE_SCREEN) == 0);
    g_allocations = -1;
    vioarr_state_unlock();
    OpenSession(ALICE);
    CreateWindow(ALICE);

    // the object was made and can not be kept
    token = CreateToken();
    g_allocations = 0;
    REQUEST(ALICE, wm_memory_create_pool_invocation, 10, &token);
    EXPECT_ERROR(ALICE, 10, ENOMEM);
    CHECK(g_attachments == 1);
    REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, 10, 0, 1, 1, 4, WM_PIXEL_FORMAT_A8R8G8B8, 0);
    EXPECT_ERROR(ALICE, 10, ENOMEM);
    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, 10, 0, 0, 1, 1);
    EXPECT_ERROR(ALICE, 10, ENOMEM);
    g_allocations = -1;
    EndSession(ALICE);
    StopServer();
}

#define ROUNDS 400

/** A client that makes and destroys its window over and over. */
static void*
ClientThread(void* argument)
{
    int client = *(int*)argument;

    for (int round = 0; round < ROUNDS; round++) {
        struct gracht_message message = { .client = client };

        wm_memory_pool_create_buffer_invocation(&message, POOL, BUFFER, 0, 16, 16, 64, WM_PIXEL_FORMAT_A8R8G8B8, 0);
        wm_screen_create_surface_invocation(&message, g_screenID, WINDOW, -1, -1, 100, 80);
        wm_screen_create_surface_invocation(&message, g_screenID, CHILD, -1, -1, 10, 10);
        wm_surface_set_buffer_invocation(&message, CHILD, BUFFER);
        wm_surface_commit_invocation(&message, CHILD);
        wm_surface_add_subsurface_invocation(&message, WINDOW, CHILD, 1, 1);
        wm_surface_set_buffer_invocation(&message, WINDOW, BUFFER);
        wm_surface_invalidate_invocation(&message, WINDOW, 1, 1, 2, 2);
        wm_surface_request_frame_invocation(&message, WINDOW);
        wm_surface_commit_invocation(&message, WINDOW);
        wm_surface_request_level_invocation(&message, WINDOW, round % 3);
        wm_core_sync_invocation(&message, (uint32_t)round);
        wm_buffer_destroy_invocation(&message, BUFFER);
        wm_surface_destroy_invocation(&message, round % 2 ? WINDOW : CHILD);
        wm_surface_destroy_invocation(&message, round % 2 ? CHILD : WINDOW);
        CHECK(g_locksHeld == 0);
    }
    return NULL;
}

/** Two clients and the draw job at the same time. The sanitizers see a place without the lock. */
static void
TestThreads(void)
{
    int       clients[] = { ALICE, BOB };
    pthread_t threads[2];

    StartServer();
    for (int i = 0; i < 2; i++) {
        OpenSession(clients[i]);
        CreatePool(clients[i], POOL);
    }

    g_dropEvents = 1;
    for (int i = 0; i < 2; i++) {
        CHECK(pthread_create(&threads[i], NULL, ClientThread, &clients[i]) == 0);
    }
    for (int round = 0; round < ROUNDS; round++) {
        vioarr_renderer_render(g_renderer);
        vioarr_renderer_end_frame(g_renderer, round % 5 ? VIOARR_SHOW_OK : VIOARR_SHOW_FAILED);
    }
    for (int i = 0; i < 2; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }

    // the requests that no frame has seen yet
    vioarr_renderer_render(g_renderer);
    vioarr_renderer_end_frame(g_renderer, VIOARR_SHOW_OK);
    g_dropEvents = 0;
    DrawFrame();
    CHECK(g_draws == 0 && g_textures == 0);
    EndSession(ALICE);
    EndSession(BOB);
    StopServer();
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "foreign-objects", TestForeignObjects },
    { "same-ids", TestSameIDs },
    { "other-types", TestOtherTypes },
    { "destroyed-objects", TestDestroyedObjects },
    { "ids", TestIDs },
    { "no-session", TestNoSession },
    { "session-ends", TestSessionEnds },
    { "leaves-in-a-frame", TestLeavesInFrame },
    { "server-objects", TestServerObjects },
    { "subsurfaces", TestSubsurfaces },
    { "surface-requests", TestSurfaceRequests },
    { "surface-regions", TestSurfaceRegions },
    { "maximize", TestMaximize },
    { "input-devices", TestInputDevices },
    { "no-memory", TestNoMemory },
    { "threads", TestThreads }
};

int
main(int argc, char** argv)
{
    for (size_t i = 0; i < COUNT_OF(g_cases); i++) {
        if (argc < 2) {
            printf("%s\n", g_cases[i].Name);
        }
        else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return EXIT_SUCCESS;
        }
    }
    if (argc < 2) {
        return EXIT_SUCCESS;
    }
    Fail("there is no case %s", argv[1]);
}
