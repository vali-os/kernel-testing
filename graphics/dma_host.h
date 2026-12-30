/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_DMA_HOST_H__
#define __GRAPHICS_DMA_HOST_H__

/**
 * Host model of the DDK DMA calls the V3D hardware library uses: DMAAllocate,
 * DMABufferData, DMABufferSize, DMABufferSegments, DMAFree, DMACreateStorage,
 * DMAMapSHMPersistent, DMAMappingSegments, DMAUnmap, DMABeginUse and
 * DMAEndUse. It sits on top of the host model of kernel SHM (shm_host.c), the
 * way the real DMA layer sits on the kernel's SHM:
 * - DMACreateStorage creates SHM storage with a creator attachment, as
 *   SHMCreate does, and records the context that created it. Its CPU cache
 *   policy is the one the test chose in DeviceCache: uncached, as for the
 *   V3D of the Raspberry Pi, unless a test asks for cached storage, as a
 *   coherent device gets. The handle is wrapped like the real call does, so
 *   SHMRelease frees it.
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
 * - A device use of cached storage counts as cache work (CacheWork), once
 *   at its begin and once at its end, as the real layer cleans and
 *   invalidates there. A use of uncached storage does no cache work.
 *
 * It does not model caches, bounce buffers, IOMMUs, waiting begins or
 * fenced uses. Two contexts take turns: each GraphicsDmaHostOpen returns the
 * other one, so a context kept from an earlier fixture is not the current
 * one.
 */
#include "shm_host.h"
#include <ddk/dma/dma.h>

// What StaleLines puts into new device storage: lines of 64 bytes of this
// byte, one every GRAPHICS_DMA_HOST_STALE_STRIDE bytes.
#define GRAPHICS_DMA_HOST_STALE_BYTE   0xA5U
#define GRAPHICS_DMA_HOST_STALE_STRIDE (65U * 64U)
#define GRAPHICS_DMA_HOST_LINE_BYTES   64U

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
 * DeviceCache: The CPU cache policy of the storage DMACreateStorage makes.
 *           GraphicsDmaHostOpen sets it to uncached.
 * FailCreateStorage: DMACreateStorage fails with OS_EOOM while set.
 * StaleLines: The next storage DMACreateStorage makes holds this many lines
 *           of 64 bytes of GRAPHICS_DMA_HOST_STALE_BYTE, as storage would
 *           whose handover cleaned no cache line. Line i starts at byte
 *           i * GRAPHICS_DMA_HOST_STALE_STRIDE of the storage, taken modulo
 *           its size. Cleared by that call.
 * CreateStorageCalls: Every DMACreateStorage call.
 * LastStorage: The attachment ID of the storage DMACreateStorage made last.
 * CacheWork: Begins and ends of device uses of cached storage.
 */
struct GraphicsDmaHostState {
    bool                         FailAllocate;
    bool                         FailMap;
    bool                         FailCreateStorage;
    enum GraphicsShmHostCpuCache DeviceCache;
    uint32_t                     StaleLines;
    uint32_t                     CreateStorageCalls;
    uuid_t                       LastStorage;
    uint32_t                     CacheWork;
    uint32_t                     ExtraPages;
    uint32_t                     FailBegins;
    uint32_t                     FailEnds;
    uint32_t                     FailUnmaps;
    uint32_t                     FailFrees;
    uint32_t                     LiveBuffers;
    uint32_t                     LiveMappings;
    uint32_t                     ActiveUses;
    uint32_t                     BeginCalls;
    uint32_t                     BusyBegins;
    uint32_t                     EndCalls;
};

extern struct GraphicsDmaHostState g_graphicsDmaHost;

/**
 * @brief Clear the controls and counters and open a context.
 * @pre Every buffer and mapping of the previous context is released.
 * @return The context. There is one at a time.
 */
struct DMAContext*
GraphicsDmaHostOpen(void);

/**
 * @brief The context that created the storage behind an SHM handle.
 * @param handleId ID of an attachment of the current group.
 * @return The context, or NULL for storage that SHMCreate made.
 */
const struct DMAContext*
GraphicsDmaHostStorageCreator(
    _In_    uuid_t handleId);

/**
 * @brief The CPU cache policy of the storage behind an SHM handle.
 * @param handleId ID of an attachment of the current group.
 */
enum GraphicsShmHostCpuCache
GraphicsDmaHostStorageCache(
    _In_    uuid_t handleId);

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
