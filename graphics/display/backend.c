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
 */

#include <assert.h>
#include <string.h>
#include "backend.h"
#include "lock.h"

// The first export ID of the fake grant tokens. Each storage adds its index.
#define __TOKEN_EXPORT_BASE 1000U

// The first export ID of the fake shared tokens. Each storage adds its index
// times __SHARE_EXPORT_STEP and the number of its earlier shares, so a new
// shared token differs from a revoked one.
#define __SHARE_EXPORT_BASE 2000U
#define __SHARE_EXPORT_STEP 100U

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

static oserr_t
__DescribeOutput(
    _In_  void*                     device,
    _In_  uint32_t                  output,
    _Out_ struct DisplayOutputInfo* infoOut)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    DisplayTestLockNeeded();
    backend->DescribeCalls++;
    status = __TakeFailure(&backend->FailDescribe);
    if (status != OS_EOK) {
        return status;
    }
    assert(output < DISPLAY_TEST_OUTPUTS);
    *infoOut = backend->Outputs[output];
    return OS_EOK;
}

static oserr_t
__DescribeMode(
    _In_  void*               device,
    _In_  uint32_t            output,
    _In_  uint32_t            index,
    _Out_ struct DisplayMode* modeOut)
{
    struct DisplayTestBackend* backend = device;

    DisplayTestLockNeeded();
    backend->DescribeCalls++;
    assert(output < DISPLAY_TEST_OUTPUTS && index < backend->Outputs[output].ModeCount);
    *modeOut = backend->Modes[output][index];
    return OS_EOK;
}

/**
 * @brief Fills a grant token that passes the field checks of
 * os/convert/grants.h. No kernel is involved, so it grants nothing.
 */
static void
__FakeToken(
    _In_  uint32_t      index,
    _In_  uint64_t      receiver,
    _In_  uint64_t      size,
    _Out_ GrantToken_t* token)
{
    memset(token, 0, sizeof(*token));
    token->Version = GRANT_TOKEN_VERSION;
    token->ExportGlobalHandleID = __TOKEN_EXPORT_BASE + index;
    token->ControlHandleID = token->ExportGlobalHandleID;
    token->Options.ResourceType = GrantTokenResourceTypeSHM;
    token->Options.TargetType = GrantTokenTargetTypeSpecific;
    token->Options.TargetGlobalHandleID = (uuid_t)receiver;
    token->Options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    token->Options.Data.SHM.Length = (uint32_t)size;
    memset(token->Secret, (int)(index + 1), sizeof(token->Secret));
}

static oserr_t
__CreateImage(
    _In_  void*                                 device,
    _In_  const struct DisplayImageDescription* description,
    _In_  uint64_t                              size,
    _In_  uint64_t                              receiver,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    struct DisplayTestBackend* backend = device;
    struct DisplayTestStorage* storage;
    oserr_t                    status;

    (void)description;
    DisplayTestLockNeeded();
    backend->CreateCalls++;
    status = __TakeFailure(&backend->FailCreate);
    if (status != OS_EOK) {
        return status;
    }
    assert(backend->StorageCount < DISPLAY_TEST_STORAGES);
    storage = &backend->Storages[backend->StorageCount];
    storage->State = DisplayTestStorageLive;
    storage->Receiver = receiver;
    storage->Size = size + DISPLAY_TEST_STORAGE_SLACK;
    if (backend->ShortStorage) {
        backend->ShortStorage = 0;
        storage->Size = size - 1;
    }

    storageOut->Storage = storage;
    storageOut->Size = storage->Size;
    __FakeToken(backend->StorageCount, receiver, storage->Size, &storageOut->Token);
    storage->Token = storageOut->Token;
    backend->StorageCount++;
    return OS_EOK;
}

/**
 * @brief Tells whether a list of the hardware model may still read storage.
 */
static bool
__HardwareReads(
    _In_ const struct DisplayTestBackend* backend,
    _In_ const struct DisplayTestStorage* storage)
{
    uint32_t output;
    uint32_t i;

    for (output = 0; output < DISPLAY_TEST_OUTPUTS; output++) {
        for (i = 0; i < backend->Hardware[output].ListCount; i++) {
            if (backend->Hardware[output].Lists[i].Storage == storage) {
                return true;
            }
        }
    }
    return false;
}

