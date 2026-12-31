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
 * Capability, lifecycle and cleanup tests. Expected fields are literal values,
 * independent of production register constants and encoding helpers.
 */
#include "model.h"
#include <stdio.h>
#include <string.h>

static void __Probe(void)
{
    const uint32_t revisions[] = {0x00, 0x10, 0x20, 0x21, 0x22, 0x24};
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    const DMAIOMMUReservedRange_t* ranges = NULL;
    uint32_t count;
    SMMU500Unit_t* unit = NULL;
    void* space = NULL;
    unsigned int index;

    for (index = 0; index < 6; index++) {
        SMMU500ModelBegin(true);
        g_smmu500Model.Registers[0x3C / 4] = revisions[index];
        if (index & 1) g_smmu500Model.Registers[0x24 / 4] |= 1U << 31;
        description = SMMU500ModelDescription();
        description.RegisterLength *= 2; // The CB base must still come from IDR1.
        assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
        assert(unit->ContextBase == SMMU500ModelBank(0));
        assert(unit->Stage2Count == 0 && unit->ContextCount == 4 && unit->SlotCount == 8);
        assert(unit->SIDMask == 0x7FFF && unit->Revision == revisions[index]);
        assert(SMMU500UnitGetBackend(unit) == unit->Base.Backend);
        count = 77;
        // The unit translates every device address up to its limit.
        assert(DMAIOMMUUnitGetReservedRanges(unit->Base.Backend, &ranges, &count) == OS_EOK && count == 0);
        assert(SMMU500UnitCreate(&description, &unit) == OS_EBUSY);
        assert(SMMU500UnitPoll(unit, faults, 1, &count) == OS_EBUSY && count == 0);
        DMAIOMMUUnitLock(unit->Base.Backend);
        assert(SMMU500SpaceCreate(unit, &space) == OS_EBUSY && space == NULL);
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        g_smmu500Model.Clock = false;
        assert(SMMU500UnitDestroy(&unit) == OS_EOK && unit == NULL);
        assert(g_smmu500Model.Writes == 0);
        SMMU500ModelEnd();
    }
}

static void __RejectedProfiles(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t* unit = NULL;
    unsigned int scenario;

    for (scenario = 0; scenario < 19; scenario++) {
        SMMU500ModelBegin(false);
        description = SMMU500ModelDescription();
        switch (scenario) {
        case 0: description.Kind = ArmSMMUv3; break;
        case 1: description.TableCoherent = false; break;
        case 2: description.RegisterLength = 4096; break;
        case 3: description.RegisterBase++; break;
        case 4: g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 29); break;
        case 5: g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 27); break;
        case 6: g_smmu500Model.Registers[0x20 / 4] |= 1U << 15; break;
        case 7: g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 8); break; // EXIDS tested separately
        case 8: g_smmu500Model.Registers[0x20 / 4] &= ~255U; break;
        case 9: g_smmu500Model.Registers[0x20 / 4] |= 1U << 15; break; // >128 SMRG clamped, tested separately
        case 10: g_smmu500Model.Registers[0x24 / 4] &= ~255U; break;
        case 11: g_smmu500Model.Registers[0x24 / 4] = (g_smmu500Model.Registers[0x24 / 4] & ~255U) | 129; break;
        case 12: g_smmu500Model.Registers[0x24 / 4] |= 5U << 16; break;
        case 13: g_smmu500Model.Registers[0x24 / 4] &= ~(7U << 28); break;
        case 14: g_smmu500Model.Registers[0x28 / 4] &= ~(1U << 12); break;
        case 15: g_smmu500Model.Registers[0x28 / 4] |= 15U; break;
        case 16: g_smmu500Model.Registers[0x28 / 4] |= 15U << 4; break;
        case 17: g_smmu500Model.Registers[0x3C / 4] = 0x23; break;
        case 18: description.RegisterBase = UINT64_MAX & ~4095ULL; break;
        }
        if (scenario == 7) {
            SMMU500ModelEnd();
            continue;
        }
        assert(SMMU500UnitCreate(&description, &unit) == OS_ENOTSUPPORTED && unit == NULL);
        assert(g_smmu500Model.Writes == 0);
        SMMU500ModelEnd();
    }
}

