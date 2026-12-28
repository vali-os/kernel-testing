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
 * What the tests of the requests to the Vioarr server have in common. The handlers, the sessions, the
 * surfaces, the buffers, the pools, the window list, the renderer and the state lock are the real
 * files. This file stands in for shared memory, the canvas, the screen, the engine and gracht:
 *
 * - A request is a direct call of its handler. The sender is the client and the process that the case
 *   sets, as the kernel would name it.
 * - The events are kept in a list. An event that is sent without the state lock is a failure.
 * - A texture is an array of pixels. An upload is refused for the same reasons as in the real canvas.
 *   A call of the canvas with the state lock held is a failure.
 * - Each pool has a mapping of the shared memory of its own. It goes with the pool, and a test can make
 *   it unreadable before that. A read of it then ends the test.
 * - client_test.c has real clients (REAL_CLIENTS). It takes only the canvas and the screen from here, and has
 *   the shared memory, the engine and gracht itself.
 */

#ifndef __REQUESTS_HOST_H__
#define __REQUESTS_HOST_H__

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <threads.h>
#include <unistd.h>

#include <os/convert/grants.h>
#include <os/shm.h>

#include "vioarr_buffer.h"
#include "vioarr_canvas.h"
#include "vioarr_engine.h"
#include "vioarr_input.h"
#include "vioarr_manager.h"
#include "vioarr_memory.h"
#include "vioarr_objects.h"
#include "vioarr_region.h"
#include "vioarr_renderer.h"
#include "vioarr_screen.h"
#include "vioarr_state.h"
#include "vioarr_surface.h"
#include "../vioarr_request.h"
#include "wm_buffer_service_server.h"
#include "wm_core_service_server.h"
#include "wm_keyboard_service_server.h"
#include "wm_memory_pool_service_server.h"
#include "wm_memory_service_server.h"
#include "wm_pointer_service_server.h"
#include "wm_screen_service_server.h"
#include "wm_surface_service_server.h"
#include "token_host.h"

#define COUNT_OF(array) (sizeof(array) / sizeof((array)[0]))

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            Fail("line %i: %s", __LINE__, #condition); \
        } \
    } while (0)

#define MEMORY_ID     100
#define MEMORY_SIZE   (4 * HOST_PAGE_SIZE)
#ifndef SCREEN_WIDTH
#define SCREEN_WIDTH  640
#define SCREEN_HEIGHT 480
#endif
#define MOST_EVENTS   256
#define MOST_VIEWS    256

// A token can name as much as this. The file has no memory behind the pages that nobody touches.
#define FILE_SIZE     (1024U * 1024U * 1024U)

// The most pixels of a picture in each direction.
#define LARGEST_PICTURE 16384

// The two clients, and the process of each.
#define ALICE         70001
#define BOB           70002
#ifndef PRINCIPAL
#define PRINCIPAL(client) (0x100000000ULL + (uint64_t)(client))
#endif

// The IDs that both clients use for their objects.
enum {
    POOL = 1,
    BUFFER,
    WINDOW,
    CHILD,
    NOTHING = 99
};

struct vioarr_canvas {
    int Unused;
};

struct vioarr_texture {
    int                  Width;
    int                  Height;
    enum wm_pixel_format Format;
    unsigned int         Flags;
    uint32_t             Pixels[];
};

struct vioarr_screen {
    vioarr_region_t* Region;
};

enum EventKind {
    EVENT_SYNC,
    EVENT_ERROR,
    EVENT_OBJECT,
    EVENT_DESTROY,
    EVENT_FORMAT,
    EVENT_RESIZE,
    EVENT_RELEASE,
    EVENT_FRAME,
    EVENT_OTHER
};

struct Event {
    enum EventKind Kind;
    int            Client;
    uint32_t       ID;
    int            Value;
};

static struct vioarr_canvas g_canvas;
static struct vioarr_screen g_screen;
static vioarr_renderer_t*   g_renderer;
static uint32_t             g_screenID;
static struct Event         g_events[MOST_EVENTS];
static int                  g_eventCount;
static int                  g_dropEvents; // a case with threads only wants the calls
static int                  g_attachments;
static int                  g_draws;
static int                  g_textures;
static int                  g_allocations = -1; // how many calls of malloc still succeed, or all
static uint8_t*             g_memory; // as the client sees it
static int                  g_memoryFile;
static struct View {
    void*  Address;
    size_t Length;
}                           g_views[MOST_VIEWS]; // as the server sees it, one for each pool
static pthread_mutex_t      g_viewsLock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t             g_principal; // the process of the sender, or 0 for the one of the client
static __thread int         g_locksHeld;