static oserr_t
__DestroyImage(
    _In_ void*                             device,
    _In_ const struct DisplayImageStorage* imageStorage)
{
    struct DisplayTestBackend* backend = device;
    struct DisplayTestStorage* storage = imageStorage->Storage;
    oserr_t                    status;

    DisplayTestLockNeeded();
    storage->DestroyCalls++;
    status = __TakeFailure(&backend->FailDestroy);
    if (status != OS_EOK) {
        return status;
    }
    assert(storage->State == DisplayTestStorageLive);
    if (__HardwareReads(backend, storage)) {
        storage->FreedWhileShown++;
    }
    if (storage->Share == DisplayTestShared) {
        storage->FreedWhileShared++;
    }
    storage->State = DisplayTestStorageFreed;
    return OS_EOK;
}

/**
 * @brief Makes a fake shared token: receiver Any, read and write, for the
 * whole storage. Like __FakeToken it passes the field checks and grants
 * nothing.
 */
static oserr_t
__ShareImage(
    _In_  void*                             device,
    _In_  const struct DisplayImageStorage* imageStorage,
    _Out_ GrantToken_t*                     tokenOut)
{
    struct DisplayTestBackend* backend = device;
    struct DisplayTestStorage* storage = imageStorage->Storage;
    uint32_t                   index = (uint32_t)(storage - backend->Storages);
    GrantToken_t               token;
    oserr_t                    status;

    DisplayTestLockNeeded();
    storage->ShareCalls++;
    status = __TakeFailure(&backend->FailShare);
    if (status != OS_EOK) {
        return status;
    }
    assert(storage->State == DisplayTestStorageLive && storage->Share == DisplayTestNotShared);
    memset(&token, 0, sizeof(token));
    token.Version = GRANT_TOKEN_VERSION;
    token.ExportGlobalHandleID = __SHARE_EXPORT_BASE + index * __SHARE_EXPORT_STEP + storage->ShareCalls;
    token.ControlHandleID = token.ExportGlobalHandleID;
    token.Options.ResourceType = GrantTokenResourceTypeSHM;
    token.Options.TargetType = GrantTokenTargetTypeAny;
    token.Options.TargetGlobalHandleID = UUID_INVALID;
    token.Options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    token.Options.Data.SHM.Length = (uint32_t)storage->Size;
    memset(token.Secret, (int)(0x80U + index), sizeof(token.Secret));
    storage->SharedToken = token;
    storage->Share = DisplayTestShared;
    *tokenOut = token;
    return OS_EOK;
}

static oserr_t
__UnshareImage(
    _In_ void*                             device,
    _In_ const struct DisplayImageStorage* imageStorage,
    _In_ const GrantToken_t*               token)
{
    struct DisplayTestBackend* backend = device;
    struct DisplayTestStorage* storage = imageStorage->Storage;
    oserr_t                    status;

    DisplayTestLockNeeded();
    storage->UnshareCalls++;
    status = __TakeFailure(&backend->FailUnshare);
    if (status != OS_EOK) {
        return status;
    }
    // Only the token ShareImage made can be revoked, and only once.
    assert(storage->Share == DisplayTestShared);
    assert(token->ControlHandleID == storage->SharedToken.ControlHandleID);
    storage->Share = DisplayTestNotShared;
    return OS_EOK;
}

static void
__AddList(
    _In_ struct DisplayTestBackend*   backend,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct DisplayTestOutput* hardware = &backend->Hardware[output];
    struct DisplayTestList*   list;

    assert(output < DISPLAY_TEST_OUTPUTS && hardware->ListCount < DISPLAY_TEST_LISTS);
    list = &hardware->Lists[hardware->ListCount++];
    list->Sequence = sequence;
    list->Storage = scanout != NULL ? scanout->Storage : NULL;
    list->ModeIndex = scanout != NULL ? scanout->ModeIndex : 0;
}

/**
 * @brief Tells whether the backend refuses a new list of an output, see
 * enum DisplayTestPendingRule.
 */
static bool
__RefusesWhilePending(
    _In_ struct DisplayTestBackend* backend,
    _In_ uint32_t                   output)
{
    const struct DisplayTestOutput* hardware = &backend->Hardware[output];

    if (backend->PendingRule != DisplayTestPendingRefused || hardware->ListCount == 0) {
        return false;
    }
    if (hardware->Lists[hardware->ListCount - 1].Sequence <= hardware->TakenSequence) {
        return false;
    }
    backend->BusyRefusals++;
    return true;
}