static void __CreationFailures(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t* unit = NULL;
    int index;

    for (index = 0; index < 5; index++) {
        SMMU500ModelBegin(false);
        description = SMMU500ModelDescription();
        if (index == 4) g_failRegisters = true;
        else g_failHeapAfter = index;
        assert(SMMU500UnitCreate(&description, &unit) == OS_EOOM && unit == NULL);
        assert(g_smmu500Model.Writes == 0);
        g_failHeapAfter = -1;
        SMMU500ModelEnd();
    }
}

static void __StartupAndCleanup(void)
{
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    uint32_t count;
    SMMU500Unit_t* unit = NULL;
    unsigned int scenario;
    uint32_t writes;
    unsigned int bank;

    for (scenario = 0; scenario < 7; scenario++) {
        SMMU500ModelBegin(scenario & 1);
        g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 14); // Firmware coherency overrides CTTW.
        description = SMMU500ModelDescription();
        assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
        if (scenario == 0) g_smmu500Model.Clock = false;
        if (scenario == 1) g_failMap = true;
        if (scenario == 2) {
            g_smmu500Model.PendingSync = g_smmu500Model.HoldSync = true;
            g_smmu500Model.Registers[0x74 / 4] = 1;
            g_smmu500Model.TimeStep = 10000000;
        }
        if (scenario < 3) {
            assert(SMMU500UnitStart(unit) != OS_EOK);
            // The wait budget begins after the pool is allocated. Without a
            // clock the budget cannot begin, so the start fails with the pool
            // in place and no register written. Destroy then frees it.
            if (scenario == 0) assert(unit->Base.Memory.State == DMAIOMMUMemoryReady);
            assert(SMMU500UnitPoll(unit, faults, 1, &count) == OS_EBUSY && count == 0);
            assert(SMMU500UnitStart(unit) == OS_ECANCELLED);
            assert(g_smmu500Model.Writes == 0);
            g_smmu500Model.Clock = false;
            assert(SMMU500UnitDestroy(&unit) == OS_EOK);
            if (scenario == 0) assert(g_unmaps == 1 && g_releases == 1);
            SMMU500ModelEnd();
            continue;
        }
        if (scenario == 3) {
            g_smmu500Model.HoldSync = true;
            g_smmu500Model.TimeStep = 1000000;
            assert(SMMU500UnitStart(unit) == OS_ETIMEOUT);
            assert(unit->StartProgress == SMMU500StartupSync);
            assert(SMMU500UnitDestroy(&unit) == OS_ETIMEOUT && unit != NULL);
            g_smmu500Model.HoldSync = false;
            g_smmu500Model.TimeStep = 1000;
        } else {
            assert(SMMU500UnitStart(unit) == OS_EOK);
            writes = g_smmu500Model.Writes;
            assert(SMMU500UnitStart(unit) == OS_EOK && g_smmu500Model.Writes == writes);
        }
        assert((g_smmu500Model.Registers[0] & 0x8000FC3F) == 0x1C12);
        assert(g_smmu500Model.Registers[0x10 / 4] == 0x10);
        for (bank = 0; bank < 4; bank++) {
            assert(g_smmu500Model.Registers[(SMMU500ModelBank(bank) + 4) / 4] == 1);
        }
        if (scenario == 4) g_failUnmap = true;
        if (scenario == 5) g_failRelease = true;
        if (scenario == 6) DMAIOMMUUnitFail(unit->Base.Backend, OS_EDEVFAULT);
        if (scenario == 4 || scenario == 5) {
            assert(SMMU500UnitDestroy(&unit) != OS_EOK && unit != NULL);
            writes = g_smmu500Model.Writes;
            g_failUnmap = g_failRelease = false;
            g_smmu500Model.Clock = false; // Hardware is already safely closed.
            assert(SMMU500UnitDestroy(&unit) == OS_EOK && unit == NULL);
            assert(g_smmu500Model.Writes == writes);
        } else assert(SMMU500UnitDestroy(&unit) == OS_EOK);
        SMMU500ModelEnd();
    }
}

static void __RejectedFaultWrite(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t* unit = NULL;

    SMMU500ModelBegin(true);
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    g_smmu500Model.IgnoreFault = true;
    assert(SMMU500UnitStart(unit) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && SMMU500UnitDestroy(&unit) == OS_ECANCELLED);
    assert(g_unmaps == 0 && g_releases == 0);
}