typedef void (*Hook_t)(void);

static Hook_t            g_onUpload; // runs once, before the next upload reads its pixels
static int               g_textureFails;
static int               g_uploadFails;
static int               g_texturesMade;
static int               g_uploads;
static int               g_shadows;
static vioarr_rect_t     g_lastShadow;
static vioarr_rect_t     g_lastUpload;
static vioarr_texture_t* g_drawn;             // the last one of the frame
static int               g_attachmentsAtDraw; // how many pools were there when the first surface was drawn
static int               g_redraws;
static int               g_engineEnded;     // the screen is gone, and the renderer with it
static int               g_protectReleased; // the server may not read the memory after a release

static void
Fail(const char* format, ...)
{
    va_list arguments;

    printf("FAIL ");
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
    fflush(stdout);
    _Exit(EXIT_FAILURE);
}

// The runners rename these in the files of the server.

int
server_log(FILE* stream, const char* format, ...)
{
#ifdef REAL_SESSIONS
    char    line[256];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    NoteLine(line);
#endif
    (void)stream; (void)format;
    return 0;
}

static int
CanAllocate(void)
{
    if (g_allocations > 0) {
        g_allocations--;
        return 1;
    }
    return g_allocations != 0;
}

void* server_malloc(size_t size) { return CanAllocate() ? malloc(size) : NULL; }
void* server_calloc(size_t count, size_t size) { return CanAllocate() ? calloc(count, size) : NULL; }
void* server_realloc(void* old, size_t size) { return CanAllocate() ? realloc(old, size) : NULL; }

// ThreadSanitizer knows the locks of pthread and not those of C11. They are the same in glibc.
int plain_lock(mtx_t* mutex) { return pthread_mutex_lock((pthread_mutex_t*)mutex) == 0 ? thrd_success : thrd_error; }
int plain_unlock(mtx_t* mutex) { return pthread_mutex_unlock((pthread_mutex_t*)mutex) == 0 ? thrd_success : thrd_error; }

int
tracked_lock(mtx_t* mutex)
{
    int status = plain_lock(mutex);
    g_locksHeld++;
    return status;
}

int
tracked_unlock(mtx_t* mutex)
{
    g_locksHeld--;
    return plain_unlock(mutex);
}

#ifndef REAL_CLIENTS
// ---------------------------------------------------------------------------------------------
// Shared memory

static void
ChangeView(void* from, void* to, size_t length)
{
    pthread_mutex_lock(&g_viewsLock);
    for (int i = 0; i < MOST_VIEWS; i++) {
        if (g_views[i].Address == from) {
            g_views[i] = (struct View) { to, length };
            pthread_mutex_unlock(&g_viewsLock);
            return;
        }
    }
    Fail("there is no place for a mapping of the server");
}

static void AddView(void* view, size_t length) { ChangeView(NULL, view, length); }
static void RemoveView(void* view) { ChangeView(view, NULL, 0); }

/** Lets the server read the memory, or not. The client always can, as it has a mapping of its own. */
static void
AllowReads(int allowed)
{
    pthread_mutex_lock(&g_viewsLock);
    for (int i = 0; i < MOST_VIEWS; i++) {
        if (g_views[i].Address != NULL) {
            CHECK(mprotect(g_views[i].Address, g_views[i].Length, allowed ? PROT_READ : PROT_NONE) == 0);
        }
    }
    pthread_mutex_unlock(&g_viewsLock);
}

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handleOut)
{
    SHMHandle_t* handle;
    uuid_t       memory;
    oserr_t      status = HostTokenImport(token, &memory);

    if (status != OS_EOK) {
        return status;
    }
    CHECK(memory == MEMORY_ID);
    handle = calloc(1, sizeof(*handle));
    CHECK(handle != NULL);
    handle->Length = token->Options.Data.SHM.Length;
    *handleOut = (OSHandle_t) { .ID = 200, .Type = OSHANDLE_SHM, .Payload = handle };
    g_attachments++;
    return OS_EOK;
}

