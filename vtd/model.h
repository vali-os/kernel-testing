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
 * - What the unit caches and walks (VTDModelCaches_t). A context cache and an
 *   IOTLB keep their answers until an invalidation drops them, so a missing
 *   invalidation shows up as a wrong answer of VTDModelTranslate.
 * - The fault records (VTDModelFaults_t). Every access that VTDModelTranslate
 *   refuses is recorded in the fault recording registers, as QEMU does.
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

// Entries of the model's context cache and of its IOTLB. A full cache drops
// its oldest entry. The tests use far fewer, so nothing they rely on is
// dropped.
#define VTD_MODEL_CACHE_ENTRIES 32U

// Answers of VTDModelTranslate: 0 for a translated access, otherwise the
// fault reason QEMU 11.1.4 reports (enum VTDFaultReason in
// hw/i386/intel_iommu_internal.h).
#define VTD_MODEL_TRANSLATED          0x0U
#define VTD_MODEL_ROOT_NOT_PRESENT    0x1U
#define VTD_MODEL_CONTEXT_NOT_PRESENT 0x2U
#define VTD_MODEL_CONTEXT_INVALID     0x3U
#define VTD_MODEL_ADDRESS_TOO_HIGH    0x4U
#define VTD_MODEL_WRITE_REFUSED       0x5U
#define VTD_MODEL_READ_REFUSED        0x6U
#define VTD_MODEL_ROOT_RESERVED       0xAU
#define VTD_MODEL_CONTEXT_RESERVED    0xBU
#define VTD_MODEL_ENTRY_RESERVED      0xCU

// The requester ID of a PCI bus, device and function.
#define VTD_MODEL_REQUESTER(bus, device, function) \
    ((uint16_t)(((bus) << 8) | ((device) << 3) | (function)))

// Options of VTDModelStartWith, combined with |.
#define VTD_MODEL_COHERENT     0x1U // The coherency bit of the extended capability register is set.
#define VTD_MODEL_CACHING_MODE 0x2U // Caching mode, as with QEMU's caching-mode=on.
#define VTD_MODEL_39BIT        0x4U // 39-bit addresses and 3 level tables only, as with QEMU's aw-bits=39.
#define VTD_MODEL_57BIT        0x8U // The unit also lists 5 level tables.
#define VTD_MODEL_NO_PASS      0x10U // The unit can't pass a device through (extended capability bit 6 is clear).

// The direction of a device access.
enum VTDModelAccess {
    VTDModelRead,  // The device reads memory.
    VTDModelWrite  // The device writes memory.
};

/**
 * @brief One entry of the model's context cache.
 *
 * Words holds the context entry the unit read for RequesterID. DomainID tags
 * the entry: the domain ID of a present entry, or 0 for a "not present"
 * answer, which only a unit in caching mode keeps. Reason is 0 for a present
 * entry and the cached fault reason otherwise.
 */
typedef struct VTDModelContext {
    bool     Valid;
    uint16_t RequesterID;
    uint16_t DomainID;
    uint32_t Reason;
    uint64_t Words[2];
} VTDModelContext_t;

/**
 * @brief One entry of the model's IOTLB.
 *
 * The translation of the page at Page for RequesterID, tagged with the domain
 * ID of the context entry it was found through. Physical is the page it maps
 * to, Read and Write the permissions of every level of the walk together.
 * Present is false for a "not present" answer, which only a unit in caching
 * mode keeps.
 */
typedef struct VTDModelTranslation {
    bool     Valid;
    bool     Present;
    bool     Read;
    bool     Write;
    uint16_t RequesterID;
    uint16_t DomainID;
    uint64_t Page;
    uint64_t Physical;
} VTDModelTranslation_t;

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
 * - HoldWaitFrom: when nonzero, the unit stops at the wait entry with this
 *   number (counted from 1 since the model was reset) and at every later one,
 *   so a test can let the first waits of a call finish and stop a later one.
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
    uint32_t HoldWaitFrom;
    uint32_t RefuseEntry;
} VTDModelQueue_t;

