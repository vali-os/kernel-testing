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
 * Display board test, the hotplug mode (hotplug.h).
 */

#include <ddk/utils.h>

#include "hotplug.h"

#define __NSEC_PER_SEC  UINT64_C(1000000000)
#define __NSEC_PER_MSEC UINT64_C(1000000)

/**
 * One run of the steps.
 * Shown: The slot of the image on the screen.
 * Mode: Mode 0 of the list that was read last.
 * Output: The output as it was read last.
 * EventCount: The events so far.
 * LastEventAt: When the last event arrived. Before the first one it is when the first
 *              picture was shown.
 */
struct __Run {
    const struct DisplayHotplugCalls* Calls;
    uint32_t                          Shown;
    struct DisplayModesMode           Mode;
    struct DisplayHotplugOutput       Output;
    uint32_t                          EventCount;
    uint64_t                          LastEventAt;
};

/** One step. Name says in the FAIL line what failed. */
struct __Step {
    const char* Name;
    oserr_t     (*Run)(struct __Run* run);
};

static const char*
__StateText(
    _In_ enum DisplayHotplugState state)
{
    switch (state) {
        case DisplayHotplugConnected: return "connected";
        case DisplayHotplugDisconnected: return "not connected";
        case DisplayHotplugUnknown: break;
    }
    return "not known";
}

// Reads the output and mode 0 of its list, and logs them.
static oserr_t
__ReadList(
    _In_ struct __Run* run)
{
    const struct DisplayHotplugCalls* calls = run->Calls;
    oserr_t                           status;

    status = calls->ReadOutput(calls->Context, &run->Output);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: get_output answered %u", status);
        return status;
    }
    status = calls->Modes.ReadMode(calls->Modes.Context, 0U, &run->Mode);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: get_mode answered %u for mode 0", status);
        return status;
    }
    NOTICE("displaytest: hotplug: monitor %s, mode list %u with %u modes, mode 0 is %ux%u @ %u mHz",
           __StateText(run->Output.State), run->Output.ListNumber, run->Output.ModeCount,
           run->Mode.Width, run->Mode.Height, run->Mode.RefreshMillihertz);
    return OS_EOK;
}

// Makes an image of the size of the mode in a slot and paints its number of blocks.
static oserr_t
__MakePicture(
    _In_ struct __Run* run,
    _In_ uint32_t      slot,
    _In_ uint32_t      number)
{
    const struct DisplayModesCalls* modes = &run->Calls->Modes;
    struct DisplayModesImage        image = { 0 };
    oserr_t                         status;

    status = modes->MakeImage(modes->Context, slot, run->Mode.Width, run->Mode.Height, &image);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: the image of picture %u could not be made: %u", number, status);
        return status;
    }
    DisplayModesPaint(&image, number);
    return OS_EOK;
}

// Waits until the picture that was sent is on the screen, and logs how long it took.
static oserr_t
__WaitShown(
    _In_ struct __Run* run,
    _In_ uint32_t      slot,
    _In_ uint32_t      number,
    _In_ uint64_t      sentAt)
{
    const struct DisplayModesCalls* modes = &run->Calls->Modes;
    oserr_t                         status;

    status = modes->WaitShown(modes->Context, slot);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: no presented event for picture %u: %u", number, status);
        return status;
    }
    run->Shown = slot;
    NOTICE("displaytest: hotplug: picture %u shown after %llu ms", number,
           (unsigned long long)((modes->Now(modes->Context) - sentAt) / __NSEC_PER_MSEC));
    return OS_EOK;
}

// Shows a new picture in mode 0 of the list.
static oserr_t
__ApplyPicture(
    _In_ struct __Run* run,
    _In_ uint32_t      slot,
    _In_ uint32_t      number)
{
    const struct DisplayModesCalls* modes = &run->Calls->Modes;
    uint64_t                        sentAt;
    oserr_t                         status;

    status = __MakePicture(run, slot, number);
    if (status != OS_EOK) {
        return status;
    }
    sentAt = modes->Now(modes->Context);
    status = modes->Apply(modes->Context, slot, 0U, run->Mode.RefreshMillihertz);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: apply_state of picture %u answered %u", number, status);
        return status;
    }
    return __WaitShown(run, slot, number, sentAt);
}

