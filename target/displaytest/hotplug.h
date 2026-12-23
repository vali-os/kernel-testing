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
 * Display board test, the hotplug mode (HP11 of docs/display-hotplug-design.md).
 *
 * The program shows a picture and asks for the HDMI cable to be pulled and put back.
 * It waits for the events of the display module (output_changed), shows another picture
 * while no monitor is there, and shows the last one in the list of modes that the
 * returned monitor has.
 *
 * The pictures are those of the modes mode (modes.h). The count of yellow blocks tells
 * them apart: none before the pull, one while the cable is out, two at the end.
 *
 * This file holds the steps. displaytest.c gives them their calls on Vali, and the
 * host test testing/graphics/displaytest_hotplug_test.c gives them stand-ins.
 */

#ifndef __DISPLAYTEST_HOTPLUG_H__
#define __DISPLAYTEST_HOTPLUG_H__

#include "modes.h"

// How long the program waits for each move of the cable.
#define DISPLAY_HOTPLUG_WAIT_SECONDS 60U

/** Whether a monitor is at output 0, as the display module says it. */
enum DisplayHotplugState {
    DisplayHotplugUnknown = 0,
    DisplayHotplugConnected,
    DisplayHotplugDisconnected
};

/** Output 0, as get_output describes it. */
struct DisplayHotplugOutput {
    enum DisplayHotplugState State;
    uint32_t                 ListNumber;
    uint32_t                 ModeCount;
};

/**
 * One output_changed event.
 * Time: When it arrived, on the clock of DisplayModesCalls.Now.
 */
struct DisplayHotplugEvent {
    enum DisplayHotplugState State;
    uint64_t                 Time;
};

/**
 * The calls of the steps. displaytest.c gives the Vali ones, which log the failures of
 * their own steps without the word FAIL.
 * Modes: The calls that the modes mode has as well. Each gets the context of its own.
 *        Sleep is not used. Apply sends the list number that ReadOutput read last.
 * ReadOutput: Reads output 0 (get_output).
 * Present: Shows the image of a slot in the mode the output has (present).
 *          DisplayModesCalls.WaitShown waits for it as after an Apply.
 * WaitEvent: Takes the oldest event that was not taken yet. Without one it waits for it
 *            until the deadline, and answers OS_ETIMEOUT when none came. A deadline of 0
 *            does not wait.
 */
struct DisplayHotplugCalls {
    void*                    Context;
    struct DisplayModesCalls Modes;
    oserr_t (*ReadOutput)(
        _In_  void*                        context,
        _Out_ struct DisplayHotplugOutput* outputOut);
    oserr_t (*Present)(
        _In_ void*    context,
        _In_ uint32_t slot);
    oserr_t (*WaitEvent)(
        _In_  void*                       context,
        _In_  uint64_t                    deadline,
        _Out_ struct DisplayHotplugEvent* eventOut);
};

/**
 * @brief Runs the steps in order and stops at the first one that fails:
 * 1. Show a picture in mode 0, and log the output.
 * 2. Ask for the cable to be pulled, and wait for the state "not connected".
 * 3. Show another picture with present. The output must run on without a monitor.
 * 4. Ask for the cable to be put back, and wait for the state "connected".
 * 5. Read the output and mode 0 of its list again, and show a picture in it.
 * A wait ends when the newest event has the state it waits for, so a cable that bounces
 * sends more events and does not fail the test. Each event is logged with its state and
 * the time since the one before. The last line is a PASS line, or a FAIL line that names
 * the step, and has the count of events.
 * @return OS_EOK for a PASS line, or the status of the step that failed. A wait that ran
 *         out gives OS_ETIMEOUT.
 */
oserr_t
DisplayHotplugRun(
    _In_ const struct DisplayHotplugCalls* calls);

#endif //!__DISPLAYTEST_HOTPLUG_H__