/**
 * @brief What the model unit cached.
 *
 * Counters: ContextGlobal and IOTLBGlobal count global invalidations of the
 * context cache and the IOTLB. ContextDevice and IOTLBDomain count the device
 * and domain invalidations, and LastContext and LastIOTLB keep word 0 of the
 * latest ones. ClearedSinceRoot is true once a global invalidation of both
 * caches and a wait entry after them were done since the root table was set.
 * Translation may only go on after that. ContextHits and TranslationHits
 * count the answers VTDModelTranslate took from the caches.
 *
 * Contents: Contexts is the context cache and Translations the IOTLB. An
 * invalidation drops entries when the unit reads it from the queue, as QEMU
 * does. A device invalidation of the context cache drops the entry of its
 * requester only when the entry carries the domain ID the invalidation
 * names. QEMU ignores that domain ID. The VT-d specification, read from
 * memory, and Linux's comment in context_present_cache_flush say that a unit
 * in caching mode tags "not present" answers with domain ID 0. The model
 * follows the specification, so a connect that names the wrong domain leaves
 * an old answer behind. NextContext and NextTranslation are the entries a full
 * cache replaces next.
 */
typedef struct VTDModelCaches {
    uint32_t              ContextGlobal;
    uint32_t              IOTLBGlobal;
    uint32_t              ContextDevice;
    uint32_t              IOTLBDomain;
    uint64_t              LastContext;
    uint64_t              LastIOTLB;
    bool                  ContextSinceRoot;
    bool                  IOTLBSinceRoot;
    bool                  ClearedSinceRoot;
    uint32_t              ContextHits;
    uint32_t              TranslationHits;
    VTDModelContext_t     Contexts[VTD_MODEL_CACHE_ENTRIES];
    VTDModelTranslation_t Translations[VTD_MODEL_CACHE_ENTRIES];
    uint32_t              NextContext;
    uint32_t              NextTranslation;
} VTDModelCaches_t;

/**
 * @brief How the model unit recorded the accesses it refused.
 *
 * The records themselves are in the register window, at the offset and in
 * the number the capability register gives (one at 0x220 by default, more
 * with VTDModelSetFaultRecords). Next is the record the next fault goes into,
 * as QEMU's next_frcd_reg. Recorded counts the faults written into a record,
 * Collapsed those dropped because their requester already had a record, Lost
 * those dropped because the next record was in use or PFO was set, and Freed
 * the records the backend freed. Reads counts the backend's register reads
 * of the records.
 */
typedef struct VTDModelFaults {
    uint32_t Next;
    uint32_t Recorded;
    uint32_t Collapsed;
    uint32_t Lost;
    uint32_t Freed;
    uint32_t Reads;
} VTDModelFaults_t;

// Register writes that the model keeps, enough for a start.
#define VTD_MODEL_WRITE_ENTRIES 32U

// One register write of the backend.
typedef struct VTDModelWriteEntry {
    uint32_t Offset;
    uint64_t Value;
} VTDModelWriteEntry_t;

/**
 * @brief What the model knows about functions that are passed through.
 *
 * The test fills RequesterIDs and Count with the functions that the unit must
 * pass through at its start. When the backend gives the unit the root table, the
 * tables must hold a complete pass through entry for each of them and nothing
 * else. With Count 0 the root table must be empty.
 * These entries have domain ID 1. While Count is not 0, no other entry may use it.
 */
typedef struct VTDModelPassThrough {
    uint32_t Count;
    uint16_t RequesterIDs[VTD_MAX_PASS_THROUGH];
} VTDModelPassThrough_t;

/**
 * @brief A device that sends reads all the time.
 *
 * While Running is true and translation is on, every barrier and every cache
 * flush of the backend sends one read of Address from RequesterID. Answers holds
 * one letter for each change of the answer: 'u' when the read went to Address
 * itself, 't' when it went to another address, 'r' when it was refused.
 */
typedef struct VTDModelProbe {
    bool     Running;
    uint16_t RequesterID;
    uint64_t Address;
    char     Answers[16];
} VTDModelProbe_t;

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
 *
 * Watch: while Watch is true and translation is on, every barrier and every
 * cache flush of the backend reads the context entry of WatchRequester as
 * the unit sees it, and asserts that it is either not present or complete.
 * A context entry that the unit could see half written stops the test.
 *
 * WriteLog holds the first register writes since the model was reset, in order.
 * Writes counts all of them.
 */
