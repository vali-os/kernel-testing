/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Host test for the SDHCI engine setup and teardown (controller.c), register
 * access (access.c), capabilities (capabilities.c), the bus and the full reset
 * (bus.c), DMA memory (dma.c), the standard variant (variants/standard.c) and
 * the PCI board hooks (pci.c). The fakes of every outside call are in
 * sdhci_fake_host.inc. Test hooks stand in for board hooks that signal at
 * 1.8 V or switch the lines to 1.8 V, a variant with a bus hook and a
 * variant with a config window. The
 * cases check results and the order of the recorded calls and register
 * accesses.
 */

#include "sdhci_fake_host.inc"

static uint32_t
__Count(
    _In_ enum EventKind kind)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == kind) {
            count++;
        }
    }
    return count;
}

static int
__FirstRegisterAccess(void)
{
    uint32_t i;

    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventRead || g_events[i].Kind == EventWrite) {
            return (int)i;
        }
    }
    return -1;
}

static void
__PrepareAndStart(
    _Out_ SDHCIController_t* controller)
{
    __Prepare(controller);
    assert(SDHCIControllerStart(controller, EVENT_DESCRIPTOR) == OS_EOK);
}

// ---------------------------------------------------------------------------
// Setup order and failures
// ---------------------------------------------------------------------------

static void
__TestSetupOrder(void)
{
    SDHCIController_t controller;
    int               prepare;
    int               firstAccess;
    int               resetWrite;
    int               open;
    int               table;
    int               control;
    int               start;
    int               quiesce;
    int               firstFree;
    int               secondFree;
    int               close;
    int               release;

    __DefaultHost();
    __Prepare(&controller);

    prepare = __Find(EventPrepare, 0, ANY_VALUE, 0);
    firstAccess = __FirstRegisterAccess();
    resetWrite = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, 0);
    open = __Find(EventDmaOpen, 0, ANY_VALUE, 0);
    table = __Find(EventDmaAllocate, 0, ANY_VALUE, 0);
    control = __Find(EventDmaAllocate, 0, ANY_VALUE, (uint32_t)table + 1);
    assert(prepare == 0 && firstAccess > prepare);
    assert(resetWrite > firstAccess && open > resetWrite);
    assert(table > open && control > table);
    assert(__Count(EventStart) == 0);
    assert(!g_started);

    // Both allocations are continuous, 8-byte aligned and sized as designed.
    assert(g_allocationCount == 2);
    assert(g_allocations[0].Length == SDHCI_ADMA_TABLE_REQUEST_SIZE);
    assert(g_allocations[1].Length >= 512);
    assert(g_allocations[0].Contiguous && g_allocations[1].Contiguous);
    assert(g_allocations[0].Alignment == 8 && g_allocations[1].Alignment == 8);
    assert(g_openLimit == UINT32_MAX);

    // The published host routes the operations back to this controller.
    assert(controller.Host.Context == &controller);
    assert(controller.Host.DMAContext == controller.Dma.Context);
    assert(controller.Host.ControlBuffer == controller.Dma.ControlBuffer);
    assert(controller.Host.Operations->SetBus != NULL);
    assert(controller.Host.Operations->Reset != NULL);
    assert(controller.Host.Operations->GetCardState != NULL);
    assert(controller.Host.Operations->Submit != NULL && controller.Host.Operations->Stop != NULL);
    assert(controller.Host.Operations->Schedule != NULL && controller.Host.Operations->CancelWork != NULL);

    assert(SDHCIControllerStart(&controller, EVENT_DESCRIPTOR) == OS_EOK);
    start = __Find(EventStart, 0, ANY_VALUE, 0);
    assert(start > control);
    assert(SDHCIControllerStart(&controller, EVENT_DESCRIPTOR) == OS_EINVALPARAMS);

    // Teardown: reset the started host, then free, close, release, stop.
    __DestroyAll(&controller);
    quiesce = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, (uint32_t)start);
    firstFree = __Find(EventDmaFree, 0, ANY_VALUE, 0);
    secondFree = __Find(EventDmaFree, 0, ANY_VALUE, (uint32_t)firstFree + 1);
    close = __Find(EventDmaClose, 0, ANY_VALUE, 0);
    release = __Find(EventRelease, 0, ANY_VALUE, 0);
    assert(quiesce > start && firstFree > quiesce && secondFree > firstFree);
    assert(close > secondFree && release > close);
    assert(__Find(EventStop, 0, ANY_VALUE, 0) > release);
    assert(__Count(EventDmaFree) == 2 && __Count(EventDmaClose) == 1);
    assert(__Count(EventRelease) == 1 && __Count(EventStop) == 1);

    // A second teardown has nothing left to do.
    assert(SDHCIControllerDestroy(&controller) == OS_EOK);
    assert(__Count(EventStop) == 1);
    printf("SDHCI setup order passed\n");
}

// Rank of each event kind in a successful setup. A failed step must not be
// followed by any event of a higher rank.
static int
__Rank(
    _In_ enum EventKind kind)
{
    switch (kind) {
        case EventPrepare: return 0;
        case EventResources: return 1;
        case EventIoctl: return 2;
        case EventAcquire: return 3;
        case EventRead:
        case EventWrite: return 4;
        case EventDmaOpen: return 5;
        case EventDmaAllocate: return 6;
        default: return 100;
    }
}

static int
__FailRank(
    _In_ enum FailPoint point)
{
    switch (point) {
        case FailPrepare: return 0;
        case FailResources: return 1;
        case FailIoctl: return 2;
        case FailAcquire: return 3;
        case FailResetTimeout: return 4;
        case FailDmaOpen:
        case FailDmaOpenCleanup: return 5;
        default: return 6;
    }
}

static void
__TestSetupFailures(void)
{
    SDHCIController_t controller;
    enum FailPoint    point;
    uint32_t          i;
    int               maximumRank;
    uint32_t          errors;
    bool              prepared;
    bool              opened;

    for (point = FailPrepare; point < FailPointCount; point++) {
        __DefaultHost();
        g_failPoint = point;
        if (point == FailResetTimeout) {
            g_resetBusyReads = FOREVER;
        }

        memset(&controller, 0, sizeof(controller));
        assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) != OS_EOK);

        // Nothing happened after the failed step.
        maximumRank = 0;
        for (i = 0; i < g_eventCount; i++) {
            if (__Rank(g_events[i].Kind) > maximumRank) {
                maximumRank = __Rank(g_events[i].Kind);
            }
        }
        assert(maximumRank == __FailRank(point));
        assert(__Count(EventStart) == 0);
        if (point == FailAllocateTable || point == FailTableSegments) {
            assert(__Count(EventDmaAllocate) == 1);
        }
        assert(SDHCIEventHostFailed(&controller) == (point == FailResetTimeout));

        // The start refuses an unprepared controller itself, before the
        // interrupt setup is tried, so nothing is logged.
        errors = g_logLevelLines[OSSYSLOGLEVEL_ERROR];
        assert(SDHCIControllerStart(&controller, EVENT_DESCRIPTOR) == OS_EINVALPARAMS);
        assert(g_logLevelLines[OSSYSLOGLEVEL_ERROR] == errors);
        assert(__Count(EventStart) == 0);

        // Teardown releases exactly what was set up, the cleanup-only
        // context of a failed DMAOpen included.
        prepared = point != FailPrepare;
        opened = point >= FailDmaOpenCleanup;
        __DestroyAll(&controller);
        assert(__Count(EventStop) == (prepared ? 1U : 0U));
        assert(__Count(EventRelease) == (point > FailAcquire ? 1U : 0U));
        assert(__Count(EventDmaClose) == (opened ? 1U : 0U));
        assert(__Count(EventDmaFree) == __Count(EventDmaAllocate) -
            ((point == FailAllocateTable || point == FailAllocateControl) ? 1U : 0U));
    }
    printf("SDHCI setup failures passed\n");
}

static void
__TestTeardownRetry(void)
{
    SDHCIController_t controller;

    // A failing free keeps its buffer and everything after it. The other,
    // independent buffer is still freed.
    __DefaultHost();
    __PrepareAndStart(&controller);
    g_failFrees = 1;
    assert(SDHCIControllerDestroy(&controller) == OS_EDEVFAULT);
    assert(g_liveBuffers == 1 && controller.Dma.ControlBuffer != NULL);
    assert(controller.Dma.TableBuffer == NULL);
    assert(g_liveContexts == 1 && g_acquired && g_prepared);
    assert(__Count(EventDmaClose) == 0 && __Count(EventRelease) == 0 && __Count(EventStop) == 0);
    __DestroyAll(&controller);
    assert(__Count(EventDmaFree) == 3);
    assert(__CountWrites(SDHCI_SOFTWARE_RESET, (uint32_t)__Find(EventStart, 0, ANY_VALUE, 0)) == 1);

    // A failing close keeps the context and the register window.
    __DefaultHost();
    __PrepareAndStart(&controller);
    g_failCloses = 1;
    assert(SDHCIControllerDestroy(&controller) == OS_EDEVFAULT);
    assert(g_liveBuffers == 0 && g_liveContexts == 1 && g_acquired);
    __DestroyAll(&controller);
    assert(__Count(EventDmaFree) == 2 && __Count(EventDmaClose) == 2);

    // A failing release keeps the window and does not repeat the close.
    __DefaultHost();
    __PrepareAndStart(&controller);
    g_failReleases = 1;
    assert(SDHCIControllerDestroy(&controller) == OS_EDEVFAULT);
    assert(g_acquired && g_prepared && g_liveContexts == 0);
    __DestroyAll(&controller);
    assert(__Count(EventDmaClose) == 1 && __Count(EventRelease) == 2 && __Count(EventStop) == 1);

    // A failing DeviceStop is retried alone.
    __DefaultHost();
    __PrepareAndStart(&controller);
    g_failStops = 1;
    assert(SDHCIControllerDestroy(&controller) == OS_EDEVFAULT);
    assert(!g_acquired && g_prepared);
    __DestroyAll(&controller);
    assert(__Count(EventRelease) == 1 && __Count(EventStop) == 2);
    assert(__CountWrites(SDHCI_SOFTWARE_RESET, (uint32_t)__Find(EventStart, 0, ANY_VALUE, 0)) == 1);

    // A failed DeviceStart leaves the controller for an ordinary teardown,
    // without a quiesce reset because the device never started.
    __DefaultHost();
    __Prepare(&controller);
    g_failStarts = 1;
    assert(SDHCIControllerStart(&controller, EVENT_DESCRIPTOR) == OS_EDEVFAULT);
    __DestroyAll(&controller);
    assert(__CountWrites(SDHCI_SOFTWARE_RESET, (uint32_t)__Find(EventStart, 0, ANY_VALUE, 0)) == 0);
    printf("SDHCI teardown retry passed\n");
}

// ---------------------------------------------------------------------------
// Capabilities and limits
// ---------------------------------------------------------------------------

static oserr_t
__PrepareHost(
    _In_  uint16_t           version,
    _In_  uint32_t           capabilities,
    _Out_ SDHCIController_t* controller)
{
    oserr_t status;

    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(version, capabilities);
    memset(controller, 0, sizeof(*controller));
    status = SDHCIControllerPrepare(controller, &g_device.Base, &g_variant, &g_board);
    if (status != OS_EOK) {
        // A rejected host never gets as far as DMA.
        assert(__Count(EventDmaOpen) == 0);
    }
    __DestroyAll(controller);
    return status;
}

static oserr_t
__RaiseMinimumClock(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    oserr_t status;

    status = SDHCIStandardDecodeCapabilities(controller, raw, capabilitiesOut);
    capabilitiesOut->MinimumClockHz = 500000;
    return status;
}

// The PCI slot's board values without card detect, as a slot whose detect
// signal is not wired reports them.
static oserr_t
__DescribeWithoutCardDetect(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*         valuesOut)
{
    oserr_t status;

    status = g_sdhciPciBoard.DescribeBoard(controller, capabilities, valuesOut);
    valuesOut->Flags &= ~SDHCI_BOARD_CARD_DETECT;
    return status;
}

