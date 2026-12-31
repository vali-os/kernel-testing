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
 * SMMUv3 register model shared by standalone and mixed host fixtures.
 * The model preserves posted work and cached translations independently of
 * CPU descriptor writes. Physical memory and lock checks enter through the
 * two boundaries in model_support.h.
 */

#include "model.h"
#include <string.h>

SMMUv3Model_t g_smmuv3Model;

void
SMMUv3ModelReset(void)
{
    memset(&g_smmuv3Model, 0, sizeof(g_smmuv3Model));
    g_smmuv3Model.Clock = true;
    g_smmuv3Model.TimeStep = 1000;
    // Independently specified baseline: stage 2, AArch64, coherent, two-level,
    // 16 SID bits (as QEMU), 256 commands, 128 events, 4 KiB granules and
    // 48 PA bits.
    g_smmuv3Model.Registers[0] = 1U | (2U << 2) | (1U << 4) | (1U << 27);
    g_smmuv3Model.Registers[1] = 16U | (8U << 21) | (7U << 16);
    g_smmuv3Model.Registers[0x14 / 4] = (1U << 4) | 5U;
}

ArmSMMUDescription_t SMMUv3ModelDescription(void)
{
    return (ArmSMMUDescription_t) { .Kind = ArmSMMUv3, .RegisterBase = 0x100000,
        .RegisterLength = 0x20000, .TableCoherent = true };
}

static bool __StreamInvalidated(uint32_t sid)
{
    uint32_t i;

    if (g_smmuv3Model.PendingAllStreams) return true;
    for (i = 0; i < g_smmuv3Model.PendingStreamCount; i++) {
        if (g_smmuv3Model.PendingStreams[i].SID == sid) return true;
    }
    return false;
}

static bool __L1Invalidated(uint32_t index)
{
    uint32_t i;

    if (g_smmuv3Model.PendingAllStreams) return true;
    for (i = 0; i < g_smmuv3Model.PendingStreamCount; i++) {
        if (!g_smmuv3Model.PendingStreams[i].Leaf && g_smmuv3Model.PendingStreams[i].SID / 64 == index) return true;
    }
    return false;
}

static void __CommitInvalidations(void)
{
    unsigned int i;

    for (i = 0; i < SMMUV3_MODEL_CACHE_ENTRIES; i++) {
        if (g_smmuv3Model.L1s[i].Present && __L1Invalidated(g_smmuv3Model.L1s[i].Index)) {
            g_smmuv3Model.L1s[i].Present = false;
        }
        if (g_smmuv3Model.Routes[i].Present && __StreamInvalidated(g_smmuv3Model.Routes[i].SID)) {
            g_smmuv3Model.Routes[i].Present = false;
        }
        if (g_smmuv3Model.Translations[i].Present && g_smmuv3Model.InvalidateVMID[g_smmuv3Model.Translations[i].VMID]) {
            g_smmuv3Model.Translations[i].Present = false;
        }
    }
    g_smmuv3Model.PendingStreamCount = 0;
    g_smmuv3Model.PendingAllStreams = false;
    memset(g_smmuv3Model.InvalidateVMID, 0, sizeof(g_smmuv3Model.InvalidateVMID));
}

bool SMMUv3ModelL1Cached(uint32_t slot)
{
    unsigned int i;

    for (i = 0; i < SMMUV3_MODEL_CACHE_ENTRIES; i++) {
        if (g_smmuv3Model.L1s[i].Present && g_smmuv3Model.L1s[i].Index == slot) return true;
    }
    return false;
}

