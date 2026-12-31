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
 * Unit capability, startup and teardown regression cases.
 */
#include "model.h"
#include <stdio.h>
#include <string.h>

static void __ProbeRejections(void)
{
    const struct { unsigned int Register; uint32_t Clear; uint32_t Set; } cases[] = {
        {0, 1, 0}, {0, 8, 0}, {0, 16, 0}, {0, 3U << 21, 3U << 21},
        {0, 3U << 24, 2U << 24}, {0, 3U << 27, 0},
        {4, 0, 1U << 30}, {4, 0, 1U << 29},
        {4, 63, 5}, {4, 63, 33}, {4, 31U << 21, 1U << 21},
        {4, 31U << 21, 20U << 21}, {4, 31U << 16, 0},
        {4, 31U << 16, 31U << 16}, {0x14, 16, 0},
        {0x14, 7, 7}, {0x1C, 0, 0x10}
    };
    ArmSMMUDescription_t description;
    SMMUv3Unit_t* unit;
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        SMMUv3ModelBegin(false);
        description = SMMUv3ModelDescription();
        g_smmuv3Model.Registers[cases[i].Register / 4] &= ~cases[i].Clear;
        g_smmuv3Model.Registers[cases[i].Register / 4] |= cases[i].Set;
        unit = NULL;
        assert(SMMUv3UnitCreate(&description, &unit) == OS_ENOTSUPPORTED);
        assert(unit == NULL && g_smmuv3Model.Writes == 0);
        SMMUv3ModelEnd();
    }
}

static void __CreateAndNoWriteCleanup(void)
{
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    const DMAIOMMUReservedRange_t* ranges = NULL;
    SMMUv3Unit_t* unit;
    uint32_t count;
    int i;

    for (i = 0; i < 4; i++) {
        SMMUv3ModelBegin(false);
        description = SMMUv3ModelDescription();
        g_failHeapAfter = i;
        unit = NULL;
        assert(SMMUv3UnitCreate(&description, &unit) == OS_EOOM);
        assert(unit == NULL && g_smmuv3Model.Writes == 0);
        SMMUv3ModelEnd();
    }
    SMMUv3ModelBegin(false);
    description = SMMUv3ModelDescription();
    unit = NULL;
    assert(SMMUv3UnitCreate(NULL, &unit) == OS_EINVALPARAMS);
    assert(SMMUv3UnitCreate(&description, NULL) == OS_EINVALPARAMS);
    assert(DMAIOMMUUnitCheck(NULL) == OS_EINVALPARAMS);
    description.TableCoherent = false;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_ENOTSUPPORTED);
    description.TableCoherent = true;
    g_failRegisters = true;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOOM);
    g_failRegisters = false;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EBUSY);
    count = 77;
    // The unit translates every device address up to its limit.
    assert(DMAIOMMUUnitGetReservedRanges(unit->Base.Backend, &ranges, &count) == OS_EOK && count == 0);
    count = 77;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_EBUSY && count == 0);
    // A read-only probe may observe firmware-active hardware. Destroy must
    // leave that state alone if Start never wrote a register.
    g_smmuv3Model.Registers[0x20 / 4] = g_smmuv3Model.Registers[0x24 / 4] = 13;
    g_smmuv3Model.Clock = false;
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_smmuv3Model.Writes == 0 && g_smmuv3Model.Registers[0x24 / 4] == 13);
    SMMUv3ModelEnd();
}

static void __PreWriteFailures(void)
{
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    SMMUv3Unit_t* unit;
    uint32_t count;
    unsigned int i;

    for (i = 0; i < 3; i++) {
        SMMUv3ModelBegin(false);
        description = SMMUv3ModelDescription();
        unit = NULL;
        assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
        if (i == 0) g_smmuv3Model.Clock = false;
        if (i == 1) g_failHeapAfter = 0;
        if (i == 2) g_failMap = true;
        assert(SMMUv3UnitStart(unit) != OS_EOK);
        // The wait budget begins after the control memory is allocated. Without
        // a clock the budget cannot begin, so the start fails with the memory
        // in place and no register written. Destroy then frees it.
        if (i == 0) {
            assert(unit->Base.Memory.State == DMAIOMMUMemoryReady);
            assert(unit->StreamRoot.Length != 0 && unit->Commands.Length != 0 && unit->Events.Length != 0);
        }
        count = 77;
        assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_EBUSY && count == 0);
        assert(SMMUv3UnitStart(unit) == OS_ECANCELLED);
        g_smmuv3Model.Clock = false;
        assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
        assert(g_smmuv3Model.Writes == 0);
        if (i == 0) assert(g_unmaps == 1 && g_releases == 1);
        SMMUv3ModelEnd();
    }
}

