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
 * Checks the regions and the client buffers of the Vioarr server on a Linux host, for
 * buffer_test.py.
 *
 * The regions, the buffers and the pools of Vali are the real files. This file stands in for shared
 * memory and gracht. The memory has exactly the size of the case, so AddressSanitizer sees a read behind
 * it. It is reached with a token, and token_host.h refuses a token as the kernel does.
 *
 * Each case is a run of its own. The name of the case is the only argument.
 */
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <os/convert/grants.h>
#include <os/shm.h>

#include "vioarr_buffer.h"
#include "vioarr_memory.h"
#include "vioarr_region.h"
#include "wm_buffer_service_server.h"
#include "token_host.h"

#define COUNT_OF(array) (sizeof(array) / sizeof((array)[0]))

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            Fail("line %i: %s", __LINE__, #condition); \
        } \
    } while (0)

#define MEMORY_ID 100
#define PIXEL     4

/** A rectangle of a region. */
struct Rectangle {
    int x;
    int y;
    int width;
    int height;
};

static uint8_t*               g_memory;
static size_t                 g_memorySize;
static int                    g_attachments;
static int                    g_errors;
static int                    g_mapFails;
static int                    g_releases;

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

/** The log of the server. buffer_test.py renames fprintf in its files. */
int
server_log(FILE* stream, const char* format, ...)
{
    (void)format;
    g_errors += stream == stderr;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Shared memory

/** One attachment. The payload of its handle starts with the part that libos has. */
struct Attachment {
    SHMHandle_t         Handle;
    GrantTokenOptions_t Options;
};

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handleOut)
{
    struct Attachment* attachment;
    uuid_t             memory;
    oserr_t            status;

    status = HostTokenImport(token, &memory);
    if (status != OS_EOK) {
        return status;
    }

    CHECK(memory == MEMORY_ID && g_memory != NULL);
    attachment = calloc(1, sizeof(*attachment));
    CHECK(attachment != NULL);
    attachment->Handle.ID = 200;
    attachment->Options = token->Options;
    *handleOut = (OSHandle_t) { .ID = 200, .Type = OSHANDLE_SHM, .Payload = attachment };
    g_attachments++;
    return OS_EOK;
}

oserr_t
SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int flags)
{
    struct Attachment* attachment = handle->Payload;
    oserr_t            status;

    CHECK(attachment->Handle.Buffer == NULL);
    status = HostTokenCheckMap(&attachment->Options, offset, length, flags);
    if (status != OS_EOK) {
        return status;
    }

    // without this a page gets its memory when it is read, which can fail in the middle of a frame
    CHECK(flags & SHM_ACCESS_COMMIT);
    if (g_mapFails) {
        return OS_EOOM;
    }
    attachment->Handle.Buffer = &g_memory[attachment->Options.Data.SHM.Offset + offset];
    attachment->Handle.Length = length;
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
    CHECK(handle->Payload != NULL);
    free(handle->Payload);
    memset(handle, 0, sizeof(*handle));
    g_attachments--;
    return OS_EOK;
}

/** The values are those of libos, which has EACCES for a missing right. */
int
OsErrToErrNoCode(oserr_t status)
{
    switch (status) {
        case OS_ECANCELLED:   return ECANCELED;
        case OS_EPERMISSIONS: return EACCES;
        case OS_EOOM:         return ENOMEM;
        default:              return EINVAL;
    }
}

/** The options of a token that the server takes. */
static GrantTokenOptions_t
PoolOptions(size_t offset, size_t length)
{
    return (GrantTokenOptions_t) {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID,
        .Scope = GrantTokenScopeRead,
        .Data.SHM = { .Offset = (uint32_t)offset, .Length = (uint32_t)length },
        .Flags = GrantTokenFlagsSingleUse
    };
}

static struct sys_grant_token
CreateToken(GrantTokenOptions_t options)
{
    GrantToken_t           token;
    struct sys_grant_token wireToken;

    CHECK(HostTokenCreate(MEMORY_ID, g_memorySize, &options, &token) == OS_EOK);
    CHECK(__ToSysGrantToken(&token, &wireToken) == OS_EOK);
    return wireToken;
}