void SMMUv3ModelAdvance(void)
{
    uint32_t* regs = g_smmuv3Model.Registers;
    uint32_t  consumer = regs[0x9C / 4] & 0xFFFFU;
    uint32_t  capacity = 1U << (g_smmuv3Model.CommandBase & 31U);
    uint32_t  sid;
    uint32_t  opcode;
    uint64_t* command;

    if (g_smmuv3Model.PendingAck && !g_smmuv3Model.HoldAck) {
        if (g_smmuv3Model.RemainingAckReads != 0) g_smmuv3Model.RemainingAckReads--;
        else {
            regs[g_smmuv3Model.PendingAckOffset / 4] = g_smmuv3Model.PendingAckValue;
            g_smmuv3Model.PendingAck = false;
        }
    }
    if ((regs[0x24 / 4] & 8U) == 0 || g_smmuv3Model.HoldCommands ||
        consumer == regs[0x98 / 4]) return;
    command = SMMUTestPhysical((g_smmuv3Model.CommandBase & 0x000FFFFFFFFFFFE0ULL) +
                                  (consumer & (capacity - 1U)) * 16U, 16);
    opcode = (uint32_t)command[0] & 0xFFU;
    assert((command[0] & ~0x0000FFFF000000FFULL) == 0 || opcode == 3);
    switch (opcode) {
    case 3:
        sid = (uint32_t)(command[0] >> 32);
        // A SID outside STRTAB_BASE_CFG.LOG2SIZE has no table entry to drop.
        assert((sid >> (regs[0x88 / 4] & 63U)) == 0 && (command[1] & ~1ULL) == 0);
        assert(g_smmuv3Model.PendingStreamCount < SMMUV3_MODEL_PENDING_ENTRIES);
        g_smmuv3Model.PendingStreams[g_smmuv3Model.PendingStreamCount].SID = sid;
        g_smmuv3Model.PendingStreams[g_smmuv3Model.PendingStreamCount].Leaf = command[1] != 0;
        g_smmuv3Model.PendingStreamCount++;
        break;
    case 4:
        assert(command[1] == 31);
        g_smmuv3Model.PendingAllStreams = true;
        break;
    case 0x28:
        assert(command[1] == 0);
        g_smmuv3Model.InvalidateVMID[(command[0] >> 32) & 65535] = true;
        break;
    case 0x30:
        assert(command[1] == 0);
        memset(g_smmuv3Model.InvalidateVMID, 1, sizeof(g_smmuv3Model.InvalidateVMID));
        break;
    case 0x46:
        assert(command[0] == 0x46 && command[1] == 0);
        if (g_smmuv3Model.HoldSync || g_smmuv3Model.HeldWalks != 0 ||
            (g_smmuv3Model.SyncStopAfter != 0 && g_smmuv3Model.Syncs >= g_smmuv3Model.SyncStopAfter)) return;
        __CommitInvalidations();
        g_smmuv3Model.Syncs++;
        break;
    default:
        assert(!"unsupported command encoding");
    }
    g_smmuv3Model.Consumed++;
    regs[0x9C / 4] = (consumer + 1U) & ((capacity * 2U) - 1U);
}

uint32_t SMMUv3TestRead32(uintptr_t base, unsigned int offset)
{
    assert(base == (uintptr_t)&g_smmuv3Model && offset < 0x20000 && offset % 4 == 0);
    // Probe can read IDs without a backend lock. All mutable registers require it.
    if (offset >= 0x20) SMMUTestAssertUnitLocked(base);
    SMMUv3ModelAdvance();
    return g_smmuv3Model.Registers[offset / 4] | (offset == 0x9C ? g_smmuv3Model.StaleError : 0);
}

static void __Acknowledge(uint32_t offset, uint32_t value)
{
    assert(!g_smmuv3Model.PendingAck);
    if (g_smmuv3Model.Registers[offset / 4] == value) return;
    g_smmuv3Model.PendingAck = true;
    g_smmuv3Model.PendingAckOffset = offset;
    g_smmuv3Model.PendingAckValue = value;
    g_smmuv3Model.RemainingAckReads = g_smmuv3Model.AckDelay;
    if (g_smmuv3Model.HoldAckOffset == offset && g_smmuv3Model.HoldAckValue == value) g_smmuv3Model.HoldAck = true;
}

