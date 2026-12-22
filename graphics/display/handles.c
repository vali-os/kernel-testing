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
 * Display test session handles
 */

#include <assert.h>
#include <string.h>
#include "handles.h"

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

// The last reference of a resource went: the kernel queues its ID once.
static void
__DropReference(
    _In_ struct DisplayTestHandles* handles,
    _In_ struct DisplayTestHandle*  handle)
{
    assert(handle->Resource == DisplayTestResourceLive && handle->References != 0);
    handle->References--;
    if (handle->References == 0) {
        handle->Resource = DisplayTestResourceReported;
        assert(handles->ReportedCount < DISPLAY_TEST_HANDLES);
        handles->Reported[handles->ReportedCount++] = handle->Handle.ResourceId;
    }
}

static struct DisplayTestHandle*
__FindToken(
    _In_ struct DisplayTestHandles* handles,
    _In_ uuid_t                     tokenId)
{
    uint32_t i;

    for (i = 0; i < handles->Count; i++) {
        if (handles->Handles[i].Handle.Token.ControlHandleID == tokenId) {
            return &handles->Handles[i];
        }
    }
    return NULL;
}

static oserr_t
__Create(
    _In_  void*                        context,
    _In_  uint64_t                     principal,
    _Out_ struct DisplaySessionHandle* handleOut)
{
    struct DisplayTestHandles* handles = context;
    struct DisplayTestHandle*  handle;
    GrantToken_t*              token;
    oserr_t                    status;

    handles->CreateCalls++;
    handles->LastPrincipal = principal;
    status = __TakeFailure(&handles->FailCreate);
    if (status != OS_EOK) {
        return status;
    }

    // A token addresses a group with a uuid_t. The module refuses a wider
    // principal, as filed does.
    if (principal == 0 || principal > UINT32_MAX) {
        return OS_EPERMISSIONS;
    }
    assert(handles->Count < DISPLAY_TEST_HANDLES);
    handle = &handles->Handles[handles->Count];
    memset(handle, 0, sizeof(*handle));
    handle->Handle.ResourceId = DISPLAY_TEST_RESOURCE_BASE + handles->Count;
    handle->Principal = principal;
    handle->Token = DisplayTestTokenUnused;
    handle->Resource = DisplayTestResourceLive;
    handle->References = 1;

    token = &handle->Handle.Token;
    token->Version = GRANT_TOKEN_VERSION;
    token->ExportGlobalHandleID = DISPLAY_TEST_TOKEN_BASE + handles->Count;
    token->ControlHandleID = token->ExportGlobalHandleID;
    token->Options.ResourceType = GrantTokenResourceTypeProvider;
    token->Options.TargetType = GrantTokenTargetTypeSpecific;
    token->Options.TargetGlobalHandleID = (uuid_t)principal;
    token->Options.Flags = GrantTokenFlagsSingleUse;
    memset(token->Secret, (int)(handles->Count + 1), sizeof(token->Secret));
    if (handles->BadToken) {
        handles->BadToken = 0;
        token->Version = 0;
    }
    handles->Count++;
    *handleOut = handle->Handle;
    return OS_EOK;
}

static oserr_t
__Revoke(
    _In_ void*                              context,
    _In_ const struct DisplaySessionHandle* sessionHandle)
{
    struct DisplayTestHandles* handles = context;
    struct DisplayTestHandle*  handle;
    oserr_t                    status;

    handle = __FindToken(handles, sessionHandle->Token.ControlHandleID);
    assert(handle != NULL && handle->Handle.ResourceId == sessionHandle->ResourceId);
    handle->RevokeCalls++;
    status = __TakeFailure(&handles->FailRevoke);
    if (status != OS_EOK) {
        return status;
    }

    switch (handle->Token) {
        case DisplayTestTokenUnused:
            handle->Token = DisplayTestTokenRevoked;
            __DropReference(handles, handle);
            return OS_EOK;
        case DisplayTestTokenImported:
            handle->Token = DisplayTestTokenFreed;
            return OS_EOK;
        default:
            return OS_ENOENT;
    }
}

struct DisplaySessionHandleOps
DisplayTestHandleCalls(
    _In_ struct DisplayTestHandles* handles)
{
    struct DisplaySessionHandleOps calls = {
        .Create = __Create,
        .Revoke = __Revoke,
        .Context = handles
    };
    return calls;
}

struct DisplayTestHandle*
DisplayTestFindHandle(
    _In_ struct DisplayTestHandles* handles,
    _In_ uuid_t                     resourceId)
{
    uint32_t i;

    for (i = 0; i < handles->Count; i++) {
        if (handles->Handles[i].Handle.ResourceId == resourceId) {
            return &handles->Handles[i];
        }
    }
    return NULL;
}

oserr_t
DisplayTestHandleImport(
    _In_  struct DisplayTestHandles* handles,
    _In_  const GrantToken_t*        token,
    _In_  uint64_t                   principal,
    _Out_ uuid_t*                    resourceOut)
{
    struct DisplayTestHandle* handle;

    // The order of the checks is that of GrantTokenImport: the record, then
    // the group, then whether the token is still active.
    handle = __FindToken(handles, token->ExportGlobalHandleID);
    if (handle == NULL || handle->Token == DisplayTestTokenRevoked || handle->Token == DisplayTestTokenFreed) {
        return OS_EINVALPARAMS;
    }
    if (handle->Principal != principal) {
        return OS_EPERMISSIONS;
    }
    if (handle->Token != DisplayTestTokenUnused) {
        return OS_ECANCELLED;
    }

    // The token hands its reference to the client, so the count stays.
    handle->Token = DisplayTestTokenImported;
    *resourceOut = handle->Handle.ResourceId;
    return OS_EOK;
}

void
DisplayTestHandleRelease(
    _In_ struct DisplayTestHandles* handles,
    _In_ uuid_t                     resourceId)
{
    struct DisplayTestHandle* handle = DisplayTestFindHandle(handles, resourceId);

    assert(handle != NULL);
    assert(handle->Token == DisplayTestTokenImported || handle->Token == DisplayTestTokenFreed);
    __DropReference(handles, handle);
}

bool
DisplayTestNextReported(
    _In_  struct DisplayTestHandles* handles,
    _Out_ uuid_t*                    resourceOut)
{
    if (handles->Delivered == handles->ReportedCount) {
        return false;
    }
    *resourceOut = handles->Reported[handles->Delivered++];
    return true;
}

void
DisplayTestCheckHandles(
    _In_ const struct DisplayTestHandles* handles)
{
    const struct DisplayTestHandle* handle;
    uint32_t                        i;

    for (i = 0; i < handles->Count; i++) {
        handle = &handles->Handles[i];
        assert(handle->Token == DisplayTestTokenRevoked || handle->Token == DisplayTestTokenFreed);
        assert(handle->RevokeCalls == 1);
    }
}
