/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Grant tokens in the host kernel model, following kernel/handles/grants.c and
 * kernel/memory/shm/view.c: export with its policy checks, revoke, attach and
 * the mapping of a token attachment.
 */
#include "shm_host_private.h"
#include <os/memory.h>
#include <assert.h>
#include <string.h>

/**
 * One grant token export. The kernel removes the record on revoke, so a later
 * attach finds no record and fails with OS_EINVALPARAMS.
 * ID: Control handle ID, which is also the export ID in the token.
 * Group: Group that holds the control handle and may revoke it.
 * StorageOffset: First storage byte of the token range.
 */
struct __HostExport {
    uuid_t                         ID;
    uuid_t                         Group;
    struct GraphicsShmHostStorage* Storage;
    size_t                         StorageOffset;
    GrantTokenOptions_t            Options;
    uint8_t                        Secret[16];
};

static struct __HostExport g_exports[SHM_HOST_CAPACITY];

/**
 * @brief Check token options the way GrantTokenCreate and the SHM export
 *        policy check them.
 */
static oserr_t
__CheckExport(
    _In_    const struct GraphicsShmHostAttachment* attachment,
    _In_    const GrantTokenOptions_t*              options)
{
    unsigned int knownScope = GrantTokenScopeRead | GrantTokenScopeWrite;

    if (options->Flags & ~(uint32_t)GrantTokenFlagsSingleUse) {
        return OS_EINVALPARAMS;
    }
    // View tokens are reusable. The model has no single-use import path.
    assert(options->Flags == 0);
    if (options->TargetType == GrantTokenTargetTypeAny && options->TargetGlobalHandleID != UUID_INVALID) {
        return OS_EINVALPARAMS;
    }
    if (options->TargetType == GrantTokenTargetTypeSpecific && options->TargetGlobalHandleID == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }
    if (options->TargetType != GrantTokenTargetTypeAny && options->TargetType != GrantTokenTargetTypeSpecific) {
        return OS_EINVALPARAMS;
    }
    if (options->ResourceType != GrantTokenResourceTypeSHM) {
        return OS_ENOTSUPPORTED;
    }
    if (options->Scope == 0 || ((unsigned int)options->Scope & ~knownScope) != 0) {
        return OS_EINVALPARAMS;
    }
    if (attachment->Storage->Flags & SHM_PRIVATE) {
        return OS_EPERMISSIONS;
    }
    if ((options->Scope & attachment->Scope) != options->Scope) {
        return OS_EPERMISSIONS;
    }
    if (!GraphicsShmHostRangeInside(attachment->Length, options->Data.SHM.Offset, options->Data.SHM.Length)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
GraphicsShmHostExportToken(
    _In_    uuid_t                     handleID,
    _In_    const GrantTokenOptions_t* options,
    _Out_   GrantToken_t*              tokenOut)
{
    struct GraphicsShmHostAttachment* attachment;
    struct __HostExport*              record;
    uint32_t                          i;
    uint32_t                          j;
    oserr_t                           status;

    g_graphicsShmHost.ExportCalls++;
    status = GraphicsShmHostFindAttachment(handleID, &attachment);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckExport(attachment, options);
    if (status != OS_EOK) {
        return status;
    }
    if (g_graphicsShmHost.FailExport) {
        return OS_EOOM;
    }
    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        record = &g_exports[i];
        if (record->ID != 0) {
            continue;
        }
        record->ID = GraphicsShmHostNextID();
        record->Group = g_graphicsShmHost.CurrentGroup;
        record->Storage = attachment->Storage;
        record->StorageOffset = attachment->Offset + options->Data.SHM.Offset;
        record->Options = *options;
        // The kernel draws its secret from a random source. Any value that a
        // client cannot guess from the other fields serves the model.
        for (j = 0; j < sizeof(record->Secret); j++) {
            record->Secret[j] = (uint8_t)(record->ID * 31U + j * 7U + 1U);
        }
        record->Storage->References++;
        *tokenOut = (GrantToken_t) {
            .ControlHandleID = record->ID,
            .Version = GRANT_TOKEN_VERSION,
            .ExportGlobalHandleID = record->ID,
            .Options = *options
        };
        memcpy(tokenOut->Secret, record->Secret, sizeof(tokenOut->Secret));
        g_graphicsShmHost.LiveExports++;
        return OS_EOK;
    }
    return OS_EOOM;
}

oserr_t
GraphicsShmHostRevokeToken(
    _In_    uuid_t controlID)
{
    struct __HostExport* record;
    uint32_t             i;

    g_graphicsShmHost.RevokeCalls++;
    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        record = &g_exports[i];
        // Only the group that holds the control handle can revoke.
        if (record->ID != controlID || record->Group != g_graphicsShmHost.CurrentGroup) {
            continue;
        }
        if (g_graphicsShmHost.FailRevoke) {
            return OS_EUNKNOWN;
        }
        GraphicsShmHostDropStorage(record->Storage);
        memset(record, 0, sizeof(*record));
        g_graphicsShmHost.LiveExports--;
        return OS_EOK;
    }
    return OS_ENOENT;
}

