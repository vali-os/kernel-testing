/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Shared parts of the host kernel model. shm_host.c holds storage,
 * attachments, CPU access sessions and the system call switch.
 * shm_host_tokens.c holds grant tokens and the mapping of token attachments.
 */
#ifndef __GRAPHICS_SHM_HOST_PRIVATE_H__
#define __GRAPHICS_SHM_HOST_PRIVATE_H__

#include "shm_host.h"
#include <os/types/grants.h>

// Entries in each table of the model. The V3D many buffers test keeps 1000
// buffers alive, each with its own storage and attachment.
#define SHM_HOST_CAPACITY 1024U

/**
 * One SHM storage object.
 * Descriptor: memfd holding the bytes. Mappings stay valid after it closes.
 * References: Attachments, exports that are not revoked, and DMA mappings of
 *             the host DMA model (dma_host.c).
 * DeviceReadUses, DeviceWriteUses: Active DMA uses of the storage by devices
 *             that only read it, and by devices that may write it. A CPU
 *             session conflicts with them as with another session: a CPU
 *             reader runs beside device readers, and every other mix waits.
 *             The model counts uses for the whole storage, not for ranges.
 */
struct GraphicsShmHostStorage {
    int          Descriptor;
    size_t       Capacity;
    unsigned int Flags;
    uint32_t     References;
    uint32_t     DeviceReadUses;
    uint32_t     DeviceWriteUses;
};

enum GraphicsShmHostAttachmentKind {
    GraphicsShmHostAttachmentFree,
    // Made by SHMCreate. It is mapped from the start.
    GraphicsShmHostAttachmentCreator,
    // Made by SHMAttachToken. It is unmapped until SHMMap.
    GraphicsShmHostAttachmentView
};

/**
 * One attachment in the grant table of Group.
 * Offset, Length: The storage bytes this attachment may reach.
 * Scope: GrantTokenScope bits. A creator attachment has both.
 * Mapping, MappedLength: The current CPU mapping, or NULL.
 * Unmapped: Release unmapped the creator mapping and then failed.
 */
struct GraphicsShmHostAttachment {
    uuid_t                             ID;
    enum GraphicsShmHostAttachmentKind Kind;
    uuid_t                             Group;
    struct GraphicsShmHostStorage*     Storage;
    size_t                             Offset;
    size_t                             Length;
    unsigned int                       Scope;
    void*                              Mapping;
    size_t                             MappedLength;
    bool                               Unmapped;
};

/** @brief Hand out a new handle ID. IDs are never reused. */
uuid_t
GraphicsShmHostNextID(void);

/** @brief Check that a range lies inside [0, limit) without integer wrap. */
bool
GraphicsShmHostRangeInside(
    _In_    size_t limit,
    _In_    size_t offset,
    _In_    size_t length);

/** @brief Drop one reference. The last one closes the memfd. */
void
GraphicsShmHostDropStorage(
    _InOut_ struct GraphicsShmHostStorage* storage);

/** @brief Map part of a storage object. Offset and length are whole pages. */
void*
GraphicsShmHostMapStorage(
    _In_    struct GraphicsShmHostStorage* storage,
    _In_    size_t                         offset,
    _In_    size_t                         length,
    _In_    bool                           writable);

/** @brief Remove the current CPU mapping of an attachment, if it has one. */
void
GraphicsShmHostUnmap(
    _InOut_ struct GraphicsShmHostAttachment* attachment);

/**
 * @brief Add an attachment to the grant table of the current group.
 * The caller takes the storage reference the attachment needs.
 */
struct GraphicsShmHostAttachment*
GraphicsShmHostNewAttachment(
    _In_    enum GraphicsShmHostAttachmentKind kind,
    _In_    struct GraphicsShmHostStorage*     storage);

/**
 * @brief Find an attachment in the grant table of the current group.
 * @return OS_EOK, or OS_ENOENT for an attachment of another group.
 */
oserr_t
GraphicsShmHostFindAttachment(
    _In_    uuid_t                             id,
    _Out_   struct GraphicsShmHostAttachment** attachmentOut);

/**
 * @brief Tell whether an active CPU session on a storage object conflicts
 *        with a device use. A device that may write conflicts with every
 *        active session. A device that only reads conflicts with a writer.
 * @param storage The storage object.
 * @param deviceWrites Whether the device may write the storage.
 */
bool
GraphicsShmHostCpuConflicts(
    _In_    const struct GraphicsShmHostStorage* storage,
    _In_    bool                                 deviceWrites);

/** @brief System call 70, GrantTokenCreate. */
oserr_t
GraphicsShmHostExportToken(
    _In_    uuid_t                     handleID,
    _In_    const GrantTokenOptions_t* options,
    _Out_   GrantToken_t*              tokenOut);

/** @brief System call 71, GrantTokenRevoke. */
oserr_t
GraphicsShmHostRevokeToken(
    _In_    uuid_t controlID);

/** @brief System call 55, SHMAttachToken. */
oserr_t
GraphicsShmHostAttachToken(
    _In_    const GrantToken_t* token,
    _Out_   SHMHandle_t*        result);

/** @brief System call 57, SHMMap, for a token attachment. */
oserr_t
GraphicsShmHostMapView(
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int flags);

#endif