static void __LockedCache(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t* unit = NULL;

    SMMU500ModelBegin(true);
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    g_smmu500Model.LockACR = true;
    assert(SMMU500UnitStart(unit) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && SMMU500UnitDestroy(&unit) == OS_ECANCELLED);
}

static void __TruncatedSID(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t* unit = NULL;

    SMMU500ModelBegin(true);
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    g_smmu500Model.SIDMask = 0x3FFF;
    assert(SMMU500UnitStart(unit) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && SMMU500UnitDestroy(&unit) == OS_ECANCELLED);
}

// The wait budget begins after the pool is allocated. A pool allocation that
// takes twice the whole budget must not fail the start. A hardware wait that
// runs past the budget still fails it.
static void __SlowPoolAllocation(void)
{
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    uint32_t count;
    SMMU500Unit_t* unit = NULL;
    unsigned int bank;

    SMMU500ModelBegin(false);
    g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 14); // Firmware coherency overrides CTTW.
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    g_smmu500Model.AllocationDelayNs = 2 * DMA_IOMMU_WAIT_MAX_NS;
    assert(SMMU500UnitStart(unit) == OS_EOK);
    assert(DMAIOMMUUnitBaseIsReady(&unit->Base) && unit->StartProgress == SMMU500StartupComplete);
    assert((g_smmu500Model.Registers[0] & 0x8000FC3F) == 0x1C12);
    assert(g_smmu500Model.Registers[0x10 / 4] == 0x10);
    for (bank = 0; bank < 4; bank++) {
        assert(g_smmu500Model.Registers[(SMMU500ModelBank(bank) + 4) / 4] == 1);
    }
    assert(SMMU500UnitPoll(unit, faults, 1, &count) == OS_EOK && count == 0);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMU500ModelEnd();

    // The same slow allocation, and then the final TLB sync never completes.
    // The hardware wait uses up the budget and the start fails.
    SMMU500ModelBegin(false);
    g_smmu500Model.Registers[0x20 / 4] &= ~(1U << 14);
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    g_smmu500Model.AllocationDelayNs = 2 * DMA_IOMMU_WAIT_MAX_NS;
    g_smmu500Model.HoldSync = true;
    g_smmu500Model.TimeStep = 1000000;
    assert(SMMU500UnitStart(unit) == OS_ETIMEOUT);
    assert(!DMAIOMMUUnitBaseIsReady(&unit->Base) && unit->StartProgress == SMMU500StartupSync);
    g_smmu500Model.HoldSync = false;
    g_smmu500Model.TimeStep = 1000;
    assert(SMMU500UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMU500ModelEnd();
}

static uint32_t g_testFaultNotifies;

static void __TestFaultNotify(void* context)
{
    assert(context == &g_testFaultNotifies);
    g_testFaultNotifies++;
}