/** Compare every token field with the export record, as GrantTokenImport does. */
static bool
__TokenMatches(
    _In_    const GrantToken_t*        token,
    _In_    const struct __HostExport* record)
{
    const GrantTokenOptions_t* left = &token->Options;
    const GrantTokenOptions_t* right = &record->Options;

    if (memcmp(token->Secret, record->Secret, sizeof(record->Secret)) != 0) {
        return false;
    }
    if (token->Version != GRANT_TOKEN_VERSION || token->ControlHandleID != token->ExportGlobalHandleID) {
        return false;
    }
    if (left->TargetType != right->TargetType || left->TargetGlobalHandleID != right->TargetGlobalHandleID) {
        return false;
    }
    if (left->ResourceType != right->ResourceType || left->Scope != right->Scope || left->Flags != right->Flags) {
        return false;
    }
    return left->Data.Words[0] == right->Data.Words[0] && left->Data.Words[1] == right->Data.Words[1];
}

static struct __HostExport*
__FindExport(
    _In_    uuid_t exportID)
{
    uint32_t i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (exportID != 0 && g_exports[i].ID == exportID) {
            return &g_exports[i];
        }
    }
    return NULL;
}

oserr_t
GraphicsShmHostAttachToken(
    _In_    const GrantToken_t* token,
    _Out_   SHMHandle_t*        result)
{
    struct __HostExport*              record;
    struct GraphicsShmHostAttachment* attachment;

    g_graphicsShmHost.AttachCalls++;
    // A revoked export has no record left, so its token fails here.
    record = __FindExport(token->ExportGlobalHandleID);
    if (record == NULL || !__TokenMatches(token, record)) {
        return OS_EINVALPARAMS;
    }
    if (record->Options.TargetType == GrantTokenTargetTypeSpecific &&
        record->Options.TargetGlobalHandleID != g_graphicsShmHost.CurrentGroup) {
        return OS_EPERMISSIONS;
    }
    attachment = GraphicsShmHostNewAttachment(GraphicsShmHostAttachmentView, record->Storage);
    attachment->Offset = record->StorageOffset;
    attachment->Length = record->Options.Data.SHM.Length;
    attachment->Scope = record->Options.Scope;
    record->Storage->References++;
    *result = (SHMHandle_t) { .ID = attachment->ID, .Capacity = attachment->Length };
    g_graphicsShmHost.LiveTokenAttachments++;
    return OS_EOK;
}

/**
 * Map a token attachment, as SHMViewMap does. Every page that the mapping
 * exposes must lie inside the token range, and the access must fit the token
 * scope.
 */
oserr_t
GraphicsShmHostMapView(
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int flags)
{
    struct GraphicsShmHostAttachment* attachment;
    size_t                            pageSize = MemoryPageSize();
    unsigned int                      scope = GrantTokenScopeRead;
    size_t                            start;
    size_t                            first;
    size_t                            span;
    oserr_t                           status;

    status = GraphicsShmHostFindAttachment(handle->ID, &attachment);
    if (status != OS_EOK) {
        return status;
    }
    // The graphics adapter keeps the mapping that SHMCreate made. Only token
    // attachments are mapped here.
    assert(attachment->Kind == GraphicsShmHostAttachmentView);
    if (!GraphicsShmHostRangeInside(attachment->Length, offset, length)) {
        return OS_EINVALPARAMS;
    }
    if (!(flags & SHM_ACCESS_READ) || (flags & SHM_ACCESS_EXECUTE)) {
        return OS_EPERMISSIONS;
    }
    if (flags & SHM_ACCESS_WRITE) {
        scope |= GrantTokenScopeWrite;
    }
    if ((attachment->Scope & scope) != scope) {
        return OS_EPERMISSIONS;
    }
    if (g_graphicsShmHost.FailMap) {
        g_graphicsShmHost.FailMap = false;
        return OS_EOOM;
    }
    start = attachment->Offset + offset;
    first = start - start % pageSize;
    span = ((start + length - first + pageSize - 1) / pageSize) * pageSize;
    if (first < attachment->Offset || first + span > attachment->Offset + attachment->Length) {
        return OS_EPERMISSIONS;
    }

    // A restricted attachment may get a new address on every map.
    GraphicsShmHostUnmap(attachment);
    attachment->Mapping = GraphicsShmHostMapStorage(
        attachment->Storage,
        first,
        span,
        (flags & SHM_ACCESS_WRITE) != 0
    );
    attachment->MappedLength = span;
    handle->Buffer = (uint8_t*)attachment->Mapping + (start - first);
    handle->Offset = offset;
    handle->Length = length;
    return OS_EOK;
}
