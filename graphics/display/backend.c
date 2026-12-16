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

// The first export ID of the fake grant tokens. Each storage adds its index.
#define __TOKEN_EXPORT_BASE 1000U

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

    storage->DestroyCalls++;
    status = __TakeFailure(&backend->FailDestroy);
    if (status != OS_EOK) {
        return status;
    }
    assert(storage->State == DisplayTestStorageLive);
    if (__HardwareReads(backend, storage)) {
        storage->FreedWhileShown++;
    }
    storage->State = DisplayTestStorageFreed;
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

static oserr_t
__Apply(
    _In_ void*                        device,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct DisplayTestBackend* backend = device;
    oserr_t                    status;

    backend->ApplyCalls++;
    status = __TakeFailure(&backend->FailApply);
    if (status != OS_EOK) {
        return status;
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

    backend->PresentCalls++;
    status = __TakeFailure(&backend->FailPresent);
    if (status != OS_EOK) {
        return status;
    }
    assert(scanout != NULL);
    __AddList(backend, output, scanout, sequence);
    return OS_EOK;
}

static const struct DisplayBackendOps g_backendOps = {
    .DescribeOutput = __DescribeOutput,
    .DescribeMode   = __DescribeMode,
    .CreateImage    = __CreateImage,
    .DestroyImage   = __DestroyImage,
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
    backend->Modes[0][0] = (struct DisplayMode) { .Width = 64, .Height = 32, .RefreshRate = 60000 };
    backend->Modes[0][1] = (struct DisplayMode) { .Width = 32, .Height = 16, .RefreshRate = 50000 };
    backend->Outputs[1].State = DisplayOutputUnknown;
    backend->Outputs[1].ModeCount = 1;
    backend->Modes[1][0] = (struct DisplayMode) { .Width = 64, .Height = 32, .RefreshRate = 60000 };
}

struct DisplayBackend
DisplayTestBackendCalls(
    _In_ struct DisplayTestBackend* backend)
{
    struct DisplayBackend calls = {
        .Ops = &g_backendOps,
        .Device = backend
    };
    return calls;
}

static oserr_t
__CheckControl(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    struct DisplayTestControl* control = context;

    control->Calls++;
    if (control->RefusedEndpoint != 0 && caller->Endpoint == control->RefusedEndpoint) {
        return control->RefusedStatus;
    }
    return OS_EOK;
}

struct DisplayControlCheck
DisplayTestControlCheck(
    _In_ struct DisplayTestControl* control)
{
    struct DisplayControlCheck check = {
        .Check = __CheckControl,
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
    }
}