static void __StartAndDestroy(bool cached, bool ats)
{
    DMAIOMMUFault_t faults[1];
    SMMUv3Unit_t* unit;
    uint32_t writes;
    uint32_t count;

    SMMUv3ModelBegin(cached);
    if (ats) g_smmuv3Model.Registers[0] |= 1U << 10;
    g_smmuv3Model.AckDelay = 2;
    g_smmuv3Model.StaleError = 3U << 24;
    unit = SMMUv3ModelStart();
    assert(unit->Stage2.Format->Levels == 4 && unit->Stage2.AddressLimit == 0xFFFFFFFFFFFFULL);
    assert((g_smmuv3Model.Registers[0x24 / 4] & 16U) == (ats ? 16U : 0));
    assert(g_smmuv3Model.Registers[0x28 / 4] == (cached ? 0x965U : 0x820U));
    assert(g_smmuv3Model.Syncs == 1);
    writes = g_smmuv3Model.Writes;
    assert(SMMUv3UnitStart(unit) == OS_EOK && g_smmuv3Model.Writes == writes);
    count = 77;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_EOK && count == 0);
    DMAIOMMUUnitFail(unit->Base.Backend, OS_EDEVFAULT);
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_ECANCELLED);
    assert(SMMUv3UnitStart(unit) == OS_ECANCELLED);
    count = 77;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_ECANCELLED && count == 0);
    assert(!DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_smmuv3Model.Syncs == 2 && g_releases == 1 && g_unmaps == 1);
    SMMUv3ModelEnd();
}

static void __CleanupRetries(void)
{
    SMMUv3Unit_t* unit;
    uint32_t producers;
    uint32_t writes;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    g_smmuv3Model.TimeStep = 10000000;
    g_smmuv3Model.HoldAckOffset = 0x24;
    g_smmuv3Model.HoldAckValue = 12;
    assert(SMMUv3UnitDestroy(&unit) == OS_ETIMEOUT && unit != NULL);
    assert(g_unmaps == 0 && g_releases == 0);
    writes = g_smmuv3Model.Writes;
    g_smmuv3Model.HoldAck = false;
    g_smmuv3Model.HoldAckOffset = 0;
    g_smmuv3Model.HoldSync = true;
    assert(SMMUv3UnitDestroy(&unit) == OS_ETIMEOUT);
    assert(g_smmuv3Model.Writes == writes + 1);
    producers = g_smmuv3Model.ProducerWrites;
    g_smmuv3Model.HoldSync = false;
    g_failUnmap = true;
    assert(SMMUv3UnitDestroy(&unit) == OS_ETIMEOUT);
    assert(g_smmuv3Model.ProducerWrites == producers && g_releases == 0);
    writes = g_smmuv3Model.Writes;
    g_failUnmap = false;
    g_failRelease = true;
    assert(SMMUv3UnitDestroy(&unit) == OS_EBUSY);
    assert(g_smmuv3Model.Writes == writes && g_unmaps == 2);
    g_failRelease = false;
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_unmaps == 2 && g_releases == 2);
    SMMUv3ModelEnd();
}

static void __FailedStartRetry(void)
{
    const uint32_t controls[] = {0, 8, 12, 13};
    ArmSMMUDescription_t description;
    SMMUv3Unit_t* unit;
    unsigned int i;

    for (i = 0; i < 4; i++) {
        SMMUv3ModelBegin(false);
        description = SMMUv3ModelDescription();
        unit = NULL;
        assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
        if (i == 0) g_smmuv3Model.Registers[0x20 / 4] = g_smmuv3Model.Registers[0x24 / 4] = 13;
        g_smmuv3Model.HoldAckOffset = 0x24;
        g_smmuv3Model.HoldAckValue = controls[i];
        g_smmuv3Model.TimeStep = 10000000;
        assert(SMMUv3UnitStart(unit) == OS_ETIMEOUT);
        assert(SMMUv3UnitStart(unit) == OS_ECANCELLED);
        g_smmuv3Model.HoldAck = false;
        g_smmuv3Model.HoldAckOffset = 0;
        g_smmuv3Model.TimeStep = 1000;
        assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
        SMMUv3ModelEnd();
    }
}

