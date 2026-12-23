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
 * - The module lock of the test service (DisplayProtocolAttach) and the stand-ins of
 *   the usched mutex it is made of. Nothing runs beside a request in these tests, so
 *   a second lock of a held mutex would wait for ever and stops the test.
 * - The fixture checks around each request that it took the lock once and released
 *   it. The backend checks that the lock is held whenever a request reaches it.
 */

#ifndef __DISPLAY_TEST_LOCK_H__
#define __DISPLAY_TEST_LOCK_H__

#include <os/osdefs.h>
#include <os/usched/mutex.h>
#include <stdbool.h>

/** Whether the server handles a message of a client, as the fixture says. */
enum DisplayTestServing {
    DisplayTestIdle,
    DisplayTestServingRequest
};

/**
 * Mutex: The lock itself.
 * Taken: How often it was taken.
 * Serving: Set by the fixture around each message it lets the server handle.
 * OnTake: Runs once, right after the next lock, and is cleared. It stands for a job
 *         that had the lock while the request waited for it.
 */
struct DisplayTestLock {
    struct usched_mtx       Mutex;
    uint32_t                Taken;
    enum DisplayTestServing Serving;
    void                    (*OnTake)(void* context);
    void*                   OnTakeContext;
};

extern struct DisplayTestLock g_displayTestLock;

/** Makes the lock free and forgets the counts. */
void
DisplayTestLockReset(void);

/** Whether the lock is held now. */
bool
DisplayTestLockHeld(void);

/**
 * @brief Stops the test when a request reaches the backend without the lock. Calls
 * that a test makes into the service itself are not checked.
 */
void
DisplayTestLockNeeded(void);

#endif //!__DISPLAY_TEST_LOCK_H__