static void __ExtendedIdsAndErrata(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t*       unit = NULL;
    SMMU500Space_t*      space = NULL;
    SMMU500Connection_t* connection = NULL;
    SMMU500Mapping_t*    mapping = NULL;
    uint32_t             sid = 0x9DA0U;
    uint64_t             physical = 0;
    SHMSG_t              extent = { .Address = 0x20000000ULL, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = {
        .DeviceAddress = 0x1000, .Length = 4096,
        .Direction = DMABidirectional, .ExtentCount = 1, .Extents = &extent
    };

    // r2p4 + EXIDS + 186 SMRGs clamped to 128.
    SMMU500ModelBegin(true);
    g_smmu500Model.Registers[0x20 / 4] = (1U << 29) | (1U << 27) | (1U << 14) | (1U << 8) | 186U;
    g_smmu500Model.Registers[0x3C / 4] = 0x24U;
    g_smmu500Model.SIDMask = 0xFFFFU;
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    assert(unit->HardwareSlotCount == 186U && unit->SlotCount == 128U);
    assert(unit->StreamIdFormat == SMMU500StreamIdExtended && unit->SIDMask == 0xFFFFU);
    assert((unit->Errata & (SMMU500_ERRATUM_CACHE_LOCK | SMMU500_ERRATUM_DISABLE_CPRE |
                            SMMU500_ERRATUM_SMRG_LIMIT_128 | SMMU500_ERRATUM_TLBI_BARRIER)) ==
           (SMMU500_ERRATUM_CACHE_LOCK | SMMU500_ERRATUM_DISABLE_CPRE |
            SMMU500_ERRATUM_SMRG_LIMIT_128 | SMMU500_ERRATUM_TLBI_BARRIER));
    assert(SMMU500UnitStart(unit) == OS_EOK);
    assert((g_smmu500Model.Registers[0] & SMMU500_CR0_EXIDENABLE) != 0);

    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500HardwareIDsPrepare(space, &sid, 1, (void**)&connection) == OS_EOK);
    assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert((g_smmu500Model.Registers[(0xC00 + connection->Routes[0].Slot * 4) / 4] &
            SMMU500_S2CR_EXIDVALID) != 0);
    assert(SMMU500ModelAccess(sid, 0x1000, false, &physical) == OS_EOK && physical == extent.Address);
    assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space, connection);
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500MappingDestroy(space, mapping);
    SMMU500SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();

    // r1p0 does not set CACHE_LOCK.
    SMMU500ModelBegin(true);
    g_smmu500Model.Registers[0x3C / 4] = 0x10U;
    description = SMMU500ModelDescription();
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    assert((unit->Errata & SMMU500_ERRATUM_CACHE_LOCK) == 0);
    assert((unit->Errata & SMMU500_ERRATUM_DISABLE_CPRE) != 0);
    assert((unit->Errata & SMMU500_ERRATUM_TLBI_BARRIER) != 0);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __PreserveFirmwareAndInterrupts(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t*       unit = NULL;
    SMMU500Space_t*      space = NULL;
    SMMU500Connection_t* connection = NULL;
    DMAIOMMUFault_t      faults[32];
    uint32_t             count = 0;
    uint32_t             gr1 = 1U << 12;
    uint32_t             untranslatedSid = 0x0DA0U;
    uint32_t             translatingSid = 0x0400U;
    uint32_t             maskedSid = 0x0500U;
    uint32_t             bank2Offset;
    uint32_t             bank3Offset;

    SMMU500ModelBegin(true);
    bank2Offset = SMMU500ModelBank(2);
    bank3Offset = SMMU500ModelBank(3);
    // Firmware left USFCFG=1, private VMID=1, CLIENTPD=1.
    g_smmu500Model.Registers[0] = SMMU500_CR0_CLIENTPD | SMMU500_CR0_UNMATCHED_FAULT |
                                  SMMU500_CR0_PRIVATE_VMID;
    // Slot 1: untranslated exact firmware slot -> bank 2 (SCTLR.M = 0).
    g_smmu500Model.Registers[(0x800 + 1 * 4) / 4] = SMMU500_SMR_VALID | untranslatedSid;
    g_smmu500Model.Registers[(0xC00 + 1 * 4) / 4] = 2U;
    g_smmu500Model.Registers[(bank2Offset + SMMU500_CB_SCTLR) / 4] = 0xE0U;
    // Slot 2: translating firmware slot -> bank 3 (SCTLR.M = 1, VMID = 1).
    g_smmu500Model.Registers[(0x800 + 2 * 4) / 4] = SMMU500_SMR_VALID | translatingSid;
    g_smmu500Model.Registers[(0xC00 + 2 * 4) / 4] = 3U;
    g_smmu500Model.Registers[(gr1 + SMMU500_CBAR(3)) / 4] = 1U;
    g_smmu500Model.Registers[(bank3Offset + SMMU500_CB_SCTLR) / 4] = 0xE1U;
    // Slot 3: masked firmware slot.
    g_smmu500Model.Registers[(0x800 + 3 * 4) / 4] = SMMU500_SMR_VALID | (0x1FU << 16) | maskedSid;
    g_smmu500Model.Registers[(0xC00 + 3 * 4) / 4] = 2U;

    // Locked ACR must only warn in preserve mode.
    g_smmu500Model.LockACR = true;

    description = SMMU500ModelDescription();
    description.Mmu500.GlobalFault = (ArmSMMUInterrupt_t) { .Line = 70, .Flags = 0 };
    description.Mmu500.ConfigurationFault = (ArmSMMUInterrupt_t) { .Line = 70, .Flags = 0 }; // Shared line.
    description.Mmu500.ContextInterruptCount = 4;
    description.Mmu500.ContextInterrupts[0] = (ArmSMMUInterrupt_t) { .Line = 71, .Flags = 0 };
    description.Mmu500.ContextInterrupts[1] = (ArmSMMUInterrupt_t) { .Line = 71, .Flags = 0 }; // Shared line.
    description.Mmu500.ContextInterrupts[2] = (ArmSMMUInterrupt_t) { .Line = 72, .Flags = 0 };
    description.Mmu500.ContextInterrupts[3] = (ArmSMMUInterrupt_t) { .Line = 73, .Flags = 0 };

    g_testFaultNotifies = 0;
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMU500UnitSetStartMode(unit, SMMU500StartPreserveFirmware) == OS_EOK);
    assert(SMMU500UnitConfigureInterrupts(unit, __TestFaultNotify, &g_testFaultNotifies) == OS_EOK);
    assert(SMMU500UnitStart(unit) == OS_EOK);
    assert(SMMU500UnitUsesInterrupts(unit));
    // Deduplicated: 70 (global+config) and 71 (banks 0+1). Banks 2 and 3 are firmware banks.
    assert(g_smmu500Model.IrqCount == 2U);
    assert(unit->Contexts[2].State == SMMU500ContextBankFirmware);
    assert(unit->Contexts[3].State == SMMU500ContextBankFirmware);
    // Firmware slots/banks untouched.
    assert(g_smmu500Model.Registers[(0x800 + 1 * 4) / 4] == (SMMU500_SMR_VALID | untranslatedSid));
    assert(g_smmu500Model.Registers[(bank3Offset + SMMU500_CB_SCTLR) / 4] == 0xE1U);

    // Space must pick free bank 0 and skip firmware VMID 1 -> VMID 2.
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(space->Bank == 0 && space->VMID == 2U);
    // Translating firmware SID is refused with OS_EBUSY.
    assert(SMMU500HardwareIDsPrepare(space, &translatingSid, 1, (void**)&connection) == OS_EBUSY);
    // Masked firmware SID is refused with OS_ENOTSUPPORTED.
    assert(SMMU500HardwareIDsPrepare(space, &maskedSid, 1, (void**)&connection) == OS_ENOTSUPPORTED);
    // Untranslated exact firmware SID reuses slot 1 as FirmwareManaged.
    assert(SMMU500HardwareIDsPrepare(space, &untranslatedSid, 1, (void**)&connection) == OS_EOK);
    assert(connection->Routes[0].Slot == 1 && unit->Slots[1].State == SMMU500SlotFirmwareManaged);
    assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    // Fire global fault ISR: clears GFSR and notifies worker.
    SMMU500ModelGlobalFault(SMMU500_GFSR_USF, 0x1234, 0x5000, false);
    assert(SMMU500ModelFireIrq(70) == IRQSTATUS_HANDLED);
    assert(g_smmu500Model.Registers[SMMU500_GFSR / 4] == 0);
    assert(g_testFaultNotifies == 1);

    // Fire context fault ISR on managed bank 0: clears CB_FSR and notifies worker.
    SMMU500ModelContextFault(0, SMMU500_FSR_TF, untranslatedSid, 0x6000, true);
    assert(SMMU500ModelFireIrq(71) == IRQSTATUS_HANDLED);
    assert(g_smmu500Model.Registers[(SMMU500ModelBank(0) + SMMU500_CB_FSR) / 4] == 0);
    assert(g_testFaultNotifies == 2);

    // Firmware bank 3 fault must be ignored by ISR.
    SMMU500ModelContextFault(3, SMMU500_FSR_TF, translatingSid, 0x7000, false);
    assert(SMMU500ModelFireIrq(71) == IRQSTATUS_NOT_HANDLED);
    assert(g_smmu500Model.Registers[(bank3Offset + SMMU500_CB_FSR) / 4] == SMMU500_FSR_TF);

    // Poll drains both captured device faults cleanly.
    assert(SMMU500UnitPoll(unit, faults, 32, &count) == OS_EOK && count == 2);
    assert(faults[0].Kind == DMAIOMMUFaultNoRoute && faults[0].HardwareID == 0x1234);
    assert(faults[1].Kind == DMAIOMMUFaultNoMapping && faults[1].HardwareID == untranslatedSid);

    // Overflow ring emits DMAIOMMUFaultReportsLost.
    for (uint32_t i = 0; i < SMMU500_PENDING_FAULT_CAPACITY + 2; i++) {
        SMMU500ModelContextFault(0, SMMU500_FSR_TF, untranslatedSid, 0x8000 + i * 0x1000, false);
        assert(SMMU500ModelFireIrq(71) == IRQSTATUS_HANDLED);
    }
    assert(SMMU500UnitPoll(unit, faults, 32, &count) == OS_EOK && count == 32);
    assert(faults[0].Kind == DMAIOMMUFaultReportsLost);
    assert(SMMU500UnitPoll(unit, faults, 32, &count) == OS_EOK && count == 1);

    // Lockless Stop must leave firmware slot 1 and bank 3 untouched.
    g_smmu500Model.Lockless = true;
    assert(SMMU500UnitStop(unit) == OS_EOK);
    g_smmu500Model.Lockless = false;
    assert(g_smmu500Model.Registers[(bank3Offset + SMMU500_CB_SCTLR) / 4] == 0xE1U);

    // Cleanup. Simulate firmware bank 3 stopped before fixture unmap check.
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space, connection);
    SMMU500SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    g_smmu500Model.Registers[(bank3Offset + SMMU500_CB_SCTLR) / 4] = 0;
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    assert(g_smmu500Model.IrqCount == 0);
    SMMU500ModelEnd();

    // Partial IRQs fall back to polling.
    SMMU500ModelBegin(true);
    description = SMMU500ModelDescription();
    description.Mmu500.GlobalFault = (ArmSMMUInterrupt_t) { .Line = 70, .Flags = 0 };
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMU500UnitConfigureInterrupts(unit, __TestFaultNotify, &g_testFaultNotifies) == OS_EOK);
    assert(SMMU500UnitStart(unit) == OS_EOK);
    assert(!SMMU500UnitUsesInterrupts(unit));
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    assert(g_smmu500Model.IrqCount == 0);
    SMMU500ModelEnd();
}

