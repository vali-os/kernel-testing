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
 * - Also the test double of the control check, and a fake render source:
 *   a progress record the test writes, which the backend's render source
 *   calls read.
 */

#ifndef __DISPLAY_TEST_BACKEND_H__
#define __DISPLAY_TEST_BACKEND_H__

#include <ddk/display/service.h>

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

// The number of the first mode list of an output. The outputs have different
// numbers, so a state that names the list of another output is refused.
#define DISPLAY_TEST_LIST_NUMBER(output) (5U + (output))

// Extra bytes the backend adds to each storage, as a page rounding would.
#define DISPLAY_TEST_STORAGE_SLACK 100U

enum DisplayTestStorageState {
    DisplayTestStorageUnused,
    DisplayTestStorageLive,
    DisplayTestStorageFreed
};

enum DisplayTestShareState {
    DisplayTestNotShared,
    DisplayTestShared
};

/**
 * One storage the backend made.
 * DestroyCalls: Every DestroyImage call for it, failed ones included.
 * FreedWhileShown: Counts the frees while a list of the hardware model could
 *                  still read it.
 * Share: Whether its shared token exists. ShareImage makes it, UnshareImage
 *        revokes it.
 * ShareCalls, UnshareCalls: Every call for it, failed ones included.
 * SharedToken: The last shared token ShareImage made for it.
 * FreedWhileShared: Counts the frees while its shared token still existed.
 * Token: The token CreateImage made for it, which only its receiver can
 *        attach.
 */