static oserr_t
__Apply(
    _In_ void*                        device,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    DisplayTestLockNeeded();
    backend->ApplyCalls++;
    status = __TakeFailure(&backend->FailApply);
    if (status != OS_EOK) {
        return status;
    }
    assert(output < DISPLAY_TEST_OUTPUTS);
    if (__RefusesWhilePending(backend, output)) {
        return OS_EBUSY;
    }
    if (scanout != NULL) {
        status = __TakeFailure(&backend->FailSwitch);
        if (status != OS_EOK) {
            backend->Hardware[output].ListCount = 0;
            assert(DisplayServiceOutputStopped(backend->Service, output) == OS_EOK);
            return status;
        }
    }
    __AddList(backend, output, scanout, sequence);
    return OS_EOK;
}

static oserr_t
__Present(
    _In_ void*                        device,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    DisplayTestLockNeeded();
    backend->PresentCalls++;
    status = __TakeFailure(&backend->FailPresent);
    if (status != OS_EOK) {
        return status;
    }
    assert(scanout != NULL && output < DISPLAY_TEST_OUTPUTS);
    if (__RefusesWhilePending(backend, output)) {
        return OS_EBUSY;
    }

    // A present keeps the mode of the output, so the output must be on.
    assert(DisplayTestBackendNewest(backend, output) != NULL);
    assert(DisplayTestBackendNewest(backend, output)->Storage != NULL);
    __AddList(backend, output, scanout, sequence);
    return OS_EOK;
}

static void
__UpdateRows(
    _In_ void*    device,
    _In_ uint32_t output,
    _In_ uint32_t firstRow,
    _In_ uint32_t rowCount)
{
    struct DisplayTestBackend* backend = device;

    DisplayTestLockNeeded();
    assert(output < DISPLAY_TEST_OUTPUTS && rowCount != 0);
    backend->Rows = (struct DisplayTestRows) {
        .Calls = backend->Rows.Calls + 1U,
        .Output = output,
        .FirstRow = firstRow,
        .RowCount = rowCount
    };
    if (backend->OnUpdateRows != NULL) {
        backend->OnUpdateRows(&backend->Rows);
    }
}

static oserr_t
__SetCursor(
    _In_ void*                       device,
    _In_ uint32_t                    output,
    _In_ const struct DisplayCursor* cursor)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    DisplayTestLockNeeded();
    assert(output < DISPLAY_TEST_OUTPUTS);
    backend->Cursor.SetCalls++;
    status = __TakeFailure(&backend->FailSetCursor);
    if (status != OS_EOK) {
        return status;
    }
    backend->Cursor.Output = output;
    if (cursor == NULL) {
        backend->Cursor.Visible = 0;
        backend->Cursor.Storage = NULL;
        backend->Cursor.X = 0;
        backend->Cursor.Y = 0;
        backend->Cursor.HotX = 0;
        backend->Cursor.HotY = 0;
        return OS_EOK;
    }
    backend->Cursor.Visible = 1;
    backend->Cursor.Storage = cursor->Storage;
    backend->Cursor.X = cursor->X;
    backend->Cursor.Y = cursor->Y;
    backend->Cursor.HotX = cursor->HotX;
    backend->Cursor.HotY = cursor->HotY;
    return OS_EOK;
}

static oserr_t
__MoveCursor(
    _In_ void*    device,
    _In_ uint32_t output,
    _In_ int32_t  x,
    _In_ int32_t  y)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    DisplayTestLockNeeded();
    assert(output < DISPLAY_TEST_OUTPUTS);
    assert(backend->Cursor.Visible != 0);
    backend->Cursor.MoveCalls++;
    status = __TakeFailure(&backend->FailMoveCursor);
    if (status != OS_EOK) {
        return status;
    }
    backend->Cursor.Output = output;
    backend->Cursor.X = x;
    backend->Cursor.Y = y;
    return OS_EOK;
}