// The wait budget begins after the control memory is allocated. A pool
// allocation that takes twice the whole budget must not fail the start. A
// hardware wait that runs past the budget still fails it.
static void __SlowPoolAllocation(void)
{
    ArmSMMUDescription_t description;
    DMAIOMMUFault_t faults[1];
    SMMUv3Unit_t* unit;
    uint32_t count;

    SMMUv3ModelBegin(false);
    description = SMMUv3ModelDescription();
    unit = NULL;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    g_smmuv3Model.AllocationDelayNs = 2 * DMA_IOMMU_WAIT_MAX_NS;
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(DMAIOMMUUnitBaseIsReady(&unit->Base) && unit->StartProgress == SMMUv3StartupComplete);
    assert((g_smmuv3Model.Registers[0x44 / 4] & (1U << 20)) != 0);
    assert((g_smmuv3Model.Registers[0x24 / 4] & 13U) == 13U);
    assert(g_smmuv3Model.Registers[0x28 / 4] == 0x820U);
    assert(g_smmuv3Model.Syncs == 1);
    count = 77;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_EOK && count == 0);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMUv3ModelEnd();

    // The same slow allocation, and then CR0ACK never follows CR0. The
    // hardware wait uses up the budget and the start fails.
    SMMUv3ModelBegin(false);
    description = SMMUv3ModelDescription();
    unit = NULL;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    g_smmuv3Model.AllocationDelayNs = 2 * DMA_IOMMU_WAIT_MAX_NS;
    g_smmuv3Model.HoldAckOffset = 0x24;
    g_smmuv3Model.HoldAckValue = 8;
    g_smmuv3Model.TimeStep = 10000000;
    assert(SMMUv3UnitStart(unit) == OS_ETIMEOUT);
    assert(!DMAIOMMUUnitBaseIsReady(&unit->Base));
    g_smmuv3Model.HoldAck = false;
    g_smmuv3Model.HoldAckOffset = 0;
    g_smmuv3Model.TimeStep = 1000;
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMUv3ModelEnd();
}

static void __PinnedGlobalError(void)
{
    DMAIOMMUFault_t faults[1];
    SMMUv3Unit_t* unit;
    uint32_t count;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    g_smmuv3Model.Registers[0x60 / 4] = 1;
    count = 77;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_ECANCELLED && count == 0);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    g_smmuv3Model.Clock = false;
    assert(SMMUv3UnitDestroy(&unit) == OS_ECANCELLED && unit != NULL);
    assert(g_unmaps == 0 && g_releases == 0);
}

static uint32_t g_v3FaultNotifies;

static void __V3FaultNotify(void* context)
{
    assert(context == &g_v3FaultNotifies);
    g_v3FaultNotifies++;
}