static void
__TestCapabilities(void)
{
    SDHCIController_t controller;
    uint32_t          baseCaps = SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330;

    // Version 2 uses a 6-bit base clock field.
    assert(__PrepareHost(SDHCI_SPEC_200, CAPS_BASE(63) | baseCaps, &controller) == OS_EOK);
    assert(controller.Capabilities.BaseClockHz == 63000000U);
    assert(controller.Host.Limits.MinimumClockHz == (63000000U + 255U) / 256U);
    assert(controller.Host.Limits.MaximumClockHz == SDHCI_DEFAULT_SPEED_CLOCK_HZ);
    assert(controller.Host.Limits.Timings == SD_HOST_TIMING_DEFAULT);
    // Bits 15:14 are reserved before version 3.
    assert(__PrepareHost(SDHCI_SPEC_200, CAPS_BASE(0xC8) | baseCaps, &controller) == OS_ENOTSUPPORTED);

    // Version 3 uses the 8-bit field.
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(0xC8) | baseCaps | SDHCI_CAPS_HIGH_SPEED, &controller) == OS_EOK);
    assert(controller.Capabilities.BaseClockHz == 200000000U);
    assert(controller.Host.Limits.MinimumClockHz == (200000000U + 2045U) / 2046U);
    assert(controller.Host.Limits.MaximumClockHz == 200000000U);
    assert(controller.Host.Limits.Flags == (SD_HOST_FLAG_REMOVABLE | SD_HOST_FLAG_WRITE_PROTECT));
    assert(controller.Host.Limits.Timings == (SD_HOST_TIMING_DEFAULT | SD_HOST_TIMING_HIGH_SPEED));
    assert(controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4));
    assert(controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    assert(controller.Host.Limits.SupplyVoltages == ((1U << 20) | (1U << 21)));
    assert(controller.Host.Limits.MaximumBlockSize == 512);
    assert(controller.Host.Limits.MaximumBlockCount == 65535);

    // No ADMA2 means no host: PIO and SDMA are excluded. The standard decoder
    // reports an SDMA-only host as an unknown engine, and the engine rejects
    // every engine type that is not ADMA2.
    g_log[0] = '\0';
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(200) | SDHCI_CAPS_SDMA | SDHCI_CAPS_VOLTAGE_330,
        &controller) == OS_ENOTSUPPORTED);
    assert(controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_UNKNOWN);
    assert(strstr(g_log, "no ADMA2") != NULL);

    // The 64-bit capability selects the 12-byte format on version 3.
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(200) | baseCaps | SDHCI_CAPS_64BIT_V3, &controller) == OS_EOK);
    assert(controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2_64);
    assert(controller.Dma.Format == SDHCIAdmaFormat64);
    assert(g_openLimit == UINT64_MAX);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL1, SDHCI_HOST_CONTROL1_DMA_ADMA2_64, 0) >= 0);
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, CAPS_BASE(200) | baseCaps | SDHCI_CAPS_64BIT_V3);
    __Prepare(&controller);
    assert(controller.Dma.Table.Capacity == 341 && controller.Dma.Table.Format == SDHCIAdmaFormat64);
    __DestroyAll(&controller);
    __DefaultHost();
    __Prepare(&controller);
    assert(controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2);
    assert(controller.Dma.Table.Capacity == 512 && controller.Dma.Table.Format == SDHCIAdmaFormat32);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL1, SDHCI_HOST_CONTROL1_DMA_ADMA2_32, 0) >= 0);
    __DestroyAll(&controller);

    // The same bit means something else before version 3, and a variant
    // without verified 64-bit support keeps the 32-bit format.
    assert(__PrepareHost(SDHCI_SPEC_200, CAPS_BASE(50) | baseCaps | SDHCI_CAPS_64BIT_V3, &controller) == OS_EOK);
    assert(controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2);
    assert(controller.Dma.Format == SDHCIAdmaFormat32 && g_openLimit == UINT32_MAX);
    g_variant.Flags &= ~SDHCI_VARIANT_ADMA2_64;
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, CAPS_BASE(200) | baseCaps | SDHCI_CAPS_64BIT_V3);
    memset(&controller, 0, sizeof(controller));
    assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) == OS_EOK);
    assert(controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2_64);
    assert(controller.Dma.Format == SDHCIAdmaFormat32);
    __DestroyAll(&controller);

    // Version and capability combinations the driver cannot run.
    assert(__PrepareHost(SDHCI_SPEC_100, CAPS_BASE(50) | baseCaps, &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(SDHCI_SPEC_420 + 1, CAPS_BASE(50) | baseCaps, &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(0xFFFF, 0xFFFFFFFFU, &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(50) | baseCaps | (3U << SDHCI_CAPS_MAX_BLOCK_SHIFT),
        &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(50) | baseCaps | (2U << SDHCI_CAPS_SLOT_TYPE_SHIFT),
        &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_180,
        &controller) == OS_ENOTSUPPORTED);
    assert(__PrepareHost(SDHCI_SPEC_300, baseCaps, &controller) == OS_ENOTSUPPORTED);

    // Embedded slot with eight lines, 2048-byte blocks and no high speed.
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(100) | baseCaps | SDHCI_CAPS_8BIT |
        (2U << SDHCI_CAPS_MAX_BLOCK_SHIFT) | (1U << SDHCI_CAPS_SLOT_TYPE_SHIFT), &controller) == OS_EOK);
    assert(controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8));
    assert(controller.Host.Limits.MaximumBlockSize == 2048);
    assert(controller.Host.Limits.Flags == 0);
    assert(controller.Host.Limits.MaximumClockHz == SDHCI_DEFAULT_SPEED_CLOCK_HZ);
    // The same host in a removable slot is wired for four lines.
    assert(__PrepareHost(SDHCI_SPEC_300, CAPS_BASE(100) | baseCaps | SDHCI_CAPS_8BIT, &controller) == OS_EOK);
    assert(controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4));
    // The 8-bit bit means nothing before version 3.
    assert(__PrepareHost(SDHCI_SPEC_200, CAPS_BASE(50) | baseCaps | SDHCI_CAPS_8BIT, &controller) == OS_EOK);
    assert(controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4));

    // A variant minimum above 400 kHz rules out card initialization.
    __DefaultHost();
    g_variant.InterpretCapabilities = __RaiseMinimumClock;
    memset(&controller, 0, sizeof(controller));
    assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) == OS_ENOTSUPPORTED);
    __DestroyAll(&controller);
    printf("SDHCI capabilities passed\n");
}

// ---------------------------------------------------------------------------
// Reset
// ---------------------------------------------------------------------------

static void
__TestReset(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint64_t          started;
    int               reset;
    int               voltage;
    int               busPower;
    int               index;

    // Firmware left version 4 mode and CMD23 on. The prepare reset writes the
    // reset bit as one byte and clears host control 2 explicitly.
    __DefaultHost();
    __StoreRegister(SDHCI_HOST_CONTROL2, 2, SDHCI_HOST_CONTROL2_V4_MODE | SDHCI_HOST_CONTROL2_CMD23_ENABLE);
    __PrepareAndStart(&controller);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, 0);
    assert(reset >= 0 && g_events[reset].Width == 1);
    index = __Find(EventWrite, SDHCI_HOST_CONTROL2, 0, (uint32_t)reset);
    assert(index > reset && g_events[index].Width == 2);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, 0, (uint32_t)reset) > reset);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_ENABLE, 0, (uint32_t)reset) > reset);

    // Power, width, timing and clock come back after a reset.
    settings = __Settings(400000, SDBusWidth4, SDBusTimingHighSpeed, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    index = (int)g_eventCount;
    assert(controller.Host.Operations->Reset(&controller.Host) == OS_EOK);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, (uint32_t)index);
    voltage = __Find(EventWrite, SDHCI_POWER_CONTROL, SDHCI_POWER_VOLTAGE_330, (uint32_t)reset);
    busPower = __Find(EventWrite, SDHCI_POWER_CONTROL, SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON, (uint32_t)reset);
    assert(reset >= 0 && voltage > reset && busPower > voltage);
    assert(__Find(EventCardPower, 0, ANY_VALUE, (uint32_t)reset) < 0);
    assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));
    assert(g_registers[SDHCI_HOST_CONTROL1] == (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 |
        SDHCI_HOST_CONTROL1_4BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED));
    assert((__LoadRegister(SDHCI_CLOCK_CONTROL, 2) & SDHCI_CLOCK_CARD_ENABLE) != 0);
    assert(controller.Bus.CardClockHz == clockHz && !SDHCIEventHostFailed(&controller));

    // A reset bit that never clears fails after the deadline, marks the
    // controller failed and keeps all DMA memory.
    g_resetBusyReads = FOREVER;
    started = g_nowUs;
    index = (int)g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_ETIMEOUT);
    assert(g_nowUs - started >= SDHCI_RESET_TIMEOUT_US);
    assert(g_nowUs - started <= SDHCI_RESET_TIMEOUT_US + 2 * SDHCI_REGISTER_POLL_US);
    assert(SDHCIEventHostFailed(&controller));
    assert(g_liveBuffers == 2 && g_liveContexts == 1);
    assert(__Find(EventDmaFree, 0, ANY_VALUE, (uint32_t)index) < 0);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EDEVFAULT);

    // Teardown of a host that cannot be reset keeps the memory too.
    assert(SDHCIControllerDestroy(&controller) == OS_ETIMEOUT);
    assert(g_liveBuffers == 2 && g_liveContexts == 1 && g_acquired && g_prepared);
    assert(__Count(EventDmaFree) == 0);

    // Once the reset works again, teardown finishes.
    g_resetBusyReads = 1;
    __DestroyAll(&controller);

    // A later successful reset clears the failed mark.
    __DefaultHost();
    __Prepare(&controller);
    g_resetBusyReads = FOREVER;
    assert(SDHCIBusReset(&controller) == OS_ETIMEOUT && SDHCIEventHostFailed(&controller));
    g_resetBusyReads = 0;
    assert(SDHCIBusReset(&controller) == OS_EOK && !SDHCIEventHostFailed(&controller));
    __DestroyAll(&controller);

    // Version 2 has no host control 2.
    assert(__PrepareHost(SDHCI_SPEC_200, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330,
        &controller) == OS_EOK);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, 0) == 0);
    printf("SDHCI reset passed\n");
}

// ---------------------------------------------------------------------------
// Clock
// ---------------------------------------------------------------------------

static uint32_t
__DecodeDivisor(
    _In_ uint8_t  specVersion,
    _In_ uint16_t bits)
{
    uint32_t divider;

    if (specVersion >= SDHCI_SPEC_300) {
        divider = ((bits >> SDHCI_CLOCK_DIVIDER_SHIFT) & 0xFFU) |
            (((bits >> SDHCI_CLOCK_DIVIDER_HIGH_SHIFT) & 0x3U) << 8);
        return divider == 0 ? 1U : divider * 2U;
    }
    divider = (bits >> SDHCI_CLOCK_DIVIDER_SHIFT) & 0xFFU;
    return divider == 0 ? 1U : divider * 2U;
}

// The fastest valid divisor whose clock does not exceed the request, found by
// trying every candidate in increasing order. Zero when none exists.
static uint32_t
__ExpectedDivisor(
    _In_ uint8_t  specVersion,
    _In_ uint32_t baseClockHz,
    _In_ uint32_t requestedHz)
{
    uint32_t divisor;

    if (baseClockHz <= requestedHz) {
        return 1;
    }
    if (specVersion >= SDHCI_SPEC_300) {
        for (divisor = 2; divisor <= 2046; divisor += 2) {
            if ((uint64_t)requestedHz * divisor >= baseClockHz) {
                return divisor;
            }
        }
        return 0;
    }
    for (divisor = 2; divisor <= 256; divisor *= 2) {
        if ((uint64_t)requestedHz * divisor >= baseClockHz) {
            return divisor;
        }
    }
    return 0;
}

static void
__TestClockTable(void)
{
    static const uint32_t bases[] = {
        200000000U, 100000000U, 63000000U, 52000000U, 50000000U, 41666666U, 25000000U, 1000000U
    };
    static const uint32_t requests[] = {
        1U, 97656U, 123457U, 200000U, 300000U, 400000U, 25000000U, 26000000U, 50000000U,
        52000000U, 49999999U, 100000000U, 200000000U, UINT32_MAX
    };
    static const uint8_t versions[] = { SDHCI_SPEC_200, SDHCI_SPEC_300, SDHCI_SPEC_420 };
    SDHCIClockSetting_t   setting;
    uint32_t              expected;
    uint32_t              v;
    uint32_t              b;
    uint32_t              r;
    oserr_t               status;

    for (v = 0; v < sizeof(versions); v++) {
        for (b = 0; b < sizeof(bases) / sizeof(bases[0]); b++) {
            for (r = 0; r < sizeof(requests) / sizeof(requests[0]); r++) {
                expected = __ExpectedDivisor(versions[v], bases[b], requests[r]);
                status = SDHCIBusSelectClock(versions[v], bases[b], requests[r], &setting);
                if (expected == 0) {
                    assert(status == OS_ENOTSUPPORTED);
                    continue;
                }
                assert(status == OS_EOK);
                assert(setting.Divisor == expected);
                assert(__DecodeDivisor(versions[v], setting.ControlBits) == expected);
                assert((uint64_t)requests[r] * setting.Divisor >= bases[b]);
                assert(setting.ClockHz == bases[b] / expected);
                assert(setting.ClockHz <= requests[r]);
                // Programmable clock mode is never selected.
                assert((setting.ControlBits & SDHCI_CLOCK_PROGRAMMABLE) == 0);
                if (versions[v] < SDHCI_SPEC_300) {
                    assert((setting.ControlBits & SDHCI_CLOCK_DIVIDER_HIGH_MASK) == 0);
                }
            }
        }
    }
    assert(SDHCIBusSelectClock(SDHCI_SPEC_300, 0, 400000, &setting) == OS_EINVALPARAMS);
    assert(SDHCIBusSelectClock(SDHCI_SPEC_300, 50000000, 0, &setting) == OS_EINVALPARAMS);
}

static void
__TestClockSequence(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz = 1;
    uint64_t          started;
    int               start;
    int               stop;
    int               internal;
    int               stable;
    int               card;

    __DefaultHost();
    __PrepareAndStart(&controller);
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 200000000U / 500U && controller.Bus.CardClockHz == clockHz);

    // The card clock is off before the divider changes, the internal clock is
    // stable before the card clock starts.
    stop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, (uint32_t)start);
    internal = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)stop + 1);
    stable = __Find(EventRead, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)internal);
    while (stable >= 0 && (g_events[stable].Value & SDHCI_CLOCK_INTERNAL_STABLE) == 0) {
        stable = __Find(EventRead, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)stable + 1);
    }
    card = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)internal + 1);
    assert(stop >= 0 && internal > stop && stable > internal && card > stable);
    assert(g_events[stop].Width == 2);
    assert(g_events[internal].Value == ((250U << SDHCI_CLOCK_DIVIDER_SHIFT) | SDHCI_CLOCK_INTERNAL_ENABLE));
    assert(g_events[card].Value == (g_events[internal].Value | SDHCI_CLOCK_CARD_ENABLE));
    assert(__Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)card + 1) < 0);

    // Zero stops the clock and writes nothing else to clock control.
    settings.ClockHz = 0;
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 0 && controller.Bus.CardClockHz == 0);
    assert(__CountWrites(SDHCI_CLOCK_CONTROL, (uint32_t)start) == 1);
    assert(__LoadRegister(SDHCI_CLOCK_CONTROL, 2) == 0);

    // A rate below the minimum is rejected before any register write.
    settings.ClockHz = controller.Host.Limits.MinimumClockHz - 1;
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(g_eventCount == (uint32_t)start);
    settings.ClockHz = controller.Host.Limits.MinimumClockHz;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz <= settings.ClockHz && clockHz > 0);

    // An internal clock that never becomes stable times out after the
    // deadline and never enables the card clock.
    g_clockStableReads = FOREVER;
    settings.ClockHz = 25000000U;
    start = (int)g_eventCount;
    started = g_nowUs;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ETIMEOUT);
    assert(g_nowUs - started >= SDHCI_CLOCK_STABLE_TIMEOUT_US);
    assert(controller.Bus.CardClockHz == 0);
    for (card = start; card < (int)g_eventCount; card++) {
        if (g_events[card].Kind == EventWrite && g_events[card].Offset == SDHCI_CLOCK_CONTROL) {
            assert((g_events[card].Value & SDHCI_CLOCK_CARD_ENABLE) == 0);
        }
    }
    // The last applied settings stay those of the last successful call.
    assert(controller.Bus.Settings.ClockHz == controller.Host.Limits.MinimumClockHz);
    __DestroyAll(&controller);

    // Version 2: 8-bit power of two divider.
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_200, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330);
    __Prepare(&controller);
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 50000000U / 128U);
    assert((__LoadRegister(SDHCI_CLOCK_CONTROL, 2) >> SDHCI_CLOCK_DIVIDER_SHIFT) == 64U);
    __DestroyAll(&controller);
}

