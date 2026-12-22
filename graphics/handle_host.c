/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "handle_host.h"
#include <assert.h>
#include <string.h>

// Entries of each table. The tests open far fewer sessions between two
// resets.
#define __CAPACITY 1024U

// The first ID. It is far from the IDs of the SHM model, so a handle of one
// model never names an object of the other.
#define __FIRST_ID 0x40000000U

/** Whether the registration of the service still exists. */
enum __Registration {
    __RegistrationOpen,
    __RegistrationClosed
};

/** Whether the cleanup queue holds a wakeup. */
enum __Wakeup {
    __WakeupNone,
    __WakeupPosted
};

/** One reference that a client imported. Resource is NULL in a free entry. */
struct __Reference {
    uuid_t                             ID;
    uuid_t                             Group;
    struct GraphicsHandleHostResource* Resource;
};

struct GraphicsHandleHostState           g_graphicsHandleHost;
static struct GraphicsHandleHostResource g_resources[__CAPACITY];
static uint32_t                          g_resourceCount;
static struct __Reference                g_references[__CAPACITY];
static uuid_t                            g_queue[__CAPACITY];
static uint32_t                          g_queueCount;
static enum __Registration               g_registration;
static enum __Wakeup                     g_wakeup;
static uuid_t                            g_nextID = __FIRST_ID;

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

/** One reference of a resource is gone (__DeleteProviderReference). */
static void
__DropReference(
    _InOut_ struct GraphicsHandleHostResource* resource)
{
    assert(resource->State == GraphicsHandleHostResourceLive && resource->References != 0);
    resource->References--;
    if (resource->References != 0) {
        return;
    }
    if (g_registration != __RegistrationOpen) {
        resource->State = GraphicsHandleHostResourceFreed;
        return;
    }
    resource->State = GraphicsHandleHostResourceQueued;
    g_queue[g_queueCount++] = resource->ID;
    if (g_queueCount == 1) {
        GraphicsHandleHostPost();
    }
}

void
GraphicsHandleHostReset(void)
{
    uint32_t i;

    for (i = 0; i < g_resourceCount; i++) {
        assert(g_resources[i].First == GraphicsHandleHostFirstClosed ||
               g_resources[i].Token == GraphicsHandleHostTokenGone);
        if (g_resources[i].Token != GraphicsHandleHostTokenNone) {
            assert(g_resources[i].Token == GraphicsHandleHostTokenGone && g_resources[i].RevokeCalls == 1);
        }
    }
    assert(g_graphicsHandleHost.LiveReferences == 0);
    memset(&g_graphicsHandleHost, 0, sizeof(g_graphicsHandleHost));
    memset(g_resources, 0, sizeof(g_resources));
    g_resourceCount = 0;
    g_queueCount = 0;
    g_registration = __RegistrationOpen;
    g_wakeup = __WakeupNone;
}

struct GraphicsHandleHostResource*
GraphicsHandleHostFind(
    _In_ uuid_t resourceID)
{
    uint32_t i;

    for (i = 0; i < g_resourceCount; i++) {
        if (g_resources[i].ID == resourceID) {
            return &g_resources[i];
        }
    }
    return NULL;
}

struct GraphicsHandleHostResource*
GraphicsHandleHostLast(void)
{
    assert(g_resourceCount != 0);
    return &g_resources[g_resourceCount - 1U];
}

oserr_t
GraphicsHandleHostCreate(
    _In_  uuid_t  group,
    _Out_ uuid_t* resourceOut)
{
    struct GraphicsHandleHostResource* resource;
    oserr_t                            status;

    status = __TakeFailure(&g_graphicsHandleHost.FailCreate);
    if (status != OS_EOK) {
        return status;
    }
    if (g_registration != __RegistrationOpen) {
        return OS_ECANCELLED;
    }
    assert(g_resourceCount < __CAPACITY);
    resource = &g_resources[g_resourceCount++];
    memset(resource, 0, sizeof(*resource));
    resource->ID = g_nextID++;
    resource->Group = group;
    resource->References = 1;
    resource->First = GraphicsHandleHostFirstHeld;
    g_graphicsHandleHost.Creates++;
    *resourceOut = resource->ID;
    return OS_EOK;
}

