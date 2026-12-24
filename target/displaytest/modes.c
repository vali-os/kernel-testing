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
 * Display board test, the modes mode (modes.h).
 */

#include <ddk/utils.h>

#include "modes.h"

// The border is one 90th of the height, 8 pixels in 720 lines and 24 in 2160.
#define __BORDER_DIVISOR 90U

// The field of the blocks. A list has at most 128 modes, which is 13 rows of ten.
// One more cell on each side keeps the blocks away from the border.
#define __FIELD_COLUMNS (DISPLAY_MODES_ROW_BLOCKS + 2U)
#define __FIELD_ROWS    15U

/** What became of one mode. */
enum __Outcome {
    __OutcomeShown = 0,
    __OutcomeSkipped,
    __OutcomeFailed
};

/** Whether a slot has an image. */
enum __SlotState {
    __SlotFree = 0,
    __SlotInUse
};

/**
 * One run through the list.
 * Slots: The slots that have an image.
 * Shown: The slot of the image on the screen. Only valid while it is in use.
 * ShownMode: The mode of that image.
 * Counts: How many modes had each outcome.
 */
struct __Run {
    const struct DisplayModesCalls* Calls;
    enum __SlotState                Slots[DISPLAY_MODES_SLOTS];
    uint32_t                        Shown;
    uint32_t                        ShownMode;
    uint32_t                        Counts[__OutcomeFailed + 1];
};

static void
__Fill(
    _In_ const struct DisplayModesImage* image,
    _In_ uint32_t                        x,
    _In_ uint32_t                        y,
    _In_ uint32_t                        width,
    _In_ uint32_t                        height,
    _In_ uint32_t                        color)
{
    uint32_t rowPixels = image->Stride / sizeof(uint32_t);

    for (uint32_t line = y; line < y + height; line++) {
        uint32_t* row = image->Pixels + (size_t)line * rowPixels;

        for (uint32_t column = x; column < x + width; column++) {
            row[column] = color;
        }
    }
}

void
DisplayModesPaint(
    _In_ const struct DisplayModesImage* image,
    _In_ uint32_t                        number)
{
    uint32_t border = image->Height / __BORDER_DIVISOR;
    uint32_t cellWidth = image->Width / __FIELD_COLUMNS;
    uint32_t cellHeight = image->Height / __FIELD_ROWS;
    uint32_t cell = cellWidth < cellHeight ? cellWidth : cellHeight;
    uint32_t block = cell * 2U / 3U;

    __Fill(image, 0, 0, image->Width, image->Height, DISPLAY_MODES_BACKGROUND);
    __Fill(image, 0, 0, image->Width, border, DISPLAY_MODES_BORDER);
    __Fill(image, 0, image->Height - border, image->Width, border, DISPLAY_MODES_BORDER);
    __Fill(image, 0, 0, border, image->Height, DISPLAY_MODES_BORDER);
    __Fill(image, image->Width - border, 0, border, image->Height, DISPLAY_MODES_BORDER);

    for (uint32_t i = 0; i < number; i++) {
        uint32_t column = i % DISPLAY_MODES_ROW_BLOCKS;
        uint32_t row = i / DISPLAY_MODES_ROW_BLOCKS;

        __Fill(image, cell * (column + 1U), cell * (row + 1U), block, block, DISPLAY_MODES_BLOCK);
    }
}

static void
__DropSlot(
    _In_ struct __Run* run,
    _In_ uint32_t      slot)
{
    if (run->Slots[slot] == __SlotInUse) {
        run->Calls->DropImage(run->Calls->Context, slot);
        run->Slots[slot] = __SlotFree;
    }
}

/**
 * @brief Shows one mode with a new image, and lets go of the image before. Logs one
 * line with the outcome.
 * @param statusOut Receives the status that skipped or failed the mode, or OS_EOK.
 */