typedef struct VTDModel {
    uint32_t              Registers[VTD_MODEL_REGISTER_LENGTH / 4U];
    uint64_t              Now;
    uint64_t              TimeStep;
    uint64_t              AllocationDelayNs;
    bool                  Clock;
    uint32_t              StatusDelay;
    uint32_t              HeldStatus;
    bool                  CommandPending;
    uint32_t              PendingStatus;
    uint32_t              RemainingReads;
    bool                  RootAddressWritten;
    uint32_t              Writes;
    uint32_t              CommandWrites;
    uint32_t              TailWrites;
    uint32_t              Barriers;
    bool                  BarrierAfterAccess;
    bool                  Watch;
    uint16_t              WatchRequester;
    VTDModelQueue_t       Queue;
    VTDModelCaches_t      Caches;
    VTDModelFaults_t      Faults;
    VTDModelPassThrough_t PassThrough;
    VTDModelProbe_t       Probe;
    VTDModelWriteEntry_t  WriteLog[VTD_MODEL_WRITE_ENTRIES];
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
extern size_t g_debugLines;
extern char   g_lastDebug[512];
extern size_t g_warnings;
extern char   g_lastWarning[512];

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

// Gives the model unit count fault recording registers (NFR in the capability
// register), from 1 up to as many as fit in the register window. Call before
// the unit is created.
void VTDModelSetFaultRecords(uint32_t count);

/**
 * @brief Translates one device access the way the unit would.
 *
 * With translation off the access passes through. Otherwise the IOTLB is
 * looked up first, then the context cache, and on a miss the model walks the
 * root table, the context table and the page table as the unit sees table
 * memory (VTDTestTableView). Read and write permission are checked at every
 * level, as QEMU does. A successful walk and its context entry are cached. A
 * unit in caching mode also caches "not present" answers. A refused access is
 * recorded in the fault records (VTDModelFaults_t).
 *
 * A pass through entry (translation type 2) answers with the device address and
 * is cached like any other entry. QEMU does not keep the translations of such an
 * entry in its IOTLB. The model does, tagged with the domain ID of the entry, so a
 * missing IOTLB invalidation shows.
 *
 * Asserts on a context entry the backend never writes: fault processing
 * turned off, a translation type other than 0 and 2, domain ID 0 or a domain ID
 * above the unit's count. A pass through entry must also have no table address
 * and the largest table depth of the unit, and the unit must support it.
 *
 * @param requesterID   PCI requester ID of the device.
 * @param deviceAddress Address the device sends.
 * @param access        Read or write.
 * @param physicalOut   Receives the physical address on success.
 * @return VTD_MODEL_TRANSLATED, or the fault reason (VTD_MODEL_*).
 */
uint32_t
VTDModelTranslate(
    _In_  uint16_t            requesterID,
    _In_  uint64_t            deviceAddress,
    _In_  enum VTDModelAccess access,
    _Out_ uint64_t*           physicalOut);

// Checks the context entry of the watched requester (see VTDModel_t.Watch).
// The barrier of the register model and the fixture's cache flush call it.
void VTDModelWatch(void);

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
// VTDModelBegin, the options (VTD_MODEL_COHERENT and the others) applied to
// the registers, and VTDModelStart.
VTDUnit_t* VTDModelStartWith(unsigned int options);
// The same, with a list of count functions that the unit passes through.
VTDUnit_t* VTDModelStartPassThrough(unsigned int options, const uint16_t* requesterIDs, uint32_t count);
// The first two steps of VTDModelStartWith.
void VTDModelBeginWith(unsigned int options);
// Lets the model expect these functions at the start of the unit.
void VTDModelExpectPassThrough(const uint16_t* requesterIDs, uint32_t count);
// Runs test in a child process, for a unit whose memory stays pinned.
void VTDModelPinned(void (*test)(void));
// Number of pages of the unit's table memory pool that are allocated.
size_t VTDModelPoolPagesInUse(VTDUnit_t* unit);

// Helpers of the space and device tests. The caller holds the unit mutex.
// Each asserts that every backend call succeeds.
VTDSpace_t* VTDModelSpace(VTDUnit_t* unit);
VTDConnection_t* VTDModelConnect(VTDSpace_t* space, const uint32_t* requesterIDs, uint32_t count);
// Disconnects and destroys the connection.
void VTDModelDisconnect(VTDSpace_t* space, VTDConnection_t* connection);
// Prepares and installs a mapping of length bytes at deviceAddress to the
// physical range at physicalAddress. The extent and the configuration are
// kept in the returned record until VTDModelUnmap.
VTDMapping_t* VTDModelMap(VTDSpace_t* space, uint64_t deviceAddress, uint64_t physicalAddress,
                          uint64_t length, enum DMADirection direction);
// Removes and destroys a mapping made by VTDModelMap.
void VTDModelUnmap(VTDSpace_t* space, VTDMapping_t* mapping);

// Test groups (backend_test.c, table_test.c, context_test.c, fault_test.c,
// pass_through_test.c).
void VTDUnitTests(void);
void VTDQueueTests(void);
void VTDTableTests(void);
void VTDContextTests(void);
void VTDFaultTests(void);
void VTDPassThroughTests(void);

#endif //!__VTD_TEST_MODEL_H__