static void
__TestClockAboveLimit(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;

    // A host without high speed allows the default speed only: 25 MHz from
    // its 200 MHz base clock. ClockHz is the highest clock the card layer
    // allows, so a value above the host's limit is lowered to the limit, and
    // a full reset applies the same limit again. Settings keeps the value
    // the card layer gave.
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, CAPS_BASE(200) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330);
    __Prepare(&controller);
    assert(controller.Host.Limits.MaximumClockHz == 25000000U);
    settings = __Settings(50000000U, SDBusWidth4, SDBusTimingDefault, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 25000000U && controller.Bus.CardClockHz == 25000000U);
    assert(controller.Bus.Settings.ClockHz == 50000000U);
    assert(SDHCIBusReset(&controller) == OS_EOK);
    assert(controller.Bus.CardClockHz == 25000000U);
    __DestroyAll(&controller);
}

static void
__TestClock(void)
{
    __TestClockTable();
    __TestClockSequence();
    __TestClockAboveLimit();
    printf("SDHCI clock passed\n");
}

// ---------------------------------------------------------------------------
// Power, width, timing and card state
// ---------------------------------------------------------------------------

static void
__TestPower(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    int               start;
    int               hook;
    int               voltage;
    int               busPower;
    int               clockStop;
    int               off;

    __DefaultHost();
    __PrepareAndStart(&controller);

    // On: platform supply, then voltage select, then bus power, all after the
    // card clock was stopped.
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, (uint32_t)start);
    hook = __Find(EventCardPower, 0, SDBusPowerOn, (uint32_t)start);
    voltage = __Find(EventWrite, SDHCI_POWER_CONTROL, ANY_VALUE, (uint32_t)start);
    busPower = __Find(EventWrite, SDHCI_POWER_CONTROL, ANY_VALUE, (uint32_t)voltage + 1);
    assert(clockStop >= 0 && hook > clockStop && voltage > hook && busPower > voltage);
    assert(g_events[voltage].Value == SDHCI_POWER_VOLTAGE_330 && g_events[voltage].Width == 1);
    assert(g_events[busPower].Value == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));

    // Already on: nothing switches, so the bus keeps its power.
    start = (int)g_eventCount;
    settings.ClockHz = 25000000U;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventCardPower, 0, ANY_VALUE, (uint32_t)start) < 0);
    assert(__CountWrites(SDHCI_POWER_CONTROL, (uint32_t)start) == 0);

    // Off: clock stopped, bus power cleared, then the platform supply.
    settings = __Settings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff);
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, (uint32_t)start);
    off = __Find(EventWrite, SDHCI_POWER_CONTROL, 0, (uint32_t)start);
    hook = __Find(EventCardPower, 0, SDBusPowerOff, (uint32_t)start);
    assert(clockStop >= 0 && off > clockStop && hook > off);
    assert(g_registers[SDHCI_POWER_CONTROL] == 0);

    // Off again still clears the register and calls the platform step, so a
    // power cycle works from any state.
    start = (int)g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    off = __Find(EventWrite, SDHCI_POWER_CONTROL, 0, (uint32_t)start);
    assert(off >= 0 && __Find(EventCardPower, 0, SDBusPowerOff, (uint32_t)start) > off);
    __DestroyAll(&controller);
    printf("SDHCI power passed\n");
}

static void
__TestWidthAndTiming(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint32_t          start;

    __DefaultHost();
    __PrepareAndStart(&controller);
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(g_registers[SDHCI_HOST_CONTROL1] == SDHCI_HOST_CONTROL1_DMA_ADMA2_32);
    settings.Width = SDBusWidth4;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(g_registers[SDHCI_HOST_CONTROL1] == (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 | SDHCI_HOST_CONTROL1_4BIT));
    settings.Timing = SDBusTimingHighSpeed;
    settings.ClockHz = 50000000U;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 50000000U);
    assert(g_registers[SDHCI_HOST_CONTROL1] == (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 |
        SDHCI_HOST_CONTROL1_4BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED));

    // Eight lines are not wired on a removable slot. Nothing is written.
    settings.Width = SDBusWidth8;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(g_eventCount == start);
    settings.Width = (enum SDBusWidth)2;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    settings.Width = SDBusWidth4;
    settings.Power = (enum SDBusPower)7;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(g_eventCount == start);
    __DestroyAll(&controller);

    // Embedded eight-line host without high speed.
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, CAPS_BASE(100) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330 |
        SDHCI_CAPS_8BIT | (1U << SDHCI_CAPS_SLOT_TYPE_SHIFT));
    __PrepareAndStart(&controller);
    settings = __Settings(400000, SDBusWidth8, SDBusTimingDefault, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(g_registers[SDHCI_HOST_CONTROL1] == (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 | SDHCI_HOST_CONTROL1_8BIT));
    settings.Timing = SDBusTimingHighSpeed;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(g_eventCount == start);
    __DestroyAll(&controller);
    printf("SDHCI width and timing passed\n");
}

static void
__TestCardState(void)
{
    SDHCIController_t controller;
    uint32_t          state;

    __DefaultHost();
    __PrepareAndStart(&controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_CARD_INSERTED | SDHCI_PRESENT_CARD_STABLE |
        SDHCI_PRESENT_WRITE_ENABLED);
    assert(controller.Host.Operations->GetCardState(&controller.Host, &state) == OS_EOK);
    assert(state == SD_SLOT_SWITCH_CARD_PRESENT);
    // The engine lists one signaling voltage and cannot read the data lines
    // yet. The output stays as it was.
    state = 0xA5U;
    assert(controller.Host.Operations->GetDataLines != NULL);
    assert(controller.Host.Operations->GetDataLines(&controller.Host, &state) == OS_ENOTSUPPORTED);
    assert(state == 0xA5U);
    assert(controller.Host.Limits.TuningTimings == 0);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_CARD_INSERTED | SDHCI_PRESENT_CARD_STABLE);
    assert(SDHCICardDetectGetState(&controller, &state) == OS_EOK);
    assert(state == (SD_SLOT_SWITCH_CARD_PRESENT | SD_SLOT_SWITCH_WRITE_PROTECTED));
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_CARD_INSERTED);
    assert(SDHCICardDetectGetState(&controller, &state) == OS_EOK);
    assert(state == 0);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_CARD_STABLE);
    assert(SDHCICardDetectGetState(&controller, &state) == OS_EOK);
    assert(state == 0);
    __DestroyAll(&controller);

    // An embedded slot has no write protect switch to report.
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, __DefaultCapabilities() | (1U << SDHCI_CAPS_SLOT_TYPE_SHIFT));
    __PrepareAndStart(&controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_CARD_INSERTED | SDHCI_PRESENT_CARD_STABLE);
    assert(SDHCICardDetectGetState(&controller, &state) == OS_EOK);
    assert(state == SD_SLOT_SWITCH_CARD_PRESENT);
    __DestroyAll(&controller);

    // A slot without card detect reports that, and leaves the output alone.
    __DefaultHost();
    g_board.DescribeBoard = __DescribeWithoutCardDetect;
    __PrepareAndStart(&controller);
    assert((controller.Host.Limits.Flags & SD_HOST_FLAG_WRITE_PROTECT) == 0);
    state = 0x55;
    assert(SDHCICardDetectGetState(&controller, &state) == OS_ENOTSUPPORTED);
    assert(state == 0x55);
    __DestroyAll(&controller);
    printf("SDHCI card state passed\n");
}

// ---------------------------------------------------------------------------
// Signaling voltage
// ---------------------------------------------------------------------------

// What the test slot's SelectSignalVoltage hook answers.
static enum SDBusSignal g_boardSignal;
static oserr_t          g_boardSignalStatus;
// Calls of the hook, and the host limits as they were at the first call.
static uint32_t         g_boardSignalCalls;
static SDHostLimits_t   g_limitsAtFirstSignalCall;

static oserr_t
__SelectSignal(
    _In_  SDHCIController_t* controller,
    _Out_ enum SDBusSignal*  signalOut)
{
    // Recorded as a supply voltage event, with the answer as its value.
    if (g_boardSignalCalls == 0) {
        g_limitsAtFirstSignalCall = controller->Host.Limits;
    }
    g_boardSignalCalls++;
    __Record(EventSupplyVoltage, 0, 0, (uint32_t)g_boardSignal);
    if (g_boardSignalStatus != OS_EOK) {
        return g_boardSignalStatus;
    }
    *signalOut = g_boardSignal;
    return OS_EOK;
}

// A host that ignores the 1.8 V signaling enable bit: it reads back clear.
static void
__DropSignalBit(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    (void)width;
    (void)value;
    if (offset == SDHCI_HOST_CONTROL2) {
        __StoreRegister(SDHCI_HOST_CONTROL2, 2,
            __LoadRegister(SDHCI_HOST_CONTROL2, 2) & ~SDHCI_HOST_CONTROL2_1V8_ENABLE);
    }
}

// The default host with 1.8 V support, in a PCI slot whose signaling voltage
// comes from the test hook.
static void
__SignalHost(
    _In_ uint16_t         version,
    _In_ uint32_t         capabilities,
    _In_ enum SDBusSignal signal)
{
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(version, capabilities);
    g_board.SelectSignalVoltage = __SelectSignal;
    g_boardSignal = signal;
    g_boardSignalStatus = OS_EOK;
    g_boardSignalCalls = 0;
    memset(&g_limitsAtFirstSignalCall, 0xFF, sizeof(g_limitsAtFirstSignalCall));
}

// Register writes of any register from event start on.
static uint32_t
__CountAllWrites(
    _In_ uint32_t start)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventWrite) {
            count++;
        }
    }
    return count;
}

// Bus settings at the given signaling voltage.
static SDBusSettings_t
__SettingsAt(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusPower  power,
    _In_ enum SDBusSignal signal)
{
    SDBusSettings_t settings = __Settings(clockHz, SDBusWidth1, SDBusTimingDefault, power);

    settings.Signal = signal;
    return settings;
}

// Setup asks the board hook once, before it derives the limits, and
// publishes the one voltage it got. Host control 2 is not written for it.
static void
__TestSignalLimits(void)
{
    SDHCIController_t controller;
    uint32_t          caps180 = __DefaultCapabilities() | SDHCI_CAPS_VOLTAGE_180;

    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    __PrepareAndStart(&controller);
    assert(g_boardSignalCalls == 1);
    assert(g_limitsAtFirstSignalCall.MaximumClockHz == 0 && g_limitsAtFirstSignalCall.SignalVoltages == 0);
    assert(controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    assert(controller.Capabilities.Signal == SDBusSignal180);
    assert(controller.Bus.Signal == SDBusSignal330);
    assert(controller.Bus.Settings.Signal == SDBusSignal180);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
    // The early call does not switch the card supply, so teardown has none
    // to switch off.
    assert(__Find(EventCardPower, 0, ANY_VALUE, 0) < 0);
    assert((controller.Stages & SDHCI_STAGE_CARD_SUPPLY) == 0);
    __DestroyAll(&controller);
    assert(__Find(EventCardPower, 0, ANY_VALUE, 0) < 0);

    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal330);
    __PrepareAndStart(&controller);
    assert(g_boardSignalCalls == 1);
    assert(controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    __DestroyAll(&controller);

    // The slot fails to set its supply: setup fails with that error, and the
    // hook has logged it (board.h), so the engine adds no line.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    g_boardSignalStatus = OS_ETIMEOUT;
    memset(&controller, 0, sizeof(controller));
    g_log[0] = '\0';
    assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) == OS_ETIMEOUT);
    assert(strstr(g_log, "signal") == NULL);
    assert(__Count(EventDmaOpen) == 0);
    __DestroyAll(&controller);

    // A version 2 host has no host control 2: a slot at 1.8 V is refused
    // during setup, even with the 1.8 V bus power bit, before the card supply
    // is ever switched.
    __SignalHost(SDHCI_SPEC_200, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330 |
        SDHCI_CAPS_VOLTAGE_180, SDBusSignal180);
    memset(&controller, 0, sizeof(controller));
    assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "the pci slot signals at 1.8 V, but host version 0x01 has no host control 2") != NULL);
    assert(__Find(EventCardPower, 0, ANY_VALUE, 0) < 0);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, 0) == 0);
    __DestroyAll(&controller);

    // The same version 2 host at 3.3 V is fine.
    __SignalHost(SDHCI_SPEC_200, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330 |
        SDHCI_CAPS_VOLTAGE_180, SDBusSignal330);
    __PrepareAndStart(&controller);
    assert(controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    __DestroyAll(&controller);
    printf("SDHCI signaling voltage limits passed\n");
}

// Calls of the signaling voltage hook, and the voltage setup had chosen, at
// the moment the engine asked for the board values. UINT32_MAX until then.
static uint32_t         g_signalCallsAtDescribe;
static enum SDBusSignal g_signalAtDescribe;

// The PCI slot's board values, recording when the engine asked for them.
static oserr_t
__DescribeAfterSignal(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*         valuesOut)
{
    g_signalCallsAtDescribe = g_boardSignalCalls;
    g_signalAtDescribe = capabilities->Signal;
    return g_sdhciPciBoard.DescribeBoard(controller, capabilities, valuesOut);
}

// The engine asks for the board values after the first signaling voltage
// call, so the board hooks can report what that call found out
// (SDHCI_BOARD_SIGNAL_SWITCH). It asks once.
static void
__TestBoardValuesAfterSignal(void)
{
    SDHCIController_t controller;

    __SignalHost(SDHCI_SPEC_300, __DefaultCapabilities() | SDHCI_CAPS_VOLTAGE_180, SDBusSignal180);
    g_board.DescribeBoard = __DescribeAfterSignal;
    g_signalCallsAtDescribe = UINT32_MAX;
    g_signalAtDescribe = SDBusSignal330;
    __PrepareAndStart(&controller);
    assert(g_signalCallsAtDescribe == 1);
    assert(g_signalAtDescribe == SDBusSignal180);
    assert(g_boardSignalCalls == 1);
    __DestroyAll(&controller);

    // A failed signaling voltage call stops setup before the board values.
    __SignalHost(SDHCI_SPEC_300, __DefaultCapabilities() | SDHCI_CAPS_VOLTAGE_180, SDBusSignal180);
    g_board.DescribeBoard = __DescribeAfterSignal;
    g_boardSignalStatus = OS_ETIMEOUT;
    g_signalCallsAtDescribe = UINT32_MAX;
    memset(&controller, 0, sizeof(controller));
    assert(SDHCIControllerPrepare(&controller, &g_device.Base, &g_variant, &g_board) == OS_ETIMEOUT);
    assert(g_signalCallsAtDescribe == UINT32_MAX);
    __DestroyAll(&controller);
    printf("SDHCI board values after the signaling voltage passed\n");
}

