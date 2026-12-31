/**
 * Copyright, Philip Meulengracht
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
 * Host SMMUv3 model and checked kernel boundaries. This interface is test-only.
 */
#ifndef __SMMUV3_TEST_MODEL_H__
#define __SMMUV3_TEST_MODEL_H__

#include "../../../kernel/arch/aarch64/iommu/smmu/v3/private.h"
#include "../model_support.h"
#include <assert.h>

#define SMMUV3_MODEL_POOL_BASE 0x80000000ULL
#define SMMUV3_MODEL_POOL_SIZE (4U * 1024U * 1024U)
#define SMMUV3_MODEL_CACHE_ENTRIES 32U
// Stream invalidations consumed but not yet retired by a SYNC. The driver's
// command ring holds at most 256 entries, so no more can be pending.
#define SMMUV3_MODEL_PENDING_ENTRIES 256U
#define SMMUV3_MODEL_MAX_IRQS        4U

// Caches outlive CPU descriptor updates. Invalidations become effective only
// at SYNC retirement, which can be held independently of command consumption.
typedef struct SMMUv3ModelRoute {
    bool     Present;
    uint32_t SID;
    uint64_t Words[8];
} SMMUv3ModelRoute_t;

// One cached Level-1 descriptor. Index is the Level-1 slot (SID >> 6).
typedef struct SMMUv3ModelL1 {
    bool     Present;
    uint32_t Index;
    uint64_t Descriptor;
} SMMUv3ModelL1_t;

// One consumed CFGI_STE. Leaf is false when the command also drops the
// cached Level-1 descriptor of the SID's slot.
typedef struct SMMUv3ModelStreamInvalidation {
    uint32_t SID;
    bool     Leaf;
} SMMUv3ModelStreamInvalidation_t;

typedef struct SMMUv3ModelTranslation {
    bool     Present;
    uint32_t VMID;
    uint64_t Address;
    uint64_t Descriptor;
} SMMUv3ModelTranslation_t;

typedef struct SMMUv3Model {
    uint32_t Registers[0x20000U / 4U];
    uint64_t CommandBase;
    uint64_t EventBase;
    uint64_t StreamBase;
    uint64_t Now;
    uint64_t TimeStep;
    // Nanoseconds the clock moves forward when the table memory pool is
    // mapped, so a test can make the pool allocation slow. Zero by default.
    uint64_t AllocationDelayNs;
    bool     Clock;
    bool     HoldAck;
    uint32_t HoldAckOffset;
    uint32_t HoldAckValue;
    bool     HoldCommands;
    bool     HoldSync;
    uint32_t SyncStopAfter;
    uint32_t HeldWalks;
    uint32_t StaleError;
    uint32_t FailIrqLine;
    uint32_t IrqCount;
    struct {
        bool               Active;
        uint32_t           Line;
        uint32_t           Flags;
        uuid_t             Handle;
        InterruptHandler_t Handler;
        void*              Context;
    } Irqs[SMMUV3_MODEL_MAX_IRQS];
    uint32_t Writes;
    uint32_t ProducerWrites;
    uint32_t Consumed;
    uint32_t Syncs;
    uint32_t DroppedEvents;
    // Transactions refused because the stream table entry was illegal
    // (C_BAD_STE), as checked by SMMUv3ModelAccess.
    uint32_t BadEntries;
    uint32_t Barriers;
    uint32_t LastProducerBarrier;
    uint32_t RemainingAckReads;
    uint32_t AckDelay;
    uint32_t PendingAckOffset;
    uint32_t PendingAckValue;
    bool     PendingAck;
    // Stream invalidation state is sized by the command ring, not by the
    // Stream ID width, so a 20-bit table costs the model nothing extra.
    SMMUv3ModelStreamInvalidation_t PendingStreams[SMMUV3_MODEL_PENDING_ENTRIES];
    uint32_t PendingStreamCount;
    bool     PendingAllStreams;
    bool     InvalidateVMID[65536];
    SMMUv3ModelL1_t    L1s[SMMUV3_MODEL_CACHE_ENTRIES];
    SMMUv3ModelRoute_t Routes[SMMUV3_MODEL_CACHE_ENTRIES];
    SMMUv3ModelTranslation_t Translations[SMMUV3_MODEL_CACHE_ENTRIES];
} SMMUv3Model_t;

extern SMMUv3Model_t g_smmuv3Model;
extern int           g_failHeapAfter;
extern bool          g_noHeap;
extern bool          g_failMap;
extern bool          g_failUnmap;
extern bool          g_failRelease;
extern bool          g_failRegisters;
extern size_t        g_heapCount;
extern size_t        g_unmaps;
extern size_t        g_releases;
extern char          g_lastError[512];
extern char          g_firstError[512];

/**
 * @brief Reset register state, pending work and caches to the baseline profile.
 * Call only after the previous modeled unit has stopped using this record.
 * This does not initialize fixture memory, locks or allocation-failure controls.
 */
void SMMUv3ModelReset(void);

// The record of slot, or NULL while the leaf of the record does not exist.
static inline SMMUv3StreamTable_t*
SMMUv3ModelRecord(SMMUv3Unit_t* unit, uint32_t slot)
{
    return sparse_array_lookup(&unit->StreamTables, slot);
}

// True when slot has no Level-2 page and no reserved IDs, with or without a record.
static inline bool
SMMUv3ModelSlotUnused(SMMUv3Unit_t* unit, uint32_t slot)
{
    SMMUv3StreamTable_t* table = SMMUv3ModelRecord(unit, slot);

    return table == NULL || (table->Block.Length == 0 && table->ReservedIDs == 0);
}

// Standalone fixture setup and teardown. Mixed tests supply their own runtime.
void SMMUv3ModelBegin(bool cached);
void SMMUv3ModelEnd(void);
ArmSMMUDescription_t SMMUv3ModelDescription(void);
SMMUv3Unit_t* SMMUv3ModelStart(void);
void SMMUv3ModelAdvance(void);
// True while the model caches the Level-1 descriptor of slot.
bool SMMUv3ModelL1Cached(uint32_t slot);
oserr_t SMMUv3ModelAccess(uint32_t sid, uint64_t address, bool write, uint64_t* physicalOut);
// Queue one event record. A full queue drops it and raises the overflow flag.
void SMMUv3ModelEventRecord(const uint64_t words[4]);
// Queue an event with only the event number, Stream ID and word 2 set.
void SMMUv3ModelEvent(uint32_t sid, uint32_t type, uint64_t address);
irqstatus_t SMMUv3ModelFireIrq(uint32_t line);
void SMMUv3ModelPinned(void (*test)(void));
void SMMUv3UnitTests(void);
void SMMUv3QueueTests(void);
void SMMUv3TableTests(void);
void SMMUv3StreamTests(void);
void SMMUv3FaultTests(void);
void SMMUv3WidthTests(void);
#endif
