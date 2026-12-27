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
 * Framebuffer display tests: the images
 * - The memory and the tokens of an image, and what is left after each failure.
 */

#include <string.h>

#include "device.h"
#include "memory_host.h"

#define __CLIENT 50U
#define __OTHER  51U

static void
__TestLife(void)
{
    struct DisplayImageStorage storage;
    GrantToken_t               shared;
    uint8_t*                   client;
    uint8_t*                   renderer;

    CHECK(FbDisplayStorageCreate(MEMORY_HOST_PAGE_SIZE + 1U, __CLIENT, &storage) == OS_EOK);
    CHECK(storage.Size == 2U * MEMORY_HOST_PAGE_SIZE);
    CHECK(MemoryHostAttach(&storage.Token, __OTHER, &client) == OS_EPERMISSIONS);
    CHECK(MemoryHostAttach(&storage.Token, __CLIENT, &client) == OS_EOK);
    for (uint32_t i = 0; i < storage.Size; i++) {
        CHECK(client[i] == 0);
    }

    // The shared token is a second one, for any group, and ends alone.
    CHECK(FbDisplayStorageShare(storage.Storage, &shared) == OS_EOK && g_memoryHost.LiveTokens == 2);
    CHECK(MemoryHostAttach(&shared, __OTHER, &renderer) == OS_EOK && renderer == client);
    CHECK(FbDisplayStorageUnshare(&shared) == OS_EOK);
    CHECK(MemoryHostAttach(&shared, __OTHER, &renderer) == OS_EINVALPARAMS);
    MemoryHostDetach(renderer);
    CHECK(MemoryHostAttach(&storage.Token, __CLIENT, &renderer) == OS_EOK);
    MemoryHostDetach(renderer);

    // A client that still has the memory keeps the pages and nothing else.
    CHECK(FbDisplayStorageDestroy(storage.Storage) == OS_EOK);
    CHECK(g_memoryHost.LiveTokens == 0 && g_memoryHost.LiveBuffers == 1);
    CHECK(MemoryHostAttach(&storage.Token, __CLIENT, &renderer) == OS_EINVALPARAMS);
    client[0] = 1;
    MemoryHostDetach(client);
    CHECK(g_memoryHost.LiveBuffers == 0 && g_memoryHost.Errors == 0);

    // Whole pages stay as they are.
    CHECK(FbDisplayStorageCreate(MEMORY_HOST_PAGE_SIZE, __CLIENT, &storage) == OS_EOK);
    CHECK(storage.Size == MEMORY_HOST_PAGE_SIZE);
    CHECK(FbDisplayStorageDestroy(storage.Storage) == OS_EOK);
}

static void
__TestFailures(void)
{
    const struct DisplayImageStorage untouched = { .Size = 99 };
    struct DisplayImageStorage       storage = untouched;
    GrantToken_t                     shared = { .Version = 99 };
    uint32_t                         errors = g_memoryHost.Errors;

    // A token names a group with 32 bits, and zero is no group.
    CHECK(FbDisplayStorageCreate(1, 0, &storage) == OS_EPERMISSIONS);
    CHECK(FbDisplayStorageCreate(1, (uint64_t)UINT32_MAX + 1U + __CLIENT, &storage) == OS_EPERMISSIONS);
    g_memoryHost.FailCreate = OS_EOOM;
    CHECK(FbDisplayStorageCreate(1, __CLIENT, &storage) == OS_EOOM);
    g_memoryHost.FailToken = OS_EUNKNOWN;
    CHECK(FbDisplayStorageCreate(1, __CLIENT, &storage) == OS_EUNKNOWN);
    CHECK(memcmp(&storage, &untouched, sizeof(storage)) == 0);
    CHECK(g_memoryHost.LiveBuffers == 0 && g_memoryHost.LiveTokens == 0);
    CHECK(g_memoryHost.Errors == errors + 4);

    CHECK(FbDisplayStorageCreate(1, __CLIENT, &storage) == OS_EOK);
    g_memoryHost.FailToken = OS_EUNKNOWN;
    CHECK(FbDisplayStorageShare(storage.Storage, &shared) == OS_EUNKNOWN && shared.Version == 99);
    CHECK(FbDisplayStorageShare(storage.Storage, &shared) == OS_EOK);
    g_memoryHost.FailRevoke = OS_EUNKNOWN;
    CHECK(FbDisplayStorageUnshare(&shared) == OS_EUNKNOWN && g_memoryHost.LiveTokens == 2);
    CHECK(FbDisplayStorageUnshare(&shared) == OS_EOK);

    // Each failure of a destroy leaves what comes after it. The next call goes on there.
    g_memoryHost.FailRevoke = OS_EUNKNOWN;
    CHECK(FbDisplayStorageDestroy(storage.Storage) == OS_EUNKNOWN);
    CHECK(g_memoryHost.LiveTokens == 1 && g_memoryHost.LiveBuffers == 1);
    g_memoryHost.FailRelease = OS_EUNKNOWN;
    CHECK(FbDisplayStorageDestroy(storage.Storage) == OS_EUNKNOWN);
    CHECK(g_memoryHost.LiveTokens == 0 && g_memoryHost.LiveBuffers == 1);
    CHECK(FbDisplayStorageDestroy(storage.Storage) == OS_EOK);
    CHECK(g_memoryHost.LiveBuffers == 0);
}

int
main(void)
{
    OSBootVideoDescriptor_t video = MemoryHostMode(1, 1, 4);

    MemoryHostStart(&video);
    __TestLife();
    __TestFailures();
    MemoryHostStop();
    printf("fb-display storage tests passed\n");
    return 0;
}
