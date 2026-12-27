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
 * GLES compose test: the second job. It sleeps for 1 ms in a loop and notes when it woke up.
 *
 * A Vali service has one execution unit, which runs one job at a time. A job gives it away
 * only when it waits. So the longest time between two wake-ups of this job tells how long
 * the drawing job kept the unit, with the wait inside eglSwapBuffers. The message loop of a
 * server would stand still for the same time.
 */

#include <errno.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>

#include "glescompose.h"
#include "measure.h"

#define __SLEEP_US 1000U

// The clock is read with the lock held, so the times in g_gap never go backwards.
static struct usched_mtx     g_lock;
static struct GlesComposeGap g_gap;
static uuid_t                g_job = UUID_INVALID;

static void
__WakeJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uint64_t now;
    oserr_t  status;
    _CRT_UNUSED(argument);

    while (!usched_is_cancelled(cancellationToken)) {
        if (usched_job_sleep_us(__SLEEP_US) != 0) {
            GlesComposeLog(GlesComposeError, "%s: the second job could not sleep: %i", GLES_COMPOSE_PREFIX, errno);
            break;
        }

        usched_mtx_lock(&g_lock);
        status = GlesComposeNow(&now);
        if (status == OS_EOK) {
            GlesComposeGapWake(&g_gap, now);
        }
        usched_mtx_unlock(&g_lock);
        if (status != OS_EOK) {
            GlesComposeLog(GlesComposeError, "%s: the second job could not read the clock: %u", GLES_COMPOSE_PREFIX,
                           status);
            break;
        }
    }

    // After a normal end nobody measures any more. After an early end the scenes that
    // follow must not take the silence of this job for a long wait.
    usched_mtx_lock(&g_lock);
    GlesComposeGapBreak(&g_gap);
    usched_mtx_unlock(&g_lock);
}

oserr_t
GlesComposeWakeStart(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    g_job = usched_job_queue(__WakeJob, NULL);
    return g_job == UUID_INVALID ? OS_EOOM : OS_EOK;
}

oserr_t
GlesComposeWakeMeasure(void)
{
    uint64_t now;
    oserr_t  status;

    usched_mtx_lock(&g_lock);
    status = GlesComposeNow(&now);
    if (status == OS_EOK) {
        GlesComposeGapStart(&g_gap, now);
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

oserr_t
GlesComposeWakeLongest(
    _Out_ uint64_t* longestOut)
{
    uint64_t now;
    oserr_t  status;

    usched_mtx_lock(&g_lock);
    status = GlesComposeNow(&now);
    if (status == OS_EOK) {
        status = GlesComposeGapEnd(&g_gap, now, longestOut);
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

void
GlesComposeWakeStop(void)
{
    if (g_job == UUID_INVALID) {
        return;
    }
    if (usched_job_cancel(g_job) != 0) {
        GlesComposeLog(GlesComposeWarning, "%s: the second job could not be cancelled: %i", GLES_COMPOSE_PREFIX,
                       errno);
    }
    g_job = UUID_INVALID;
}
