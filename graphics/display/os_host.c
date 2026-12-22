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
 * Display client OS stand-in
 */

#include <assert.h>
#include <os/handle.h>
#include <os/shm.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "os_host.h"

struct DisplayOsHost g_displayOsHost;

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

void
DisplayOsHostStart(
    _In_ struct DisplayTestFixture* fixture)
{
    memset(&g_displayOsHost, 0, sizeof(g_displayOsHost));
    g_displayOsHost.Fixture = fixture;
}

void
DisplayOsHostCheckReleased(void)
{
    uint32_t i;

    assert(g_displayOsHost.LiveAttachments == 0);
    for (i = 0; i < DISPLAY_OS_HOST_ATTACHMENTS; i++) {
        assert(g_displayOsHost.Attachments[i].State == DisplayOsHostAttachmentFree);
    }
}

struct DisplayOsHostAttachment*
DisplayOsHostFindAttachment(
    _In_ uuid_t handleId)
{
    struct DisplayOsHostAttachment* attachment;

    if (handleId < DISPLAY_OS_HOST_ATTACHMENT_BASE ||
        handleId >= DISPLAY_OS_HOST_ATTACHMENT_BASE + DISPLAY_OS_HOST_ATTACHMENTS) {
        return NULL;
    }
    attachment = &g_displayOsHost.Attachments[handleId - DISPLAY_OS_HOST_ATTACHMENT_BASE];
    if (attachment->State == DisplayOsHostAttachmentFree) {
        return NULL;
    }
    return attachment;
}

oserr_t
OSHandleImport(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    uuid_t  resource;
    oserr_t status;

    assert(g_displayOsHost.Fixture != NULL);
    status = __TakeFailure(&g_displayOsHost.FailImport);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayTestHandleImport(&g_displayOsHost.Fixture->Handles, token, (uint64_t)getpid(), &resource);
    if (status != OS_EOK) {
        return status;
    }
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = resource;
    g_displayOsHost.Imports++;
    return OS_EOK;
}

oserr_t
OSHandleRelease(
    _InOut_ OSHandle_t* handle)
{
    assert(g_displayOsHost.Fixture != NULL);
    if (handle == NULL || handle->ID == 0) {
        return OS_EOK;
    }

    // Only session handles reach this call. DisplayTestHandleRelease stops
    // the test for a handle the client never imported.
    DisplayTestHandleRelease(&g_displayOsHost.Fixture->Handles, handle->ID);
    memset(handle, 0, sizeof(*handle));
    g_displayOsHost.Releases++;
    return OS_EOK;
}

/**
 * @brief The live storage of the test backend whose CreateImage token is
 * exactly this token, or NULL.
 */
static struct DisplayTestStorage*
__FindStorage(
    _In_ const GrantToken_t* token)
{
    struct DisplayTestBackend* backend = &g_displayOsHost.Fixture->Backend;
    uint32_t                   i;

    for (i = 0; i < backend->StorageCount; i++) {
        if (backend->Storages[i].State == DisplayTestStorageLive &&
            memcmp(&backend->Storages[i].Token, token, sizeof(*token)) == 0) {
            return &backend->Storages[i];
        }
    }
    return NULL;
}

oserr_t
SHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    struct DisplayOsHostAttachment* attachment = NULL;
    struct DisplayTestStorage*      storage;
    oserr_t                         status;
    uint32_t                        i;

    assert(g_displayOsHost.Fixture != NULL);
    status = __TakeFailure(&g_displayOsHost.FailAttach);
    if (status != OS_EOK) {
        return status;
    }
    storage = __FindStorage(token);
    if (storage == NULL) {
        return OS_EINVALPARAMS;
    }
    if (token->Options.TargetType != GrantTokenTargetTypeSpecific ||
        token->Options.TargetGlobalHandleID != (uuid_t)getpid()) {
        return OS_EPERMISSIONS;
    }

    for (i = 0; i < DISPLAY_OS_HOST_ATTACHMENTS; i++) {
        if (g_displayOsHost.Attachments[i].State == DisplayOsHostAttachmentFree) {
            attachment = &g_displayOsHost.Attachments[i];
            break;
        }
    }
    assert(attachment != NULL);
    attachment->State = DisplayOsHostAttachmentAttached;
    attachment->Storage = storage;
    attachment->Bytes = NULL;
    attachment->Length = token->Options.Data.SHM.Length;

    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = DISPLAY_OS_HOST_ATTACHMENT_BASE + i;
    g_displayOsHost.Attaches++;
    g_displayOsHost.LiveAttachments++;
    return OS_EOK;
}

oserr_t
SHMMap(
    _In_ OSHandle_t*  handle,
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    struct DisplayOsHostAttachment* attachment;
    oserr_t                         status;

    status = __TakeFailure(&g_displayOsHost.FailMap);
    if (status != OS_EOK) {
        return status;
    }
    attachment = DisplayOsHostFindAttachment(handle->ID);
    if (attachment == NULL) {
        return OS_EINVALPARAMS;
    }
    if (offset > attachment->Length || length == 0 || length > attachment->Length - offset) {
        return OS_EINVALPARAMS;
    }
    if (flags & SHM_ACCESS_EXECUTE) {
        return OS_EPERMISSIONS;
    }
    if (attachment->Bytes == NULL) {
        attachment->Bytes = calloc(1, attachment->Length);
        assert(attachment->Bytes != NULL);
    }
    attachment->State = DisplayOsHostAttachmentMapped;
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    struct DisplayOsHostAttachment* attachment = DisplayOsHostFindAttachment(handle->ID);

    if (attachment == NULL || attachment->State != DisplayOsHostAttachmentMapped) {
        return NULL;
    }
    return attachment->Bytes;
}

oserr_t
SHMRelease(
    _InOut_ OSHandle_t* handle)
{
    struct DisplayOsHostAttachment* attachment;

    if (handle == NULL || handle->ID == 0) {
        return OS_EOK;
    }
    attachment = DisplayOsHostFindAttachment(handle->ID);
    assert(attachment != NULL);
    free(attachment->Bytes);
    memset(attachment, 0, sizeof(*attachment));
    attachment->State = DisplayOsHostAttachmentFree;
    memset(handle, 0, sizeof(*handle));
    g_displayOsHost.LiveAttachments--;
    return OS_EOK;
}