static enum __Outcome
__ShowMode(
    _In_  struct __Run* run,
    _In_  uint32_t      index,
    _Out_ oserr_t*      statusOut)
{
    const struct DisplayModesCalls* calls = run->Calls;
    struct DisplayModesMode         mode = { 0 };
    struct DisplayModesImage        image = { 0 };
    uint32_t                        slot = run->Slots[run->Shown] == __SlotInUse ? 1U - run->Shown : run->Shown;
    uint64_t                        sent;
    uint64_t                        answered;
    uint64_t                        shown;
    oserr_t                         status;

    status = calls->ReadMode(calls->Context, index, &mode);
    *statusOut = status;
    if (status != OS_EOK) {
        ERROR("displaytest: mode %u: failed, get_mode answered %u", index, status);
        return __OutcomeFailed;
    }

    status = calls->MakeImage(calls->Context, slot, mode.Width, mode.Height, &image);
    *statusOut = status;
    if (status != OS_EOK) {
        WARNING("displaytest: mode %u: %ux%u @ %u mHz: skipped, its image could not be made: %u",
                index, mode.Width, mode.Height, mode.RefreshMillihertz, status);
        return __OutcomeSkipped;
    }
    run->Slots[slot] = __SlotInUse;
    DisplayModesPaint(&image, index);

    sent = calls->Now(calls->Context);
    status = calls->Apply(calls->Context, slot, index, mode.RefreshMillihertz);
    answered = calls->Now(calls->Context);
    *statusOut = status;
    if (status != OS_EOK) {
        ERROR("displaytest: mode %u: %ux%u @ %u mHz: failed, apply_state answered %u after %llu ms",
              index, mode.Width, mode.Height, mode.RefreshMillihertz, status,
              (unsigned long long)((answered - sent) / 1000000U));
        __DropSlot(run, slot);
        return __OutcomeFailed;
    }
    status = calls->WaitShown(calls->Context, slot);
    shown = calls->Now(calls->Context);
    *statusOut = status;
    if (status != OS_EOK) {
        ERROR("displaytest: mode %u: %ux%u @ %u mHz: failed, no presented event %llu ms after apply_state: %u",
              index, mode.Width, mode.Height, mode.RefreshMillihertz,
              (unsigned long long)((shown - sent) / 1000000U), status);
        __DropSlot(run, slot);
        return __OutcomeFailed;
    }

    // The image before is no longer on the screen.
    __DropSlot(run, 1U - slot);
    run->Shown = slot;
    run->ShownMode = index;
    NOTICE("displaytest: mode %u: %ux%u @ %u mHz%s: shown after %llu ms, apply_state answered after %llu ms",
           index, mode.Width, mode.Height, mode.RefreshMillihertz, mode.Preferred ? " (preferred)" : "",
           (unsigned long long)((shown - sent) / 1000000U), (unsigned long long)((answered - sent) / 1000000U));
    return __OutcomeShown;
}

oserr_t
DisplayModesRun(
    _In_ const struct DisplayModesCalls* calls,
    _In_ uint32_t                        modeCount)
{
    struct __Run   run = { .Calls = calls };
    enum __Outcome outcome;
    oserr_t        status = OS_EOK;
    oserr_t        firstFailure = OS_EOK;
    oserr_t        modeStatus;

    NOTICE("displaytest: modes: the output has %u modes, each is held for %llu s", modeCount,
           (unsigned long long)(DISPLAY_MODES_HOLD_NS / 1000000000U));
    for (uint32_t i = 0; i < modeCount; i++) {
        outcome = __ShowMode(&run, i, &modeStatus);
        run.Counts[outcome]++;
        if (outcome == __OutcomeSkipped) {
            continue;
        }
        if (outcome == __OutcomeFailed && firstFailure == OS_EOK) {
            firstFailure = modeStatus;
        }

        // The state of the output is not known after a failure, so mode 0 comes back
        // before the next mode is tried.
        if (outcome == __OutcomeFailed && __ShowMode(&run, 0, &status) != __OutcomeShown) {
            break;
        }
        calls->Sleep(calls->Context, DISPLAY_MODES_HOLD_NS);
    }

    if (status == OS_EOK && (run.Slots[run.Shown] != __SlotInUse || run.ShownMode != 0)) {
        (void)__ShowMode(&run, 0, &status);
    }
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL modes: %u shown, %u skipped, %u failed, mode 0 cannot be shown again: %u",
              run.Counts[__OutcomeShown], run.Counts[__OutcomeSkipped], run.Counts[__OutcomeFailed], status);
        return status;
    }
    if (firstFailure != OS_EOK) {
        ERROR("displaytest: FAIL modes: %u shown, %u skipped, %u failed, mode 0 is shown again",
              run.Counts[__OutcomeShown], run.Counts[__OutcomeSkipped], run.Counts[__OutcomeFailed]);
        return firstFailure;
    }
    NOTICE("displaytest: PASS modes: %u shown, %u skipped, %u failed, mode 0 is shown again",
           run.Counts[__OutcomeShown], run.Counts[__OutcomeSkipped], run.Counts[__OutcomeFailed]);
    return OS_EOK;
}