static oserr_t
__AttachRenderSource(
    _In_ void*                                    device,
    _In_ const struct DisplayRenderSourceRequest* request)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    status = __TakeFailure(&backend->FailAttach);
    if (status != OS_EOK) {
        return status;
    }
    backend->AttachCalls++;
    backend->LastAttach = *request;
    return OS_EOK;
}

static void
__ReadRenderSource(
    _In_  void*                         device,
    _In_  void*                         context,
    _Out_ struct DisplayRenderProgress* progressOut)
{
    struct DisplayTestSource* source = context;

    (void)device;
    assert(source->State == DisplayTestSourceLive);
    source->ReadCalls++;
    *progressOut = source->Progress;
}

static void
__DestroyRenderSource(
    _In_ void* device,
    _In_ void* context)
{
    struct DisplayTestSource* source = context;

    (void)device;
    assert(source->State == DisplayTestSourceLive);
    source->DestroyCalls++;
    source->State = DisplayTestSourceDestroyed;
}

static void
__PresentHeld(
    _In_ void* device)
{
    struct DisplayTestBackend* backend = device;

    backend->HeldCalls++;
}

static const struct DisplayRenderSourceOps g_renderOps = {
    .Attach      = __AttachRenderSource,
    .Read        = __ReadRenderSource,
    .Destroy     = __DestroyRenderSource,
    .PresentHeld = __PresentHeld
};

static const struct DisplayBackendOps g_backendOps = {
    .DescribeOutput = __DescribeOutput,
    .DescribeMode   = __DescribeMode,
    .CreateImage    = __CreateImage,
    .DestroyImage   = __DestroyImage,
    .ShareImage     = __ShareImage,
    .UnshareImage   = __UnshareImage,
    .Apply          = __Apply,
    .Present        = __Present
};

void
DisplayTestBackendInitialize(
    _Out_ struct DisplayTestBackend* backend)
{
    memset(backend, 0, sizeof(*backend));
    backend->Outputs[0].State = DisplayOutputConnected;
    backend->Outputs[0].ModeCount = 2;
    backend->Outputs[0].ListNumber = DISPLAY_TEST_LIST_NUMBER(0);
    backend->Modes[0][0] = (struct DisplayMode) {
        .Width = 64, .Height = 32, .RefreshRate = 60000, .Flags = DISPLAY_MODE_PREFERRED
    };
    backend->Modes[0][1] = (struct DisplayMode) { .Width = 32, .Height = 16, .RefreshRate = 50000 };
    backend->Outputs[1].State = DisplayOutputUnknown;
    backend->Outputs[1].ModeCount = 1;
    backend->Outputs[1].ListNumber = DISPLAY_TEST_LIST_NUMBER(1);
    backend->Modes[1][0] = (struct DisplayMode) { .Width = 64, .Height = 32, .RefreshRate = 60000 };
}

struct DisplayBackend
DisplayTestBackendCalls(
    _In_ struct DisplayTestBackend* backend)
{
    struct DisplayBackend calls = {
        .Ops = &g_backendOps,
        .RenderSources = &g_renderOps,
        .Device = backend
    };
    return calls;
}

struct DisplayBackend
DisplayTestCopyingBackendCalls(
    _In_ struct DisplayTestBackend* backend)
{
    struct DisplayBackend calls = {
        .Ops = &backend->CopyingOps,
        .RenderSources = NULL,
        .Device = backend
    };

    backend->CopyingOps = g_backendOps;
    backend->CopyingOps.UpdateRows = __UpdateRows;
    return calls;
}

struct DisplayBackend
DisplayTestCursorBackendCalls(
    _In_ struct DisplayTestBackend* backend)
{
    struct DisplayBackend calls = {
        .Ops = &backend->CursorOps,
        .RenderSources = NULL,
        .Device = backend
    };

    backend->CursorOps = g_backendOps;
    backend->CursorOps.SetCursor = __SetCursor;
    backend->CursorOps.MoveCursor = __MoveCursor;
    return calls;
}

struct DisplayTestSource*
DisplayTestNewSource(
    _In_ struct DisplayTestBackend* backend,
    _In_ uint64_t                   sessionGeneration)
{
    struct DisplayTestSource* source;

    assert(backend->SourceCount < DISPLAY_TEST_SOURCES);
    source = &backend->Sources[backend->SourceCount++];
    source->State = DisplayTestSourceLive;
    source->Progress = (struct DisplayRenderProgress) {
        .Changes = 1,
        .State = DisplayRenderSessionOpen,
        .SessionGeneration = sessionGeneration
    };
    return source;
}