oserr_t
SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int flags)
{
    SHMHandle_t* attachment = handle->Payload;

    // buffer_test.c checks the rules of a mapping
    CHECK(offset == 0 && length == attachment->Length && flags == (SHM_ACCESS_READ | SHM_ACCESS_COMMIT));
    attachment->Buffer = mmap(NULL, length, PROT_READ, MAP_SHARED, g_memoryFile, 0);
    CHECK(attachment->Buffer != MAP_FAILED);
    AddView(attachment->Buffer, length);
    return OS_EOK;
}

void*
SHMBuffer(OSHandle_t* handle)
{
    return ((SHMHandle_t*)handle->Payload)->Buffer;
}

size_t
SHMBufferLength(OSHandle_t* handle)
{
    return ((SHMHandle_t*)handle->Payload)->Length;
}

oserr_t
SHMRelease(OSHandle_t* handle)
{
    SHMHandle_t* attachment = handle->Payload;

    // a late read ends the test here
    if (attachment->Buffer != NULL) {
        RemoveView(attachment->Buffer);
        CHECK(munmap(attachment->Buffer, attachment->Length) == 0);
    }
    free(attachment);
    __atomic_fetch_sub(&g_attachments, 1, __ATOMIC_SEQ_CST);
    return OS_EOK;
}

int
OsErrToErrNoCode(oserr_t status)
{
    return status == OS_ECANCELLED ? ECANCELED : EINVAL;
}

/** Makes the token of a client for the first part of the memory. */
static struct sys_grant_token
CreateTokenOfSize(uint32_t size)
{
    GrantTokenOptions_t    options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID,
        .Scope = GrantTokenScopeRead,
        .Data.SHM.Length = size,
        .Flags = GrantTokenFlagsSingleUse
    };
    GrantToken_t           token;
    struct sys_grant_token wireToken;

    CHECK(HostTokenCreate(MEMORY_ID, FILE_SIZE, &options, &token) == OS_EOK);
    CHECK(__ToSysGrantToken(&token, &wireToken) == OS_EOK);
    return wireToken;
}

static struct sys_grant_token
CreateToken(void)
{
    return CreateTokenOfSize(MEMORY_SIZE);
}

#endif //!REAL_CLIENTS

// ---------------------------------------------------------------------------------------------
// The canvas, the screen and the engine

vioarr_canvas_t* vioarr_canvas_create(void) { return &g_canvas; }
void vioarr_canvas_destroy(vioarr_canvas_t* canvas) { (void)canvas; }

void
vioarr_canvas_begin_frame(vioarr_canvas_t* canvas, int framebufferWidth, int framebufferHeight, int screenWidth,
    int screenHeight)
{
    (void)canvas; (void)framebufferWidth; (void)framebufferHeight; (void)screenWidth; (void)screenHeight;
    CHECK(g_locksHeld == 0);
}

int
vioarr_canvas_end_frame(vioarr_canvas_t* canvas)
{
    (void)canvas;
    CHECK(g_locksHeld == 0);
    return 0;
}

void
vioarr_canvas_draw_texture(vioarr_canvas_t* canvas, vioarr_texture_t* texture, const vioarr_rect_t* target, float alpha)
{
    (void)canvas; (void)target; (void)alpha;
    CHECK(texture != NULL && g_locksHeld == 0);
#ifdef REAL_CLIENTS
    ComposeTexture(texture, target);
#endif
    g_draws++;
    g_drawn = texture;
    if (g_draws == 1) {
        g_attachmentsAtDraw = g_attachments;
    }
}

void
vioarr_canvas_draw_shadow(vioarr_canvas_t* canvas, const vioarr_rect_t* window, const vioarr_rect_t* area, float radius)
{
    (void)canvas; (void)window; (void)radius;
    g_shadows++;
    g_lastShadow = *area;
}

vioarr_texture_t*
vioarr_texture_create(vioarr_canvas_t* canvas, int width, int height, enum wm_pixel_format format, unsigned int flags)
{
    vioarr_texture_t* texture;

    (void)canvas;
    CHECK(g_locksHeld == 0 && width > 0 && height > 0);
    if (g_textureFails) {
        return NULL;
    }
    texture = calloc(1, sizeof(*texture) + (size_t)width * (size_t)height * 4);
    CHECK(texture != NULL);
    texture->Width = width;
    texture->Height = height;
    texture->Format = format;
    texture->Flags = flags;
    g_textures++;
    g_texturesMade++;
    return texture;
}