static void __StallStormSuppression(void)
{
    ArmSMMUDescription_t description;
    SMMU500Unit_t*       unit = NULL;
    SMMU500Space_t*      space = NULL;
    DMAIOMMUFault_t      faults[4];
    uint32_t             count = 0;

    SMMU500ModelBegin(true);
    description = SMMU500ModelDescription();
    description.Mmu500.GlobalFault = (ArmSMMUInterrupt_t) { .Line = 80, .Flags = 0 };
    description.Mmu500.ContextInterruptCount = 4;
    for (uint32_t i = 0; i < 4; i++) {
        description.Mmu500.ContextInterrupts[i] = (ArmSMMUInterrupt_t) { .Line = 81 + i, .Flags = 0 };
    }
    assert(SMMU500UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMU500UnitConfigureInterrupts(unit, __TestFaultNotify, &g_testFaultNotifies) == OS_EOK);
    assert(SMMU500UnitStart(unit) == OS_EOK);
    assert(SMMU500UnitUsesInterrupts(unit));
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    g_smmu500Model.Registers[(SMMU500ModelBank(0) + SMMU500_CB_SCTLR) / 4] = SMMU500_SCTLR_CFIE;
    unit->ManagedBanks[0] |= 1ULL;

    SMMU500ModelContextFault(0, SMMU500_FSR_SS | SMMU500_FSR_TF, 0x10, 0x9000, false);
    assert(SMMU500ModelFireIrq(81) == IRQSTATUS_HANDLED);
    // CFIE cleared to stop level-triggered storm.
    assert((g_smmu500Model.Registers[(SMMU500ModelBank(0) + SMMU500_CB_SCTLR) / 4] &
            SMMU500_SCTLR_CFIE) == 0);
    assert(SMMU500UnitPoll(unit, faults, 4, &count) == OS_ECANCELLED && count == 0);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    assert((g_smmu500Model.Registers[0] & SMMU500_CR0_FAULT_IRQS) == 0);
}

void SMMU500UnitTests(void)
{
    __Probe();
    __RejectedProfiles();
    __CreationFailures();
    __StartupAndCleanup();
    __SlowPoolAllocation();
    __ExtendedIdsAndErrata();
    __PreserveFirmwareAndInterrupts();
    SMMU500ModelPinned(__StallStormSuppression);
    SMMU500ModelPinned(__RejectedFaultWrite);
    SMMU500ModelPinned(__LockedCache);
    SMMU500ModelPinned(__TruncatedSID);
}

int main(void)
{
    SMMU500UnitTests();
    SMMU500ContextTests();
    SMMU500TableTests();
    SMMU500StreamTests();
    SMMU500FaultTests();
    SMMU500FirmwareStateTests();
    puts("MMU-500: capability, context, table, stream, fault and generic DMA tests passed");
    return 0;
}