// SetBus refuses a voltage the limits do not list, before any register
// write and without asking the board hook.
static void
__TestSignalRefused(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          caps180 = __DefaultCapabilities() | SDHCI_CAPS_VOLTAGE_180;
    uint32_t          clockHz = 0x55;
    uint32_t          start;

    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    __PrepareAndStart(&controller);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    assert(__Find(EventSupplyVoltage, 0, ANY_VALUE, start) < 0);
    assert(__Find(EventCardPower, 0, ANY_VALUE, start) < 0);
    assert(clockHz == 0x55);
    assert(controller.Bus.Settings.Signal == SDBusSignal180 && controller.Bus.Settings.Power == SDBusPowerOff);
    assert(strstr(g_log, "signaling voltage 0 is not supported (voltages 0x2)") != NULL);
    // Power off at a voltage the limits do not list is refused the same way.
    settings = __SettingsAt(0, SDBusPowerOff, SDBusSignal330);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    __DestroyAll(&controller);

    // A PCI host signals at 3.3 V only, even with the 1.8 V bus power bit.
    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, caps180);
    __PrepareAndStart(&controller);
    assert(controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    __DestroyAll(&controller);

    // A board hook that answers another voltage at power on than it gave
    // during setup breaks the board contract. The card supply stays off.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    __PrepareAndStart(&controller);
    g_boardSignal = SDBusSignal330;
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EDEVFAULT);
    assert(__Find(EventCardPower, 0, SDBusPowerOn, start) < 0);
    assert(__CountWrites(SDHCI_POWER_CONTROL, start) == 0 && __CountWrites(SDHCI_HOST_CONTROL2, start) == 0);
    assert(controller.Bus.Signal == SDBusSignal330);
    assert(strstr(g_log, "the pci slot now signals at 3.3 V, the bus settings ask for 1.8 V") != NULL);
    __DestroyAll(&controller);
    printf("SDHCI signaling voltage refusals passed\n");
}

static void
__TestSignalVoltage(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          caps180 = __DefaultCapabilities() | SDHCI_CAPS_VOLTAGE_180;
    uint32_t          clockHz;
    uint32_t          start;
    int               clockStop;
    int               signal;
    int               bit;
    int               readBack;
    int               supply;
    int               voltage;
    int               reset;

    // 1.8 V: the slot's voltage, the bit in host control 2 and its read
    // back, then the card supply and the power control register.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    __PrepareAndStart(&controller);
    assert(controller.Bus.Signal == SDBusSignal330);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
    signal = __Find(EventSupplyVoltage, 0, SDBusSignal180, start);
    bit = __Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, start);
    readBack = __Find(EventRead, SDHCI_HOST_CONTROL2, ANY_VALUE, (uint32_t)bit);
    supply = __Find(EventCardPower, 0, SDBusPowerOn, start);
    voltage = __Find(EventWrite, SDHCI_POWER_CONTROL, SDHCI_POWER_VOLTAGE_330, start);
    assert(clockStop >= 0 && signal > clockStop && bit > signal && readBack > bit);
    assert(supply > readBack && voltage > supply);
    // The timing step writes the same value again, with its own read back:
    // at 1.8 V every SetBus writes host control 2 while the clock is stopped.
    assert(g_events[bit].Width == 2 && __CountWrites(SDHCI_HOST_CONTROL2, start) == 2);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, (uint32_t)voltage) >
        voltage);
    assert(controller.Bus.Signal == SDBusSignal180);
    // The card supply stays at 3.3 V: only the signaling changes.
    assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));

    // A full reset clears host control 2, and the bit is the first thing
    // written back after the reset bit cleared.
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, start);
    bit = __Find(EventWrite, SDHCI_HOST_CONTROL2, ANY_VALUE, (uint32_t)reset);
    assert(reset >= 0 && bit > reset);
    assert(g_events[bit].Value == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_ENABLE, ANY_VALUE, (uint32_t)reset) > bit);
    assert(__Find(EventWrite, SDHCI_POWER_CONTROL, ANY_VALUE, (uint32_t)reset) > bit);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(__Find(EventSupplyVoltage, 0, ANY_VALUE, start) < 0);

    // A power cycle asks the slot again and keeps the bit.
    settings = __SettingsAt(0, SDBusPowerOff, SDBusSignal180);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventSupplyVoltage, 0, ANY_VALUE, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);

    // A host that drops the bit after a reset fails the reset and is marked
    // failed.
    g_onWrite = __DropSignalBit;
    assert(SDHCIBusReset(&controller) == OS_EDEVFAULT);
    assert(SDHCIEventHostFailed(&controller));
    assert(strstr(g_log, "1.8 V signaling enable did not stay set") != NULL);
    g_onWrite = NULL;
    __DestroyAll(&controller);

    // 3.3 V: host control 2 is not written at power on, so a 3.3 V board
    // sees the same register writes as before. The capability register's
    // 1.8 V bus power bit does not change the card supply: power control
    // gets 3.3 V.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal330);
    __PrepareAndStart(&controller);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventSupplyVoltage, 0, SDBusSignal330, start) >= 0);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, start) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
    assert(__Find(EventWrite, SDHCI_POWER_CONTROL, SDHCI_POWER_VOLTAGE_330, start) >= 0);
    assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, 0, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
    __DestroyAll(&controller);

    // A host without the 1.8 V bus power bit (capabilities bit 26) still
    // signals at 1.8 V. That bit is about the card supply, which stays at
    // 3.3 V. The read back of the enable bit is the proof.
    __SignalHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDBusSignal180);
    __PrepareAndStart(&controller);
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventCardPower, 0, SDBusPowerOn, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));
    assert(controller.Bus.Signal == SDBusSignal180);
    __DestroyAll(&controller);

    // A host that leaves the bit clear: the card supply stays off.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal180);
    __PrepareAndStart(&controller);
    g_onWrite = __DropSignalBit;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EDEVFAULT);
    assert(__Find(EventCardPower, 0, SDBusPowerOn, start) < 0);
    assert(__CountWrites(SDHCI_POWER_CONTROL, start) == 0);
    g_onWrite = NULL;
    __DestroyAll(&controller);

    // The slot fails to set its supply at power on: that error, and no card
    // supply. The hook logs its own failure (board.h), so the engine adds no
    // line.
    __SignalHost(SDHCI_SPEC_300, caps180, SDBusSignal330);
    __PrepareAndStart(&controller);
    g_boardSignalStatus = OS_ETIMEOUT;
    settings = __SettingsAt(400000, SDBusPowerOn, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ETIMEOUT);
    assert(__Find(EventCardPower, 0, SDBusPowerOn, start) < 0);
    assert(strstr(g_log, "signaling voltage failed") == NULL);
    __DestroyAll(&controller);
    printf("SDHCI signaling voltage passed\n");
}

// ---------------------------------------------------------------------------
// MMC HS200
// ---------------------------------------------------------------------------

// Host control 2 of a slot at 1.8 V running at HS200: the enable bit and the
// SDR104 bus speed mode.
#define HS200_CONTROL2 (SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_SDR104)
#define TUNING_BITS    (SDHCI_HOST_CONTROL2_EXEC_TUNING | SDHCI_HOST_CONTROL2_TUNED_CLOCK)

// The PCI slot's board values, with HS200 allowed when g_boardAllowsHs200 is
// set, and HS400 with enhanced strobe when g_boardAllowsHs400Es is set.
static bool g_boardAllowsHs200;
static bool g_boardAllowsHs400Es;

static oserr_t
__DescribeHs200Board(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*        valuesOut)
{
    oserr_t status;

    status = g_sdhciPciBoard.DescribeBoard(controller, capabilities, valuesOut);
    if (g_boardAllowsHs200) {
        valuesOut->Flags |= SDHCI_BOARD_MMC_HS200;
    }
    if (g_boardAllowsHs400Es) {
        valuesOut->Flags |= SDHCI_BOARD_MMC_HS400_ES;
    }
    return status;
}

// A version 3.00 host whose high capabilities word is capabilities1, in a
// slot at the given voltage, on a board that allows HS200 or not.
static void
__Hs200Host(
    _In_ uint16_t         version,
    _In_ uint32_t         capabilities1,
    _In_ enum SDBusSignal signal,
    _In_ bool             boardAllows)
{
    __SignalHost(version, __DefaultCapabilities(), signal);
    __StoreRegister(SDHCI_CAPABILITIES1, 4, capabilities1);
    g_board.DescribeBoard = __DescribeHs200Board;
    g_boardAllowsHs200 = boardAllows;
    g_boardAllowsHs400Es = false;
}

// Settings for an MMC device on four lines at the given clock and timing,
// with the card powered at 1.8 V signaling.
static SDBusSettings_t
__MmcSettings(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusTiming timing)
{
    SDBusSettings_t settings = __Settings(clockHz, SDBusWidth4, timing, SDBusPowerOn);

    settings.Device = SDBusDeviceMmc;
    settings.Signal = SDBusSignal180;
    return settings;
}

// Prepares the host set up before and checks whether it lists HS200 and
// which setup line it logged.
static void
__ExpectHs200Limit(
    _In_ bool        listed,
    _In_ const char* logLine)
{
    SDHCIController_t controller;

    g_log[0] = '\0';
    g_logLength = 0;
    __PrepareAndStart(&controller);
    assert(((controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0) == listed);
    assert(strstr(g_log, logLine) != NULL);
    __DestroyAll(&controller);
}

// HS200 is listed only when the host lists SDR104, the board allows it and
// the slot signals at 1.8 V. Each missing condition keeps it out on its own,
// and the setup line names the condition.
static void
__TestHs200Limits(void)
{
    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal180, true);
    __ExpectHs200Limit(true, "SDHCI 7: MMC HS200 available");

    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR50 | SDHCI_CAPS1_DDR50, SDBusSignal180, true);
    __ExpectHs200Limit(false, "SDHCI 7: no MMC HS200, the host does not list SDR104");

    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal180, false);
    __ExpectHs200Limit(false, "SDHCI 7: no MMC HS200, the pci board does not allow it");

    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal330, true);
    __ExpectHs200Limit(false, "SDHCI 7: no MMC HS200, the slot signals at 3.3 V");

    // All three missing: the board is named, as it decides first.
    __Hs200Host(SDHCI_SPEC_300, 0, SDBusSignal330, false);
    __ExpectHs200Limit(false, "SDHCI 7: no MMC HS200, the pci board does not allow it");

    // A version 2 host has no high capabilities word, so a value at its
    // offset means nothing.
    __Hs200Host(SDHCI_SPEC_200, SDHCI_CAPS1_SDR104, SDBusSignal330, true);
    __StoreRegister(SDHCI_CAPABILITIES, 4, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330);
    __ExpectHs200Limit(false, "SDHCI 7: no MMC HS200, the host does not list SDR104");
    printf("SDHCI HS200 limits passed\n");
}

// The writes of host control 2 from event start on.
static uint32_t
__HostControl2Writes(
    _In_ uint32_t start)
{
    return __CountWrites(SDHCI_HOST_CONTROL2, start);
}

static void
__TestHs200Bus(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint32_t          start;
    int               clockStop;
    int               control1;
    int               control2;
    int               clockStart;

    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal180, true);
    __PrepareAndStart(&controller);
    settings = __MmcSettings(400000, SDBusTimingDefault);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);

    // HS200 at 200 MHz: host control 1 with the high speed bit, and host
    // control 2 with the enable bit and SDR104, both while the card clock is
    // stopped. The bus already has power, so host control 2 is written once.
    settings = __MmcSettings(200000000, SDBusTimingMmcHs200);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 200000000U);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
    control1 = __Find(EventWrite, SDHCI_HOST_CONTROL1, SDHCI_HOST_CONTROL1_DMA_ADMA2_32 |
        SDHCI_HOST_CONTROL1_4BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED, start);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, HS200_CONTROL2, start);
    clockStart = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)clockStop + 1);
    assert(clockStop >= 0 && control1 > clockStop && control2 > clockStop);
    assert(clockStart > control1 && clockStart > control2);
    assert(g_events[control2].Width == 2 && __HostControl2Writes(start) == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);

    // A tuning has set Sampling Clock Select. The next SetBus drops it, and
    // a tuning that still ran would end too.
    __StoreRegister(SDHCI_HOST_CONTROL2, 2, HS200_CONTROL2 | TUNING_BITS);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, HS200_CONTROL2, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);

    // Back to high speed: the mode goes back to zero, the enable bit stays.
    settings = __MmcSettings(52000000, SDBusTimingHighSpeed);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert((g_registers[SDHCI_HOST_CONTROL1] & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0);

    // A full reset restores the mode and the enable bit of the last settings,
    // without the tuning bits.
    settings = __MmcSettings(200000000, SDBusTimingMmcHs200);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    __StoreRegister(SDHCI_HOST_CONTROL2, 2, HS200_CONTROL2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK);
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, ANY_VALUE, start);
    assert(control2 > __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, start));
    assert(g_events[control2].Value == HS200_CONTROL2 && __HostControl2Writes(start) == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    assert((g_registers[SDHCI_HOST_CONTROL1] & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0);

    // Power off at 1.8 V writes the register too, with the timing given.
    settings = __MmcSettings(0, SDBusTimingDefault);
    settings.Power = SDBusPowerOff;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, start) >= 0);
    __DestroyAll(&controller);

    // A host that does not list HS200 refuses it before any register write.
    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal180, false);
    __PrepareAndStart(&controller);
    settings = __MmcSettings(200000000, SDBusTimingMmcHs200);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    assert(strstr(g_log, "bus timing 2 is not supported (timings 0x3)") != NULL);
    __DestroyAll(&controller);

    // At 3.3 V host control 2 is never written by SetBus, whatever the
    // timing or power, as before HS200 existed.
    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal330, true);
    __PrepareAndStart(&controller);
    start = g_eventCount;
    settings = __Settings(400000, SDBusWidth4, SDBusTimingDefault, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    settings = __Settings(50000000, SDBusWidth4, SDBusTimingHighSpeed, SDBusPowerOn);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    settings = __Settings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__HostControl2Writes(start) == 0);
    __DestroyAll(&controller);
    printf("SDHCI HS200 bus settings passed\n");
}