oserr_t
GraphicsHandleHostCreateToken(
    _In_  uuid_t                     group,
    _In_  uuid_t                     referenceID,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              tokenOut)
{
    struct GraphicsHandleHostResource* resource;
    oserr_t                            status;

    status = __TakeFailure(&g_graphicsHandleHost.FailToken);
    if (status != OS_EOK) {
        return status;
    }

    // GrantTokenCreate and HandleProviderReferenceForExport, in their order.
    if (options->Flags & ~(uint32_t)GrantTokenFlagsSingleUse) {
        return OS_EINVALPARAMS;
    }
    if (options->TargetType == GrantTokenTargetTypeAny) {
        if (options->TargetGlobalHandleID != UUID_INVALID) {
            return OS_EINVALPARAMS;
        }
    } else if (options->TargetType != GrantTokenTargetTypeSpecific || options->TargetGlobalHandleID == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }
    if (options->ResourceType != GrantTokenResourceTypeProvider) {
        return OS_ENOTSUPPORTED;
    }
    if (options->Data.Words[0] != 0 || options->Data.Words[1] != 0) {
        return OS_EINVALPARAMS;
    }
    resource = GraphicsHandleHostFind(referenceID);
    if (resource == NULL || resource->Group != group || resource->First != GraphicsHandleHostFirstHeld) {
        return OS_ENOENT;
    }
    if (g_registration != __RegistrationOpen) {
        return OS_ECANCELLED;
    }
    // The first reference of a session handle has an access mask of zero.
    if ((uint32_t)options->Scope != 0) {
        return OS_EPERMISSIONS;
    }

    // The model keeps one token for each resource, and the import of a
    // reusable token is not modelled. A session handle needs neither.
    assert(resource->Token == GraphicsHandleHostTokenNone);
    assert(options->Flags == GrantTokenFlagsSingleUse);
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->Options = *options;
    tokenOut->ExportGlobalHandleID = g_nextID++;
    tokenOut->ControlHandleID = tokenOut->ExportGlobalHandleID;
    memset(tokenOut->Secret, (int)(tokenOut->ExportGlobalHandleID & 0x7FU) + 1, sizeof(tokenOut->Secret));
    resource->Value = *tokenOut;
    resource->Token = GraphicsHandleHostTokenActive;
    resource->References++;
    if (g_graphicsHandleHost.BadToken) {
        g_graphicsHandleHost.BadToken = false;
        tokenOut->Version = 0;
    }
    return OS_EOK;
}

static struct GraphicsHandleHostResource*
__FindToken(
    _In_ uuid_t tokenID)
{
    uint32_t i;

    for (i = 0; i < g_resourceCount; i++) {
        if (g_resources[i].Token != GraphicsHandleHostTokenNone &&
            g_resources[i].Value.ExportGlobalHandleID == tokenID) {
            return &g_resources[i];
        }
    }
    return NULL;
}

bool
GraphicsHandleHostIsToken(
    _In_ uuid_t controlID)
{
    return __FindToken(controlID) != NULL;
}

oserr_t
GraphicsHandleHostRevoke(
    _In_ uuid_t group,
    _In_ uuid_t controlID)
{
    struct GraphicsHandleHostResource* resource = __FindToken(controlID);
    enum GraphicsHandleHostToken       before;
    oserr_t                            status;

    if (resource == NULL || resource->Group != group) {
        return OS_ENOENT;
    }
    resource->RevokeCalls++;
    status = __TakeFailure(&g_graphicsHandleHost.FailRevoke);
    if (status != OS_EOK) {
        return status;
    }
    if (resource->Token == GraphicsHandleHostTokenGone) {
        return OS_ENOENT;
    }
    before = resource->Token;
    resource->Token = GraphicsHandleHostTokenGone;
    if (before == GraphicsHandleHostTokenActive) {
        __DropReference(resource);
    }
    return OS_EOK;
}

/** Compares every token field with the record, as __GrantTokenMatches does. */
static bool
__TokenMatches(
    _In_ const GrantToken_t* token,
    _In_ const GrantToken_t* record)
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

oserr_t
GraphicsHandleHostImport(
    _In_  uuid_t              group,
    _In_  const GrantToken_t* token,
    _Out_ uuid_t*             referenceOut)
{
    struct GraphicsHandleHostResource* resource = __FindToken(token->ExportGlobalHandleID);
    oserr_t                            status;
    uint32_t                           i;

    status = __TakeFailure(&g_graphicsHandleHost.FailImport);
    if (status != OS_EOK) {
        return status;
    }

    // GrantTokenImport: the record, its fields, the group, then the status.
    if (resource == NULL || resource->Token == GraphicsHandleHostTokenGone ||
        !__TokenMatches(token, &resource->Value)) {
        return OS_EINVALPARAMS;
    }
    if (resource->Value.Options.TargetType == GrantTokenTargetTypeSpecific &&
        resource->Value.Options.TargetGlobalHandleID != group) {
        return OS_EPERMISSIONS;
    }
    if (resource->Token != GraphicsHandleHostTokenActive) {
        return OS_ECANCELLED;
    }

    // The single-use token is used up also when the registration is closed.
    resource->Token = GraphicsHandleHostTokenUsed;
    if (g_registration != __RegistrationOpen) {
        __DropReference(resource);
        return OS_ECANCELLED;
    }
    for (i = 0; i < __CAPACITY; i++) {
        if (g_references[i].Resource != NULL) {
            continue;
        }

        // The token's reference goes over to the client, so the count stays.
        g_references[i] = (struct __Reference) { .ID = g_nextID++, .Group = group, .Resource = resource };
        g_graphicsHandleHost.LiveReferences++;
        *referenceOut = g_references[i].ID;
        return OS_EOK;
    }
    assert(0 && "the handle model is out of references");
    return OS_EOOM;
}

