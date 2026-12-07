"""Check the SDHCI engine setup, reset, bus settings, the standard variant and the PCI slot."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STORAGE = ROOT / "modules/storage"
# Sources linked into the test, relative to modules/storage. The time
# helpers of ddk/time.h and usched are replaced by the fake clock in
# sdhci_fake_host.inc. controller.c publishes the request and worker
# operations, so the whole engine is linked.
TEST_SOURCES = ("sdhci/variants/standard.c", "sdhci/pci.c",
                "sdhci/controller.c", "sdhci/access.c", "sdhci/bus.c", "sdhci/capabilities.c", "sdhci/dma.c",
                "sdhci/adma.c", "sdhci/request.c", "sdhci/tuning.c", "sdhci/diagnostics.c", "sdhci/interrupt.c", "sdhci/worker.c",
                "sdhci/event.c")
# Sources and headers that must also build for every Vali target.
TARGET_SOURCES = TEST_SOURCES
HEADERS = ("sdhci/types.h", "sdhci/variant.h", "sdhci/board.h", "sdhci/controller.h", "sdhci/access.h",
           "sdhci/bus.h", "sdhci/capabilities.h", "sdhci/dma.h", "sdhci/variants/standard.h", "sdhci/pci.h")

# Each mutation must make an assertion in sdhci_controller_test.c fail. The
# path is relative to modules/storage, inside a copy of the source tree.
MUTATIONS = (
    ("board values before the signaling voltage", "sdhci/controller.c",
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n",
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"),
    ("clock divider one step too fast", "sdhci/bus.c",
     "divisor = ((uint64_t)baseClockHz + requestedHz - 1U) / requestedHz;",
     "divisor = (uint64_t)baseClockHz / requestedHz;"),
    ("bus power written before the voltage select", "sdhci/bus.c",
     "status = SDHCIWrite8(controller, SDHCI_POWER_CONTROL, voltage);",
     "status = SDHCIWrite8(controller, SDHCI_POWER_CONTROL, voltage | SDHCI_POWER_BUS_ON);"),
    ("power control not restored after a reset", "sdhci/bus.c",
     "if (settings->Power == SDBusPowerOn) {\n        status = __WritePowerOn(controller);",
     "if (false) {\n        status = __WritePowerOn(controller);"),
    ("DeviceStart before both DMA allocations", "sdhci/controller.c",
     "if (controller == NULL || (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0 ||\n"
     "        (controller->Stages & SDHCI_STAGE_STARTED) != 0) {",
     "if (controller == NULL || (controller->Stages & SDHCI_STAGE_STARTED) != 0) {"),
    ("version 2 host with reserved base clock bits accepted", "sdhci/variants/standard.c",
     "if ((raw->Capabilities & __CAPS_BASE_CLOCK_V3_ONLY) != 0) {",
     "if (false) {"),
    ("64-bit ADMA2 bit used before version 3", "sdhci/variants/standard.c",
     "if (specVersion >= SDHCI_SPEC_300 && (raw->Capabilities & SDHCI_CAPS_64BIT_V3) != 0) {",
     "if (specVersion >= SDHCI_SPEC_100 && (raw->Capabilities & SDHCI_CAPS_64BIT_V3) != 0) {"),
    ("host without ADMA2 accepted", "sdhci/capabilities.c",
     "if (!__HasAdma2(capabilities->DmaEngine)) {",
     "if (!__HasAdma2(capabilities->DmaEngine) && false) {"),
    ("removable PCI slot wired for eight lines", "sdhci/pci.c",
     "if (!removable && (capabilities->BusWidths & SD_HOST_BUS_WIDTH_8) != 0) {",
     "if ((capabilities->BusWidths & SD_HOST_BUS_WIDTH_8) != 0) {"),
    ("board wiring not applied", "sdhci/capabilities.c",
     "    capabilities->BusWidths &= wiredWidths;\n", ""),
    ("board card detect ignored", "sdhci/event.c",
     "    if ((controller->BoardValues.Flags & SDHCI_BOARD_CARD_DETECT) == 0) {\n        return OS_ENOTSUPPORTED;",
     "    if (false) {\n        return OS_ENOTSUPPORTED;"),
    ("1.8 V bit not set", "sdhci/bus.c",
     "        value |= SDHCI_HOST_CONTROL2_1V8_ENABLE;",
     "        value |= 0;"),
    ("1.8 V bit not restored after a reset", "sdhci/bus.c",
     "    status = __WriteHostControl2(controller, controller->Bus.Settings.Timing);",
     "    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, 0);"),
    ("1.8 V bit not read back", "sdhci/bus.c",
     "    if ((readBack & SDHCI_HOST_CONTROL2_1V8_ENABLE) == 0) {",
     "    if (false) {"),
    ("1.8 V refusal skipped", "sdhci/capabilities.c",
     "    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {",
     "    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_300 && false) {"),
    ("1.8 V accepted on a version 2 host", "sdhci/capabilities.c",
     "    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {",
     "    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_200) {"),
    ("1.8 V signaling gated on the 1.8 V bus power bit", "sdhci/capabilities.c",
     "    if (signal == SDBusSignal180 && controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {",
     "    if (signal == SDBusSignal180 && (controller->Capabilities.SpecVersion < SDHCI_SPEC_300 ||\n"
     "        (controller->Capabilities.Voltages & SDHCI_CAPS_VOLTAGE_180) == 0)) {"),
    ("card supply before the signaling voltage", "sdhci/bus.c",
     "    status = __SetSignalVoltage(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    if (controller->Bus.Signal == SDBusSignal180) {",
     "    (void)controller->Board->SetCardPower(controller, SDBusPowerOn);\n"
     "    status = __SetSignalVoltage(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    if (controller->Bus.Signal == SDBusSignal180) {"),
    ("host control 2 written at 3.3 V power on", "sdhci/bus.c",
     "    }\n    if (controller->Bus.Signal == SDBusSignal180) {\n"
     "        status = __WriteHostControl2(controller, settings->Timing);",
     "    }\n    if (true) {\n"
     "        status = __WriteHostControl2(controller, settings->Timing);"),
    ("signaling voltage outside the limits accepted", "sdhci/bus.c",
     "    if ((limits->SignalVoltages & SDBusSignalBit(settings->Signal)) == 0) {",
     "    if (false) {"),
    ("limits always list 3.3 V", "sdhci/capabilities.c",
     "    limits->SignalVoltages = SDBusSignalBit(capabilities->Signal);",
     "    limits->SignalVoltages = SD_HOST_SIGNAL_330;"),
    ("board hook asked after the limits are published", "sdhci/controller.c",
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    SDHCICapabilitiesSelectDmaFormat(controller);\n"
     "    status = SDHCICapabilitiesDeriveLimits(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n",
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    SDHCICapabilitiesSelectDmaFormat(controller);\n"
     "    status = SDHCICapabilitiesDeriveLimits(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"),
    ("changed board answer at power on accepted", "sdhci/bus.c",
     "    if (signal != settings->Signal) {",
     "    if (false) {"),
    ("card supply voltage gated on the signaling voltage", "sdhci/bus.c",
     "    if ((controller->Capabilities.Voltages & SDHCI_CAPS_VOLTAGE_330) != 0) {",
     "    if ((controller->Capabilities.Voltages & SDHCI_CAPS_VOLTAGE_330) != 0 &&\n"
     "        (controller->Host.Limits.SignalVoltages & SD_HOST_SIGNAL_330) != 0) {"),
    ("high speed bit not decoded", "sdhci/variants/standard.c",
     "        capabilitiesOut->Timings |= SD_HOST_TIMING_HIGH_SPEED;",
     "        capabilitiesOut->Timings |= 0;"),
    ("default timing missing from the limits", "sdhci/capabilities.c",
     "    uint32_t                   timings = capabilities->Timings | SD_HOST_TIMING_DEFAULT;",
     "    uint32_t                   timings = capabilities->Timings & ~SD_HOST_TIMING_DEFAULT;"),
    ("variant bus hook skipped by SetBus", "sdhci/bus.c",
     "    status = controller->Variant->ConfigureBus(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    *clockHzOut = 0;",
     "    *clockHzOut = 0;"),
    ("variant bus hook skipped after a reset", "sdhci/bus.c",
     "    status = controller->Variant->ConfigureBus(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    if (settings->ClockHz == 0) {",
     "    if (settings->ClockHz == 0) {"),
    ("invalid device kind accepted", "sdhci/bus.c",
     "    if (settings->Device != SDBusDeviceSd && settings->Device != SDBusDeviceMmc) {",
     "    if (false) {"),
    ("variant window size not checked", "sdhci/controller.c",
     "        controller->Registers.Access.Memory.Length < minimumSize) {",
     "        controller->Registers.Access.Memory.Length < SDHCI_REGISTER_WINDOW_SIZE) {"),
    ("config window size not checked", "sdhci/controller.c",
     "        controller->ConfigRegisters.Access.Memory.Length < minimumSize) {",
     "        false) {"),
    ("card clock above the host limit", "sdhci/bus.c",
     "    if (highestHz > controller->Host.Limits.MaximumClockHz) {",
     "    if (false) {"),
    ("engine logs a failed variant bus hook again", "sdhci/bus.c",
     "    status = controller->Variant->ConfigureBus(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    *clockHzOut = 0;",
     "    status = controller->Variant->ConfigureBus(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: the %s variant's bus configuration failed: %u\",\n"
     "            controller->Device->Id, controller->Variant->Name, status);\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    *clockHzOut = 0;"),
    ("config window not released", "sdhci/controller.c",
     "    status = DeviceIoRelease(&controller->ConfigRegisters);",
     "    status = OS_EOK;"),
    ("armed state kept across a full reset", "sdhci/interrupt.c",
     "    if (controller->Interrupt.State == SDHCIInterruptArmed) {\n"
     "        controller->Interrupt.State = SDHCIInterruptDisarmed;\n"
     "    }\n"
     "    controller->Interrupt.Mode = SDHCIInterruptModeRequests;\n\n"
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);",
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);"),
    ("HS200 listed without SDR104", "sdhci/variants/standard.c",
     "    if (specVersion >= SDHCI_SPEC_300 && (raw->Capabilities1 & SDHCI_CAPS1_SDR104) != 0) {",
     "    if (specVersion >= SDHCI_SPEC_300) {"),
    ("HS200 listed without the board flag", "sdhci/capabilities.c",
     "    if ((values->Flags & SDHCI_BOARD_MMC_HS200) == 0) {\n        capabilities->Timings",
     "    if (false) {\n        capabilities->Timings"),
    ("HS200 listed on a slot at 3.3 V", "sdhci/capabilities.c",
     "    if (capabilities->Signal != SDBusSignal180) {\n        timings &=",
     "    if (false) {\n        timings &="),
    ("HS200 limit logged with the wrong reason", "sdhci/capabilities.c",
     "    } else if ((controller->BoardValues.Flags & SDHCI_BOARD_MMC_HS200) == 0) {",
     "    } else if (false) {"),
    ("high speed bit left out at HS200", "sdhci/bus.c",
     "        case SDBusTimingHighSpeed:\n        case SDBusTimingMmcHs200:\n",
     "        case SDBusTimingHighSpeed:\n"),
    ("HS200 bus speed mode of SDR50", "sdhci/bus.c",
     "        case SDBusTimingMmcHs200:   return SDHCI_HOST_CONTROL2_UHS_SDR104;",
     "        case SDBusTimingMmcHs200:   return 0x0002U;"),
    ("host control 2 not written by SetBus at 1.8 V", "sdhci/bus.c",
     "    if (controller->Bus.Signal == SDBusSignal180) {\n"
     "        status = __WriteHostControl2(controller, settings->Timing);\n"
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }\n"
     "    }\n"
     "\n"
     "    // The card clock is stopped here",
     "    // The card clock is stopped here"),
    ("host control 2 written by SetBus at 3.3 V", "sdhci/bus.c",
     "    if (controller->Bus.Signal == SDBusSignal180) {\n"
     "        status = __WriteHostControl2(controller, settings->Timing);\n"
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }\n"
     "    }\n"
     "\n"
     "    // The card clock is stopped here",
     "    if (true) {\n"
     "        status = __WriteHostControl2(controller, settings->Timing);\n"
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }\n"
     "    }\n"
     "\n"
     "    // The card clock is stopped here"),
    ("SetBus keeps Sampling Clock Select", "sdhci/bus.c",
     "    value = __BusSpeedMode(timing);",
     "    value = __BusSpeedMode(timing) |\n"
     "        (SDHCIRead16(controller, SDHCI_HOST_CONTROL2) & SDHCI_HOST_CONTROL2_TUNED_CLOCK);"),
    ("reset restores host control 2 without the bus speed mode", "sdhci/bus.c",
     "    status = __WriteHostControl2(controller, controller->Bus.Settings.Timing);",
     "    status = __WriteHostControl2(controller, SDBusTimingDefault);"),
    ("HS400 with enhanced strobe listed without the board flag", "sdhci/capabilities.c",
     "    if ((controller->BoardValues.Flags & SDHCI_BOARD_MMC_HS400_ES) == 0) {",
     "    if (false) {"),
    ("HS400 with enhanced strobe listed without the variant flag", "sdhci/capabilities.c",
     "    if ((controller->Variant->Flags & SDHCI_VARIANT_ENHANCED_STROBE) == 0) {",
     "    if (false) {"),
    ("HS400 with enhanced strobe listed on a version 2 host", "sdhci/capabilities.c",
     "    if (capabilities->SpecVersion < SDHCI_SPEC_300) {\n        TRACE(\"SDHCI %u: no MMC HS400",
     "    if (false) {\n        TRACE(\"SDHCI %u: no MMC HS400"),
    ("HS400 with enhanced strobe listed without high speed", "sdhci/capabilities.c",
     "    if ((capabilities->Timings & SD_HOST_TIMING_HIGH_SPEED) == 0) {\n        TRACE(",
     "    if (false) {\n        TRACE("),
    ("HS400 with enhanced strobe listed on four lines", "sdhci/capabilities.c",
     "    if ((capabilities->BusWidths & SD_HOST_BUS_WIDTH_8) == 0) {",
     "    if (false) {"),
    ("HS400 with enhanced strobe listed on a slot at 3.3 V", "sdhci/capabilities.c",
     "    if (capabilities->Signal != SDBusSignal180) {\n        TRACE(\"SDHCI %u: no MMC HS400",
     "    if (false) {\n        TRACE(\"SDHCI %u: no MMC HS400"),
    ("HS400 with enhanced strobe from the variant kept", "sdhci/capabilities.c",
     "    timings &= ~SD_HOST_TIMING_MMC_HS400_ES;\n", ""),
    ("HS400 with enhanced strobe never listed", "sdhci/capabilities.c",
     "        timings |= SD_HOST_TIMING_MMC_HS400_ES;",
     "        timings |= 0;"),
    ("high speed bit left out at HS400 with enhanced strobe", "sdhci/bus.c",
     "        case SDBusTimingMmcHs200:\n        case SDBusTimingMmcHs400Es:\n",
     "        case SDBusTimingMmcHs200:\n"),
    ("HS400 bus speed mode of SDR104", "sdhci/bus.c",
     "        case SDBusTimingMmcHs400Es: return SDHCI_HOST_CONTROL2_UHS_HS400;",
     "        case SDBusTimingMmcHs400Es: return SDHCI_HOST_CONTROL2_UHS_SDR104;"),
    ("HS400 with enhanced strobe accepted on four lines", "sdhci/bus.c",
     "(settings->Width != SDBusWidth8 || settings->Signal != SDBusSignal180)",
     "(settings->Signal != SDBusSignal180)"),
    ("HS400 with enhanced strobe accepted at 3.3 V", "sdhci/bus.c",
     "(settings->Width != SDBusWidth8 || settings->Signal != SDBusSignal180)",
     "(settings->Width != SDBusWidth8)"),
    ("SD UHS-I listed on a slot fixed at 1.8 V", "sdhci/capabilities.c",
     "    if (capabilities->Signal != SDBusSignal330) {\n        TRACE(\"SDHCI %u: no SD UHS-I",
     "    if (false) {\n        TRACE(\"SDHCI %u: no SD UHS-I"),
    ("SD UHS-I listed without the board flag", "sdhci/capabilities.c",
     "    if ((controller->BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0) {",
     "    if (false) {"),
    ("SD UHS-I limit on a version 2 host logged with the wrong reason", "sdhci/capabilities.c",
     "    if (capabilities->SpecVersion < SDHCI_SPEC_300) {\n        TRACE(\"SDHCI %u: no SD UHS-I",
     "    if (false) {\n        TRACE(\"SDHCI %u: no SD UHS-I"),
    ("SD UHS-I listed without SDR50, SDR104 or DDR50", "sdhci/capabilities.c",
     "    if ((capabilities->Timings & __SD_UHS_FAST_MODES) == 0) {",
     "    if (false) {"),
    ("SD UHS-I listed on a slot without four lines", "sdhci/capabilities.c",
     "    if ((capabilities->BusWidths & SD_HOST_BUS_WIDTH_4) == 0) {\n        TRACE(\"SDHCI %u: no SD UHS-I",
     "    if (false) {\n        TRACE(\"SDHCI %u: no SD UHS-I"),
    ("SDR12 and SDR25 left out", "sdhci/capabilities.c",
     "    uint32_t timings = SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_SDR25;",
     "    uint32_t timings = 0;"),
    ("SDR104 without SDR50", "sdhci/capabilities.c",
     "        timings |= SD_HOST_TIMING_SD_SDR50;\n", ""),
    ("host's SD UHS modes kept on a slot without the switch", "sdhci/capabilities.c",
     "    timings &= ~SD_HOST_TIMINGS_SD_UHS;\n", ""),
    ("SD UHS timings never listed", "sdhci/capabilities.c",
     "        timings |= __SdUhsTimings(capabilities);",
     "        timings |= __SdUhsTimings(capabilities) & 0U;"),
    ("1.8 V not listed with the SD UHS timings", "sdhci/capabilities.c",
     "        limits->SignalVoltages |= SD_HOST_SIGNAL_180;\n", ""),
    ("SDR50 tuning bit ignored", "sdhci/capabilities.c",
     "    if (capabilities->Sdr50NeedsTuning) {",
     "    if (capabilities->Sdr50NeedsTuning && false) {"),
    ("SDR50 always tuned", "sdhci/capabilities.c",
     "    if (capabilities->Sdr50NeedsTuning) {",
     "    if (capabilities->Sdr50NeedsTuning || true) {"),
    ("DDR50 not tuned", "sdhci/capabilities.c",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104;"),
    ("SDR104 not tuned", "sdhci/capabilities.c",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_DDR50;"),
    ("SD UHS setup line without the tuning timings", "sdhci/capabilities.c",
     "    __SdUhsText(limits->TuningTimings, tuning);",
     "    __SdUhsText(limits->Timings, tuning);"),
    ("SDR50 mode not decoded", "sdhci/variants/standard.c",
     "        capabilities->Timings |= SD_HOST_TIMING_SD_SDR50;",
     "        capabilities->Timings |= 0;"),
    ("SDR104 mode not decoded", "sdhci/variants/standard.c",
     "        capabilities->Timings |= SD_HOST_TIMING_SD_SDR104;",
     "        capabilities->Timings |= 0;"),
    ("DDR50 mode not decoded", "sdhci/variants/standard.c",
     "        capabilities->Timings |= SD_HOST_TIMING_SD_DDR50;",
     "        capabilities->Timings |= 0;"),
    ("SDR50 tuning bit not decoded", "sdhci/variants/standard.c",
     "    capabilities->Sdr50NeedsTuning = (raw->Capabilities1 & SDHCI_CAPS1_SDR50_TUNING) != 0;",
     "    capabilities->Sdr50NeedsTuning = false;"),
    ("SD UHS modes decoded before version 3", "sdhci/variants/standard.c",
     "    if (specVersion < SDHCI_SPEC_300) {\n        return;\n    }\n    if ((raw->Capabilities1 & SDHCI_CAPS1_SDR50) != 0) {",
     "    if (specVersion < SDHCI_SPEC_100) {\n        return;\n    }\n    if ((raw->Capabilities1 & SDHCI_CAPS1_SDR50) != 0) {"),
    ("PCI board without the switch flag", "sdhci/pci.c",
     "SDHCI_BOARD_CARD_DETECT | SDHCI_BOARD_SIGNAL_SWITCH |",
     "SDHCI_BOARD_CARD_DETECT |"),
    ("SD UHS timing accepted on another width", "sdhci/bus.c",
     "        (settings->Width != SDBusWidth4 || settings->Signal != SDBusSignal180)) {\n"
     "        WARNING(\"SDHCI %u: SD UHS",
     "        (settings->Signal != SDBusSignal180)) {\n"
     "        WARNING(\"SDHCI %u: SD UHS"),
    ("SD UHS timing accepted at 3.3 V", "sdhci/bus.c",
     "        (settings->Width != SDBusWidth4 || settings->Signal != SDBusSignal180)) {\n"
     "        WARNING(\"SDHCI %u: SD UHS",
     "        (settings->Width != SDBusWidth4)) {\n"
     "        WARNING(\"SDHCI %u: SD UHS"),
    ("switch back to 3.3 V with power on accepted", "sdhci/bus.c",
     "        if (settings->Signal != SDBusSignal180) {",
     "        if (false) {"),
    ("switch with a running clock accepted", "sdhci/bus.c",
     "        if (settings->ClockHz != 0) {",
     "        if (false) {"),
    ("voltage switch handled as a power on", "sdhci/bus.c",
     "    } else if (__IsVoltageSwitch(controller, settings)) {",
     "    } else if (false) {"),
    ("board switch hook not called", "sdhci/bus.c",
     "    if (controller->Board->SwitchSignalTo180 != NULL) {",
     "    if (false) {"),
    ("1.8 V bit set before the board switch hook", "sdhci/bus.c",
     "    if (controller->Board->SwitchSignalTo180 != NULL) {\n"
     "        status = controller->Board->SwitchSignalTo180(controller);\n"
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }\n"
     "    }\n"
     "\n"
     "    // The 1.8 V bit with the bus speed mode of the timing, and its read\n"
     "    // back. The card layer waits with the clock stopped after this call.\n"
     "    status = __WriteHostControl2(controller, settings->Timing);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n",
     "    status = __WriteHostControl2(controller, settings->Timing);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    if (controller->Board->SwitchSignalTo180 != NULL) {\n"
     "        status = controller->Board->SwitchSignalTo180(controller);\n"
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }\n"
     "    }\n"),
    ("switch voltage kept only after a successful hook", "sdhci/bus.c",
     "    controller->Bus.Signal = SDBusSignal180;\n\n"
     "    // The board's I/O supply moves first",
     "    // The board's I/O supply moves first"),
    ("1.8 V bit kept at power off after a switch", "sdhci/bus.c",
     "    if (!__LinesSwitched(controller)) {",
     "    if (!__LinesSwitched(controller) || true) {"),
    ("power off after a switch writes the bit again", "sdhci/bus.c",
     "    controller->Bus.Signal = SDBusSignal330;\n", ""),
    ("1.8 V bit cleared at power off on a slot fixed at 1.8 V", "sdhci/bus.c",
     "    return controller->Bus.Signal == SDBusSignal180 && controller->Capabilities.Signal == SDBusSignal330;",
     "    return controller->Bus.Signal == SDBusSignal180;"),
    ("SDR12 bus speed mode of SDR25", "sdhci/bus.c",
     "        case SDBusTimingSdSdr12:    return SDHCI_HOST_CONTROL2_UHS_SDR12;",
     "        case SDBusTimingSdSdr12:    return SDHCI_HOST_CONTROL2_UHS_SDR25;"),
    ("SDR25 bus speed mode of SDR12", "sdhci/bus.c",
     "        case SDBusTimingSdSdr25:    return SDHCI_HOST_CONTROL2_UHS_SDR25;",
     "        case SDBusTimingSdSdr25:    return SDHCI_HOST_CONTROL2_UHS_SDR12;"),
    ("SDR50 bus speed mode of SDR104", "sdhci/bus.c",
     "        case SDBusTimingSdSdr50:    return SDHCI_HOST_CONTROL2_UHS_SDR50;",
     "        case SDBusTimingSdSdr50:    return SDHCI_HOST_CONTROL2_UHS_SDR104;"),
    ("SDR104 bus speed mode of SDR50", "sdhci/bus.c",
     "        case SDBusTimingSdSdr104:   return SDHCI_HOST_CONTROL2_UHS_SDR104;",
     "        case SDBusTimingSdSdr104:   return SDHCI_HOST_CONTROL2_UHS_SDR50;"),
    ("DDR50 bus speed mode of SDR50", "sdhci/bus.c",
     "        case SDBusTimingSdDdr50:    return SDHCI_HOST_CONTROL2_UHS_DDR50;",
     "        case SDBusTimingSdDdr50:    return SDHCI_HOST_CONTROL2_UHS_SDR50;"),
    ("high speed bit left out at SDR25", "sdhci/bus.c",
     "        case SDBusTimingSdSdr25:\n", ""),
    ("high speed bit left out at SDR50", "sdhci/bus.c",
     "        case SDBusTimingSdSdr50:\n", ""),
    ("high speed bit left out at SDR104", "sdhci/bus.c",
     "        case SDBusTimingSdSdr104:\n", ""),
    ("high speed bit left out at DDR50", "sdhci/bus.c",
     "        case SDBusTimingSdDdr50:\n", ""),
    ("high speed bit set at SDR12", "sdhci/bus.c",
     "        case SDBusTimingSdSdr25:\n",
     "        case SDBusTimingSdSdr12:\n        case SDBusTimingSdSdr25:\n"),
    ("DAT0 level not read", "sdhci/bus.c",
     "        lines |= SD_DATA_LINE_DAT0;", "        lines |= 0;"),
    ("DAT1 level read as DAT2", "sdhci/bus.c",
     "        lines |= SD_DATA_LINE_DAT1;", "        lines |= SD_DATA_LINE_DAT2;"),
    ("DAT2 level read as DAT1", "sdhci/bus.c",
     "        lines |= SD_DATA_LINE_DAT2;", "        lines |= SD_DATA_LINE_DAT1;"),
    ("DAT3 level not read", "sdhci/bus.c",
     "        lines |= SD_DATA_LINE_DAT3;", "        lines |= 0;"),
    ("data lines read on a host with one voltage", "sdhci/bus.c",
     "    if ((controller->Host.Limits.SignalVoltages & SD_HOST_SIGNAL_180) == 0 ||\n"
     "        (controller->Host.Limits.SignalVoltages & SD_HOST_SIGNAL_330) == 0) {",
     "    if (false) {"),
    ("data lines read during a request", "sdhci/bus.c",
     "    if (controller->Request.Active != NULL) {\n        WARNING(\"SDHCI %u: reading the data lines",
     "    if (false) {\n        WARNING(\"SDHCI %u: reading the data lines"),
    ("GetDataLines not wired to the bus", "sdhci/controller.c",
     "    return SDHCIBusGetDataLines(host->Context, linesOut);",
     "    (void)host;\n    (void)linesOut;\n    return OS_ENOTSUPPORTED;"),
    ("re-tuning mode 2 not taken as the event", "sdhci/variants/standard.c",
     "    capabilities->RetuneInterrupt = mode == SDHCI_CAPS1_RETUNING_MODE_2 || mode == SDHCI_CAPS1_RETUNING_MODE_3;",
     "    capabilities->RetuneInterrupt = mode == SDHCI_CAPS1_RETUNING_MODE_3;"),
    ("re-tuning mode 1 taken as the event", "sdhci/variants/standard.c",
     "    capabilities->RetuneInterrupt = mode == SDHCI_CAPS1_RETUNING_MODE_2 || mode == SDHCI_CAPS1_RETUNING_MODE_3;",
     "    capabilities->RetuneInterrupt = mode != 3U;"),
    ("re-tuning mode read from a version 2 host", "sdhci/variants/standard.c",
     "    if (specVersion < SDHCI_SPEC_300) {\n        return;\n    }\n    mode =",
     "    (void)specVersion;\n    mode ="),
    ("re-tuning mode read from the wrong bits", "sdhci/registers.h",
     "#define SDHCI_CAPS1_RETUNING_MODE_SHIFT     14U",
     "#define SDHCI_CAPS1_RETUNING_MODE_SHIFT     12U"),
    ("timed re-tuning notice without a timer", "sdhci/capabilities.c",
     "    if (mode == SDHCI_CAPS1_RETUNING_MODE_1 && timer != 0 && limits->TuningTimings != 0) {",
     "    if (mode == SDHCI_CAPS1_RETUNING_MODE_1 && limits->TuningTimings != 0) {\n"
     "        timer = timer == 0 ? 1U : timer;"),
    ("timed re-tuning notice on a host that never tunes", "sdhci/capabilities.c",
     "    if (mode == SDHCI_CAPS1_RETUNING_MODE_1 && timer != 0 && limits->TuningTimings != 0) {",
     "    if (mode == SDHCI_CAPS1_RETUNING_MODE_1 && timer != 0 && limits != NULL) {"),
    ("re-tuning period of 2^n seconds", "sdhci/capabilities.c",
     "controller->Device->Id, 1U << (timer - 1U));",
     "controller->Device->Id, 1U << timer);"),
    ("re-tuning line logged by a version 2 host", "sdhci/capabilities.c",
     "    if (controller->Capabilities.SpecVersion < SDHCI_SPEC_300) {\n        return;\n    }\n    mode =",
     "    mode ="),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("modules/storage", "testing/include", "librt/libos/include", "librt/libddk/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags()
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(STORAGE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "modules/storage", "librt/libc/include", "librt/libos/include",
        "librt/libddk/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(STORAGE / source),
                           "-o", str(output / "target.o")], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(STORAGE / header) + '"\n')
            subprocess.run(target_flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("SDHCI controller production compilation:", arch, "passed", flush=True)


def run_test(flags, source_root, binary, environment):
    test_source = str(ROOT / "testing/sdhci_controller_test.c")
    sources = [str(source_root / source) for source in TEST_SOURCES]
    subprocess.run(flags + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sdhci-controller-") as directory:
        output = Path(directory)
        binary = output / "controller"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, STORAGE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SDHCI controller test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        # The mutant sources include their headers by relative path, so the
        # sd and sdhci directories are copied together. The test itself keeps
        # using the original headers.
        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            for directory_name in ("sd", "sdhci"):
                shutil.copytree(STORAGE / directory_name, mutant_root / directory_name)
            target = mutant_root / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            completed = run_test(flags, mutant_root, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("SDHCI controller mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
