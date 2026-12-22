/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_SHM_HOST_H__
#define __GRAPHICS_SHM_HOST_H__

#include <os/shm.h>

// Security group that the graphics service runs as in this model. It is far
// above any Linux PID, so it never equals a client principal in the tests.
#define GRAPHICS_SHM_HOST_SERVICE_GROUP 0xFFFF0000U

/**
 * The CPU cache policy of a storage object, as the kernel keeps it for each
 * SHM buffer. SHMCreate makes cached storage. The host DMA model makes device
 * storage with the policy its test chose (dma_host.h). The model caches
 * nothing: the policy only shows in the memory attributes MemoryQueryAttributes
 * reports for a mapping of the storage, and in the cache work the DMA model
 * counts.
 */
enum GraphicsShmHostCpuCache {
    GraphicsShmHostCpuCacheCached,
    GraphicsShmHostCpuCacheUncached
};

/**
 * Fault controls and counters of the host model of the kernel SHM and grant
 * boundary. Faults apply at the kernel boundary. Counters include the calls of
 * every security group.
 * FailMap: The next SHMMap of a token attachment fails with OS_EOOM, once.
 * Live counters:
 * - LiveBuffers: Attachments made by SHMCreate that are not fully released.
 * - LiveStorage: SHM storage still alive. Attachments and exports that are
 *   not revoked keep it alive.
 * - LiveExports: Grant tokens that are not revoked.
 * - LiveTokenAttachments: Token attachments that are not released.
 * - LiveSessions, ActiveSessions: Open and active CPU access sessions.
 * - ReleasesWhileMapped: Releases of a creator attachment while a DMA
 *   mapping of the host DMA model still held its storage. The service must
 *   unmap storage for the device before it releases it.
 * CurrentGroup: Security group of the next kernel calls. Change it with
 *               GraphicsShmHostSwitchGroup.
 * Ordinary memory of the program tests (memory_host.c):
 * - FailMemoryAllocate: MemoryAllocate fails with OS_EOOM.
 * - FailMemoryQuery: MemoryQueryAttributes fails with OS_EINVALPARAMS.
 * - FlipLastPage: MemoryQueryAttributes reports the last page of a range of
 *   two or more pages with the other cache policy, as a kernel with mixed
 *   attributes would.
 * - UncachedOrdinary: MemoryQueryAttributes reports ordinary memory as
 *   uncached, as a broken query would.
 * - LiveMemory: MemoryAllocate regions that are not freed.
 * - MemoryQueries: Calls of MemoryQueryAttributes.
 */
struct GraphicsShmHostState {
    bool FailCreate;
    bool FailOpen;
    bool FailBegin;
    bool FailEnd;
    bool FailClose;
    bool FailReleaseAfterUnmap;
    bool FailExport;
    bool FailRevoke;
    bool FailMap;
    uint32_t LiveBuffers;
    uint32_t LiveStorage;
    uint32_t LiveExports;
    uint32_t LiveTokenAttachments;
    uint32_t LiveSessions;
    uint32_t ActiveSessions;
    uint32_t CreateCalls;
    uint32_t OpenCalls;
    uint32_t BeginCalls;
    uint32_t EndCalls;
    uint32_t CloseCalls;
    uint32_t ReleaseCalls;
    uint32_t ReadBegins;
    uint32_t WriteBegins;
    uint32_t ExportCalls;
    uint32_t RevokeCalls;
    uint32_t AttachCalls;
    uint32_t ReleasesWhileMapped;
    uuid_t CurrentGroup;
    bool FailMemoryAllocate;
    bool FailMemoryQuery;
    bool FlipLastPage;
    bool UncachedOrdinary;
    uint32_t LiveMemory;
    uint32_t MemoryQueries;
};

extern struct GraphicsShmHostState g_graphicsShmHost;

/**
 * @brief Clear fault controls and counters between independent test fixtures.
 * Kernel calls run as GRAPHICS_SHM_HOST_SERVICE_GROUP afterwards. Also checks
 * and clears the model of the session handles (GraphicsHandleHostReset).
 * @pre All attachments, exports and access sessions from the previous fixture
 *      are gone, and the service group is current.
 */
void
GraphicsShmHostReset(void);

/**
 * @brief Run the next kernel calls as another security group.
 * Handles live in the grant table of the group that made them. A call that
 * names a handle of another group fails the way the kernel lookup fails.
 * @param group Nonzero security group ID.
 * @return The group that was current before the call.
 */
uuid_t
GraphicsShmHostSwitchGroup(
    _In_    uuid_t group);

#endif