// ---------------------------------------------------------------------------
// MMC HS400 with enhanced strobe
// ---------------------------------------------------------------------------

// Host control 2 of a slot at 1.8 V running at HS400 with enhanced strobe:
// the enable bit and the HS400 bus speed mode.
#define HS400_ES_CONTROL2 (SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_HS400)

// Capabilities of an embedded version 3.00 host with high speed and eight
// lines. The PCI board hooks wire all eight lines of an embedded slot.
static uint32_t
__EightLineCapabilities(void)
{
    return __DefaultCapabilities() | SDHCI_CAPS_8BIT | (SDHCI_CAPS_SLOT_EMBEDDED << SDHCI_CAPS_SLOT_TYPE_SHIFT);
}

// A host with the given registers in a slot at the given voltage. The board
// allows HS400 with enhanced strobe or not, and the variant has the strobe
// switch or not. The board does not allow HS200.
static void
__Hs400EsHost(
    _In_ uint16_t         version,
    _In_ uint32_t         capabilities,
    _In_ enum SDBusSignal signal,
    _In_ bool             boardAllows,
    _In_ bool             variantAllows)
{
    __SignalHost(version, capabilities, signal);
    g_board.DescribeBoard = __DescribeHs200Board;
    g_boardAllowsHs200 = false;
    g_boardAllowsHs400Es = boardAllows;
    if (variantAllows) {
        g_variant.Flags |= SDHCI_VARIANT_ENHANCED_STROBE;
    }
}

// The host above with every condition for HS400 with enhanced strobe met.
static void
__FullHs400EsHost(void)
{
    __Hs400EsHost(SDHCI_SPEC_300, __EightLineCapabilities(), SDBusSignal180, true, true);
}

// Prepares the host set up before and checks whether it lists HS400 with
// enhanced strobe and which setup line it logged.
static void
__ExpectHs400EsLimit(
    _In_ bool        listed,
    _In_ const char* logLine)
{
    SDHCIController_t controller;

    g_log[0] = '\0';
    g_logLength = 0;
    __PrepareAndStart(&controller);
    assert(((controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) != 0) == listed);
    assert(strstr(g_log, logLine) != NULL);
    __DestroyAll(&controller);
}

// A variant that lists HS400 with enhanced strobe in its capabilities,
// which only the engine may decide.
static oserr_t
__ClaimHs400Es(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    oserr_t status;

    status = SDHCIStandardDecodeCapabilities(controller, raw, capabilitiesOut);
    capabilitiesOut->Timings |= SD_HOST_TIMING_MMC_HS400_ES;
    return status;
}

// HS400 with enhanced strobe is listed only when the board allows it, the
// variant has the strobe switch, the host is version 3.00 or later and lists
// high speed, and the slot has eight lines at 1.8 V. Each missing condition
// keeps it out on its own, and the setup line names the first one missing.
static void
__TestHs400EsLimits(void)
{
    const uint32_t eightLines = __EightLineCapabilities();
    // A version 2 host takes a base clock of at most 63 MHz, and lists eight
    // lines only from version 3.
    const uint32_t version2 = CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330 | SDHCI_CAPS_HIGH_SPEED;

    __FullHs400EsHost();
    __ExpectHs400EsLimit(true, "SDHCI 7: MMC HS400 with enhanced strobe available");

    __Hs400EsHost(SDHCI_SPEC_300, eightLines, SDBusSignal180, false, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the pci board does not allow it");

    __Hs400EsHost(SDHCI_SPEC_300, eightLines, SDBusSignal180, true, false);
    __ExpectHs400EsLimit(false,
        "SDHCI 7: no MMC HS400 with enhanced strobe, the standard variant cannot sample with the strobe");

    // A version 2 host cannot signal at 1.8 V either, so this one is at
    // 3.3 V. The version is named first.
    __Hs400EsHost(SDHCI_SPEC_200, version2, SDBusSignal330, true, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, host version 0x01 has no host control 2");

    __Hs400EsHost(SDHCI_SPEC_300, eightLines & ~SDHCI_CAPS_HIGH_SPEED, SDBusSignal180, true, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the host does not list high speed");

    // A removable PCI slot is wired for four lines, and so is a host
    // without the eight-line bit.
    __Hs400EsHost(SDHCI_SPEC_300, __DefaultCapabilities() | SDHCI_CAPS_8BIT, SDBusSignal180, true, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the slot has no eight data lines");
    __Hs400EsHost(SDHCI_SPEC_300, eightLines & ~SDHCI_CAPS_8BIT, SDBusSignal180, true, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the slot has no eight data lines");

    __Hs400EsHost(SDHCI_SPEC_300, eightLines, SDBusSignal330, true, true);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the slot signals at 3.3 V");

    // Every condition missing: the board is named, as it decides first.
    __Hs400EsHost(SDHCI_SPEC_300, __DefaultCapabilities() & ~SDHCI_CAPS_HIGH_SPEED, SDBusSignal330, false, false);
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the pci board does not allow it");

    // A variant that lists the timing itself changes nothing: without the
    // board flag the timing stays out.
    __Hs400EsHost(SDHCI_SPEC_300, eightLines, SDBusSignal180, false, true);
    g_variant.InterpretCapabilities = __ClaimHs400Es;
    __ExpectHs400EsLimit(false, "SDHCI 7: no MMC HS400 with enhanced strobe, the pci board does not allow it");

    // Both MMC timings can be listed together, each with its own line.
    __FullHs400EsHost();
    __StoreRegister(SDHCI_CAPABILITIES1, 4, SDHCI_CAPS1_SDR104);
    g_boardAllowsHs200 = true;
    __ExpectHs400EsLimit(true, "SDHCI 7: MMC HS200 available");
    printf("SDHCI HS400 with enhanced strobe limits passed\n");
}

// Settings for an MMC device on eight lines at the given clock and timing,
// with the card powered at 1.8 V signaling.
static SDBusSettings_t
__EightLineMmcSettings(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusTiming timing)
{
    SDBusSettings_t settings = __MmcSettings(clockHz, timing);

    settings.Width = SDBusWidth8;
    return settings;
}

// SetBus at HS400 with enhanced strobe. Host control 1 gets the high speed
// bit and eight lines, and host control 2 the enable bit and the HS400
// mode, both while the card clock is stopped. Returns the event index of
// the host control 2 write.
static int
__ExpectHs400EsBus(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           clockHz,
    _In_ uint32_t           expectedHz)
{
    SDBusSettings_t settings = __EightLineMmcSettings(clockHz, SDBusTimingMmcHs400Es);
    uint32_t        actualHz;
    uint32_t        start = g_eventCount;
    int             clockStop;
    int             control1;
    int             control2;
    int             clockStart;

    assert(SDHCIBusSet(controller, &settings, &actualHz) == OS_EOK);
    assert(actualHz == expectedHz);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
    control1 = __Find(EventWrite, SDHCI_HOST_CONTROL1, SDHCI_HOST_CONTROL1_DMA_ADMA2_32 |
        SDHCI_HOST_CONTROL1_8BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED, start);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, HS400_ES_CONTROL2, start);
    clockStart = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)clockStop + 1);
    assert(clockStop >= 0 && control1 > clockStop && control2 > clockStop);
    assert(clockStart > control1 && clockStart > control2);
    assert(g_events[control2].Width == 2 && __HostControl2Writes(start) == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS400_ES_CONTROL2);
    return control2;
}

static void
__TestHs400EsBus(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz = 0x55;
    uint32_t          start;
    int               control2;

    // The bus speed modes on the way MMC setup takes: high speed keeps
    // zero (SDR12) at 1.8 V, as in Linux, then HS400 with enhanced strobe
    // at the high speed clock and at 200 MHz.
    __FullHs400EsHost();
    __PrepareAndStart(&controller);
    settings = __EightLineMmcSettings(400000, SDBusTimingDefault);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    settings = __EightLineMmcSettings(52000000, SDBusTimingHighSpeed);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    (void)__ExpectHs400EsBus(&controller, 52000000, 50000000);
    (void)__ExpectHs400EsBus(&controller, 200000000, 200000000);

    // A full reset restores the mode and the enable bit of the kept
    // settings, and the high speed bit and eight lines in host control 1.
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, ANY_VALUE, start);
    assert(control2 > __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, start));
    assert(g_events[control2].Value == HS400_ES_CONTROL2 && __HostControl2Writes(start) == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS400_ES_CONTROL2);
    assert(g_registers[SDHCI_HOST_CONTROL1] ==
        (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 | SDHCI_HOST_CONTROL1_8BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED));

    // Power off goes back to default timing: the mode is cleared.
    settings = __EightLineMmcSettings(0, SDBusTimingDefault);
    settings.Power = SDBusPowerOff;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);

    // The timing on four lines is refused before any register write, and
    // the bus keeps its settings.
    settings = __MmcSettings(52000000, SDBusTimingMmcHs400Es);
    start = g_eventCount;
    clockHz = 0x55;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0 && clockHz == 0x55);
    assert(controller.Bus.Settings.Timing == SDBusTimingDefault);
    assert(strstr(g_log, "HS400 with enhanced strobe needs eight lines at 1.8 V, not width 4 at 1.8 V") != NULL);

    // So is the timing at 3.3 V. Limits list one voltage, and only 1.8 V
    // comes with this timing, so the test lists 3.3 V as well to reach the
    // check of the timing itself.
    controller.Host.Limits.SignalVoltages |= SD_HOST_SIGNAL_330;
    settings = __EightLineMmcSettings(52000000, SDBusTimingMmcHs400Es);
    settings.Signal = SDBusSignal330;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    assert(strstr(g_log, "HS400 with enhanced strobe needs eight lines at 1.8 V, not width 8 at 3.3 V") != NULL);
    __DestroyAll(&controller);

    // A host that does not list the timing refuses it like any other.
    __Hs400EsHost(SDHCI_SPEC_300, __EightLineCapabilities(), SDBusSignal180, false, true);
    __PrepareAndStart(&controller);
    settings = __EightLineMmcSettings(52000000, SDBusTimingMmcHs400Es);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0);
    assert(strstr(g_log, "bus timing 3 is not supported (timings 0x3)") != NULL);
    __DestroyAll(&controller);
    printf("SDHCI HS400 with enhanced strobe bus settings passed\n");
}

// ---------------------------------------------------------------------------
// SD UHS-I
// ---------------------------------------------------------------------------

// The SD UHS-I timings with SDR12 and SDR25, as a host lists them with all
// three capability bits.
#define ALL_UHS_CAPS1 (SDHCI_CAPS1_SDR50 | SDHCI_CAPS1_SDR104 | SDHCI_CAPS1_DDR50)
// The capability words of the Raspberry Pi 4 host (BCM2711 EMMC2): SDR50
// and DDR50 without SDR104, and Use Tuning for SDR50.
#define PI4_CAPS  0x45ee6432U
#define PI4_CAPS1 0x0000a525U
// The value the test's SwitchSignalTo180 hook records as a supply voltage
// event, so the order against the register writes can be checked.
#define SWITCH_HOOK_EVENT 0x180U

// What the test board says: whether it can switch the lines
// (SDHCI_BOARD_SIGNAL_SWITCH), and how many lines the slot is wired for.
static bool            g_boardSwitchesLines;
static enum SDBusWidth g_boardWiredWidth;
// Calls of the test's SwitchSignalTo180 hook, and what it returns.
static uint32_t        g_switchHookCalls;
static oserr_t         g_switchHookStatus;

static oserr_t
__DescribeUhsBoard(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*        valuesOut)
{
    oserr_t status;

    // The PCI board hooks set the switch flag on every slot.
    status = g_sdhciPciBoard.DescribeBoard(controller, capabilities, valuesOut);
    assert((valuesOut->Flags & SDHCI_BOARD_SIGNAL_SWITCH) != 0);
    if (!g_boardSwitchesLines) {
        valuesOut->Flags &= ~SDHCI_BOARD_SIGNAL_SWITCH;
    }
    if (g_boardWiredWidth != 0) {
        valuesOut->WiredBusWidth = g_boardWiredWidth;
    }
    return status;
}

static oserr_t
__SwitchSignalTo180(
    _In_ SDHCIController_t* controller)
{
    (void)controller;
    g_switchHookCalls++;
    __Record(EventSupplyVoltage, 0, 0, SWITCH_HOOK_EVENT);
    return g_switchHookStatus;
}

// A host whose high capabilities word is capabilities1, in a slot that
// powers up at the given voltage, on a board that can switch the lines or
// not. The slot is removable and wired for four lines, as a PCI slot is.
static void
__UhsHost(
    _In_ uint16_t         version,
    _In_ uint32_t         capabilities,
    _In_ uint32_t         capabilities1,
    _In_ enum SDBusSignal signal,
    _In_ bool             boardSwitches)
{
    __SignalHost(version, capabilities, signal);
    __StoreRegister(SDHCI_CAPABILITIES1, 4, capabilities1);
    g_board.DescribeBoard = __DescribeUhsBoard;
    g_boardSwitchesLines = boardSwitches;
    g_boardWiredWidth = 0;
    g_switchHookCalls = 0;
    g_switchHookStatus = OS_EOK;
}

// Prepares the host set up before, and checks its signaling voltages, its
// timings and tuning timings, and the setup line it logged.
static void
__ExpectUhsLimits(
    _In_ uint32_t    signalVoltages,
    _In_ uint32_t    timings,
    _In_ uint32_t    tuningTimings,
    _In_ const char* logLine)
{
    SDHCIController_t controller;

    g_log[0] = '\0';
    g_logLength = 0;
    __PrepareAndStart(&controller);
    assert(controller.Host.Limits.SignalVoltages == signalVoltages);
    assert(controller.Host.Limits.Timings == timings);
    assert(controller.Host.Limits.TuningTimings == tuningTimings);
    assert(strstr(g_log, logLine) != NULL);
    __DestroyAll(&controller);
}