oserr_t
GraphicsHandleHostClose(
    _In_ uuid_t group,
    _In_ uuid_t referenceID)
{
    struct GraphicsHandleHostResource* resource = GraphicsHandleHostFind(referenceID);
    oserr_t                            status;
    uint32_t                           i;

    if (resource != NULL && resource->Group == group && resource->First == GraphicsHandleHostFirstHeld) {
        status = __TakeFailure(&g_graphicsHandleHost.FailRelease);
        if (status != OS_EOK) {
            return status;
        }
        resource->First = GraphicsHandleHostFirstClosed;
        __DropReference(resource);
        return OS_EOK;
    }
    for (i = 0; i < __CAPACITY; i++) {
        if (g_references[i].Resource == NULL || g_references[i].ID != referenceID || g_references[i].Group != group) {
            continue;
        }
        resource = g_references[i].Resource;
        memset(&g_references[i], 0, sizeof(g_references[i]));
        g_graphicsHandleHost.LiveReferences--;
        if (resource->State == GraphicsHandleHostResourceLive) {
            __DropReference(resource);
        }
        return OS_EOK;
    }
    return OS_ENOENT;
}

uint32_t
GraphicsHandleHostEndGroup(
    _In_ uuid_t group)
{
    uint32_t closed = 0;
    uint32_t i;

    for (i = 0; i < __CAPACITY; i++) {
        if (g_references[i].Resource != NULL && g_references[i].Group == group) {
            assert(GraphicsHandleHostClose(group, g_references[i].ID) == OS_EOK);
            closed++;
        }
    }
    return closed;
}

uint32_t
GraphicsHandleHostPending(void)
{
    return g_queueCount;
}

void
GraphicsHandleHostPost(void)
{
    g_wakeup = __WakeupPosted;
}

bool
GraphicsHandleHostPosted(void)
{
    return g_wakeup == __WakeupPosted;
}

bool
GraphicsHandleHostTakePost(void)
{
    bool posted = g_wakeup == __WakeupPosted;

    g_wakeup = __WakeupNone;
    return posted;
}

uint32_t
GraphicsHandleHostRead(
    _Out_ uuid_t*  resourceIDs,
    _In_  uint32_t capacity)
{
    uint32_t count = g_queueCount < capacity ? g_queueCount : capacity;
    uint32_t i;

    for (i = 0; i < count; i++) {
        resourceIDs[i] = g_queue[i];
        GraphicsHandleHostFind(g_queue[i])->State = GraphicsHandleHostResourceRead;
    }
    memmove(g_queue, &g_queue[count], (g_queueCount - count) * sizeof(g_queue[0]));
    g_queueCount -= count;
    return count;
}

void
GraphicsHandleHostCloseRegistration(void)
{
    uint32_t i;

    g_registration = __RegistrationClosed;
    for (i = 0; i < g_queueCount; i++) {
        GraphicsHandleHostFind(g_queue[i])->State = GraphicsHandleHostResourceFreed;
    }
    g_queueCount = 0;
}

/////////////////////////////////////////////////////////////////////////////
// The calls of a module.

static oserr_t
__Create(
    _In_  void*                         context,
    _In_  uint64_t                      principal,
    _Out_ struct GraphicsSessionHandle* handleOut)
{
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeProvider,
        .TargetType = GrantTokenTargetTypeSpecific,
        .TargetGlobalHandleID = (uuid_t)principal,
        .Flags = GrantTokenFlagsSingleUse
    };
    struct GraphicsSessionHandle handle;
    oserr_t                      status;

    (void)context;
    if (principal == 0 || principal > UINT32_MAX) {
        return OS_EPERMISSIONS;
    }
    status = GraphicsHandleHostCreate(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, &handle.ResourceId);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsHandleHostCreateToken(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, handle.ResourceId, &options,
        &handle.Token);
    assert(status == OS_EOK);
    assert(GraphicsHandleHostClose(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, handle.ResourceId) == OS_EOK);
    *handleOut = handle;
    return OS_EOK;
}

static oserr_t
__Revoke(
    _In_ void*                               context,
    _In_ const struct GraphicsSessionHandle* handle)
{
    struct GraphicsHandleHostResource* resource = GraphicsHandleHostFind(handle->ResourceId);

    (void)context;
    assert(resource != NULL && resource->Value.ControlHandleID == handle->Token.ControlHandleID);
    return GraphicsHandleHostRevoke(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, handle->Token.ControlHandleID);
}

const struct GraphicsSessionHandleOps*
GraphicsHandleHostOps(void)
{
    static const struct GraphicsSessionHandleOps calls = {
        .Create = __Create,
        .Revoke = __Revoke,
        .Context = NULL
    };
    return &calls;
}