static void __Interrupts(void)
{
    ArmSMMUDescription_t description;
    SMMUv3Unit_t*        unit = NULL;
    DMAIOMMUFault_t      faults[1];
    uint32_t             count = 0;

    // Separate EventQ and GError SPIs.
    SMMUv3ModelBegin(false);
    g_v3FaultNotifies = 0;
    description = SMMUv3ModelDescription();
    description.V3.EventQueue = (ArmSMMUInterrupt_t) { .Line = 90, .Flags = 0 };
    description.V3.GlobalError = (ArmSMMUInterrupt_t) { .Line = 91, .Flags = 0 };
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitConfigureInterrupts(unit, __V3FaultNotify, &g_v3FaultNotifies) == OS_EOK);
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(SMMUv3UnitUsesInterrupts(unit));
    assert(g_smmuv3Model.IrqCount == 2U);
    assert(g_smmuv3Model.Registers[0x54 / 4] == 5U);
    assert(SMMUv3ModelFireIrq(90) == IRQSTATUS_HANDLED && g_v3FaultNotifies == 1U);
    assert(SMMUv3ModelFireIrq(91) == IRQSTATUS_HANDLED && g_v3FaultNotifies == 2U);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    assert(g_smmuv3Model.IrqCount == 0U && g_smmuv3Model.Registers[0x54 / 4] == 0U);
    SMMUv3ModelEnd();

    // Shared EventQ + GError SPI deduplication.
    SMMUv3ModelBegin(false);
    g_v3FaultNotifies = 0;
    description = SMMUv3ModelDescription();
    description.V3.EventQueue = (ArmSMMUInterrupt_t) { .Line = 92, .Flags = 0 };
    description.V3.GlobalError = (ArmSMMUInterrupt_t) { .Line = 92, .Flags = 0 };
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitConfigureInterrupts(unit, __V3FaultNotify, &g_v3FaultNotifies) == OS_EOK);
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(SMMUv3UnitUsesInterrupts(unit) && g_smmuv3Model.IrqCount == 1U);
    assert(SMMUv3ModelFireIrq(92) == IRQSTATUS_HANDLED && g_v3FaultNotifies == 1U);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && g_smmuv3Model.IrqCount == 0U);
    SMMUv3ModelEnd();

    // Partial wiring falls back to polling.
    SMMUv3ModelBegin(false);
    description = SMMUv3ModelDescription();
    description.V3.EventQueue = (ArmSMMUInterrupt_t) { .Line = 93, .Flags = 0 };
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitConfigureInterrupts(unit, __V3FaultNotify, &g_v3FaultNotifies) == OS_EOK);
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(!SMMUv3UnitUsesInterrupts(unit));
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && g_smmuv3Model.IrqCount == 0U);
    SMMUv3ModelEnd();

    // IRQ_CTRLACK timeout falls back to polling while keeping the unit healthy.
    SMMUv3ModelBegin(false);
    description = SMMUv3ModelDescription();
    description.V3.EventQueue = (ArmSMMUInterrupt_t) { .Line = 94, .Flags = 0 };
    description.V3.GlobalError = (ArmSMMUInterrupt_t) { .Line = 95, .Flags = 0 };
    g_smmuv3Model.HoldAckOffset = 0x54;
    g_smmuv3Model.HoldAckValue = 5U;
    g_smmuv3Model.TimeStep = 10000000;
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitConfigureInterrupts(unit, __V3FaultNotify, &g_v3FaultNotifies) == OS_EOK);
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(!SMMUv3UnitUsesInterrupts(unit) && g_smmuv3Model.IrqCount == 0U);
    assert(g_smmuv3Model.Registers[0x50 / 4] == 0U);
    g_smmuv3Model.HoldAck = false;
    g_smmuv3Model.HoldAckOffset = 0;
    g_smmuv3Model.TimeStep = 1000;
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();

    // GERROR.CMDQ_ERR logs CMDQ_CONS.ERR and clears IRQ_CTRL.
    SMMUv3ModelBegin(false);
    g_firstError[0] = '\0';
    description = SMMUv3ModelDescription();
    description.V3.EventQueue = (ArmSMMUInterrupt_t) { .Line = 96, .Flags = 0 };
    description.V3.GlobalError = (ArmSMMUInterrupt_t) { .Line = 97, .Flags = 0 };
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK);
    assert(SMMUv3UnitConfigureInterrupts(unit, __V3FaultNotify, &g_v3FaultNotifies) == OS_EOK);
    assert(SMMUv3UnitStart(unit) == OS_EOK);
    assert(SMMUv3UnitUsesInterrupts(unit));
    g_smmuv3Model.Registers[0x9C / 4] |= 3U << 24;
    g_smmuv3Model.Registers[0x60 / 4] = 1U;
    assert(SMMUv3UnitPoll(unit, faults, 1, &count) == OS_ECANCELLED && count == 0);
    assert(!SMMUv3UnitUsesInterrupts(unit));
    assert(g_smmuv3Model.Registers[0x50 / 4] == 0U);
    assert(strstr(g_firstError, "CMDQ_CONS.ERR 3") != NULL);
}

void SMMUv3UnitTests(void)
{
    __ProbeRejections();
    __CreateAndNoWriteCleanup();
    __PreWriteFailures();
    __StartAndDestroy(false, false);
    __StartAndDestroy(true, true);
    __CleanupRetries();
    __FailedStartRetry();
    __SlowPoolAllocation();
    SMMUv3ModelPinned(__Interrupts);
    SMMUv3ModelPinned(__PinnedGlobalError);
}

int main(void)
{
    SMMUv3UnitTests();
    SMMUv3QueueTests();
    SMMUv3TableTests();
    SMMUv3StreamTests();
    SMMUv3FaultTests();
    SMMUv3WidthTests();
    puts("SMMUv3: unit, queue, table, stream, fault, width and generic DMA tests passed");
    return 0;
}
