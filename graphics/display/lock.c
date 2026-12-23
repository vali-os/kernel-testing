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
 * Display test lock
 */

#include <assert.h>
#include <gracht/server.h>
#include <string.h>
#include "lock.h"

struct DisplayTestLock g_displayTestLock;

int __real_gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer);
int __wrap_gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer);

void
DisplayTestLockReset(void)
{
    memset(&g_displayTestLock, 0, sizeof(g_displayTestLock));
}

bool
DisplayTestLockHeld(void)
{
    return g_displayTestLock.Mutex.references != 0;
}

void
DisplayTestLockNeeded(void)
{
    assert(g_displayTestLock.Serving == DisplayTestIdle || DisplayTestLockHeld());
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    void (*action)(void* context) = g_displayTestLock.OnTake;

    assert(mutex == &g_displayTestLock.Mutex && mutex->references == 0);
    mutex->references = 1;
    g_displayTestLock.Taken++;
    g_displayTestLock.OnTake = NULL;
    if (action != NULL) {
        action(g_displayTestLock.OnTakeContext);
    }
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    assert(mutex == &g_displayTestLock.Mutex && mutex->references == 1);
    mutex->references = 0;
}

/**
 * Stands between the generated answers and Gracht. The send of an answer can wait for
 * the client, so no request may still have the lock.
 */
int
__wrap_gracht_server_respond(
    _In_ struct gracht_message* message,
    _In_ gracht_buffer_t*       buffer)
{
    assert(!DisplayTestLockHeld());
    return __real_gracht_server_respond(message, buffer);
}
