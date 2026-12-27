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
 * GLES compose test: the numbers of a scene. Nothing here reads a clock. The caller passes
 * every time in, in microseconds on the monotonic clock, so the host test can check the
 * numbers with times of its own.
 */

#ifndef __GLES_COMPOSE_MEASURE_H__
#define __GLES_COMPOSE_MEASURE_H__

#include <os/osdefs.h>
#include <stdint.h>

/**
 * @brief The average and the longest of some times.
 * Count, Total: The number of times and their sum.
 */
struct GlesComposeTimes {
    uint32_t Count;
    uint64_t Total;
    uint64_t Longest;
};

/**
 * @brief The frames of a scene.
 * Times: The time from each swap to the next one.
 * LateAfter: A frame is late when it took longer than this, one and a half refreshes.
 * Late: The number of late frames.
 * LastSwap: When the last swap returned.
 */
struct GlesComposeFrames {
    struct GlesComposeTimes Times;
    uint64_t                LateAfter;
    uint32_t                Late;
    uint64_t                LastSwap;
};

/** Whether the wake-ups of the second job are measured. */
enum GlesComposeGapState {
    GlesComposeGapIdle,
    GlesComposeGapMeasuring,
    // The second job has ended early. Nothing is measured any more.
    GlesComposeGapBroken
};

/**
 * @brief The longest time between two wake-ups of the second job.
 * LastWake: The last wake-up, or the start of the measurement before the first one.
 */
struct GlesComposeGap {
    enum GlesComposeGapState State;
    uint64_t                 LastWake;
    uint64_t                 Longest;
};

/** @brief Adds one time. */
__EXTERN void
GlesComposeTimesAdd(
    _InOut_ struct GlesComposeTimes* times,
    _In_    uint64_t                 time);

/** @brief The average to the nearest microsecond, or 0 without any time. */
__EXTERN uint64_t
GlesComposeTimesAverage(
    _In_ const struct GlesComposeTimes* times);

/**
 * @brief Starts the measurement of frames.
 * @param refreshMillihertz The refresh rate of the window, not 0. 60 Hz is 60000.
 * @param now When the swap before the first measured frame returned.
 */
__EXTERN void
GlesComposeFramesStart(
    _Out_ struct GlesComposeFrames* frames,
    _In_  uint32_t                  refreshMillihertz,
    _In_  uint64_t                  now);

/**
 * @brief Counts a frame.
 * @param now When its swap returned.
 */
__EXTERN void
GlesComposeFramesAdd(
    _InOut_ struct GlesComposeFrames* frames,
    _In_    uint64_t                  now);

/** @brief Starts the measurement of the wake-ups. A broken one stays broken. */
__EXTERN void
GlesComposeGapStart(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now);

/** @brief Counts a wake-up of the second job. Does nothing while nothing is measured. */
__EXTERN void
GlesComposeGapWake(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now);

/**
 * @brief Ends the measurement. The time since the last wake-up counts too, so a job that
 * never got to run shows up with its full time.
 * @param longestOut Receives the longest time. Only valid when OS_EOK is returned.
 * @return OS_EOK, or OS_ENOENT when nothing was measured.
 */
__EXTERN oserr_t
GlesComposeGapEnd(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now,
    _Out_   uint64_t*              longestOut);

/** @brief Says that the second job has ended early. */
__EXTERN void
GlesComposeGapBreak(
    _InOut_ struct GlesComposeGap* gap);

#endif //!__GLES_COMPOSE_MEASURE_H__
