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
 * The jobs of syslogd on a host:
 * - Stands in for the user scheduler (usched). Every job is a thread, and only one
 *   of them runs at a time, until it waits, sleeps, yields or ends. That is how the
 *   one execution unit of a service runs its jobs, so a test sees the order that
 *   syslogd sees and never depends on timing.
 * - The clock is a number. It moves on only when every job waits, to the end of the
 *   first wait that has one. So a wait of 10 seconds takes no time, and a test can
 *   tell how long syslogd waited.
 * - The test itself runs outside of the jobs. While it runs, no job does.
 */

#ifndef __SYSLOGD_TEST_JOBS_H__
#define __SYSLOGD_TEST_JOBS_H__

#include <os/osdefs.h>
#include <os/usched/job.h>
#include <stdbool.h>

/**
 * @brief Forgets every job and sets the clock to zero.
 * @param poll Called when every job waits, before the clock moves. It wakes the jobs
 *             that wait for input (JobsWake) and tells whether there were any.
 */
void
JobsStart(
    _In_ bool (*poll)(void));

/**
 * @brief Runs the jobs for this many milliseconds of the clock. Returns once every
 * job waits longer than that.
 */
void
JobsRun(
    _In_ uint32_t milliseconds);

/** @brief Cancels every job (usched_is_cancelled). */
void
JobsCancel(void);

/**
 * @brief Moves the clock on while a job runs, as work that takes time does. Every wait
 * that ends by then ends at the next turn.
 */
void
JobsSpend(
    _In_ uint64_t microseconds);

/** @brief How many jobs have not ended. */
int
JobsLeft(void);

/**
 * @brief Lets the running job wait until JobsWake is called for object.
 */
void
JobsWait(
    _In_ const void* object);

/** @brief Wakes every job that waits for object. */
void
JobsWake(
    _In_ const void* object);

/** @brief The clock in milliseconds. */
uint64_t
JobsNow(void);

/** @brief The clock in microseconds. */
uint64_t
JobsNowUs(void);

/** @brief How many locks the running job holds. The test itself holds none. */
int
JobsHeldLocks(void);

/** @brief How many jobs were queued since JobsStart. */
int
JobsQueued(void);

#endif //!__SYSLOGD_TEST_JOBS_H__
