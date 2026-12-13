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
 * Host model of an Intel VT-d unit and the checked kernel boundaries of its
 * test fixture. This interface is test-only.
 *
 * The model has three parts, so later slices can add to each without
 * changing the others:
 * - Registers and global commands (VTDModel_t up to Commands). Every write is
 *   checked against what the backend may do at that point.
 * - The invalidation queue (VTDModelQueue_t). The model reads one entry for
 *   each register read, checks its fields, and can hold entries and wait
 *   entries back or refuse an entry.
 * - What the unit caches and walks (VTDModelCaches_t). This slice only counts
 *   the global invalidations. The context cache, the IOTLB, table walks and
 *   fault records belong here later.
 * Memory enters through the boundaries at the end of this file, which the
 * fixture (model.c) supplies.
 */
#ifndef __VTD_TEST_MODEL_H__
#define __VTD_TEST_MODEL_H__

#include "../../kernel/arch/x86/iommu/vtd/private.h"
#include <assert.h>

// Physical window of the fixture's device memory, from which the 2 MiB pool
// of a unit is taken.
#define VTD_MODEL_POOL_BASE 0x80000000ULL
#define VTD_MODEL_POOL_SIZE (4U * 1024U * 1024U)

// Register window of the model unit, as in QEMU's DMAR table.
#define VTD_MODEL_REGISTER_BASE   0xFED90000ULL
#define VTD_MODEL_REGISTER_LENGTH 0x1000U

// Register values of QEMU 11.1.4 intel-iommu with default options, read
// from a paused q35 machine (docs/iommu-patch-5b.md): version 1.0, 65536
// domain IDs, 39 and 48 bit tables, 48-bit addresses, one fault record at
// 0x220, read and write draining, no caching mode, no write buffer flushes,
// the queue and interrupt remapping present, walks not coherent.
#define VTD_MODEL_VERSION            0x10U
#define VTD_MODEL_CAPABILITY         0x80D2008C222F0606ULL
#define VTD_MODEL_EXTENDED_CAPABILITY 0xF00F4AULL

/**
 * @brief The invalidation queue as the model unit sees it.
 *
 * Address is the last value of the queue address register. Head is the index
 * of the next entry the unit reads, and Tail the last index the backend
 * wrote. Entries counts the entries read, and Waits the wait entries done.
 *
 * Test controls:
 * - HoldEntries: the unit reads no entry.
 * - HoldWaits: the unit stops at the next wait entry and does not write its
 *   status word.
 * - RefuseEntry: when nonzero, the entry with this number (counted from 1
 *   since the model was reset) sets the queue error bit, and the unit stops,
 *   as QEMU does for an invalid entry.
 */
typedef struct VTDModelQueue {
    uint64_t Address;
    uint32_t Head;
    uint32_t Tail;
    uint32_t Entries;
    uint32_t Waits;
    bool     HoldEntries;
    bool     HoldWaits;
    uint32_t RefuseEntry;
} VTDModelQueue_t;

/**
 * @brief What the model unit cached, as far as this slice models it.
 *
 * ContextGlobal and IOTLBGlobal count global invalidations of the context
 * cache and the IOTLB. ContextDevice and IOTLBDomain count the device and
 * domain invalidations, and LastContext and LastIOTLB keep word 0 of the
 * latest ones. ClearedSinceRoot is true once a global invalidation of both
 * caches and a wait entry after them were done since the root table was set.
 * Translation may only go on after that.
 */
typedef struct VTDModelCaches {
    uint32_t ContextGlobal;
    uint32_t IOTLBGlobal;
    uint32_t ContextDevice;
    uint32_t IOTLBDomain;
    uint64_t LastContext;
    uint64_t LastIOTLB;
    bool     ContextSinceRoot;
    bool     IOTLBSinceRoot;
    bool     ClearedSinceRoot;
} VTDModelCaches_t;