/** Copies the pixels as GL does, and refuses what the real canvas refuses. */
int
vioarr_texture_update(vioarr_texture_t* texture, const vioarr_rect_t* rectangle, const void* pixels, int stride)
{
    Hook_t hook = g_onUpload;

    CHECK(texture != NULL && g_locksHeld == 0);
    g_onUpload = NULL;
    if (hook != NULL) {
        hook();
    }
    if (rectangle->x < 0 || rectangle->y < 0 || rectangle->width <= 0 || rectangle->height <= 0 ||
        rectangle->x > texture->Width - rectangle->width || rectangle->y > texture->Height - rectangle->height ||
        stride % 4 != 0 || stride / 4 < texture->Width) {
        Fail("an upload of %i, %i, %i x %i with the stride %i into %i x %i", rectangle->x, rectangle->y,
            rectangle->width, rectangle->height, stride, texture->Width, texture->Height);
    }

    g_uploads++;
    g_lastUpload = *rectangle;
    for (int y = rectangle->y; y < rectangle->y + rectangle->height; y++) {
        memcpy(&texture->Pixels[y * texture->Width + rectangle->x],
            (const uint8_t*)pixels + (size_t)y * (size_t)stride + (size_t)rectangle->x * 4,
            (size_t)rectangle->width * 4);
    }
    return g_uploadFails ? -1 : 0;
}

void
vioarr_texture_destroy(vioarr_canvas_t* canvas, vioarr_texture_t* texture)
{
    (void)canvas;
    CHECK(texture != NULL && g_locksHeld == 0);
    g_textures--;
    free(texture);
}

int vioarr_canvas_largest_texture(vioarr_canvas_t* canvas) { (void)canvas; return LARGEST_PICTURE; }

vioarr_region_t*  vioarr_screen_region(vioarr_screen_t* screen) { return screen->Region; }
int               vioarr_screen_scale(vioarr_screen_t* screen) { (void)screen; return 1; }
enum wm_transform vioarr_screen_transform(vioarr_screen_t* screen) { (void)screen; return WM_TRANSFORM_NO_TRANSFORM; }

int vioarr_engine_x_minimum(void) { return 0; }
int vioarr_engine_y_minimum(void) { return 0; }
int vioarr_engine_x_maximum(void) { return SCREEN_WIDTH; }
int vioarr_engine_y_maximum(void) { return SCREEN_HEIGHT; }
int vioarr_engine_largest_picture(void) { return LARGEST_PICTURE; }

#ifndef REAL_CLIENTS
int
vioarr_screen_publish_modes(vioarr_screen_t* screen, int client)
{
    CHECK(screen == &g_screen && client == ALICE);
    return 0;
}

void vioarr_engine_request_redraw(void) { __atomic_fetch_add(&g_redraws, 1, __ATOMIC_SEQ_CST); }

int
vioarr_engine_queue_cleanup(vioarr_surface_t* surface)
{
    CHECK(g_locksHeld == 1);
    if (g_engineEnded) {
        return -1;
    }
    vioarr_renderer_queue_cleanup(g_renderer, surface);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// gracht

gracht_server_t* vioarr_get_server_handle(void) { return NULL; }

#ifndef REAL_SESSIONS
/** The real one asks the kernel. The rest of the message is never looked at. */
vioarr_session_t*
vioarr_request_find_session(struct gracht_message* message)
{
    CHECK(g_locksHeld == 1);
    return vioarr_session_find(message->client, g_principal ? g_principal : PRINCIPAL(message->client));
}

/** The sessions of these tests have no token. */
void vioarr_request_end_token(vioarr_session_t* session) { (void)session; }

#define MESSAGE_OF(sender) { .client = (sender) }
#endif

static int
Send(enum EventKind kind, int client, uint32_t id, int value)
{
    CHECK(g_locksHeld == 1);
#ifdef REAL_SESSIONS
    CHECK(IsRegistered(client));
#endif
    if (g_dropEvents) {
        return 0;
    }
    CHECK(g_eventCount < MOST_EVENTS);
    g_events[g_eventCount++] = (struct Event) { kind, client, id, value };
    if (kind == EVENT_RELEASE && g_protectReleased) {
        AllowReads(0);
    }
    return 0;
}

int wm_core_event_sync_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t serial)
{ (void)server; return Send(EVENT_SYNC, client, serial, 0); }
int wm_core_event_error_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const int error, const char* text)
{ (void)server; CHECK(text != NULL && text[0] != '\0'); return Send(EVENT_ERROR, client, id, error); }
int wm_core_event_object_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const enum wm_object_type type)
{ (void)server; return Send(EVENT_OBJECT, client, id, (int)type); }
int wm_core_event_destroy_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id)
{ (void)server; return Send(EVENT_DESTROY, client, id, 0); }
int wm_surface_event_format_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const enum wm_pixel_format format)
{ (void)server; return Send(EVENT_FORMAT, client, id, (int)format); }
int wm_surface_event_resize_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const int width, const int height, const enum wm_surface_edge edges)
{ (void)server; (void)edges; return Send(EVENT_RESIZE, client, id, (int)((unsigned int)width * 10000U + (unsigned int)height)); }

