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
 * Display board test, how a state is applied (apply.h).
 */

#include <ddk/utils.h>

#include "apply.h"

#define __NSEC_PER_MSEC UINT64_C(1000000)

// Half a frame of a mode is this number divided by its refresh rate in millihertz.
#define __HALF_FRAME_DIVIDEND UINT64_C(500000000000)

oserr_t
DisplayApplyRun(
    _In_ const struct DisplayApplyCalls* calls,
    _In_ uint32_t                        refreshMillihertz)
{
    uint64_t start = calls->Now(calls->Context);
    uint64_t pause;
    uint64_t elapsed;
    uint64_t left;
    uint32_t tries = 1;
    oserr_t  status;

    if (refreshMillihertz == 0) {
        ERROR("displaytest: apply_state for a mode with a refresh rate of 0");
        return OS_EINVALPARAMS;
    }
    pause = __HALF_FRAME_DIVIDEND / refreshMillihertz;

    for (;;) {
        status = calls->Apply(calls->Context);
        elapsed = calls->Now(calls->Context) - start;
        if (status != OS_EBUSY) {
            break;
        }

        // The last pause ends at the limit, and no try follows it.
        if (elapsed < DISPLAY_APPLY_WAIT_NS) {
            left = DISPLAY_APPLY_WAIT_NS - elapsed;
            calls->Sleep(calls->Context, pause < left ? pause : left);
            elapsed = calls->Now(calls->Context) - start;
        }
        if (elapsed >= DISPLAY_APPLY_WAIT_NS) {
            ERROR("displaytest: apply_state still answered OS_EBUSY after %llu ms and %u tries",
                  (unsigned long long)(elapsed / __NSEC_PER_MSEC), tries);
            return OS_ETIMEOUT;
        }
        tries++;
    }

    if (tries > 1) {
        NOTICE("displaytest: apply_state answered %u after %llu ms and %u tries, an earlier list was not taken yet",
               status, (unsigned long long)(elapsed / __NSEC_PER_MSEC), tries);
    }
    return status;
}