void
DisplayTestSourceSet(
    _In_ struct DisplayTestSource* source,
    _In_ uint64_t                  acceptedThrough,
    _In_ uint64_t                  endedThrough)
{
    source->Progress.AcceptedThrough = acceptedThrough;
    source->Progress.EndedThrough = endedThrough;
    source->Progress.Changes++;
}

uint32_t
DisplayTestLiveSources(
    _In_ const struct DisplayTestBackend* backend)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < backend->SourceCount; i++) {
        if (backend->Sources[i].State == DisplayTestSourceLive) {
            count++;
        }
    }
    return count;
}

static oserr_t
__CheckCaller(
    _In_ const struct DisplayTestControl* control,
    _In_ const struct DisplayCaller*      caller)
{
    if (control->RefusedEndpoint != 0 && caller->Endpoint == control->RefusedEndpoint) {
        return control->RefusedStatus;
    }
    return OS_EOK;
}

static oserr_t
__CheckControl(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    struct DisplayTestControl* control = context;

    control->Calls++;
    return __CheckCaller(control, caller);
}

static oserr_t
__CheckConsole(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    struct DisplayTestControl* control = context;

    control->ConsoleCalls++;
    return __CheckCaller(control, caller);
}

struct DisplayControlCheck
DisplayTestControlCheck(
    _In_ struct DisplayTestControl* control)
{
    struct DisplayControlCheck check = {
        .Check = __CheckControl,
        .CheckConsole = __CheckConsole,
        .Context = control
    };
    return check;
}

struct DisplayDeviceInfo
DisplayTestDeviceInfo(void)
{
    struct DisplayDeviceInfo info = {
        .DeviceId = DISPLAY_TEST_DEVICE_ID,
        .DeviceGeneration = DISPLAY_TEST_GENERATION,
        .Backend = DisplayBackendTest,
        .MaxSessions = DISPLAY_TEST_SESSIONS,
        .OutputCount = DISPLAY_TEST_OUTPUTS,
        .MaxImagesPerSession = DISPLAY_TEST_IMAGES,
        .MaxImageBytes = DISPLAY_TEST_MAX_IMAGE_BYTES,
        .Formats = DISPLAY_FORMAT_BIT(DisplayFormatXrgb8888) | DISPLAY_FORMAT_BIT(DisplayFormatArgb8888),
        .StrideAlignment = DISPLAY_TEST_STRIDE_ALIGNMENT
    };
    return info;
}

void
DisplayTestBackendTake(
    _In_ struct DisplayTestBackend* backend,
    _In_ uint32_t                   output,
    _In_ uint64_t                   sequence)
{
    struct DisplayTestOutput* hardware = &backend->Hardware[output];
    uint32_t                  taken;
    uint32_t                  i;

    for (taken = 0; taken < hardware->ListCount; taken++) {
        if (hardware->Lists[taken].Sequence == sequence) {
            break;
        }
    }
    assert(taken < hardware->ListCount);
    for (i = taken; i < hardware->ListCount; i++) {
        hardware->Lists[i - taken] = hardware->Lists[i];
    }
    hardware->ListCount -= taken;
    hardware->TakenSequence = sequence;
}

const struct DisplayTestList*
DisplayTestBackendNewest(
    _In_ const struct DisplayTestBackend* backend,
    _In_ uint32_t                         output)
{
    const struct DisplayTestOutput* hardware = &backend->Hardware[output];

    if (hardware->ListCount == 0) {
        return NULL;
    }
    return &hardware->Lists[hardware->ListCount - 1];
}

uint32_t
DisplayTestLiveStorages(
    _In_ const struct DisplayTestBackend* backend)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < backend->StorageCount; i++) {
        if (backend->Storages[i].State == DisplayTestStorageLive) {
            count++;
        }
    }
    return count;
}

void
DisplayTestCheckStorages(
    _In_ const struct DisplayTestBackend* backend)
{
    uint32_t i;

    for (i = 0; i < backend->StorageCount; i++) {
        assert(backend->Storages[i].FreedWhileShown == 0);
        assert(backend->Storages[i].FreedWhileShared == 0);
    }
}