int wm_surface_event_frame_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id)
{ (void)server; return Send(EVENT_FRAME, client, id, 0); }
int wm_surface_event_focus_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const uint8_t focus)
{ (void)server; return Send(EVENT_OTHER, client, id, focus); }
int wm_buffer_event_release_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id)
{ (void)server; return Send(EVENT_RELEASE, client, id, 0); }
int wm_screen_event_properties_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const int x, const int y, const enum wm_transform transform, const int scale)
{ (void)server; (void)x; (void)y; (void)transform; (void)scale; return Send(EVENT_OTHER, client, id, 0); }
int wm_pointer_event_enter_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const uint32_t surface, const int x, const int y)
{ (void)server; (void)surface; (void)x; (void)y; return Send(EVENT_OTHER, client, id, 0); }
int wm_pointer_event_leave_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const uint32_t surface)
{ (void)server; (void)surface; return Send(EVENT_OTHER, client, id, 0); }
int wm_pointer_event_move_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const uint32_t surface, const int x, const int y)
{ (void)server; (void)surface; (void)x; (void)y; return Send(EVENT_OTHER, client, id, 0); }
int wm_pointer_event_click_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id, const uint32_t surface, const enum wm_pointer_button button, const uint8_t pressed)
{ (void)server; (void)surface; (void)button; (void)pressed; return Send(EVENT_OTHER, client, id, 0); }
int wm_keyboard_event_key_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t surface, const uint32_t code, const uint16_t modifiers, const uint8_t pressed)
{ (void)server; (void)code; (void)modifiers; (void)pressed; return Send(EVENT_OTHER, client, surface, 0); }

// ---------------------------------------------------------------------------------------------
// What the cases have in common