static oserr_t
__ShowFirst(
    _In_ struct __Run* run)
{
    const struct DisplayModesCalls* modes = &run->Calls->Modes;
    oserr_t                         status;

    status = __ReadList(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __ApplyPicture(run, 0U, 0U);
    run->LastEventAt = modes->Now(modes->Context);
    return status;
}

static void
__CountEvent(
    _In_ struct __Run*                     run,
    _In_ const struct DisplayHotplugEvent* event)
{
    uint64_t elapsed = event->Time > run->LastEventAt ? event->Time - run->LastEventAt : 0;

    run->EventCount++;
    NOTICE("displaytest: hotplug: event %u: monitor %s, %llu ms after %s", run->EventCount,
           __StateText(event->State), (unsigned long long)(elapsed / __NSEC_PER_MSEC),
           run->EventCount == 1U ? "the first picture" : "the event before");
    run->LastEventAt = event->Time;
}

/**
 * @brief Waits until the newest event has a state. The events that came earlier, also
 * during the step before, are taken first.
 * @return OS_EOK, OS_ETIMEOUT when the time ran out, or the status of WaitEvent.
 */
static oserr_t
__WaitForState(
    _In_ struct __Run*            run,
    _In_ enum DisplayHotplugState wanted)
{
    const struct DisplayHotplugCalls* calls = run->Calls;
    struct DisplayHotplugEvent        event = { DisplayHotplugUnknown, 0 };
    enum DisplayHotplugState          newest = DisplayHotplugUnknown;
    uint64_t                          deadline;
    oserr_t                           status;

    deadline = calls->Modes.Now(calls->Modes.Context) + DISPLAY_HOTPLUG_WAIT_SECONDS * __NSEC_PER_SEC;
    for (;;) {
        // With the wanted state only the events that are there already are taken.
        status = calls->WaitEvent(calls->Context, newest == wanted ? 0U : deadline, &event);
        if (status == OS_ETIMEOUT && newest == wanted) {
            return OS_EOK;
        }
        if (status == OS_ETIMEOUT) {
            ERROR("displaytest: hotplug: no event with the state \"%s\" within %u s",
                  __StateText(wanted), DISPLAY_HOTPLUG_WAIT_SECONDS);
            return status;
        }
        if (status != OS_EOK) {
            ERROR("displaytest: hotplug: waiting for an event failed: %u", status);
            return status;
        }
        __CountEvent(run, &event);
        newest = event.State;
    }
}

static oserr_t
__WaitForPull(
    _In_ struct __Run* run)
{
    NOTICE("displaytest: hotplug: PULL the HDMI cable now, within %u s", DISPLAY_HOTPLUG_WAIT_SECONDS);
    return __WaitForState(run, DisplayHotplugDisconnected);
}

static oserr_t
__PresentWithoutMonitor(
    _In_ struct __Run* run)
{
    const struct DisplayHotplugCalls* calls = run->Calls;
    uint32_t                          before = run->Shown;
    uint32_t                          slot = 1U - before;
    uint64_t                          sentAt;
    oserr_t                           status;

    status = __MakePicture(run, slot, 1U);
    if (status != OS_EOK) {
        return status;
    }
    sentAt = calls->Modes.Now(calls->Modes.Context);
    status = calls->Present(calls->Context, slot);
    if (status != OS_EOK) {
        ERROR("displaytest: hotplug: present of picture 1 answered %u", status);
        return status;
    }
    status = __WaitShown(run, slot, 1U, sentAt);
    if (status != OS_EOK) {
        return status;
    }
    calls->Modes.DropImage(calls->Modes.Context, before);
    return OS_EOK;
}

static oserr_t
__WaitForReturn(
    _In_ struct __Run* run)
{
    NOTICE("displaytest: hotplug: PUT the HDMI cable BACK now, within %u s", DISPLAY_HOTPLUG_WAIT_SECONDS);
    return __WaitForState(run, DisplayHotplugConnected);
}

static oserr_t
__ShowInNewList(
    _In_ struct __Run* run)
{
    const struct DisplayModesCalls* modes = &run->Calls->Modes;
    uint32_t                        before = run->Shown;
    oserr_t                         status;

    status = __ReadList(run);
    if (status != OS_EOK) {
        return status;
    }
    status = __ApplyPicture(run, 1U - before, 2U);
    if (status != OS_EOK) {
        return status;
    }
    modes->DropImage(modes->Context, before);
    return OS_EOK;
}

oserr_t
DisplayHotplugRun(
    _In_ const struct DisplayHotplugCalls* calls)
{
    static const struct __Step steps[] = {
        { "first picture", __ShowFirst },
        { "pull the cable", __WaitForPull },
        { "present without a monitor", __PresentWithoutMonitor },
        { "put the cable back", __WaitForReturn },
        { "picture in the new list", __ShowInNewList }
    };
    struct __Run run = { .Calls = calls };
    oserr_t      status;

    for (uint32_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        status = steps[i].Run(&run);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL hotplug: step %u (%s) failed: %u, %u events",
                  i + 1U, steps[i].Name, status, run.EventCount);
            return status;
        }
    }
    NOTICE("displaytest: PASS hotplug: %u events, mode 0 of list %u is shown", run.EventCount, run.Output.ListNumber);
    return OS_EOK;
}
