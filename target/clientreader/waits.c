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
 * The waits of the client reader test. See waits.h.
 */

#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/services/process.h>

#include <sys_process_service_client.h>

#include "waits.h"

// Rounds of the two kinds. The old start-up code hung within the first few.
#define __ZERO_ROUNDS  500
#define __MIXED_ROUNDS 200

// Asks processd for the tick base and waits with the flags 0.
static oserr_t
__AskWithFlagsZero(void)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetProcess());
    UInteger64_t             tick;
    oserr_t                  result;
    oserr_t                  oserr;
    int                      status;

    status = sys_process_get_tick_base(GetGrachtClient(), &msg.base, OSProcessCurrentID());
    if (status != 0) {
        return OS_ECONNABORTED;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, 0);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_process_get_tick_base_result(GetGrachtClient(), &msg.base, &result, &tick.u.LowPart,
                                              &tick.u.HighPart);
    return status != 0 ? OS_EPROTOCOL : result;
}

oserr_t
ClientWaitsRun(
    _In_ const char* name)
{
    clock_t tick;
    oserr_t oserr;

    for (int i = 0; i < __ZERO_ROUNDS; i++) {
        oserr = __AskWithFlagsZero();
        if (oserr != OS_EOK) {
            ERROR("clientreader: FAIL %s wait %i with the flags 0: %u", name, i, oserr);
            return oserr;
        }
    }
    NOTICE("clientreader: %s made %i waits with the flags 0", name, __ZERO_ROUNDS);

    // Two waits with the flags 0 in a row change the order in which the jobs
    // wake up, and the async wait changes it back.
    for (int i = 0; i < __MIXED_ROUNDS; i++) {
        oserr = __AskWithFlagsZero();
        if (oserr == OS_EOK) {
            oserr = __AskWithFlagsZero();
        }
        if (oserr == OS_EOK) {
            oserr = OSProcessTickBase(&tick);
        }
        if (oserr != OS_EOK) {
            ERROR("clientreader: FAIL %s mixed round %i: %u", name, i, oserr);
            return oserr;
        }
    }
    NOTICE("clientreader: %s made %i mixed rounds", name, __MIXED_ROUNDS);
    return OS_EOK;
}