/** Makes a request. A handler gives the lock back in every case. */
#define REQUEST(sender, handler, ...) \
    do { \
        struct gracht_message message = MESSAGE_OF(sender); \
        g_eventCount = 0; \
        handler(&message, ##__VA_ARGS__); \
        CHECK(g_locksHeld == 0); \
    } while (0)

static int
CountEvents(enum EventKind kind)
{
    int count = 0;

    for (int i = 0; i < g_eventCount; i++) {
        count += g_events[i].Kind == kind;
    }
    return count;
}

/** The request must have failed with one error, which goes to its sender. */
#define EXPECT_ERROR(client, id, error) ExpectOne(__LINE__, EVENT_ERROR, client, id, error)

/** The request must have made one object. */
#define EXPECT_OBJECT(client, id, type) ExpectOne(__LINE__, EVENT_OBJECT, client, id, type)

static void
ExpectOne(int line, enum EventKind kind, int client, uint32_t id, int value)
{
    struct Event* event = &g_events[0];

    if (g_eventCount != 1 || event->Kind != kind || event->Client != client || event->ID != id || event->Value != value) {
        Fail("line %i: there are %i events, the first is of kind %i for client %i, object %u, with %i", line, g_eventCount,
            (int)event->Kind, event->Client, event->ID, event->Value);
    }
}

#define EXPECT_NO_ERROR() CHECK(CountEvents(EVENT_ERROR) == 0)

/** Draws a frame, and says what the screen did with it. */
static void
DrawFrameWith(enum vioarr_show_result result)
{
    g_eventCount = 0;
    g_draws = 0;
    g_uploads = 0;
    g_shadows = 0;
    g_drawn = NULL;
    vioarr_renderer_render(g_renderer);
    vioarr_renderer_end_frame(g_renderer, result);
    CHECK(g_locksHeld == 0);
}

static void
DrawFrame(void)
{
    DrawFrameWith(VIOARR_SHOW_OK);
}

static void
StartServer(void)
{
    g_memoryFile = memfd_create("vioarr-test", 0);
    CHECK(g_memoryFile >= 0 && ftruncate(g_memoryFile, FILE_SIZE) == 0);
    g_memory = mmap(NULL, MEMORY_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_memoryFile, 0);
    CHECK(g_memory != MAP_FAILED);
    g_screen.Region = vioarr_region_create();
    CHECK(g_screen.Region != NULL);
    vioarr_region_add(g_screen.Region, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    CHECK(vioarr_state_initialize() == 0);
    vioarr_manager_initialize();
    g_renderer = vioarr_renderer_create(&g_screen, SCREEN_WIDTH, SCREEN_HEIGHT);
    CHECK(g_renderer != NULL);

    vioarr_state_lock();
    g_screenID = vioarr_objects_create_server_object(&g_screen, WM_OBJECT_TYPE_SCREEN);
    vioarr_state_unlock();
    CHECK(g_screenID == 0x80000000U);
}

/** The engine ends, by itself or because the server stops. */
static void
EndEngine(void)
{
    vioarr_state_lock();
    vioarr_objects_remove_server_object(g_screenID);
    vioarr_state_unlock();
    vioarr_renderer_destroy(g_renderer);
    g_engineEnded = 1;
}

/** Nothing may be left, which the leak check sees as well. */
static void
StopServer(void)
{
    if (!g_engineEnded) {
        DrawFrame();
        EndEngine();
    }
    g_engineEnded = 0;
    CHECK(g_attachments == 0 && g_textures == 0);
    free(g_screen.Region);
    CHECK(munmap(g_memory, MEMORY_SIZE) == 0 && close(g_memoryFile) == 0);
    g_renderer = NULL;
    g_memory = NULL;
    memset(g_events, 0, sizeof(g_events));
}

static void
OpenSession(int client)
{
    vioarr_session_t* session;

    vioarr_state_lock();
    CHECK(vioarr_session_create(client, PRINCIPAL(client), &session) == 0);
    CHECK(vioarr_session_client(session) == client);
    vioarr_state_unlock();
}

static void
EndSession(int client)
{
    vioarr_session_t* session;

    vioarr_state_lock();
    session = vioarr_session_find(client, PRINCIPAL(client));
    CHECK(session != NULL);
    vioarr_session_destroy(session);
    CHECK(vioarr_session_find(client, PRINCIPAL(client)) == NULL);
    vioarr_state_unlock();
}

static void
CreatePool(int client, uint32_t id)
{
    struct sys_grant_token token = CreateToken();

    REQUEST(client, wm_memory_create_pool_invocation, id, &token);
    EXPECT_OBJECT(client, id, WM_OBJECT_TYPE_MEMORY_POOL);
}

static void
CreateBuffer(int client, uint32_t pool, uint32_t id)
{
    REQUEST(client, wm_memory_pool_create_buffer_invocation, pool, id, 0, 16, 16, 64, WM_PIXEL_FORMAT_A8R8G8B8, 0);
    EXPECT_OBJECT(client, id, WM_OBJECT_TYPE_BUFFER);
}

static void
CreateSurface(int client, uint32_t id)
{
    REQUEST(client, wm_screen_create_surface_invocation, g_screenID, id, 10, 10, 100, 80);
    EXPECT_OBJECT(client, id, WM_OBJECT_TYPE_SURFACE);
}

/** Gives the client a pool, a buffer, and a window that shows it. */
static void
CreateWindow(int client)
{
    CreatePool(client, POOL);
    CreateBuffer(client, POOL, BUFFER);
    CreateSurface(client, WINDOW);
    REQUEST(client, wm_surface_set_buffer_invocation, WINDOW, BUFFER);
    REQUEST(client, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
}
#endif //!REAL_CLIENTS

#endif //!__REQUESTS_HOST_H__