/**
 * @brief State of the model unit.
 *
 * Registers holds the 4 KiB register window. The 64-bit registers are two
 * 32-bit words, low word first.
 *
 * Clock: Now is the timestamp in nanoseconds, moved on by TimeStep at every
 * read of the timer, and by AllocationDelayNs when the pool is mapped. With
 * Clock false the system timer does not run.
 *
 * Global commands: a command takes effect in the status register after
 * StatusDelay register reads. PendingStatus is the status value it will
 * show. A command that would change a status bit in HeldStatus stays pending
 * until the test clears that bit, which makes the backend's wait time out.
 * RootAddressWritten records that the root table address was
 * written since the last root pointer command.
 *
 * Counters: Writes counts register writes, CommandWrites writes of the
 * global command register, TailWrites writes of the queue tail, and Barriers
 * the backend's barriers. BarrierAfterAccess is true when a barrier came
 * after the last register access.
 */
typedef struct VTDModel {
    uint32_t         Registers[VTD_MODEL_REGISTER_LENGTH / 4U];
    uint64_t         Now;
    uint64_t         TimeStep;
    uint64_t         AllocationDelayNs;
    bool             Clock;
    uint32_t         StatusDelay;
    uint32_t         HeldStatus;
    bool             CommandPending;
    uint32_t         PendingStatus;
    uint32_t         RemainingReads;
    bool             RootAddressWritten;
    uint32_t         Writes;
    uint32_t         CommandWrites;
    uint32_t         TailWrites;
    uint32_t         Barriers;
    bool             BarrierAfterAccess;
    VTDModelQueue_t  Queue;
    VTDModelCaches_t Caches;
} VTDModel_t;

extern VTDModel_t g_vtdModel;

// Fixture controls and counters (model.c).
extern int    g_failHeapAfter;
extern bool   g_noHeap;
extern bool   g_failMap;
extern bool   g_failUnmap;
extern bool   g_failRelease;
extern bool   g_failRegisters;
extern bool   g_noCacheFlush;
extern size_t g_heapCount;
extern size_t g_unmaps;
extern size_t g_releases;
extern size_t g_cacheFlushes;
extern char   g_lastError[512];
extern char   g_firstError[512];

/**
 * @brief Resets registers, the queue and the caches to the QEMU defaults.
 *
 * Call only when no unit uses the model. Fixture memory, locks and failure
 * controls are not touched.
 */
void VTDModelReset(void);

// Reads and writes a 64-bit register of the model without the checks of the
// backend's register calls. Tests use them to set up options.
uint64_t VTDModelGet64(unsigned int offset);
void VTDModelSet64(unsigned int offset, uint64_t value);

// Runs the model one step: a pending global command, then one queue entry.
// Register reads of the backend call it.
void VTDModelAdvance(void);

/**
 * @brief Resolves a physical range in the CPU's view of fixture memory.
 *
 * The queue entries and the status words are coherent, so the model reads
 * and writes them here. Asserts if any byte lies outside a live mapping.
 */
void*
VTDTestPhysical(
    _In_ uint64_t physicalAddress,
    _In_ size_t   length);

/**
 * @brief Resolves a physical range of table memory as the unit sees it.
 *
 * With coherent walks this is the CPU's view. Without, it is a copy that only
 * X86CacheFlushRange updates, so a table write the backend did not flush is
 * not seen by the model.
 */
const void*
VTDTestTableView(
    _In_ uint64_t physicalAddress,
    _In_ size_t   length);

/**
 * @brief Asserts that the unit mutex is held, for the register window at
 * registers. The model calls it for every register access that changes or
 * depends on started hardware.
 */
void
VTDTestAssertUnitLocked(
    _In_ uintptr_t registers);

// Standalone fixture (model.c).
void VTDModelBegin(bool cached);
void VTDModelEnd(void);
VTDDescription_t VTDModelDescription(void);
VTDUnit_t* VTDModelStart(void);
// Runs test in a child process, for a unit whose memory stays pinned.
void VTDModelPinned(void (*test)(void));

// Test groups (backend_test.c).
void VTDUnitTests(void);
void VTDQueueTests(void);

#endif //!__VTD_TEST_MODEL_H__