void SMMUv3TestWrite32(uintptr_t base, unsigned int offset, uint32_t value)
{
    // The shared fixture can recognize both units. This hook must still reject
    // the other model's register base, even when that unit's mutex is held.
    assert(base == (uintptr_t)&g_smmuv3Model);
    SMMUTestAssertUnitLocked(base);
    assert(offset < 0x20000 && offset % 4 == 0);
    g_smmuv3Model.Writes++;
    g_smmuv3Model.Registers[offset / 4] = value;
    switch (offset) {
    case 0x20:
        // RES0 ATSCHK cannot be echoed when ATS is absent.
        __Acknowledge(0x24, value & ((g_smmuv3Model.Registers[0] & (1U << 10)) ? 31U : 15U));
        break;
    case 0x44:
        assert(value & (1U << 31));
        __Acknowledge(0x44, value & ~(1U << 31));
        break;
    case 0x50:
        assert((value & ~5U) == 0);
        if (value == 0 && g_smmuv3Model.PendingAck && g_smmuv3Model.PendingAckOffset == 0x54) {
            g_smmuv3Model.PendingAck = false;
        }
        __Acknowledge(0x54, value);
        break;
    case 0x28:
    case 0x2C:
    case 0x88:
        assert(g_smmuv3Model.Registers[0x24 / 4] == 0);
        break;
    case 0x98:
        if ((g_smmuv3Model.Registers[0x24 / 4] & 8U) != 0) {
            assert(g_smmuv3Model.Barriers > g_smmuv3Model.LastProducerBarrier);
            g_smmuv3Model.LastProducerBarrier = g_smmuv3Model.Barriers;
            g_smmuv3Model.ProducerWrites++;
        }
        break;
    case 0x9C:
        assert((g_smmuv3Model.Registers[0x24 / 4] & 8U) == 0);
        break;
    case 0x100A8:
        assert((g_smmuv3Model.Registers[0x24 / 4] & 4U) == 0);
        break;
    case 0x100AC:
        break;
    default:
        assert(!"unexpected register write");
    }
}

void SMMUv3TestWrite64(uintptr_t base, unsigned int offset, uint64_t value)
{
    assert(base == (uintptr_t)&g_smmuv3Model);
    SMMUTestAssertUnitLocked(base);
    assert(g_smmuv3Model.Registers[0x24 / 4] == 0 && offset % 8 == 0);
    g_smmuv3Model.Writes++;
    switch (offset) {
    case 0x80: g_smmuv3Model.StreamBase = value; break;
    case 0x90: g_smmuv3Model.CommandBase = value; break;
    case 0xA0: g_smmuv3Model.EventBase = value; break;
    default: assert(!"unexpected wide register write");
    }
}

void SMMUv3TestBarrier(void)
{
    SMMUTestAssertUnitLocked((uintptr_t)&g_smmuv3Model);
    g_smmuv3Model.Barriers++;
}

// Return the Level-1 descriptor for slot, reading the root table on a miss.
// Only the one 8-byte root entry is read, so a wide table costs nothing here.
static uint64_t __L1Descriptor(uint32_t slot)
{
    SMMUv3ModelL1_t* cached = NULL;
    uint32_t log2Size = g_smmuv3Model.Registers[0x88 / 4] & 63U;
    uint64_t base = g_smmuv3Model.StreamBase & 0x000FFFFFFFFFFFC0ULL;
    uint64_t* root;
    unsigned int index;

    for (index = 0; index < SMMUV3_MODEL_CACHE_ENTRIES; index++) {
        if (g_smmuv3Model.L1s[index].Present && g_smmuv3Model.L1s[index].Index == slot) {
            return g_smmuv3Model.L1s[index].Descriptor;
        }
        if (!g_smmuv3Model.L1s[index].Present) cached = &g_smmuv3Model.L1s[index];
    }
    assert(cached != NULL);
    // Two-level format with a six-bit split, and a base aligned to the larger
    // of 64 bytes and the Level-1 table size, as the SMMU ignores lower bits.
    assert((g_smmuv3Model.Registers[0x88 / 4] & ~63U) == ((1U << 16) | (6U << 6)));
    assert(log2Size >= 6 && log2Size <= 32 && ((uint64_t)slot >> (log2Size - 6)) == 0);
    assert((base & ((8ULL << (log2Size - 6)) - 1) & ~63ULL) == 0);
    root = SMMUTestPhysical(base + (uint64_t)slot * 8, 8);
    cached->Present = true;
    cached->Index = slot;
    cached->Descriptor = *root;
    return cached->Descriptor;
}