// Both voltages are listed only when the slot powers up at 3.3 V, the board
// can switch the lines, the host is version 3.00 or later and lists one of
// SDR50, SDR104 and DDR50, and the slot has four lines. Each missing
// condition keeps them out on its own, and the setup line names it.
static void
__TestSdUhsLimits(void)
{
    uint32_t both = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    uint32_t basic = SD_HOST_TIMING_DEFAULT | SD_HOST_TIMING_HIGH_SPEED;
    uint32_t slow = SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_SDR25;

    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), ALL_UHS_CAPS1, SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | SD_HOST_TIMINGS_SD_UHS, SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50,
        "SDHCI 7: SD UHS-I available at 3.3 V and 1.8 V, timings SDR12 SDR25 SDR50 DDR50 SDR104, "
        "tuning at DDR50 SDR104");

    // A slot fixed at 1.8 V lists that voltage alone, and HS200 with it.
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), ALL_UHS_CAPS1, SDBusSignal180, true);
    __ExpectUhsLimits(SD_HOST_SIGNAL_180, basic, 0,
        "SDHCI 7: no SD UHS-I, the lines power up at 1.8 V");

    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), ALL_UHS_CAPS1, SDBusSignal330, false);
    __ExpectUhsLimits(SD_HOST_SIGNAL_330, basic, 0,
        "SDHCI 7: no SD UHS-I, the pci board cannot switch the lines to 1.8 V");

    // A version 2 host has no high capabilities word.
    __UhsHost(SDHCI_SPEC_200, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_HIGH_SPEED | SDHCI_CAPS_VOLTAGE_330,
        ALL_UHS_CAPS1, SDBusSignal330, true);
    __ExpectUhsLimits(SD_HOST_SIGNAL_330, basic, 0,
        "SDHCI 7: no SD UHS-I, host version 0x01 has no host control 2");

    // SDR50 tuning alone is no mode.
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_SDR50_TUNING, SDBusSignal330, true);
    __ExpectUhsLimits(SD_HOST_SIGNAL_330, basic, 0,
        "SDHCI 7: no SD UHS-I, the host lists none of SDR50, SDR104 and DDR50");

    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), ALL_UHS_CAPS1, SDBusSignal330, true);
    g_boardWiredWidth = SDBusWidth1;
    __ExpectUhsLimits(SD_HOST_SIGNAL_330, basic, 0,
        "SDHCI 7: no SD UHS-I, the slot has no four data lines");

    // All missing: the slot's voltage is named, as it decides first.
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), 0, SDBusSignal180, false);
    g_boardWiredWidth = SDBusWidth1;
    __ExpectUhsLimits(SD_HOST_SIGNAL_180, basic, 0,
        "SDHCI 7: no SD UHS-I, the lines power up at 1.8 V");

    // Each capability word on its own. SDR50 tunes only with its tuning bit.
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_SDR50, SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_SDR50, 0,
        "timings SDR12 SDR25 SDR50, tuning at none");
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_SDR50 | SDHCI_CAPS1_SDR50_TUNING,
        SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_SDR50, SD_HOST_TIMING_SD_SDR50,
        "timings SDR12 SDR25 SDR50, tuning at SDR50");
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_DDR50, SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_DDR50, SD_HOST_TIMING_SD_DDR50,
        "timings SDR12 SDR25 DDR50, tuning at DDR50");

    // SDR104 brings SDR50 with it, as in Linux. HS200 stays out: the slot
    // powers up at 3.3 V, and MMC has no voltage switch.
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_SDR104, SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104,
        SD_HOST_TIMING_SD_SDR104, "timings SDR12 SDR25 SDR50 SDR104, tuning at SDR104");
    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), SDHCI_CAPS1_SDR104 | SDHCI_CAPS1_SDR50_TUNING,
        SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104,
        SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104, "tuning at SDR50 SDR104");

    // The Raspberry Pi 4 words: SDR50 and DDR50, both tuned, no SDR104. The
    // board decides whether they are listed at all.
    __UhsHost(SDHCI_SPEC_300, PI4_CAPS, PI4_CAPS1, SDBusSignal330, true);
    __ExpectUhsLimits(both, basic | slow | SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50,
        SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50,
        "SDHCI 7: SD UHS-I available at 3.3 V and 1.8 V, timings SDR12 SDR25 SDR50 DDR50, tuning at SDR50 DDR50");
    __UhsHost(SDHCI_SPEC_300, PI4_CAPS, PI4_CAPS1, SDBusSignal330, false);
    __ExpectUhsLimits(SD_HOST_SIGNAL_330, basic, 0,
        "SDHCI 7: no SD UHS-I, the pci board cannot switch the lines to 1.8 V");
    printf("SDHCI SD UHS-I limits passed\n");
}

// The standard decode takes the UHS modes and the SDR50 tuning bit from the
// high capabilities word only from version 3.00 on.
static void
__TestSdUhsDecode(void)
{
    SDHCIController_t      controller;
    SDHCIRawCapabilities_t raw = {
        .Version = SDHCI_SPEC_300,
        .Capabilities = __DefaultCapabilities(),
        .Capabilities1 = ALL_UHS_CAPS1 | SDHCI_CAPS1_SDR50_TUNING
    };
    SDHCICapabilities_t    capabilities;

    __DefaultHost();
    memset(&controller, 0, sizeof(controller));
    controller.Device = &g_device.Base;
    memset(&capabilities, 0, sizeof(capabilities));
    assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
    assert((capabilities.Timings & SD_HOST_TIMINGS_SD_UHS) ==
        (SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50));
    assert(capabilities.Sdr50NeedsTuning);

    raw.Version = SDHCI_SPEC_200;
    raw.Capabilities = CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330;
    memset(&capabilities, 0, sizeof(capabilities));
    assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
    assert((capabilities.Timings & SD_HOST_TIMINGS_SD_UHS) == 0);
    assert(!capabilities.Sdr50NeedsTuning);
    printf("SDHCI SD UHS-I capability decode passed\n");
}

// The high capabilities word of the Compute Module 5 host (BCM2712 eMMC
// slot). Like the Pi 4 word, it has re-tuning mode 3 and a timer count of 5.
#define CM5_CAPS1 0x8000a527U

// The re-tuning mode field holds the mode minus one. Modes 2 and 3 ask with
// the re-tuning event, as Linux reads them (sdhci_set_default_irqs).
static void
__TestRetuningDecode(void)
{
    SDHCIController_t      controller;
    SDHCIRawCapabilities_t raw = {
        .Version = SDHCI_SPEC_300,
        .Capabilities = __DefaultCapabilities()
    };
    SDHCICapabilities_t    capabilities;
    uint32_t               field;

    __DefaultHost();
    memset(&controller, 0, sizeof(controller));
    controller.Device = &g_device.Base;
    for (field = 0; field < 4; field++) {
        raw.Capabilities1 = SDHCI_CAPS1_SDR104 | (field << SDHCI_CAPS1_RETUNING_MODE_SHIFT);
        memset(&capabilities, 0, sizeof(capabilities));
        assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
        assert(capabilities.RetuneInterrupt == (field == 1 || field == 2));
    }

    // The two board hosts: mode 3 on both.
    raw.Capabilities1 = CM5_CAPS1;
    memset(&capabilities, 0, sizeof(capabilities));
    assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
    assert(capabilities.RetuneInterrupt);
    raw.Capabilities = PI4_CAPS;
    raw.Capabilities1 = PI4_CAPS1;
    memset(&capabilities, 0, sizeof(capabilities));
    assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
    assert(capabilities.RetuneInterrupt);

    // A version 2 host has no high capabilities word, so the bits at its
    // offset mean nothing.
    raw.Version = SDHCI_SPEC_200;
    raw.Capabilities = CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330;
    raw.Capabilities1 = 2U << SDHCI_CAPS1_RETUNING_MODE_SHIFT;
    memset(&capabilities, 0, sizeof(capabilities));
    assert(SDHCIStandardDecodeCapabilities(&controller, &raw, &capabilities) == OS_EOK);
    assert(!capabilities.RetuneInterrupt);
    printf("SDHCI re-tuning mode decode passed\n");
}

// Prepares the host set up before and checks the re-tuning lines it logged.
// noticeLine is NULL when no NOTICE line may be logged.
static void
__ExpectRetuningLog(
    _In_ const char* traceLine,
    _In_ const char* noticeLine)
{
    SDHCIController_t controller;

    g_log[0] = '\0';
    g_logLength = 0;
    __PrepareAndStart(&controller);
    assert(strstr(g_log, traceLine) != NULL);
    if (noticeLine != NULL) {
        assert(strstr(g_log, noticeLine) != NULL);
    } else {
        assert(strstr(g_log, "not implemented") == NULL);
    }
    __DestroyAll(&controller);
}

// One TRACE line names the mode and the timer field. A host in mode 1 with a
// timer that tunes gets the NOTICE that timed re-tuning is not implemented.
static void
__TestRetuningLog(void)
{
    const char* notice = "SDHCI 7: the host asks to be tuned again every 16 s (re-tuning mode 1), which is not "
        "implemented, it is tuned again only after a CRC error";

    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104 | (5U << SDHCI_CAPS1_RETUNING_TIMER_SHIFT), SDBusSignal180, true);
    __ExpectRetuningLog("SDHCI 7: re-tuning mode 1, timer count field 5, re-tuning event not used", notice);

    // Mode 1 without a timer asks for nothing.
    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104, SDBusSignal180, true);
    __ExpectRetuningLog("SDHCI 7: re-tuning mode 1, timer count field 0, re-tuning event not used", NULL);

    // A host that never tunes needs no new tuning either.
    __Hs200Host(SDHCI_SPEC_300, SDHCI_CAPS1_SDR104 | (5U << SDHCI_CAPS1_RETUNING_TIMER_SHIFT), SDBusSignal180,
        false);
    __ExpectRetuningLog("SDHCI 7: re-tuning mode 1, timer count field 5, re-tuning event not used", NULL);

    // The Compute Module 5 word: mode 3, and the event is watched.
    __Hs200Host(SDHCI_SPEC_300, CM5_CAPS1, SDBusSignal180, true);
    __ExpectRetuningLog("SDHCI 7: re-tuning mode 3, timer count field 5, re-tuning event watched", NULL);

    // A version 2 host has no field to log.
    __Hs200Host(SDHCI_SPEC_200, CM5_CAPS1, SDBusSignal330, true);
    __StoreRegister(SDHCI_CAPABILITIES, 4, CAPS_BASE(50) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_VOLTAGE_330);
    __ExpectRetuningLog("SDHCI 7: no MMC HS200", NULL);
    assert(strstr(g_log, "re-tuning mode") == NULL);
    printf("SDHCI re-tuning setup lines passed\n");
}

// Settings for an SD card on the given lines at the given clock, timing,
// power and signaling voltage.
static SDBusSettings_t
__SdSettings(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ enum SDBusPower  power,
    _In_ enum SDBusSignal signal)
{
    SDBusSettings_t settings = __Settings(clockHz, width, timing, power);

    settings.Signal = signal;
    return settings;
}

// A host with every SD UHS-I timing, prepared and started, with the card
// powered at 3.3 V at the setup clock. With the hook set, the board moves
// its I/O supply in a SwitchSignalTo180 hook.
static void
__UhsHostPowered(
    _Out_ SDHCIController_t* controller,
    _In_  bool               withHook)
{
    SDBusSettings_t settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal330);
    uint32_t        clockHz;

    __UhsHost(SDHCI_SPEC_300, __DefaultCapabilities(), ALL_UHS_CAPS1, SDBusSignal330, true);
    if (withHook) {
        g_board.SwitchSignalTo180 = __SwitchSignalTo180;
    }
    __PrepareAndStart(controller);
    assert(controller->Host.Limits.SignalVoltages == (SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180));
    assert(SDHCIBusSet(controller, &settings, &clockHz) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
}

// The voltage switch, as the card layer asks for it: SetBus with the clock
// stopped and 1.8 V. Returns the event count before the call.
static uint32_t
__SwitchTo180(
    _In_ SDHCIController_t* controller,
    _In_ oserr_t            expected)
{
    SDBusSettings_t settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal180);
    uint32_t        clockHz = 0x55;
    uint32_t        start = g_eventCount;

    assert(SDHCIBusSet(controller, &settings, &clockHz) == expected);
    if (expected == OS_EOK) {
        assert(clockHz == 0);
    }
    return start;
}

// The switch writes, in order: the card clock stopped, the board's hook
// once, the 1.8 V bit and its read back, then host control 1 and the same
// host control 2 value again. Power control is not touched, the card keeps
// its supply, and the clock stays stopped.
static void
__TestSdUhsSwitch(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint32_t          start;
    int               clockStop;
    int               hook;
    int               bit;
    int               readBack;
    int               control1;
    int               second;

    __UhsHostPowered(&controller, true);
    start = __SwitchTo180(&controller, OS_EOK);
    clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
    hook = __Find(EventSupplyVoltage, 0, SWITCH_HOOK_EVENT, start);
    bit = __Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, start);
    readBack = __Find(EventRead, SDHCI_HOST_CONTROL2, ANY_VALUE, (uint32_t)bit);
    control1 = __Find(EventWrite, SDHCI_HOST_CONTROL1, ANY_VALUE, start);
    second = __Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, (uint32_t)bit + 1);
    assert(clockStop >= 0 && hook > clockStop && bit > hook && readBack > bit);
    assert(control1 > readBack && second > control1);
    assert(g_switchHookCalls == 1 && __HostControl2Writes(start) == 2);
    assert(__CountWrites(SDHCI_POWER_CONTROL, start) == 0 && __Find(EventCardPower, 0, ANY_VALUE, start) < 0);
    assert(__Find(EventSupplyVoltage, 0, SDBusSignal330, start) < 0);
    assert(__CountWrites(SDHCI_CLOCK_CONTROL, start) == 1);
    assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));
    assert(controller.Bus.Signal == SDBusSignal180 && controller.Bus.Settings.Signal == SDBusSignal180);
    assert(strstr(g_log, "SDHCI 7: lines switched to 1.8 V") != NULL);

    // The clock comes back at 1.8 V at default timing: the bit stays, the
    // mode is zero, the high speed bit clear. The hook is not called again.
    settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz > 0 && g_switchHookCalls == 1);
    assert(__HostControl2Writes(start) == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert((g_registers[SDHCI_HOST_CONTROL1] & SDHCI_HOST_CONTROL1_HIGH_SPEED) == 0);
    __DestroyAll(&controller);

    // Without the hook the controller moves the lines itself, as on PCI.
    __UhsHostPowered(&controller, false);
    start = __SwitchTo180(&controller, OS_EOK);
    assert(g_switchHookCalls == 0);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    __DestroyAll(&controller);

    // A hook that fails: its error, and no bit. The hook has logged it
    // (board.h). The lines may have moved, so the next power off clears the
    // bit all the same.
    __UhsHostPowered(&controller, true);
    g_switchHookStatus = OS_ETIMEOUT;
    start = __SwitchTo180(&controller, OS_ETIMEOUT);
    assert(g_switchHookCalls == 1 && __HostControl2Writes(start) == 0);
    assert(strstr(g_log, "lines switched") == NULL);
    assert(controller.Bus.Settings.Signal == SDBusSignal330);
    settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, 0, start) > __Find(EventCardPower, 0, SDBusPowerOff, start));
    assert(controller.Bus.Signal == SDBusSignal330);
    __DestroyAll(&controller);

    // A host that does not keep the bit: OS_EDEVFAULT. The card keeps its
    // supply, and the next power off clears the bit.
    __UhsHostPowered(&controller, true);
    g_onWrite = __DropSignalBit;
    start = __SwitchTo180(&controller, OS_EDEVFAULT);
    assert(__CountWrites(SDHCI_POWER_CONTROL, start) == 0);
    assert(strstr(g_log, "1.8 V signaling enable did not stay set") != NULL);
    g_onWrite = NULL;
    settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, 0, start) >= 0);
    __DestroyAll(&controller);
    printf("SDHCI SD UHS-I voltage switch passed\n");
}

