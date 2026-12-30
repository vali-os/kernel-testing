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
 * Window client test (see README.md): the entry on Vali. Both programs are services, and the build says
 * which of them this one is.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdlib.h>

#include "client.h"

#if defined(VIOARR_CLIENT_SECOND)
#define __ROLE CLIENT_SECOND
#else
#define __ROLE CLIENT_FIRST
#endif

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // This must return quickly, so the test runs in its own job.
    if (usched_job_queue(ClientJob, (void*)(uintptr_t)__ROLE) == UUID_INVALID) {
        ERROR("vioarrclient: FAIL start: the test job could not be queued");
        exit(EXIT_FAILURE);
    }
}