static SMMUv3ModelRoute_t* __Route(uint32_t sid)
{
    SMMUv3ModelRoute_t* cached = NULL;
    uint64_t* entry;
    uint64_t descriptor;
    unsigned int index;

    for (index = 0; index < SMMUV3_MODEL_CACHE_ENTRIES; index++) {
        if (g_smmuv3Model.Routes[index].Present && g_smmuv3Model.Routes[index].SID == sid) return &g_smmuv3Model.Routes[index];
        if (!g_smmuv3Model.Routes[index].Present) cached = &g_smmuv3Model.Routes[index];
    }
    assert(cached != NULL);
    descriptor = __L1Descriptor(sid / 64);
    memset(cached->Words, 0, sizeof(cached->Words));
    if ((descriptor & 31) != 0) {
        assert((descriptor & 31) == 7);
        entry = SMMUTestPhysical((descriptor & 0x000FFFFFFFFFFFC0ULL) + (sid % 64) * 64, 64);
        memcpy(cached->Words, entry, 64);
    }
    cached->SID = sid;
    cached->Present = true;
    return cached;
}

// Checks the stage 2 fields of a stream table entry as the architecture does
// (IHI 0070 STE.S2*, Arm DDI 0487 R_SRKBC for the start level), and returns
// false for an entry the unit treats as ILLEGAL. Written from the
// specification, not from the driver:
// - the 4 KiB granule (S2TG 0) is the only one modelled, SL0 3 is reserved,
// - a level 0 start needs an output size (IDR5.OAS) of 44 bits or more,
// - S2T0SZ must not give more input bits than the output size (the model has
//   no stage 1, so its input size is the output size),
// - the root at the start level indexes 1 to 9 bits, plus up to 4 more bits
//   (16 joined tables) at level 1 and below, never at level 0,
// - S2TTB must lie inside the effective S2PS (S2PS above OAS acts as OAS) and
//   be aligned to the size of the root,
// - S2HD and S2HA need hardware table updates, which the model lacks.
// On success, *startLevelOut and *rootBitsOut describe the walk.
static bool __Stage2EntryLegal(const uint64_t* words, uint32_t* startLevelOut, uint32_t* rootBitsOut)
{
    static const uint32_t sizes[] = { 32, 36, 40, 42, 44, 48, 52 };
    uint32_t control = (uint32_t)(words[2] >> 32) & 0x7FFFFU;
    uint32_t oas = g_smmuv3Model.Registers[0x14 / 4] & 7U;
    uint32_t ps = (control >> 16) & 7U;
    uint32_t inputBits = 64U - (control & 63U);
    uint32_t sl0 = (control >> 6) & 3U;
    uint64_t root = words[3] & 0x000FFFFFFFFFFFF0ULL;
    uint32_t levelBits;
    int32_t rootBits;

    assert(oas < 7U);
    if (((control >> 14) & 3U) != 0 || sl0 == 3U) return false;
    if ((words[2] & ((1ULL << 55) | (1ULL << 56))) != 0) return false;
    *startLevelOut = 2U - sl0;
    if (*startLevelOut == 0 && sizes[oas] < 44U) return false;
    if (inputBits > sizes[oas]) return false;
    levelBits = 12U + 9U * (3U - *startLevelOut);
    rootBits = (int32_t)inputBits - (int32_t)levelBits;
    if (rootBits < 1 || rootBits > (*startLevelOut == 0 ? 9 : 13)) return false;
    if (ps > oas) ps = oas;
    if ((root >> sizes[ps]) != 0) return false;
    if ((root & ((8ULL << rootBits) - 1)) != 0) return false;
    *rootBitsOut = (uint32_t)rootBits;
    return true;
}