/** Makes shared memory in which every pixel has another value. */
static void
CreateMemory(size_t size)
{
    g_memorySize = size;
    g_memory = malloc(size);
    CHECK(g_memory != NULL);
    for (size_t i = 0; i + PIXEL <= size; i += PIXEL) {
        uint32_t value = 0xA5000000U + (uint32_t)(i / PIXEL);
        memcpy(&g_memory[i], &value, PIXEL);
    }
}

static void
DestroyMemory(void)
{
    CHECK(g_attachments == 0);
    free(g_memory);
    g_memory = NULL;
}

/** Makes memory and a pool of all of it. The size is in whole pages. */
static vioarr_memory_pool_t*
CreatePool(size_t size)
{
    vioarr_memory_pool_t*  pool;
    struct sys_grant_token token;

    CreateMemory(size);
    token = CreateToken(PoolOptions(0, size));
    CHECK(vioarr_memory_create_pool(&token, NULL, &pool) == 0);
    CHECK(g_attachments == 1);
    return pool;
}

static void
DestroyPool(vioarr_memory_pool_t* pool)
{
    vioarr_memory_destroy_pool(pool);
    DestroyMemory();
}

// ---------------------------------------------------------------------------------------------
// gracht

gracht_server_t* vioarr_get_server_handle(void) { return NULL; }

