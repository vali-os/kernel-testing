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
 * GLES compose test: the numbers of a scene. See measure.h.
 */

#include "measure.h"

// One second in microseconds, times 1000 because the refresh rate is in millihertz.
#define __REFRESH_SCALE UINT64_C(1000000000)

void
GlesComposeTimesAdd(
    _InOut_ struct GlesComposeTimes* times,
    _In_    uint64_t                 time)
{
    times->Count++;
    times->Total += time;
    if (time > times->Longest) {
        times->Longest = time;
    }
}

uint64_t
GlesComposeTimesAverage(
    _In_ const struct GlesComposeTimes* times)
{
    if (times->Count == 0) {
        return 0;
    }
    return (times->Total + times->Count / 2U) / times->Count;
}

void
GlesComposeFramesStart(
    _Out_ struct GlesComposeFrames* frames,
    _In_  uint32_t                  refreshMillihertz,
    _In_  uint64_t                  now)
{
    *frames = (struct GlesComposeFrames) {
        .LateAfter = __REFRESH_SCALE * 3U / (2U * (uint64_t)refreshMillihertz),
        .LastSwap = now
    };
}

void
GlesComposeFramesAdd(
    _InOut_ struct GlesComposeFrames* frames,
    _In_    uint64_t                  now)
{
    uint64_t time = now - frames->LastSwap;

    GlesComposeTimesAdd(&frames->Times, time);
    if (time > frames->LateAfter) {
        frames->Late++;
    }
    frames->LastSwap = now;
}

void
GlesComposeGapStart(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now)
{
    if (gap->State == GlesComposeGapBroken) {
        return;
    }
    gap->State = GlesComposeGapMeasuring;
    gap->LastWake = now;
    gap->Longest = 0;
}

void
GlesComposeGapWake(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now)
{
    uint64_t time = now - gap->LastWake;

    if (gap->State != GlesComposeGapMeasuring) {
        return;
    }
    if (time > gap->Longest) {
        gap->Longest = time;
    }
    gap->LastWake = now;
}

oserr_t
GlesComposeGapEnd(
    _InOut_ struct GlesComposeGap* gap,
    _In_    uint64_t               now,
    _Out_   uint64_t*              longestOut)
{
    if (gap->State != GlesComposeGapMeasuring) {
        return OS_ENOENT;
    }
    GlesComposeGapWake(gap, now);
    gap->State = GlesComposeGapIdle;
    *longestOut = gap->Longest;
    return OS_EOK;
}

void
GlesComposeGapBreak(
    _InOut_ struct GlesComposeGap* gap)
{
    gap->State = GlesComposeGapBroken;
}