oserr_t SMMUv3ModelAccess(uint32_t sid, uint64_t address, bool write, uint64_t* physicalOut)
{
    SMMUv3ModelRoute_t* route;
    SMMUv3ModelTranslation_t* cached = NULL;
    uint64_t* table;
    uint64_t descriptor;
    uint64_t root;
    uint64_t mask;
    uint32_t control;
    uint32_t vmid;
    uint32_t level;
    uint32_t rootBits;
    unsigned int index;

    // A SID at or above 1 << LOG2SIZE ends in C_BAD_STREAMID on hardware.
    if ((g_smmuv3Model.Registers[0x24 / 4] & 1U) == 0 ||
        ((uint64_t)sid >> (g_smmuv3Model.Registers[0x88 / 4] & 63)) != 0) return OS_EDEVFAULT;
    route = __Route(sid);
    if ((route->Words[0] & 15ULL) != 13ULL) return OS_EDEVFAULT;
    vmid = route->Words[2] & 65535;
    assert(vmid != 0 && (route->Words[2] & (1ULL << 51)) != 0);
    assert((route->Words[2] & ((1ULL << 52) | (1ULL << 57))) == 0);
    control = (uint32_t)(route->Words[2] >> 32) & 0x7FFFFU;
    // An illegal entry stops every transaction of the stream with C_BAD_STE.
    if (!__Stage2EntryLegal(route->Words, &level, &rootBits)) {
        g_smmuv3Model.BadEntries++;
        SMMUv3ModelEvent(sid, 0x04, 0);
        return OS_EDEVFAULT;
    }
    if ((address >> (64 - (control & 63))) != 0) return OS_EDEVFAULT;
    for (index = 0; index < SMMUV3_MODEL_CACHE_ENTRIES; index++) {
        if (g_smmuv3Model.Translations[index].Present && g_smmuv3Model.Translations[index].VMID == vmid &&
            g_smmuv3Model.Translations[index].Address == (address & ~4095ULL)) {
            cached = &g_smmuv3Model.Translations[index];
            break;
        }
        if (!g_smmuv3Model.Translations[index].Present) cached = &g_smmuv3Model.Translations[index];
    }
    assert(cached != NULL);
    if (!cached->Present) {
        // The table at the start level has 2^rootBits entries. Above 9 bits
        // it is a root of joined pages, read as one table.
        root = route->Words[3] & 0x000FFFFFFFFFFFF0ULL;
        mask = (1ULL << rootBits) - 1;
        for (;;) {
            table = SMMUTestPhysical(root, (size_t)(mask + 1) * 8);
            descriptor = table[(address >> (39 - level * 9)) & mask];
            mask = 511;
            if ((descriptor & 3) != 3) return OS_EDEVFAULT;
            if (level == 3) break;
            root = descriptor & 0x0000FFFFFFFFF000ULL;
            level++;
        }
        assert((descriptor & (1ULL << 10)) != 0);
        assert((descriptor & (3ULL << 53)) == (2ULL << 53));
        cached->Present = true;
        cached->VMID = vmid;
        cached->Address = address & ~4095ULL;
        cached->Descriptor = descriptor;
    }
    descriptor = cached->Descriptor;
    if ((descriptor & (1ULL << (write ? 7 : 6))) == 0) return OS_EDEVFAULT;
    *physicalOut = (descriptor & 0x0000FFFFFFFFF000ULL) | (address & 4095);
    return OS_EOK;
}

void SMMUv3ModelEventRecord(const uint64_t words[4])
{
    uint32_t capacity = 1U << (g_smmuv3Model.EventBase & 31);
    uint32_t mask = capacity * 2 - 1;
    uint32_t producer = g_smmuv3Model.Registers[0x100A8 / 4];
    uint32_t consumer = g_smmuv3Model.Registers[0x100AC / 4];
    uint64_t* entry;

    // A full queue drops the record. OVFLG toggles only when software has
    // acknowledged the previous overflow (OVFLG == OVACKFLG), as in hardware.
    if (((producer - consumer) & mask) == capacity) {
        if (((producer ^ consumer) & (1U << 31)) == 0) g_smmuv3Model.Registers[0x100A8 / 4] ^= 1U << 31;
        g_smmuv3Model.DroppedEvents++;
        return;
    }
    entry = SMMUTestPhysical((g_smmuv3Model.EventBase & 0x000FFFFFFFFFFFE0ULL) +
                             (producer & (capacity - 1)) * 32, 32);
    memcpy(entry, words, 32);
    g_smmuv3Model.Registers[0x100A8 / 4] = (producer & (1U << 31)) | ((producer + 1) & mask);
}

void SMMUv3ModelEvent(uint32_t sid, uint32_t type, uint64_t address)
{
    const uint64_t words[4] = { type | ((uint64_t)sid << 32), 0, address, 0 };

    SMMUv3ModelEventRecord(words);
}