// Each refusal comes before any register write, and the hook is not called.
static void
__ExpectRefused(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings,
    _In_ const char*            logLine)
{
    uint32_t clockHz = 0x55;
    uint32_t start = g_eventCount;
    uint32_t hookCalls = g_switchHookCalls;

    assert(SDHCIBusSet(controller, settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(__CountAllWrites(start) == 0 && clockHz == 0x55);
    assert(g_switchHookCalls == hookCalls);
    assert(strstr(g_log, logLine) != NULL);
}

static void
__TestSdUhsRefusals(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;

    // A switch with the clock running.
    __UhsHostPowered(&controller, true);
    settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal180);
    __ExpectRefused(&controller, &settings, "a switch to 1.8 V needs the card clock stopped, not 400000 Hz");
    assert(controller.Bus.Signal == SDBusSignal330 && controller.Bus.Settings.Signal == SDBusSignal330);

    // An SD UHS timing at 3.3 V, on four lines and with the card powered.
    settings = __SdSettings(400000, SDBusWidth4, SDBusTimingSdSdr25, SDBusPowerOn, SDBusSignal330);
    __ExpectRefused(&controller, &settings, "SD UHS timing 5 needs four lines at 1.8 V, not width 4 at 3.3 V");

    // After the switch: an SD UHS timing on one line, and a switch back to
    // 3.3 V while the card has power, with or without a clock.
    (void)__SwitchTo180(&controller, OS_EOK);
    settings = __SdSettings(400000, SDBusWidth1, SDBusTimingSdSdr50, SDBusPowerOn, SDBusSignal180);
    __ExpectRefused(&controller, &settings, "SD UHS timing 6 needs four lines at 1.8 V, not width 1 at 1.8 V");
    settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal330);
    __ExpectRefused(&controller, &settings, "the lines go back to 3.3 V only with the card power off");
    settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal330);
    __ExpectRefused(&controller, &settings, "the lines go back to 3.3 V only with the card power off");
    assert(controller.Bus.Signal == SDBusSignal180 && controller.Bus.Settings.Signal == SDBusSignal180);
    __DestroyAll(&controller);

    // An SD UHS timing on eight lines, in an embedded slot wired for them.
    __UhsHost(SDHCI_SPEC_300, __EightLineCapabilities(), ALL_UHS_CAPS1, SDBusSignal330, true);
    __PrepareAndStart(&controller);
    assert((controller.Host.Limits.BusWidths & SD_HOST_BUS_WIDTH_8) != 0);
    settings = __SdSettings(400000, SDBusWidth8, SDBusTimingSdSdr104, SDBusPowerOn, SDBusSignal180);
    __ExpectRefused(&controller, &settings, "SD UHS timing 8 needs four lines at 1.8 V, not width 8 at 1.8 V");
    __DestroyAll(&controller);
    printf("SDHCI SD UHS-I refusals passed\n");
}

// Power off after a switch clears the 1.8 V bit with the card supply off,
// whatever voltage the power off names. The next power on starts at 3.3 V:
// the board hook is asked again and host control 2 is not written.
static void
__TestSdUhsPowerCycle(void)
{
    static const enum SDBusSignal offSignals[] = { SDBusSignal330, SDBusSignal180 };
    SDHCIController_t             controller;
    SDBusSettings_t               settings;
    uint32_t                      clockHz;
    uint32_t                      start;
    uint32_t                      i;
    int                           supplyOff;
    int                           cleared;

    for (i = 0; i < sizeof(offSignals) / sizeof(offSignals[0]); i++) {
        __UhsHostPowered(&controller, true);
        (void)__SwitchTo180(&controller, OS_EOK);
        settings = __SdSettings(400000, SDBusWidth4, SDBusTimingSdSdr50, SDBusPowerOn, SDBusSignal180);
        assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);

        settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff, offSignals[i]);
        start = g_eventCount;
        assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
        supplyOff = __Find(EventCardPower, 0, SDBusPowerOff, start);
        cleared = __Find(EventWrite, SDHCI_HOST_CONTROL2, 0, start);
        assert(supplyOff >= 0 && cleared > supplyOff && __HostControl2Writes(start) == 1);
        assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
        assert(controller.Bus.Signal == SDBusSignal330);

        settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal330);
        start = g_eventCount;
        assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
        assert(__Find(EventSupplyVoltage, 0, SDBusSignal330, start) <
            __Find(EventCardPower, 0, SDBusPowerOn, start));
        assert(__Find(EventSupplyVoltage, 0, SDBusSignal330, start) >= 0);
        assert(__HostControl2Writes(start) == 0 && __LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
        assert(g_registers[SDHCI_POWER_CONTROL] == (SDHCI_POWER_VOLTAGE_330 | SDHCI_POWER_BUS_ON));

        // The card can switch again after the power cycle.
        (void)__SwitchTo180(&controller, OS_EOK);
        assert(g_switchHookCalls == 2);
        __DestroyAll(&controller);
    }

    // A power off at 3.3 V that follows no switch writes nothing to host
    // control 2, as before.
    __UhsHostPowered(&controller, true);
    settings = __SdSettings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff, SDBusSignal330);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(__HostControl2Writes(start) == 0);

    // A card never powers up at 1.8 V on such a slot: the board answers
    // 3.3 V, and the card supply stays off.
    settings = __SdSettings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn, SDBusSignal180);
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EDEVFAULT);
    assert(__Find(EventCardPower, 0, SDBusPowerOn, start) < 0);
    assert(strstr(g_log, "the pci slot now signals at 3.3 V, the bus settings ask for 1.8 V") != NULL);
    __DestroyAll(&controller);
    printf("SDHCI SD UHS-I power cycle passed\n");
}

// Host control 2 of a switched slot: the 1.8 V bit and a bus speed mode.
#define UHS_CONTROL2(mode) (SDHCI_HOST_CONTROL2_1V8_ENABLE | (mode))

// Each SD UHS timing on four lines at 1.8 V: its bus speed mode in host
// control 2, and the high speed bit of host control 1 as Linux's
// sdhci_set_ios sets it, for every timing but SDR12.
static void
__TestSdUhsModes(void)
{
    static const struct {
        enum SDBusTiming Timing;
        uint16_t         Mode;
        bool             HighSpeed;
    } modes[] = {
        { SDBusTimingDefault,  SDHCI_HOST_CONTROL2_UHS_SDR12,  false },
        { SDBusTimingSdSdr12,  SDHCI_HOST_CONTROL2_UHS_SDR12,  false },
        { SDBusTimingSdSdr25,  SDHCI_HOST_CONTROL2_UHS_SDR25,  true },
        { SDBusTimingSdSdr50,  SDHCI_HOST_CONTROL2_UHS_SDR50,  true },
        { SDBusTimingSdSdr104, SDHCI_HOST_CONTROL2_UHS_SDR104, true },
        { SDBusTimingSdDdr50,  SDHCI_HOST_CONTROL2_UHS_DDR50,  true }
    };
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint32_t          start;
    uint32_t          i;
    int               clockStop;
    int               control2;
    int               clockStart;

    __UhsHostPowered(&controller, false);
    (void)__SwitchTo180(&controller, OS_EOK);
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        settings = __SdSettings(400000, SDBusWidth4, modes[i].Timing, SDBusPowerOn, SDBusSignal180);
        start = g_eventCount;
        assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
        clockStop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
        control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, UHS_CONTROL2(modes[i].Mode), start);
        clockStart = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)clockStop + 1);
        assert(clockStop >= 0 && control2 > clockStop && clockStart > control2);
        assert(__HostControl2Writes(start) == 1);
        assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == UHS_CONTROL2(modes[i].Mode));
        assert(((g_registers[SDHCI_HOST_CONTROL1] & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0) == modes[i].HighSpeed);
        assert((g_registers[SDHCI_HOST_CONTROL1] & SDHCI_HOST_CONTROL1_4BIT) != 0);
    }

    // A full reset at SDR50 with the clock running restores the bit and the
    // mode first, then host control 1 with the high speed bit.
    settings = __SdSettings(100000000, SDBusWidth4, SDBusTimingSdSdr50, SDBusPowerOn, SDBusSignal180);
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 100000000U);
    __StoreRegister(SDHCI_HOST_CONTROL2, 2, UHS_CONTROL2(SDHCI_HOST_CONTROL2_UHS_SDR50) |
        SDHCI_HOST_CONTROL2_TUNED_CLOCK);
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, ANY_VALUE, start);
    assert(control2 > __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, start));
    assert(g_events[control2].Value == UHS_CONTROL2(SDHCI_HOST_CONTROL2_UHS_SDR50));
    assert(__HostControl2Writes(start) == 1);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL1, ANY_VALUE, start) > control2);
    assert(g_registers[SDHCI_HOST_CONTROL1] ==
        (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 | SDHCI_HOST_CONTROL1_4BIT | SDHCI_HOST_CONTROL1_HIGH_SPEED));
    assert(controller.Bus.Signal == SDBusSignal180 && g_switchHookCalls == 0);
    assert(controller.Bus.CardClockHz == 100000000U);
    __DestroyAll(&controller);
    printf("SDHCI SD UHS-I bus speed modes passed\n");
}

// GetDataLines reads DAT0 to DAT3 from the present state register, through
// the published host operation.
static void
__TestDataLines(void)
{
    static const struct {
        uint32_t PresentState;
        uint32_t Lines;
    } levels[] = {
        { 0,                                                 0 },
        { SDHCI_PRESENT_DAT0_LEVEL,                          SD_DATA_LINE_DAT0 },
        { SDHCI_PRESENT_DAT1_LEVEL,                          SD_DATA_LINE_DAT1 },
        { SDHCI_PRESENT_DAT2_LEVEL,                          SD_DATA_LINE_DAT2 },
        { SDHCI_PRESENT_DAT3_LEVEL,                          SD_DATA_LINE_DAT3 },
        { SDHCI_PRESENT_DAT_LEVEL_MASK | SDHCI_PRESENT_CMD_LEVEL |
          SDHCI_PRESENT_CARD_INSERTED,                       SD_DATA_LINE_DAT0 | SD_DATA_LINE_DAT1 |
                                                             SD_DATA_LINE_DAT2 | SD_DATA_LINE_DAT3 },
        { SDHCI_PRESENT_CMD_LEVEL | SDHCI_PRESENT_CARD_INSERTED, 0 }
    };
    SDHCIController_t controller;
    SDRequest_t       request;
    uint32_t          lines;
    uint32_t          start;
    uint32_t          i;

    __UhsHostPowered(&controller, false);
    for (i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        __StoreRegister(SDHCI_PRESENT_STATE, 4, levels[i].PresentState);
        lines = 0x55;
        start = g_eventCount;
        assert(controller.Host.Operations->GetDataLines(&controller.Host, &lines) == OS_EOK);
        assert(lines == levels[i].Lines);
        assert(__CountAllWrites(start) == 0);
    }

    // While a request is accepted the lines carry data.
    memset(&request, 0, sizeof(request));
    controller.Request.Active = &request;
    lines = 0x55;
    assert(controller.Host.Operations->GetDataLines(&controller.Host, &lines) == OS_EBUSY);
    assert(lines == 0x55);
    assert(strstr(g_log, "reading the data lines refused while a request is accepted") != NULL);
    controller.Request.Active = NULL;
    __DestroyAll(&controller);

    // A host that lists one voltage has no switch to check.
    __DefaultHost();
    __StoreRegister(SDHCI_CAPABILITIES1, 4, ALL_UHS_CAPS1);
    __PrepareAndStart(&controller);
    assert(controller.Host.Limits.SignalVoltages == (SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180));
    controller.Host.Limits.SignalVoltages = SD_HOST_SIGNAL_330;
    __StoreRegister(SDHCI_PRESENT_STATE, 4, SDHCI_PRESENT_DAT_LEVEL_MASK);
    lines = 0x55;
    assert(controller.Host.Operations->GetDataLines(&controller.Host, &lines) == OS_ENOTSUPPORTED);
    assert(lines == 0x55);
    controller.Host.Limits.SignalVoltages = SD_HOST_SIGNAL_180;
    assert(controller.Host.Operations->GetDataLines(&controller.Host, &lines) == OS_ENOTSUPPORTED);
    assert(lines == 0x55);
    __DestroyAll(&controller);
    printf("SDHCI data line levels passed\n");
}

// ---------------------------------------------------------------------------
// Variant bus hook and config register window
// ---------------------------------------------------------------------------

// Calls of the test variant's ConfigureBus hook.
static SDBusSettings_t g_busCalls[8];
static uint32_t        g_busCallEvents[8];
static uint32_t        g_busCallCount;
static oserr_t         g_busCallStatus;

