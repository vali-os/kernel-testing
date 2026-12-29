/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_HANDLE_HOST_H__
#define __GRAPHICS_HANDLE_HOST_H__

/**
 * Host model of the kernel's handle service, as kernel/handles/provider.c and
 * kernel/handles/grants.c keep it, for the session handles of the graphics
 * service (docs/display-session-end-design.md). It answers as strictly as
 * the kernel does for what the service and its clients rely on:
 * - A resource has a first reference in the grant table of the service. Its
 *   ID is the ID of the resource, and IDs are never used twice.
 * - A token can only be made from a reference the caller holds, and only
 *   with the options GrantTokenCreate accepts. An unused token holds the
 *   resource.
 * - An import checks, in this order, the record and every field of the
 *   token (OS_EINVALPARAMS), the group (OS_EPERMISSIONS) and whether the token
 *   is still active (OS_ECANCELLED). It uses a single-use token up and gives
 *   the client a new reference with an ID of its own, not the resource ID.
 * - A revoke needs the group that made the token. A revoke of an unused token
 *   lets go of the resource. A revoke of a used token frees only the token. A
 *   second revoke finds none and answers OS_ENOENT.
 * - When the last reference of a resource is gone, its ID joins the queue
 *   once. A read takes IDs in the order they were queued. A closed
 *   registration frees the queued resources and queues no more.
 *
 * Two users stand on it. GraphicsHandleHostOps gives a graphics core that
 * runs without a module the calls of a module. handle_host_os.c gives the
 * libos calls that the session-handle library and the clients make.
 */
#include <ddk/graphics/backend.h>

// The security group of the graphics service in GraphicsHandleHostOps. The
// SHM model uses the same value (GRAPHICS_SHM_HOST_SERVICE_GROUP).
#define GRAPHICS_HANDLE_HOST_SERVICE_GROUP 0xFFFF0000U

/**
 * The token of a resource.
 * None: No token was made.
 * Active: The unused token holds the resource.
 * Used: An import used it up. The service still holds the token itself.
 * Gone: A revoke destroyed it.
 */
enum GraphicsHandleHostToken {
    GraphicsHandleHostTokenNone,
    GraphicsHandleHostTokenActive,
    GraphicsHandleHostTokenUsed,
    GraphicsHandleHostTokenGone
};

/**
 * Live: Something holds the resource.
 * Queued: Its last reference is gone, and its ID waits to be read.
 * Read: The service read its ID.
 * Freed: The registration closed before the ID was read, or before the last
 *        reference went.
 */
enum GraphicsHandleHostResourceState {
    GraphicsHandleHostResourceLive,
    GraphicsHandleHostResourceQueued,
    GraphicsHandleHostResourceRead,
    GraphicsHandleHostResourceFreed
};

/** Whether the service holds the first reference of a resource. */
enum GraphicsHandleHostFirst {
    GraphicsHandleHostFirstHeld,
    GraphicsHandleHostFirstClosed
};

/**
 * One resource.
 * ID: Of the resource and of its first reference.
 * Group: The service that made it.
 * References: References in grant tables, the first one included, and one for
 *             an active token.
 * First: Whether the service still holds the first reference.
 * Token, Value: The token, and its fields as it was made.
 * RevokeCalls: Every revoke of the token, failed ones included.
 */
struct GraphicsHandleHostResource {
    uuid_t                               ID;
    uuid_t                               Group;
    enum GraphicsHandleHostResourceState State;
    uint32_t                             References;
    enum GraphicsHandleHostFirst         First;
    enum GraphicsHandleHostToken         Token;
    GrantToken_t                         Value;
    uint32_t                             RevokeCalls;
};

/**
 * Fault controls and counters.
 * FailCreate, FailToken, FailRelease, FailRevoke, FailImport: When not
 *             OS_EOK, the next call of that kind returns this error and
 *             changes nothing, and the value goes back to OS_EOK. FailRelease
 *             is for the first reference only.
 * BadToken: The next token has a wrong version, which os/convert/grants.h
 *           refuses to encode.
 * Creates: Resources made.
 * LiveReferences: Client references that are not closed.
 */
struct GraphicsHandleHostState {
    oserr_t  FailCreate;
    oserr_t  FailToken;
    oserr_t  FailRelease;
    oserr_t  FailRevoke;
    oserr_t  FailImport;
    bool     BadToken;
    uint32_t Creates;
    uint32_t LiveReferences;
};

extern struct GraphicsHandleHostState g_graphicsHandleHost;

/**
 * @brief Check the end state of every resource and clear the model: each
 * token was revoked exactly once and no client reference is left. Aborts
 * otherwise. Call it after the service is gone.
 */
void
GraphicsHandleHostReset(void);

/**
 * @brief The session handle calls for a core without a module. Create makes
 * the resource and the token and closes the first reference, as
 * SessionHandleCreate does.
 */
const struct GraphicsSessionHandleOps*
GraphicsHandleHostOps(void);

/** @brief The resource with this ID, or NULL. */
struct GraphicsHandleHostResource*
GraphicsHandleHostFind(
    _In_ uuid_t resourceID);

/** @brief The resource made last. Aborts when none was made. */
struct GraphicsHandleHostResource*
GraphicsHandleHostLast(void);

/** @brief HandleProviderCreate: a resource with its first reference. */
oserr_t
GraphicsHandleHostCreate(
    _In_  uuid_t  group,
    _Out_ uuid_t* resourceOut);

/** @brief GrantTokenCreate for a reference of a handle service. */
oserr_t
GraphicsHandleHostCreateToken(
    _In_  uuid_t                     group,
    _In_  uuid_t                     referenceID,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              tokenOut);

/** @brief Whether a control handle ID names a token of this model. */
bool
GraphicsHandleHostIsToken(
    _In_ uuid_t controlID);

/** @brief GrantTokenRevoke. */
oserr_t
GraphicsHandleHostRevoke(
    _In_ uuid_t group,
    _In_ uuid_t controlID);

/** @brief HandleProviderImport: a new reference for the group. */
oserr_t
GraphicsHandleHostImport(
    _In_  uuid_t              group,
    _In_  const GrantToken_t* token,
    _Out_ uuid_t*             referenceOut);

/**
 * @brief DestroyHandle of a reference, first or imported. The end of a
 * client's process does the same with each reference it holds.
 * @return OS_EOK, or OS_ENOENT when the group holds no such reference.
 */
oserr_t
GraphicsHandleHostClose(
    _In_ uuid_t group,
    _In_ uuid_t referenceID);

/**
 * @brief The end of a client's process: the kernel closes every reference its
 * group holds.
 * @return How many references were closed.
 */
uint32_t
GraphicsHandleHostEndGroup(
    _In_ uuid_t group);

/** @brief The number of IDs that wait to be read. */
uint32_t
GraphicsHandleHostPending(void);

/**
 * @brief Give the cleanup queue a wakeup. The first ID in an empty queue does
 * the same.
 */
void
GraphicsHandleHostPost(void);

/** @brief Whether the cleanup queue holds a wakeup. */
bool
GraphicsHandleHostPosted(void);

/**
 * @brief Take the wakeup of the cleanup queue, as a wait does.
 * @return Whether there was one.
 */
bool
GraphicsHandleHostTakePost(void);

/** @brief HandleProviderGetEvents: take up to capacity IDs, oldest first. */
uint32_t
GraphicsHandleHostRead(
    _Out_ uuid_t*  resourceIDs,
    _In_  uint32_t capacity);

/** @brief __CloseProviderLocked: the registration of the service is gone. */
void
GraphicsHandleHostCloseRegistration(void);

#endif
