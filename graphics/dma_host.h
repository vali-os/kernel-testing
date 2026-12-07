/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_DMA_HOST_H__
#define __GRAPHICS_DMA_HOST_H__

/**
 * Host model of the DDK DMA calls the V3D hardware library uses: DMAAllocate,
 * DMABufferData, DMABufferSize, DMABufferSegments, DMAFree,
 * DMAMapSHMPersistent, DMAMappingSegments, DMAUnmap, DMABeginUse and
 * DMAEndUse. It sits on top of the host model of kernel SHM (shm_host.c), the
 * way the real DMA layer sits on the kernel's SHM:
 * - A persistent mapping finds the storage through the caller's attachment,
 *   and keeps the storage alive until DMAUnmap, as the kernel does.
 * - A device use conflicts with CPU access sessions on the same storage, as
 *   docs/ddk-dma.md describes: a device that may write keeps out every CPU
 *   session, a device that only reads keeps out CPU writers, and CPU access
 *   keeps out the device the same way. A begin that conflicts answers
 *   OS_EBUSY. Only nonblocking begins are allowed, as on the graphics
 *   executor.
 * - DMAUnmap answers OS_EBUSY while a use is active.
 *
 * Device addresses are made up, and lie above 4 GiB so a 32-bit truncation
 * shows. Allocations are one segment each. A persistent mapping has one
 * segment for each two pages, with a gap of one page between segments, so the
 * segments are not one block and cannot be merged.
 * GraphicsDmaHostTranslate turns a device address back into a CPU pointer,
 * for the register model's page table walk.
 *
 * It does not model caches, bounce buffers, IOMMUs, waiting begins or
 * fenced uses.
 */
#include <ddk/dma.h>

/**
 * Fault controls and counters of the model.
 * FailAllocate, FailMap: The next call fails with OS_EOOM.
 * ExtraPages: The next persistent mapping returns segments for this many
 *             pages more than were asked for, as a broken DMA layer would.
 *             The mapping itself covers only the bytes asked for.
 * FailBegins: The next FailBegins begins fail with OS_EDEVFAULT.
 * FailEnds: The next FailEnds ends fail with OS_EDEVFAULT. The use stays
 *           active, as the header says.
 * FailUnmaps, FailFrees: The next calls fail with OS_EDEVFAULT.
 * LiveBuffers, LiveMappings: Allocations and mappings not released.
 * ActiveUses: Device uses begun and not ended.
 * BeginCalls, BusyBegins, EndCalls: Every begin, the begins that answered
 *           OS_EBUSY, and every end.
 */
struct GraphicsDmaHostState {
    bool     FailAllocate;
    bool     FailMap;
    uint32_t ExtraPages;
    uint32_t FailBegins;
    uint32_t FailEnds;
    uint32_t FailUnmaps;
    uint32_t FailFrees;
    uint32_t LiveBuffers;
    uint32_t LiveMappings;
    uint32_t ActiveUses;
    uint32_t BeginCalls;
    uint32_t BusyBegins;
    uint32_t EndCalls;
};

extern struct GraphicsDmaHostState g_graphicsDmaHost;

/**
 * @brief Clear the controls and counters and open a context.
 * @pre Every buffer and mapping of the previous context is released.
 * @return The context. There is one at a time.
 */
struct DMAContext*
GraphicsDmaHostOpen(void);

/** @brief Close the context. Every buffer and mapping must be released. */
void
GraphicsDmaHostClose(
    _In_    struct DMAContext* context);

/**
 * @brief Turn a device address into a CPU pointer to the same byte.
 * @param address Device address.
 * @param length Bytes that must lie in the same page.
 * @return The pointer, or NULL when no live allocation or mapping holds the
 *         address.
 */
void*
GraphicsDmaHostTranslate(
    _In_    uint64_t address,
    _In_    size_t   length);

/**
 * @brief Find the device address of a byte of a live persistent mapping of
 *        the storage behind an SHM handle.
 * @param handleId ID of the SHM attachment the mapping was made through.
 * @param offset Byte offset in the storage.
 * @return The device address, or 0 when no live mapping covers it.
 */
uint64_t
GraphicsDmaHostDeviceAddress(
    _In_    uuid_t handleId,
    _In_    size_t offset);

#endif