static oserr_t
__RecordConfigureBus(
    _In_ SDHCIController_t*     controller,
    _In_ const SDBusSettings_t* settings)
{
    // The card clock must be stopped whenever the hook runs.
    assert(controller->Bus.CardClockHz == 0);
    assert((__LoadRegister(SDHCI_CLOCK_CONTROL, 2) & SDHCI_CLOCK_CARD_ENABLE) == 0);
    assert(g_busCallCount < 8);
    g_busCalls[g_busCallCount] = *settings;
    g_busCallEvents[g_busCallCount] = g_eventCount;
    g_busCallCount++;
    return g_busCallStatus;
}

static oserr_t
__SelectSecondBar(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    (void)controller;
    if (resources->Count < 2) {
        return OS_ENOENT;
    }
    *registersOut = resources->Registers[1];
    return OS_EOK;
}

// The default host, with a config window in BAR 1 of the given length.
static void
__ConfigHost(
    _In_ size_t configLength)
{
    __DefaultHost();
    __AddBar(1, configLength, true);
    g_configWindowId = BAR_ID_BASE + 1;
    g_variant.Flags |= SDHCI_VARIANT_CONFIG_REGISTERS;
    g_variant.ConfigWindowSize = 0x50;
    g_board.SelectConfigRegisters = __SelectSecondBar;
}

static oserr_t
__TryPrepare(
    _Out_ SDHCIController_t* controller)
{
    memset(controller, 0, sizeof(*controller));
    return SDHCIControllerPrepare(controller, &g_device.Base, &g_variant, &g_board);
}

static void
__TestVariantBusHook(void)
{
    SDHCIController_t controller;
    SDBusSettings_t   settings;
    uint32_t          clockHz;
    uint32_t          start;
    int               control1;
    int               card;

    __DefaultHost();
    g_variant.ConfigureBus = __RecordConfigureBus;
    g_busCallCount = 0;
    g_busCallStatus = OS_EOK;
    __PrepareAndStart(&controller);
    // Setup restores the "everything off" settings after its reset.
    assert(g_busCallCount == 1 && g_busCalls[0].Power == SDBusPowerOff && g_busCalls[0].ClockHz == 0);

    // SetBus: after host control 1, before the card clock starts, with the
    // settings as asked, the device kind included.
    settings = __Settings(400000, SDBusWidth4, SDBusTimingHighSpeed, SDBusPowerOn);
    settings.Device = SDBusDeviceMmc;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(g_busCallCount == 2);
    assert(g_busCalls[1].Device == SDBusDeviceMmc && g_busCalls[1].Timing == SDBusTimingHighSpeed);
    assert(g_busCalls[1].Width == SDBusWidth4 && g_busCalls[1].ClockHz == 400000);
    control1 = __Find(EventWrite, SDHCI_HOST_CONTROL1, ANY_VALUE, start);
    card = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, g_busCallEvents[1]);
    assert(control1 >= 0 && (uint32_t)control1 < g_busCallEvents[1] && card >= 0);
    assert(controller.Bus.Settings.Device == SDBusDeviceMmc);

    // A full reset calls it again with the kept settings, before the clock
    // starts.
    start = g_eventCount;
    assert(SDHCIBusReset(&controller) == OS_EOK);
    assert(g_busCallCount == 3 && g_busCallEvents[2] > start);
    assert(g_busCalls[2].Device == SDBusDeviceMmc && g_busCalls[2].Timing == SDBusTimingHighSpeed);
    assert(__Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, g_busCallEvents[2]) >= 0);

    // A stopped clock still calls it.
    settings.ClockHz = 0;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EOK);
    assert(g_busCallCount == 4 && clockHz == 0);

    // A failing hook fails the bus change, and the card clock stays off. The
    // hook logs its own failure (variant.h), so the engine adds no line.
    g_busCallStatus = OS_EDEVFAULT;
    settings.ClockHz = 400000;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_EDEVFAULT);
    assert(__Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, g_busCallEvents[4]) < 0);
    assert(controller.Bus.CardClockHz == 0);
    assert(strstr(g_log, "bus configuration failed") == NULL);
    g_busCallStatus = OS_EOK;

    // A device kind outside the enum is refused before any register write.
    settings.Device = (enum SDBusDevice)5;
    start = g_eventCount;
    assert(SDHCIBusSet(&controller, &settings, &clockHz) == OS_ENOTSUPPORTED);
    assert(g_eventCount == start);
    __DestroyAll(&controller);

    // A variant without the hook is refused.
    __DefaultHost();
    g_variant.ConfigureBus = NULL;
    assert(__TryPrepare(&controller) == OS_EINVALPARAMS);
    assert(g_eventCount == 0);
    printf("SDHCI variant bus hook passed\n");
}

static void
__TestConfigWindow(void)
{
    SDHCIController_t controller;
    int               host;
    int               config;
    int               releaseConfig;
    int               releaseHost;

    // A variant that needs a larger host window: refused with the size it
    // needs, and accepted with a window that large.
    __DefaultHost();
    g_variant.RegisterWindowSize = 0x260;
    assert(__TryPrepare(&controller) == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "pci register window is not a memory window of at least 608 bytes") != NULL);
    assert(__Count(EventAcquire) == 0);
    __DestroyAll(&controller);
    __DefaultHost();
    __AddBar(0, 0x260, true);
    g_variant.RegisterWindowSize = 0x260;
    assert(__TryPrepare(&controller) == OS_EOK);
    __DestroyAll(&controller);
    __DefaultHost();
    g_variant.RegisterWindowSize = SDHCI_REGISTER_WINDOW_SIZE - 1;
    assert(__TryPrepare(&controller) == OS_EINVALPARAMS);

    // The config window: acquired after the host window, released before it.
    __ConfigHost(0x200);
    assert(__TryPrepare(&controller) == OS_EOK);
    host = __Find(EventAcquire, 0, BAR_ID_BASE, 0);
    config = __Find(EventAcquire, 0, BAR_ID_BASE + 1, 0);
    assert(host >= 0 && config > host && g_configAcquired);
    assert(__Find(EventRead, SDHCI_HOST_VERSION, ANY_VALUE, 0) > config);
    assert((controller.Stages & SDHCI_STAGE_CONFIG_REGISTERS) != 0);
    assert(controller.ConfigRegisters.Id == BAR_ID_BASE + 1);
    __DestroyAll(&controller);
    releaseConfig = __Find(EventRelease, 0, BAR_ID_BASE + 1, 0);
    releaseHost = __Find(EventRelease, 0, BAR_ID_BASE, 0);
    assert(releaseConfig >= 0 && releaseHost > releaseConfig);
    assert(__Find(EventStop, 0, ANY_VALUE, 0) > releaseHost);

    // A failed release of the config window keeps both windows, and a retry
    // finishes.
    __ConfigHost(0x200);
    assert(__TryPrepare(&controller) == OS_EOK);
    g_failReleases = 1;
    assert(SDHCIControllerDestroy(&controller) == OS_EDEVFAULT);
    assert(g_configAcquired && g_acquired);
    __DestroyAll(&controller);

    // The slot has no config range to give: the PCI slot has no hook, and a
    // hook that finds none.
    __ConfigHost(0x200);
    g_board.SelectConfigRegisters = NULL;
    assert(__TryPrepare(&controller) == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "the standard variant needs a config register range and the pci slot has none") != NULL);
    assert(!g_configAcquired && __Count(EventRead) == 0);
    __DestroyAll(&controller);
    assert(__Count(EventRelease) == 1);
    // A hook that finds none logs it itself (board.h). The engine adds no
    // line of its own.
    __ConfigHost(0x200);
    g_barListed[1] = false;
    assert(__TryPrepare(&controller) == OS_ENOENT);
    assert(strstr(g_log, "needs a config register range") == NULL);
    __DestroyAll(&controller);

    // A window that is too short or not memory, and a failed mapping.
    __ConfigHost(0x40);
    assert(__TryPrepare(&controller) == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "pci config register window is not a memory window of at least 80 bytes") != NULL);
    assert(!g_configAcquired);
    __DestroyAll(&controller);
    __ConfigHost(0x200);
    g_device.IoSpaces[1].Type = DeviceIoPortBased;
    assert(__TryPrepare(&controller) == OS_ENOTSUPPORTED);
    __DestroyAll(&controller);
    __ConfigHost(0x200);
    g_failPoint = FailAcquireConfig;
    assert(__TryPrepare(&controller) == OS_EPERMISSIONS);
    assert(strstr(g_log, "mapping the config register window failed") != NULL);
    assert((controller.Stages & SDHCI_STAGE_CONFIG_REGISTERS) == 0);
    __DestroyAll(&controller);
    assert(__Find(EventRelease, 0, BAR_ID_BASE + 1, 0) < 0);

    // A variant with the flag must say how much of the window it uses.
    __ConfigHost(0x200);
    g_variant.ConfigWindowSize = 0;
    assert(__TryPrepare(&controller) == OS_EINVALPARAMS);
    assert(g_eventCount == 0);
    printf("SDHCI config window passed\n");
}

// ---------------------------------------------------------------------------
// PCI slot information
// ---------------------------------------------------------------------------

static oserr_t
__PrepareSlot(
    _In_  uint8_t            slotInformation,
    _Out_ SDHCIController_t* controller)
{
    oserr_t status;

    g_slotInformation = slotInformation;
    __SetHost(SDHCI_SPEC_300, __DefaultCapabilities());
    memset(controller, 0, sizeof(*controller));
    status = SDHCIControllerPrepare(controller, &g_device.Base, &g_variant, &g_board);
    __DestroyAll(controller);
    return status;
}

static void
__TestPciBoard(void)
{
    static const uint32_t bars[] = { 0, 1, 2, 3, 5 };
    SDHCIController_t     controller;
    char                  expected[96];
    uint32_t              i;
    uint32_t              slots;
    uint8_t               slotInformation;
    int                   ioctl;

    for (i = 0; i < sizeof(bars) / sizeof(bars[0]); i++) {
        slots = 1 + (i % 3);
        __Reset();
        // A decoy memory BAR next to the slot's BAR must not be chosen.
        __AddBar(bars[i], 0x100, true);
        __AddBar(bars[i] == 4 ? 3 : 4, 0x1000, true);
        slotInformation = (uint8_t)(bars[i] | ((slots - 1) << SDHCI_PCI_SLOT_INFO_SLOTS_SHIFT));
        assert(__PrepareSlot(slotInformation, &controller) == OS_EOK);
        ioctl = __Find(EventIoctl, 0, ANY_VALUE, 0);
        assert(ioctl > __Find(EventPrepare, 0, ANY_VALUE, 0));
        assert(g_events[ioctl].Offset == SDHCI_PCI_SLOT_INFO && g_events[ioctl].Width == 1);
        assert(__Find(EventAcquire, 0, BAR_ID_BASE + bars[i], 0) > ioctl);
        assert(__Count(EventAcquire) == 1);
        snprintf(expected, sizeof(expected), "%u slot(s), first slot in BAR %u", slots, bars[i]);
        assert(strstr(g_log, expected) != NULL);
        assert((strstr(g_log, "only the first one is used") != NULL) == (slots > 1));
    }

    // BAR 6 and 7 do not exist.
    __Reset();
    __AddBar(0, 0x100, true);
    assert(__PrepareSlot(6, &controller) == OS_ENOTSUPPORTED);
    assert(__Count(EventAcquire) == 0);
    // The named BAR is an I/O port BAR.
    __Reset();
    __AddBar(1, 0x100, true);
    g_device.IoSpaces[1].Type = DeviceIoPortBased;
    assert(__PrepareSlot(1, &controller) == OS_ENOTSUPPORTED);
    // The named BAR is too small for the register map.
    __Reset();
    __AddBar(2, 0x80, true);
    assert(__PrepareSlot(2, &controller) == OS_ENOTSUPPORTED);
    // The named BAR is not among the device resources.
    __Reset();
    __AddBar(2, 0x100, false);
    __AddBar(0, 0x100, true);
    assert(__PrepareSlot(2, &controller) == OS_ENOENT);
    assert(__Count(EventAcquire) == 0);
    // A device that is not on PCI.
    __Reset();
    __AddBar(0, 0x100, true);
    g_device.Base.Kind = DeviceDescriptionBase;
    g_device.Base.Length = sizeof(Device_t);
    assert(__PrepareSlot(0, &controller) == OS_ENOTSUPPORTED);
    assert(__Count(EventIoctl) == 0);
    printf("SDHCI PCI board hooks passed\n");
}

// A full reset clears the signal enable register, and with it the request
// bits of an armed command. The armed state must follow the register, or
// the next arm returns without writing and no request gets its interrupt.
static void
__TestResetDisarms(void)
{
    SDHCIController_t controller;
    uint32_t          mark;

    __DefaultHost();
    __PrepareAndStart(&controller);
    assert(SDHCIInterruptArm(&controller) == OS_EOK);
    assert(controller.Interrupt.State == SDHCIInterruptArmed);
    assert((__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) & SDHCI_INT_HANDLED) == SDHCI_INT_HANDLED);

    assert(SDHCIBusReset(&controller) == OS_EOK);
    assert(controller.Interrupt.State == SDHCIInterruptDisarmed);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == controller.Interrupt.Masks.SignalEnable);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == controller.Interrupt.Masks.StatusEnable);

    mark = g_eventCount;
    assert(SDHCIInterruptArm(&controller) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL,
        SDHCI_INT_HANDLED | controller.Interrupt.Masks.SignalEnable, mark) >= 0);
    assert(SDHCIInterruptDisarm(&controller) == OS_EOK);
    __DestroyAll(&controller);
    printf("SDHCI reset disarms passed\n");
}

int
main(void)
{
    __TestSetupOrder();
    __TestSetupFailures();
    __TestTeardownRetry();
    __TestCapabilities();
    __TestReset();
    __TestResetDisarms();
    __TestClock();
    __TestPower();
    __TestWidthAndTiming();
    __TestCardState();
    __TestSignalLimits();
    __TestBoardValuesAfterSignal();
    __TestSignalRefused();
    __TestSignalVoltage();
    __TestHs200Limits();
    __TestHs200Bus();
    __TestHs400EsLimits();
    __TestHs400EsBus();
    __TestSdUhsLimits();
    __TestSdUhsDecode();
    __TestRetuningDecode();
    __TestRetuningLog();
    __TestSdUhsSwitch();
    __TestSdUhsRefusals();
    __TestSdUhsPowerCycle();
    __TestSdUhsModes();
    __TestDataLines();
    __TestVariantBusHook();
    __TestConfigWindow();
    __TestPciBoard();
    printf("SDHCI controller tests passed\n");
    return 0;
}