int
wm_buffer_event_release_single(gracht_server_t* server, const gracht_conn_t client, const uint32_t id)
{
    (void)server;
    CHECK(client == 1 && id == 2);
    g_releases++;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Regions

static void
CheckRegion(vioarr_region_t* region, struct Rectangle expected, const char* text)
{
    if (vioarr_region_x(region) != expected.x || vioarr_region_y(region) != expected.y ||
        vioarr_region_width(region) != expected.width || vioarr_region_height(region) != expected.height) {
        Fail("%s: the region is %i, %i, %i x %i, expected %i, %i, %i x %i", text,
            vioarr_region_x(region), vioarr_region_y(region), vioarr_region_width(region), vioarr_region_height(region),
            expected.x, expected.y, expected.width, expected.height);
    }
}

static void
Add(vioarr_region_t* region, struct Rectangle rectangle)
{
    vioarr_region_add(region, rectangle.x, rectangle.y, rectangle.width, rectangle.height);
}

static const struct {
    const char*   Text;
    struct Rectangle First;
    struct Rectangle Second;
    struct Rectangle Expected;
} g_unions[] = {
    { "one far from the corner", { 500, 300, 10, 10 }, { 0, 0, 0, 0 }, { 500, 300, 10, 10 } },
    { "one at a negative place", { -7, -9, 3, 4 }, { 0, 0, 0, 0 }, { -7, -9, 3, 4 } },
    { "apart", { 500, 300, 10, 10 }, { 20, 40, 5, 6 }, { 20, 40, 490, 270 } },
    { "to the right and below", { 20, 40, 5, 6 }, { 500, 300, 10, 10 }, { 20, 40, 490, 270 } },
    { "inside", { 10, 10, 100, 100 }, { 20, 30, 5, 6 }, { 10, 10, 100, 100 } },
    { "around", { 20, 30, 5, 6 }, { 10, 10, 100, 100 }, { 10, 10, 100, 100 } },
    { "wider and less high", { 10, 10, 10, 50 }, { 5, 20, 30, 10 }, { 5, 10, 30, 50 } },
    { "nothing wide", { 10, 10, 10, 10 }, { 500, 500, 0, 10 }, { 10, 10, 10, 10 } },
    { "nothing high", { 10, 10, 10, 10 }, { 500, 500, 10, 0 }, { 10, 10, 10, 10 } },
    { "a negative width", { 10, 10, 10, 10 }, { 500, 500, -5, 10 }, { 10, 10, 10, 10 } },
    { "a negative height", { 10, 10, 10, 10 }, { 500, 500, 10, INT_MIN }, { 10, 10, 10, 10 } },
    { "past the last position", { INT_MAX - 4, 0, 10, 1 }, { 0, 0, 0, 0 }, { INT_MAX - 4, 0, 4, 1 } },
    { "at the last position", { INT_MAX, 0, 10, 1 }, { 1, 2, 3, 4 }, { 1, 2, 3, 4 } },
    { "below the last position", { 0, INT_MAX - 1, 1, INT_MAX }, { 0, 0, 0, 0 }, { 0, INT_MAX - 1, 1, 1 } },
    { "over all positions", { INT_MIN, INT_MIN, 1, 1 }, { INT_MAX - 1, INT_MAX - 1, 1, 1 },
      { INT_MIN, INT_MIN, INT_MAX, INT_MAX } }
};

static void
TestRegionUnion(void)
{
    vioarr_region_t* region = vioarr_region_create();

    CHECK(region != NULL);
    for (size_t i = 0; i < COUNT_OF(g_unions); i++) {
        // the place that an earlier use left behind must not count
        vioarr_region_zero(region);
        vioarr_region_set_position(region, -1000, 1000);
        Add(region, g_unions[i].First);
        Add(region, g_unions[i].Second);
        CheckRegion(region, g_unions[i].Expected, g_unions[i].Text);
    }
    free(region);
}

/** Places near the limits of an int, where a sum would overflow. */
static void
TestRegionLimits(void)
{
    vioarr_region_t* first = vioarr_region_create();
    vioarr_region_t* second = vioarr_region_create();

    CHECK(first != NULL && second != NULL);
    vioarr_region_set_position(first, INT_MAX - 5, INT_MAX - 5);
    vioarr_region_set_size(first, INT_MAX, INT_MAX);
    CHECK(vioarr_region_contains(first, INT_MAX, INT_MAX) && !vioarr_region_contains(first, 0, 0));
    vioarr_region_set_size(second, 640, 480);
    CHECK(!vioarr_region_intersects(first, second) && !vioarr_region_intersects(second, first));
    vioarr_region_set_position(first, -10, -10);
    CHECK(vioarr_region_intersects(first, second) && vioarr_region_intersects(second, first));
    vioarr_region_set_size(first, 10, 11);
    CHECK(!vioarr_region_intersects(first, second) && !vioarr_region_intersects(second, first));
    vioarr_region_set_size(first, 11, 10);
    CHECK(!vioarr_region_intersects(first, second) && !vioarr_region_intersects(second, first));
    vioarr_region_set_size(first, 11, 11);
    CHECK(vioarr_region_intersects(first, second) && vioarr_region_intersects(second, first));

    CHECK(vioarr_region_add_positions(INT_MAX - 1, 5) == INT_MAX);
    CHECK(vioarr_region_add_positions(INT_MIN + 1, -5) == INT_MIN);
    CHECK(vioarr_region_add_positions(7, -9) == -2);
    free(first);
    free(second);
}

static void
TestRegionEmpty(void)
{
    vioarr_region_t* region = vioarr_region_create();

    CHECK(region != NULL);
    Add(region, (struct Rectangle) { 5, 6, 0, 0 });
    Add(region, (struct Rectangle) { 5, 6, -1, -1 });
    CHECK(vioarr_region_is_zero(region));
    Add(region, (struct Rectangle) { 5, 6, 1, 1 });
    CHECK(!vioarr_region_is_zero(region));
    CHECK(vioarr_region_contains(region, 5, 6) && !vioarr_region_contains(region, 0, 0));
    free(region);
}

/** Compares every union of three small rectangles with the places that it must hold. */
static void
TestRegionModel(void)
{
    static const int starts[]  = { -3, 0, 4 };
    static const int lengths[] = { 0, 1, 5 };
    enum { LINES = COUNT_OF(starts) * COUNT_OF(lengths) };
    vioarr_region_t* region = vioarr_region_create();

    CHECK(region != NULL);
    for (int i = 0; i < LINES * LINES * LINES; i++) {
        int lines[3] = { i % LINES, i / LINES % LINES, i / (LINES * LINES) };
        int first = INT_MAX;
        int end = INT_MIN;

        vioarr_region_zero(region);
        for (int k = 0; k < 3; k++) {
            int start = starts[lines[k] % (int)COUNT_OF(starts)];
            int length = lengths[lines[k] / (int)COUNT_OF(starts)];

            // the second direction is mirrored, so exchanged directions are seen
            vioarr_region_add(region, start, -start - length, length, length);
            if (length != 0) {
                first = start < first ? start : first;
                end = start + length > end ? start + length : end;
            }
        }
        if (first == INT_MAX) {
            CHECK(vioarr_region_is_zero(region));
            continue;
        }
        CheckRegion(region, (struct Rectangle) { first, -end, end - first, end - first }, "three rectangles");
    }
    free(region);
}

// ---------------------------------------------------------------------------------------------
// Buffers

#define A8R8G8B8 WM_PIXEL_FORMAT_A8R8G8B8

// The pool has this size in the tables below.
#define POOL_SIZE ((int)HOST_PAGE_SIZE)

struct BufferCase {
    const char* Text;
    int         Offset;
    int         Width;
    int         Height;
    int         Stride;
    int         Format;
};

static const struct BufferCase g_accepted[] = {
    { "one pixel", 0, 1, 1, 4, A8R8G8B8 },
    { "the last pixel of the pool", POOL_SIZE - 4, 1, 1, 4, A8R8G8B8 },
    { "the whole pool", 0, 32, 32, 128, A8R8G8B8 },
    { "a stride with a gap", 0, 16, 32, 128, A8R8G8B8 },
    { "a last row without its gap", 64, 16, 32, 128, A8R8G8B8 },
    { "one row with the largest stride", POOL_SIZE - 40, 10, 1, INT_MAX - 3, A8R8G8B8 },
    { "the second format", 0, 2, 2, 8, WM_PIXEL_FORMAT_A8B8G8R8 },
    { "the third format", 0, 2, 2, 8, WM_PIXEL_FORMAT_X8R8G8B8 },
    { "the fourth format", 0, 2, 2, 8, WM_PIXEL_FORMAT_X8B8G8R8 },
    { "the fifth format", 0, 2, 2, 8, WM_PIXEL_FORMAT_R8G8B8A8 },
    { "the last format", 0, 2, 2, 8, WM_PIXEL_FORMAT_B8G8R8A8 }
};

static const struct BufferCase g_refused[] = {
    { "no width", 0, 0, 1, 4, A8R8G8B8 },
    { "a negative width", 0, -1, 1, 4, A8R8G8B8 },
    { "the least width", 0, INT_MIN, 1, 4, A8R8G8B8 },
    { "no height", 0, 1, 0, 4, A8R8G8B8 },
    { "a negative height", 0, 1, -1, 4, A8R8G8B8 },
    { "no stride", 0, 1, 1, 0, A8R8G8B8 },
    { "a negative stride", 0, 1, 1, -4, A8R8G8B8 },
    { "a negative stride and height", 0, 1, -1, -4, A8R8G8B8 },
    { "a stride below the width", 0, 32, 2, 124, A8R8G8B8 },
    { "a stride of a part of a pixel", 0, 32, 2, 130, A8R8G8B8 },
    { "a width that overflows in bytes", 0, 0x40000001, 1, 4, A8R8G8B8 },
    { "a size that overflows 32 bits to 0", 0, 1, 0x10001, 0x10000, A8R8G8B8 },
    { "a size that overflows 32 bits to a small one", 0, 1, 0x4001, 0x40000, A8R8G8B8 },
    { "the largest numbers", 0, INT_MAX / PIXEL, INT_MAX, INT_MAX - 3, A8R8G8B8 },
    { "one row too many", 0, 32, 33, 128, A8R8G8B8 },
    { "one pixel past the end", 4, 32, 32, 128, A8R8G8B8 },
    { "one byte past the end", POOL_SIZE - 3, 1, 1, 4, A8R8G8B8 },
    { "a start at the end", POOL_SIZE, 1, 1, 4, A8R8G8B8 },
    { "a start behind the end", POOL_SIZE + 4, 1, 1, 4, A8R8G8B8 },
    { "the largest start", INT_MAX, 1, 1, 4, A8R8G8B8 },
    { "a negative start", -4, 1, 1, 4, A8R8G8B8 },
    { "a format behind the list", 0, 1, 1, 4, WM_PIXEL_FORMAT_B8G8R8A8 + 1 },
    { "a negative format", 0, 1, 1, 4, -1 }
};

static int
CreateBuffer(vioarr_memory_pool_t* pool, const struct BufferCase* test, vioarr_buffer_t** bufferOut)
{
    return vioarr_buffer_create(2, pool, test->Offset, test->Width, test->Height, test->Stride,
        (enum wm_pixel_format)test->Format, 0, bufferOut);
}

static void
TestBufferAccepted(void)
{
    vioarr_memory_pool_t* pool = CreatePool(POOL_SIZE);

    for (size_t i = 0; i < COUNT_OF(g_accepted); i++) {
        const struct BufferCase* test = &g_accepted[i];
        vioarr_buffer_t*         buffer;

        if (CreateBuffer(pool, test, &buffer) != 0) {
            Fail("%s was refused", test->Text);
        }
        CHECK(vioarr_buffer_data(buffer) == &g_memory[test->Offset]);
        CHECK(vioarr_buffer_width(buffer) == test->Width && vioarr_buffer_height(buffer) == test->Height);
        CHECK(vioarr_buffer_stride(buffer) == test->Stride);
        CHECK((int)vioarr_buffer_format(buffer) == test->Format);
        vioarr_buffer_destroy(buffer);
    }
    CHECK(g_errors == 0);
    DestroyPool(pool);
}

static void
TestBufferRefused(void)
{
    vioarr_memory_pool_t* pool = CreatePool(POOL_SIZE);

    for (size_t i = 0; i < COUNT_OF(g_refused); i++) {
        vioarr_buffer_t* buffer = NULL;

        g_errors = 0;
        if (CreateBuffer(pool, &g_refused[i], &buffer) != -1 || buffer != NULL) {
            Fail("%s was accepted", g_refused[i].Text);
        }
        if (g_errors != 1) {
            Fail("%s gave %i lines in the log", g_refused[i].Text, g_errors);
        }
    }
    DestroyPool(pool);
}

/** A token that the server must not take, and the error that the client gets. */
static void
RefuseToken(const char* text, struct sys_grant_token token, int expected)
{
    vioarr_memory_pool_t* pool = NULL;
    int                   attachments = g_attachments;
    int                   error;

    g_errors = 0;
    error = vioarr_memory_create_pool(&token, NULL, &pool);
    if (error != expected || pool != NULL) {
        Fail("%s gave the error %i, expected %i", text, error, expected);
    }
    if (g_errors != 1 || g_attachments != attachments) {
        Fail("%s gave %i lines in the log and left %i attachments", text, g_errors, g_attachments - attachments);
    }
}

static void
TestPoolToken(void)
{
    GrantTokenOptions_t    options = PoolOptions(0, POOL_SIZE);
    vioarr_memory_pool_t*  pool;
    struct sys_grant_token token;
    struct sys_grant_token changed;

    CreateMemory(3 * POOL_SIZE);

    // one use, and the pool stays after the end of the token
    token = CreateToken(options);
    CHECK(vioarr_memory_create_pool(&token, NULL, &pool) == 0);
    RefuseToken("a used token", token, ECANCELED);
    CHECK(HostTokenRevoke(token.export_id) == OS_EOK);
    CHECK(vioarr_memory_pool_data(pool, 0, POOL_SIZE) == g_memory);
    vioarr_memory_destroy_pool(pool);
    RefuseToken("a revoked token", token, EINVAL);

    // the pool is the range of the token and nothing around it
    token = CreateToken(PoolOptions(POOL_SIZE, POOL_SIZE));
    CHECK(vioarr_memory_create_pool(&token, NULL, &pool) == 0);
    CHECK(vioarr_memory_pool_data(pool, 0, POOL_SIZE) == &g_memory[POOL_SIZE]);
    CHECK(vioarr_memory_pool_data(pool, 0, POOL_SIZE + 1) == NULL);
    vioarr_memory_destroy_pool(pool);

    // a client can not make the range larger, or give the server another right
    token = CreateToken(options);
    changed = token;
    changed.data1 = 4 * POOL_SIZE;
    RefuseToken("a range beyond the token", changed, EINVAL);
    changed = token;
    changed.data0 = POOL_SIZE;
    RefuseToken("another range", changed, EINVAL);
    changed = token;
    changed.secret0++;
    RefuseToken("a wrong secret", changed, EINVAL);
    changed = token;
    changed.version++;
    RefuseToken("another version", changed, EINVAL);

    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    RefuseToken("a token that allows writes", CreateToken(options), EINVAL);
    options = PoolOptions(0, POOL_SIZE);
    options.Flags = 0;
    RefuseToken("a token for many uses", CreateToken(options), EINVAL);

    // whole pages only
    RefuseToken("a part of a page", CreateToken(PoolOptions(0, POOL_SIZE - 4)), EACCES);
    RefuseToken("a start inside a page", CreateToken(PoolOptions(4, POOL_SIZE)), EACCES);

    changed = token;
    changed.resource_type = GrantTokenResourceTypeProvider;
    changed.data1 = 0;
    RefuseToken("a token of a service", changed, EINVAL);

    g_mapFails = 1;
    RefuseToken("no memory for the pages", token, ENOMEM);
    DestroyMemory();
}

/** The memory stays as long as the client or the server needs a buffer of the pool. */
static void
TestPoolIsHeld(void)
{
    vioarr_memory_pool_t* pool = CreatePool(POOL_SIZE);
    vioarr_buffer_t*      buffer;

    // two uses, and one release after the last one
    CHECK(vioarr_buffer_create(2, pool, 0, 8, 8, 32, A8R8G8B8, 0, &buffer) == 0);
    vioarr_memory_destroy_pool(pool);
    vioarr_buffer_begin_use(buffer);
    vioarr_buffer_begin_use(buffer);
    vioarr_buffer_end_use(buffer, 1);
    CHECK(g_releases == 0);
    vioarr_buffer_end_use(buffer, 1);
    CHECK(g_releases == 1 && g_attachments == 1);

    // the client gives it up while it is in use, and hears nothing more
    vioarr_buffer_begin_use(buffer);
    vioarr_buffer_destroy(buffer);
    CHECK(g_attachments == 1 && *(uint32_t*)vioarr_buffer_data(buffer) == 0xA5000000U);
    vioarr_buffer_end_use(buffer, 1);
    CHECK(g_releases == 1);
    DestroyMemory();
}

static void
TestPoolData(void)
{
    vioarr_memory_pool_t* pool = CreatePool(POOL_SIZE);

    CHECK(vioarr_memory_pool_data(pool, 0, POOL_SIZE) == g_memory);
    CHECK(vioarr_memory_pool_data(pool, 1, POOL_SIZE - 1) == &g_memory[1]);
    CHECK(vioarr_memory_pool_data(pool, 1, POOL_SIZE) == NULL);
    CHECK(vioarr_memory_pool_data(pool, 1, SIZE_MAX) == NULL);
    CHECK(vioarr_memory_pool_data(pool, INT_MAX, 0) == NULL);
    CHECK(vioarr_memory_pool_data(pool, -1, 1) == NULL);
    DestroyPool(pool);
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "region-union", TestRegionUnion },
    { "region-limits", TestRegionLimits },
    { "region-empty", TestRegionEmpty },
    { "region-model", TestRegionModel },
    { "buffer-accepted", TestBufferAccepted },
    { "buffer-refused", TestBufferRefused },
    { "pool-token", TestPoolToken },
    { "pool-is-held", TestPoolIsHeld },
    { "pool-data", TestPoolData }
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
