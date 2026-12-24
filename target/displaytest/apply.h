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
 * Display board test, how a state is applied (stage 5 of
 * docs/display-modes-hotplug-design.md). Every mode of the program that shows a picture
 * with apply_state uses it.
 *
 * The display module takes one list of an output at a time. While the scaler has not taken
 * the list before, apply_state answers OS_EBUSY. That list can belong to another client,
 * such as the system log, which gets the screen back when a program ended. No event tells
 * this program when that list was taken, so it sleeps for a short time and tries again.
 *
 * This file holds the steps. displaytest.c gives them their calls on Vali, and the host
 * test testing/graphics/displaytest_apply_test.c gives them stand-ins.
 */

#ifndef __DISPLAYTEST_APPLY_H__
#define __DISPLAYTEST_APPLY_H__

#include <os/osdefs.h>

// How long the program tries apply_state while it answers OS_EBUSY: 3 seconds, the same
// time that the EGL platform of Mesa has. An earlier list is taken within a frame. When
// it belongs to another mode, the output stops and starts first, which can take about 1.6
// seconds (9.4 of docs/display-mode-setting-design.md).
#define DISPLAY_APPLY_WAIT_NS (UINT64_C(3) * 1000000000U)

/**
 * The calls of the steps.
 * Apply: Sends apply_state once. The answer is the status of the display module, or
 *        another failure (logged).
 * Now: The monotonic time in nanoseconds.
 * Sleep: Waits for a number of nanoseconds.
 */
struct DisplayApplyCalls {
    void* Context;
    oserr_t (*Apply)(
        _In_ void* context);
    uint64_t (*Now)(
        _In_ void* context);
    void (*Sleep)(
        _In_ void*    context,
        _In_ uint64_t nanoseconds);
};

/**
 * @brief Applies a state, and tries again while the answer is OS_EBUSY. Every other answer
 * is the result at once. Between two tries it sleeps for half a frame of the mode. No try
 * is sent after DISPLAY_APPLY_WAIT_NS. A state that took more than one try logs one line.
 * @param refreshMillihertz The refresh rate of the mode that is applied. Must not be zero.
 * @return OS_EOK, the answer of the display module, OS_EINVALPARAMS for a refresh rate of
 *         zero, or OS_ETIMEOUT when the last try still got OS_EBUSY (both logged).
 */
oserr_t
DisplayApplyRun(
    _In_ const struct DisplayApplyCalls* calls,
    _In_ uint32_t                        refreshMillihertz);

#endif //!__DISPLAYTEST_APPLY_H__
