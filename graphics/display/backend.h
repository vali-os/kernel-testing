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
 * Display test backend
 * - Stands in for the hardware side of a display module. It records every
 *   call, can fail each kind of call on request, and keeps a record of each
 *   storage it made, so a test can check that storage is freed exactly once
 *   and never while a list may still read it.
 * - Also the test double of the control check.
 */

#ifndef __DISPLAY_TEST_BACKEND_H__
#define __DISPLAY_TEST_BACKEND_H__

#include <display/backend.h>

#define DISPLAY_TEST_OUTPUTS 2U
#define DISPLAY_TEST_MODES 2U
#define DISPLAY_TEST_STORAGES 64U

// Limits of the test service. Small, so the tests can reach them.
#define DISPLAY_TEST_SESSIONS 3U
#define DISPLAY_TEST_IMAGES 3U
#define DISPLAY_TEST_STRIDE_ALIGNMENT 64U
// 64 by 32 pixels with a stride of 256 bytes, or one 1920x1080 image
// with room to spare.
#define DISPLAY_TEST_MAX_IMAGE_BYTES (16U * 1024U * 1024U)
#define DISPLAY_TEST_DEVICE_ID 7U
#define DISPLAY_TEST_GENERATION 11U

// Extra bytes the backend adds to each storage, as a page rounding would.
#define DISPLAY_TEST_STORAGE_SLACK 100U

enum DisplayTestStorageState {
    DisplayTestStorageUnused,
    DisplayTestStorageLive,
    DisplayTestStorageFreed
};

/**
 * One storage the backend made.
 * DestroyCalls: Every DestroyImage call for it, failed ones included.
 * FreedWhileShown: Counts the frees while a list of the hardware model could
 *                  still read it.
 */
struct DisplayTestStorage {
    enum DisplayTestStorageState State;
    uint64_t                     Size;
    uint64_t                     Receiver;
    uint32_t                     DestroyCalls;
    uint32_t                     FreedWhileShown;
};

// Lists the model of an output keeps: the one shown and those not taken.
#define DISPLAY_TEST_LISTS 4U

/**
 * One list the backend got.
 * Storage: NULL for a list that turns the output off.
 */
struct DisplayTestList {
    uint64_t                   Sequence;
    struct DisplayTestStorage* Storage;
    uint32_t                   ModeIndex;
};

/**
 * The model of the hardware of one output. Lists holds the list the
 * hardware shows first, then the lists it was given and has not taken, in
 * order. The hardware may read the storage of every one of them.
 */
struct DisplayTestOutput {
    struct DisplayTestList Lists[DISPLAY_TEST_LISTS];
    uint32_t               ListCount;
};

/**
 * Fail*: When not OS_EOK, the next call of that kind returns this error and
 *        the value goes back to OS_EOK.
 * ShortStorage: When set, CreateImage makes storage one byte smaller than
 *               it was asked for, once.
 * Hardware: The model of each output.
 */
struct DisplayTestBackend {
    struct DisplayOutputInfo  Outputs[DISPLAY_TEST_OUTPUTS];
    struct DisplayMode        Modes[DISPLAY_TEST_OUTPUTS][DISPLAY_TEST_MODES];
    struct DisplayTestStorage Storages[DISPLAY_TEST_STORAGES];
    uint32_t                  StorageCount;
    struct DisplayTestOutput  Hardware[DISPLAY_TEST_OUTPUTS];
    uint32_t                  DescribeCalls;
    uint32_t                  CreateCalls;
    uint32_t                  ApplyCalls;
    uint32_t                  PresentCalls;
    oserr_t                   FailDescribe;
    oserr_t                   FailCreate;
    oserr_t                   FailDestroy;
    oserr_t                   FailApply;
    oserr_t                   FailPresent;
    uint32_t                  ShortStorage;
};

/**
 * The control check double. It refuses the callers whose endpoint is
 * RefusedEndpoint with RefusedStatus, and allows the others.
 */
struct DisplayTestControl {
    uint64_t RefusedEndpoint;
    oserr_t  RefusedStatus;
    uint32_t Calls;
};

/**
 * @brief Sets up the backend with two outputs. Output 0 is connected and
 * has the modes 64x32 and 32x16. Output 1 state is unknown and has the mode
 * 64x32.
 */
void
DisplayTestBackendInitialize(
    _Out_ struct DisplayTestBackend* backend);

/**
 * @brief The backend calls with backend as their device.
 */
struct DisplayBackend
DisplayTestBackendCalls(
    _In_ struct DisplayTestBackend* backend);

/**
 * @brief The control check with control as its context.
 */
struct DisplayControlCheck
DisplayTestControlCheck(
    _In_ struct DisplayTestControl* control);

/**
 * @brief The device info of the test service.
 */
struct DisplayDeviceInfo
DisplayTestDeviceInfo(void);

/**
 * @brief Lets the hardware model of an output take the list with this
 * sequence. Older lists of the output are dropped from the model.
 * Aborts the test when the model has no such list.
 */
void
DisplayTestBackendTake(
    _In_ struct DisplayTestBackend* backend,
    _In_ uint32_t                   output,
    _In_ uint64_t                   sequence);

/**
 * @brief The newest list the backend got for an output, or NULL.
 */
const struct DisplayTestList*
DisplayTestBackendNewest(
    _In_ const struct DisplayTestBackend* backend,
    _In_ uint32_t                         output);

/**
 * @brief Counts the storages that are live.
 */
uint32_t
DisplayTestLiveStorages(
    _In_ const struct DisplayTestBackend* backend);

/**
 * @brief Checks every storage: freed at most once, never while a list
 * showed it. Aborts the test otherwise.
 */
void
DisplayTestCheckStorages(
    _In_ const struct DisplayTestBackend* backend);

#endif //!__DISPLAY_TEST_BACKEND_H__