struct DisplayTestStorage {
    enum DisplayTestStorageState State;
    uint64_t                     Size;
    uint64_t                     Receiver;
    GrantToken_t                 Token;
    uint32_t                     DestroyCalls;
    uint32_t                     FreedWhileShown;
    enum DisplayTestShareState   Share;
    uint32_t                     ShareCalls;
    uint32_t                     UnshareCalls;
    GrantToken_t                 SharedToken;
    uint32_t                     FreedWhileShared;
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
 * TakenSequence: The sequence of the last list the hardware took, 0 before
 *                the first.
 */
struct DisplayTestOutput {
    struct DisplayTestList Lists[DISPLAY_TEST_LISTS];
    uint32_t               ListCount;
    uint64_t               TakenSequence;
};

/**
 * What the backend does with a list while the hardware has not taken the
 * list before it.
 * DisplayTestPendingAccepted: It accepts the list. The model keeps both.
 * DisplayTestPendingRefused: Apply and Present answer OS_EBUSY, as
 *     bcm-display does while its PendingAction is set
 *     (modules/graphics/bcm-display/module/service.c). display-common sends
 *     no list of a client while one is pending, so only the list of close
 *     that turns the output off meets this.
 */
enum DisplayTestPendingRule {
    DisplayTestPendingAccepted,
    DisplayTestPendingRefused
};

// Fake render sources one test can make.
#define DISPLAY_TEST_SOURCES 16U

enum DisplayTestSourceState {
    DisplayTestSourceUnused,
    DisplayTestSourceLive,
    DisplayTestSourceDestroyed
};

/**
 * One fake render source: the progress record of a graphics session, as the
 * test sets it.
 * Progress: What Read returns.
 * ReadCalls: Every Read of it. Read of a destroyed source stops the test.
 * DestroyCalls: Every Destroy of it. A second Destroy stops the test.
 */
struct DisplayTestSource {
    enum DisplayTestSourceState  State;
    struct DisplayRenderProgress Progress;
    uint32_t                     ReadCalls;
    uint32_t                     DestroyCalls;
};

/**
 * What the backend was told about changed rows (UpdateRows).
 * Calls: Every call. The other fields are those of the last one.
 */
struct DisplayTestRows {
    uint32_t Calls;
    uint32_t Output;
    uint32_t FirstRow;
    uint32_t RowCount;
};

/**
 * Hardware cursor state recorded by the test backend.
 */
struct DisplayTestCursor {
    uint32_t                   SetCalls;
    uint32_t                   MoveCalls;
    uint32_t                   Visible;
    uint32_t                   Output;
    struct DisplayTestStorage* Storage;
    int32_t                    X;
    int32_t                    Y;
    uint32_t                   HotX;
    uint32_t                   HotY;
};

/**
 * Fail*: When not OS_EOK, the next call of that kind returns this error and
 *        the value goes back to OS_EOK.
 * FailSwitch: As the Fail values, for the next Apply that shows an image. The
 *             backend has stopped the output for it, so it drops every list of
 *             the model and calls DisplayServiceOutputStopped before it
 *             answers, as display/backend.h asks for.
 * Service: The service DisplayServiceOutputStopped is called for.
 * ShortStorage: When set, CreateImage makes storage one byte smaller than
 *               it was asked for, once.
 * Hardware: The model of each output.
 * Sources: The fake render sources, made with DisplayTestNewSource.
 * AttachCalls, LastAttach: Every successful Attach, and its last request.
 * HeldCalls: Every PresentHeld.
 * PendingRule: See enum DisplayTestPendingRule. Accepted after
 *              DisplayTestBackendInitialize.
 * BusyRefusals: Every list refused by PendingRule.
 * Rows: The changed rows of a backend that copies.
 * OnUpdateRows: When set, it runs for every UpdateRows, for a test that keeps a
 *               copy of the screen.
 * CopyingOps: The calls of DisplayTestCopyingBackendCalls.
 */
struct DisplayTestBackend {
    struct DisplayOutputInfo          Outputs[DISPLAY_TEST_OUTPUTS];
    struct DisplayMode                Modes[DISPLAY_TEST_OUTPUTS][DISPLAY_TEST_MODES];
    struct DisplayTestStorage         Storages[DISPLAY_TEST_STORAGES];
    uint32_t                          StorageCount;
    struct DisplayTestOutput          Hardware[DISPLAY_TEST_OUTPUTS];
    uint32_t                          DescribeCalls;
    uint32_t                          CreateCalls;
    uint32_t                          ApplyCalls;
    uint32_t                          PresentCalls;
    oserr_t                           FailDescribe;
    oserr_t                           FailCreate;
    oserr_t                           FailDestroy;
    oserr_t                           FailShare;
    oserr_t                           FailUnshare;
    oserr_t                           FailApply;
    oserr_t                           FailPresent;
    oserr_t                           FailSwitch;
    struct DisplayService*            Service;
    uint32_t                          ShortStorage;
    struct DisplayTestSource          Sources[DISPLAY_TEST_SOURCES];
    uint32_t                          SourceCount;
    uint32_t                          AttachCalls;
    struct DisplayRenderSourceRequest LastAttach;
    oserr_t                           FailAttach;
    uint32_t                          HeldCalls;
    enum DisplayTestPendingRule       PendingRule;
    uint32_t                          BusyRefusals;
    struct DisplayTestRows            Rows;
    void                              (*OnUpdateRows)(const struct DisplayTestRows* rows);
    struct DisplayBackendOps          CopyingOps;
    struct DisplayTestCursor          Cursor;
    oserr_t                           FailSetCursor;
    oserr_t                           FailMoveCursor;
    struct DisplayBackendOps          CursorOps;
};

/**
 * The control check double. It refuses the callers whose endpoint is
 * RefusedEndpoint with RefusedStatus, and allows the others.
 * Calls: Every check for a control session.
 * ConsoleCalls: Every check for the console session.
 */
struct DisplayTestControl {
    uint64_t RefusedEndpoint;
    oserr_t  RefusedStatus;
    uint32_t Calls;
    uint32_t ConsoleCalls;
};

/**
 * @brief Sets up the backend with two outputs. Output 0 is connected and
 * has the modes 64x32, which is preferred, and 32x16. Output 1 state is unknown
 * and has the mode 64x32.
 */
void
DisplayTestBackendInitialize(
    _Out_ struct DisplayTestBackend* backend);

/**
 * @brief The backend calls with backend as their device, the render source
 * calls included.
 */
struct DisplayBackend
DisplayTestBackendCalls(
    _In_ struct DisplayTestBackend* backend);

/**
 * @brief The backend calls of a display that copies images to the screen: with
 * UpdateRows, and without render source calls.
 */
struct DisplayBackend
DisplayTestCopyingBackendCalls(
    _In_ struct DisplayTestBackend* backend);

/**
 * @brief The backend calls of a display with a hardware cursor plane: with
 * SetCursor and MoveCursor.
 */
struct DisplayBackend
DisplayTestCursorBackendCalls(
    _In_ struct DisplayTestBackend* backend);

/**
 * @brief Makes a live fake render source of a graphics session with this
 * generation. Its state is Open and no job was accepted yet.
 */
struct DisplayTestSource*
DisplayTestNewSource(
    _In_ struct DisplayTestBackend* backend,
    _In_ uint64_t                   sessionGeneration);

/**
 * @brief Sets the request IDs of a fake source, and counts one change.
 */
void
DisplayTestSourceSet(
    _In_ struct DisplayTestSource* source,
    _In_ uint64_t                  acceptedThrough,
    _In_ uint64_t                  endedThrough);

/**
 * @brief Counts the fake render sources that are live.
 */
uint32_t
DisplayTestLiveSources(
    _In_ const struct DisplayTestBackend* backend);

/**
 * @brief The checks for control and the console, with control as their context.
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
 * showed it and never while its shared token existed. Aborts the test
 * otherwise.
 */
void
DisplayTestCheckStorages(
    _In_ const struct DisplayTestBackend* backend);

#endif //!__DISPLAY_TEST_BACKEND_H__
