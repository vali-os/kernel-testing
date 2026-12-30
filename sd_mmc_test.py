"""Check the MMC and eMMC setup: register decoding and the setup sequence against a fake host and device."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "librt/libddk/sd"
SOURCES = ("sequence.c", "sd_registers.c", "setup.c", "sd_setup.c", "mmc_registers.c", "mmc_setup.c")
HEADERS = ("include/ddk/sd/mmc_commands.h", "csd_layout.h", "include/ddk/sd/mmc_registers.h", "mmc_setup.h", "setup.h")
PUBLIC_HEADERS = ("card.h", "disks.h", "firmware.h", "host.h", "mmc_commands.h", "mmc_registers.h",
                  "sd_commands.h", "sd_registers.h", "sectors.h", "sequence.h", "slot.h", "storage.h", "teardown.h")

# Each mutation must make an assertion in sd_mmc_test.c fail. The whole sd
# directory is copied and the named file is changed in the copy.
MUTATIONS = (
    ("CMD1 without the sector access mode", "mmc_commands.h",
     "return (voltageWindow & MMC_OCR_VOLTAGE_MASK) | MMC_OCR_ACCESS_MODE_SECTOR;",
     "return (voltageWindow & MMC_OCR_VOLTAGE_MASK);"),
    ("silent first CMD1 is not an empty slot", "mmc_setup.c",
     "if (SDResultNoAnswer(result) && !card->Setup.OperatingConditionAnswered) {",
     "if (SDResultNoAnswer(result) && false) {"),
    ("CMD1 budget ignored", "setup.c",
     "if (card->Setup.OperatingConditionWaitedUs >= __OCR_BUDGET_US) {",
     "if (card->Setup.OperatingConditionWaitedUs >= 2U * __OCR_BUDGET_US) {"),
    ("specification version below 4 accepted", "mmc_setup.c",
     "if (card->MMCRegisters.Csd.SpecVersion < MMC_CSD_SPEC_VERSION_4) {",
     "if (false) {"),
    ("EXT_CSD structure not checked", "mmc_registers.c",
     "if (extCsd.Structure > MMC_EXT_CSD_STRUCTURE_MAXIMUM) {",
     "if (false) {"),
    ("SEC_COUNT read with the highest byte first", "mmc_registers.c",
     "return (uint32_t)data[index] | ((uint32_t)data[index + 1U] << 8) |\n"
     "           ((uint32_t)data[index + 2U] << 16) | ((uint32_t)data[index + 3U] << 24);",
     "return ((uint32_t)data[index] << 24) | ((uint32_t)data[index + 1U] << 16) |\n"
     "           ((uint32_t)data[index + 2U] << 8) | (uint32_t)data[index + 3U];"),
    ("sector addressed capacity from the CSD", "mmc_setup.c",
     "    card->SectorCount = extCsd->SectorCount;",
     "    card->SectorCount = card->MMCRegisters.Csd.SectorCount;"),
    ("CSD capacity without C_SIZE + 1", "csd_layout.h",
     "(uint64_t)deviceSize + 1U,",
     "(uint64_t)deviceSize,"),
    ("year not corrected for the revision", "mmc_setup.c",
     "    MMCCidYearForRevision(&card->MMCRegisters.Cid, card->MMCRegisters.ExtCsd.Revision);\n",
     ""),
    ("eight lines without the host wiring", "mmc_setup.c",
     "if ((widths & SD_HOST_BUS_WIDTH_8) != 0 && limit == SDCardWidthLimitNone) {",
     "if (limit == SDCardWidthLimitNone) {"),
    ("four line limit ignored", "mmc_setup.c",
     "if ((widths & SD_HOST_BUS_WIDTH_8) != 0 && limit == SDCardWidthLimitNone) {",
     "if ((widths & SD_HOST_BUS_WIDTH_8) != 0 && limit != SDCardWidthLimitOneLine) {"),
    ("BUS_WIDTH value of four lines for eight", "mmc_setup.c",
     "width == SDBusWidth8 ? MMC_BUS_WIDTH_8 : MMC_BUS_WIDTH_4,",
     "MMC_BUS_WIDTH_4,"),
    ("no EXT_CSD comparison after the width switch", "mmc_setup.c",
     "if (!MMCExtCsdSameProperties(card->Setup.MMCFirstExtCsd, SDSetupControlData(card))) {",
     "if (false) {"),
    ("SEC_COUNT not compared", "mmc_registers.c",
     "    __EXT_CSD_SEC_COUNT,\n    __EXT_CSD_SEC_COUNT + 1U,\n",
     "    __EXT_CSD_SEC_COUNT + 1U,\n"),
    ("SWITCH_ERROR not in the card error mask", "mmc_commands.h",
     "                           MMC_R1_SWITCH_ERROR)",
     "                           0)"),
    ("SD bit 3 in the MMC card error mask", "mmc_commands.h",
     "MMC_R1_CC_ERROR | MMC_R1_ERROR | MMC_R1_CID_CSD_OVERWRITE |",
     "MMC_R1_CC_ERROR | MMC_R1_ERROR | MMC_R1_CID_CSD_OVERWRITE | 0x8U |"),
    ("state after a switch not checked", "setup.c",
     "    if (!SDCardReadyForData(result->Response[0])) {\n        return SDVerdictFail(OS_EPROTOCOL);\n    }\n",
     ""),
    ("52 MHz for a device with HS_26 only", "mmc_setup.c",
     "if ((card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS_52) != 0) {",
     "if ((card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS_52) != 0 || true) {"),
    ("high speed without the host timing bit", "setup.c",
     "return (card->Host->Limits.Timings & timingBit) != 0 &&",
     "return true &&"),
    ("high speed without DEVICE_TYPE", "mmc_setup.c",
     "(card->MMCRegisters.ExtCsd.DeviceType & (MMC_DEVICE_TYPE_HS_26 | MMC_DEVICE_TYPE_HS_52)) != 0;",
     "true;"),
    ("blocked timing ignored", "setup.c",
     "(card->Setup.Options.BlockedTimings & timingBit) == 0;",
     "true;"),
    ("MMC setup asks the shared check for default timing", "mmc_setup.c",
     "return SDSetupTimingAllowed(card, SDBusTimingHighSpeed) &&",
     "return SDSetupTimingAllowed(card, SDBusTimingDefault) &&"),
    ("failed timing not recorded", "setup.c",
     "    card->Setup.SwitchTiming = timing;",
     "    (void)timing;"),
    ("bus settings without the signaling voltage", "setup.c",
     "        .Signal = card->Signal",
     "        .Signal = SDBusSignal330"),
    ("setup starts at 3.3 V on a host that lists only 1.8 V", "setup.c",
     "    card->Signal = SDBusSignal180;\n",
     "    card->Signal = SDBusSignal330;\n"),
    ("default timing at 52 MHz", "mmc_setup.c",
     "        default:\n            return SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;",
     "        default:\n            return SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ;"),
    ("data clock limit of the options ignored", "setup.c",
     "    if (optionLimit != 0 && optionLimit < clockLimit) {",
     "    if (false) {"),
    ("partition access left as found", "mmc_setup.c",
     "return (card->MMCRegisters.ExtCsd.PartitionConfig & MMC_PARTITION_ACCESS_MASK) != 0;",
     "return (card->MMCRegisters.ExtCsd.PartitionConfig & 0U) != 0;"),
    ("partition switch clears the boot bits", "mmc_setup.c",
     "value = (uint8_t)(card->MMCRegisters.ExtCsd.PartitionConfig & ~MMC_PARTITION_ACCESS_MASK);",
     "value = 0;"),
    ("PARTITION_SWITCH_TIME ignored", "mmc_setup.c",
     "__SwitchTimeoutUs(card, card->MMCRegisters.ExtCsd.PartitionSwitchTimeMs, __PARTITION_SWITCH_MINIMUM_MS)",
     "__SwitchTimeoutUs(card, 0, __PARTITION_SWITCH_MINIMUM_MS)"),
    ("write cache left on", "mmc_setup.c",
     "return (card->MMCRegisters.ExtCsd.CacheControl & MMC_CACHE_CTRL_ON) != 0;",
     "return (card->MMCRegisters.ExtCsd.CacheControl & 0U) != 0;"),
    ("GENERIC_CMD6_TIME ignored", "mmc_setup.c",
     "uint32_t timeoutMs = card->MMCRegisters.ExtCsd.GenericSwitchTimeMs;",
     "uint32_t timeoutMs = card->MMCRegisters.ExtCsd.GenericSwitchTimeMs & 0U;"),
    ("no lower bound on the switch time", "mmc_setup.c",
     "    if (timeoutMs < __SWITCH_MINIMUM_MS) {",
     "    if (false) {"),
    ("width failure reported as a plain failure", "setup.c",
     "return SDCardSetupBusWidthFailed;",
     "return SDCardSetupFailed;"),
    ("speed failure reported as a plain failure", "setup.c",
     "return SDCardSetupTimingFailed;",
     "return SDCardSetupFailed;"),
    ("host chooses relative address 2", "mmc_setup.c",
     "#define __RELATIVE_ADDRESS 0x0001U",
     "#define __RELATIVE_ADDRESS 0x0002U"),
    ("CMD16 sent to a sector addressed device", "setup.c",
     "    if (card->Addressing == SDCardAddressingSectors) {\n        return SDStartSkip();\n    }\n"
     "    SDSetupPrepareCommand(card, request, SD_CMD_SET_BLOCKLEN",
     "    if (card->Addressing == SDCardAddressingSectors && false) {\n        return SDStartSkip();\n    }\n"
     "    SDSetupPrepareCommand(card, request, SD_CMD_SET_BLOCKLEN"),
    ("card kind not set", "mmc_setup.c",
     "        SDCardKindMmc,\n",
     "        SDCardKindSd,\n"),
    ("setup ignores where the sequence failed", "setup.c",
     "card->Setup.Sequence.Failure == SDSequenceFailureHost",
     "false"),
    ("power off in front of the MMC CMD0", "mmc_setup.c",
     "    oserr = SDSetupApplySetupBus(card);",
     "    (void)SDSetupSetBus(card, 0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff);\n"
     "    oserr = SDSetupApplySetupBus(card);"),
    ("power-up wait after the bus setup", "mmc_setup.c",
     "    oserr = SDSetupApplySetupBus(card);\n    if (oserr != OS_EOK) {\n        return SDStartFail(oserr);\n    }\n"
     "    return SDStartNoCommand();",
     "    oserr = SDSetupApplySetupBus(card);\n    if (oserr != OS_EOK) {\n        return SDStartFail(oserr);\n    }\n"
     "    return SDStartDelay(36185U);"),
    ("bus setup clock not taken from the host", "setup.c",
     "    card->ClockHz = selectedClockHz;\n",
     "    card->ClockHz = clockHz + (selectedClockHz & 0U);\n"),
    ("stopped host clock accepted", "setup.c",
     "if (clockHz != 0 && selectedClockHz == 0) {",
     "if (false) {"),
    ("bus settings name the wrong device kind", "setup.c",
     "? SDBusDeviceMmc : SDBusDeviceSd",
     "? SDBusDeviceSd : SDBusDeviceSd"),
    ("MMC setup on a card that SD setup did not find empty", "mmc_setup.c",
     "        (card->State != SDCardStateNoCard || card->Kind != SDCardKindSd)) {",
     "        false) {"),
    ("control buffer too small without its cause", "setup.c",
     "        ERROR(\"%s: the host's control buffer holds %llu bytes in its first segment, CMD%u needs %u\",",
     "        TRACE(\"%s: the host's control buffer holds %llu bytes in its first segment, CMD%u needs %u\","),
    ("HS200 without the 1.8 V DEVICE_TYPE bit", "mmc_setup.c",
     "if ((card->MMCRegisters.ExtCsd.DeviceType & MMC_DEVICE_TYPE_HS200_1_8V) == 0) {",
     "if (false) {"),
    ("HS200 DEVICE_TYPE bit of 1.2 V", "mmc_registers.h",
     "#define MMC_DEVICE_TYPE_HS200_1_8V   0x10U",
     "#define MMC_DEVICE_TYPE_HS200_1_8V   0x20U"),
    ("HS200 without the host timing bit or with it blocked", "mmc_setup.c",
     "if (!SDSetupTimingAllowed(card, SDBusTimingMmcHs200)) {",
     "if (false) {"),
    ("HS200 on one data line", "mmc_setup.c",
     "if (card->Width != SDBusWidth4 && card->Width != SDBusWidth8) {",
     "if (false) {"),
    ("HS200 on a bus that signals at 3.3 V", "mmc_setup.c",
     "    if (card->Width != SDBusWidth4 && card->Width != SDBusWidth8) {\n        return false;\n    }\n"
     "    return card->Signal == SDBusSignal180;",
     "    if (card->Width != SDBusWidth4 && card->Width != SDBusWidth8) {\n        return false;\n    }\n"
     "    return true;"),
    ("HS200 never chosen", "mmc_setup.c",
     "    if (__Hs200Allowed(card)) {",
     "    if (__Hs200Allowed(card) && false) {"),
    ("high speed rows run after HS200", "mmc_setup.c",
     "    if (__TargetTiming(card) != SDBusTimingHighSpeed) {\n        return SDStartSkip();\n    }\n"
     "    SDSetupBeginTimingPart(card, SDBusTimingHighSpeed);",
     "    if (!__HighSpeedAllowed(card)) {\n        return SDStartSkip();\n    }\n"
     "    SDSetupBeginTimingPart(card, SDBusTimingHighSpeed);"),
    ("HS_TIMING value of high speed for HS200", "mmc_setup.c",
     "value = (uint8_t)(MMC_HS_TIMING_HS200 | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));",
     "value = (uint8_t)(MMC_HS_TIMING_HIGH_SPEED | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));"),
    ("driver strength type 1 instead of 0", "mmc_commands.h",
     "#define MMC_DRIVER_STRENGTH_DEFAULT   0x0U",
     "#define MMC_DRIVER_STRENGTH_DEFAULT   0x1U"),
    ("HS200 part counted against high speed", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs200);",
     "    SDSetupBeginTimingPart(card, SDBusTimingHighSpeed);"),
    ("HS200 part not started", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs200);\n",
     ""),
    ("host follows HS200 at the setup clock", "mmc_setup.c",
     "clockHz = SDSetupDataClockLimit(card, __TimingClockHz(card, SDBusTimingHighSpeed));\n"
     "    oserr = SDSetupSetBus(card, clockHz, card->Width, SDBusTimingMmcHs200,",
     "clockHz = card->ClockHz;\n"
     "    oserr = SDSetupSetBus(card, clockHz, card->Width, SDBusTimingMmcHs200,"),
    ("data clock limit ignored while the host follows HS200", "mmc_setup.c",
     "clockHz = SDSetupDataClockLimit(card, __TimingClockHz(card, SDBusTimingHighSpeed));\n"
     "    oserr = SDSetupSetBus(card, clockHz, card->Width, SDBusTimingMmcHs200,",
     "clockHz = __TimingClockHz(card, SDBusTimingHighSpeed);\n"
     "    oserr = SDSetupSetBus(card, clockHz, card->Width, SDBusTimingMmcHs200,"),
    ("CMD13 before the host follows HS200", "mmc_setup.c",
     "    __StepHs200HostTiming,\n    __StepHs200Status,\n",
     "    __StepHs200Status,\n    __StepHs200HostTiming,\n"),
    ("HS200 data clock of high speed", "mmc_setup.c",
     "            return SD_CARD_MMC_HS200_CLOCK_HZ;",
     "            return SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ;"),
    ("tuning before the data clock", "mmc_setup.c",
     "    __StepDataClock,\n    __StepTuning,\n",
     "    __StepTuning,\n    __StepDataClock,\n"),
    ("tuning left out", "mmc_setup.c",
     "    if (!SDSetupTuningNeeded(card)) {\n        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);",
     "    if (true) {\n        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);"),
    ("tuning at high speed", "mmc_setup.c",
     "    if (!SDSetupTuningNeeded(card)) {\n        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);",
     "    if (card->Timing == SDBusTimingDefault) {\n        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);"),
    ("tuning sent as a read", "card.h",
     "    request->Direction = SDDataTuning;",
     "    request->Direction = SDDataRead;"),
    ("tuning block of four lines on eight", "card.h",
     "        if (card->Width == SDBusWidth8) {\n            request->BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;",
     "        if (false) {\n            request->BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;"),
    ("tuning with the wait of one tuning block", "card.h",
     "    request->DataTimeoutUs = SD_CARD_TUNING_TIMEOUT_US;",
     "    request->DataTimeoutUs = SD_CARD_TUNING_BLOCK_WAIT_US;"),
    ("failed tuning accepted", "mmc_setup.c",
     "    if (result->Status != OS_EOK) {\n        return SDVerdictFail(result->Status);\n    }\n"
     "    TRACE(\"MMC: the host has tuned",
     "    (void)result;\n    TRACE(\"MMC: the host has tuned"),
    ("tuning judged by the response the host does not deliver", "mmc_setup.c",
     "    if (result->Status != OS_EOK) {\n        return SDVerdictFail(result->Status);\n    }\n"
     "    TRACE(\"MMC: the host has tuned",
     "    if (SDResultR1Status(result) != OS_EOK) {\n        return SDVerdictFail(SDResultR1Status(result));\n    }\n"
     "    TRACE(\"MMC: the host has tuned"),
    ("any error of the HS200 CMD13 passes", "mmc_setup.c",
     "if (result->Status == OS_EDEVFAULT && result->TransportErrors == SD_TRANSPORT_COMMAND_CRC) {",
     "if (result->Status != OS_EOK) {"),
    ("a CRC error of the HS200 CMD13 fails", "mmc_setup.c",
     "if (result->Status == OS_EDEVFAULT && result->TransportErrors == SD_TRANSPORT_COMMAND_CRC) {",
     "if (false) {"),
    ("a CRC error with other errors of the HS200 CMD13 passes", "mmc_setup.c",
     "if (result->Status == OS_EDEVFAULT && result->TransportErrors == SD_TRANSPORT_COMMAND_CRC) {",
     "if (result->Status == OS_EDEVFAULT && (result->TransportErrors & SD_TRANSPORT_COMMAND_CRC) != 0) {"),
    ("second CMD13 at HS200", "mmc_setup.c",
     "    if (card->Timing == SDBusTimingMmcHs200 || card->Timing == SDBusTimingMmcHs400Es) {",
     "    if (card->Timing == SDBusTimingMmcHs400Es) {"),
    ("final CMD13 skipped at high speed too", "mmc_setup.c",
     "    if (card->Timing == SDBusTimingMmcHs200 || card->Timing == SDBusTimingMmcHs400Es) {",
     "    if (card->Timing != SDBusTimingDefault) {"),
    ("tuning limit of one tuning block", "card.h",
     "#define SD_CARD_TUNING_TIMEOUT_US       (SD_CARD_TUNING_COMMANDS_MAXIMUM * SD_CARD_TUNING_BLOCK_WAIT_US)",
     "#define SD_CARD_TUNING_TIMEOUT_US       (SD_CARD_TUNING_BLOCK_WAIT_US + (SD_CARD_TUNING_COMMANDS_MAXIMUM & 0U))"),
    ("HS200 named high speed in the log", "card.h",
     "            return \"HS200\";",
     "            return \"high speed\";"),
    ("HS400 DEVICE_TYPE bit of 1.2 V", "mmc_registers.h",
     "#define MMC_DEVICE_TYPE_HS400_1_8V   0x40U",
     "#define MMC_DEVICE_TYPE_HS400_1_8V   0x80U"),
    ("STROBE_SUPPORT read from HS_TIMING", "mmc_registers.c",
     "#define __EXT_CSD_STROBE_SUPPORT        184U",
     "#define __EXT_CSD_STROBE_SUPPORT        185U"),
    ("STROBE_SUPPORT read before revision 8", "mmc_registers.c",
     "    if (extCsd.Revision >= MMC_EXT_CSD_REVISION_STROBE) {",
     "    if (true) {"),
    ("STROBE_SUPPORT never read", "mmc_registers.c",
     "        extCsd.StrobeSupport = data[__EXT_CSD_STROBE_SUPPORT];\n",
     ""),
    ("HS400ES without the HS400 DEVICE_TYPE bit", "mmc_setup.c",
     "if ((extCsd->DeviceType & MMC_DEVICE_TYPE_HS400_1_8V) == 0) {",
     "if (false) {"),
    ("HS400ES without STROBE_SUPPORT", "mmc_setup.c",
     "if (extCsd->StrobeSupport == 0) {",
     "if (false) {"),
    ("HS400ES without the host timing bit or with it blocked", "mmc_setup.c",
     "if (!SDSetupTimingAllowed(card, SDBusTimingMmcHs400Es)) {",
     "if (false) {"),
    ("HS400ES on four data lines", "mmc_setup.c",
     "    if (card->Width != SDBusWidth8) {",
     "    if (card->Width == SDBusWidth1) {"),
    ("HS400ES on a bus that signals at 3.3 V", "mmc_setup.c",
     "    if (card->Width != SDBusWidth8) {\n        return false;\n    }\n"
     "    return card->Signal == SDBusSignal180;",
     "    if (card->Width != SDBusWidth8) {\n        return false;\n    }\n"
     "    return true;"),
    ("HS400ES never chosen", "mmc_setup.c",
     "    if (__Hs400EsAllowed(card)) {",
     "    if (__Hs400EsAllowed(card) && false) {"),
    ("HS200 chosen before HS400ES", "mmc_setup.c",
     "    if (__Hs400EsAllowed(card)) {\n        return SDBusTimingMmcHs400Es;\n    }\n"
     "    if (__Hs200Allowed(card)) {\n        return SDBusTimingMmcHs200;\n    }\n",
     "    if (__Hs200Allowed(card)) {\n        return SDBusTimingMmcHs200;\n    }\n"
     "    if (__Hs400EsAllowed(card)) {\n        return SDBusTimingMmcHs400Es;\n    }\n"),
    ("HS400ES part counted against HS200", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs200);"),
    ("HS400ES part not started", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);\n",
     ""),
    ("HS400ES goes straight to HS400 without high speed first", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);\n"
     "    __PrepareSwitch(card, request, MMC_EXT_CSD_HS_TIMING, MMC_HS_TIMING_HIGH_SPEED,",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);\n"
     "    __PrepareSwitch(card, request, MMC_EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS400,"),
    ("host follows high speed for HS400 at the setup clock", "mmc_setup.c",
     "    clockHz = SDSetupDataClockLimit(\n        card,\n"
     "        __TimingClockHz(card, SDBusTimingHighSpeed)\n    );\n"
     "    oserr = SDSetupSetBus(\n        card,\n        clockHz,\n        card->Width,\n"
     "        SDBusTimingHighSpeed,",
     "    clockHz = card->ClockHz;\n"
     "    oserr = SDSetupSetBus(\n        card,\n        clockHz,\n        card->Width,\n"
     "        SDBusTimingHighSpeed,"),
    ("data clock limit ignored while the host follows high speed for HS400", "mmc_setup.c",
     "    clockHz = SDSetupDataClockLimit(\n        card,\n"
     "        __TimingClockHz(card, SDBusTimingHighSpeed)\n    );\n"
     "    oserr = SDSetupSetBus(\n        card,\n        clockHz,\n        card->Width,\n"
     "        SDBusTimingHighSpeed,",
     "    clockHz = __TimingClockHz(card, SDBusTimingHighSpeed);\n"
     "    oserr = SDSetupSetBus(\n        card,\n        clockHz,\n        card->Width,\n"
     "        SDBusTimingHighSpeed,"),
    ("CMD13 before the host follows high speed for HS400", "mmc_setup.c",
     "    __StepHs400EsHighSpeedHost,\n    __StepHs400EsHighSpeedStatus,\n",
     "    __StepHs400EsHighSpeedStatus,\n    __StepHs400EsHighSpeedHost,\n"),
    ("BUS_WIDTH without the strobe bit", "mmc_setup.c",
     "        MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_STROBE,",
     "        MMC_BUS_WIDTH_8_DDR,"),
    ("BUS_WIDTH at single data rate for HS400", "mmc_setup.c",
     "        MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_STROBE,",
     "        MMC_BUS_WIDTH_8 | MMC_BUS_WIDTH_STROBE,"),
    ("strobe bit 6 instead of 7", "mmc_commands.h",
     "#define MMC_BUS_WIDTH_STROBE          0x80U",
     "#define MMC_BUS_WIDTH_STROBE          0x40U"),
    ("CMD13 after BUS_WIDTH for HS400 left out", "mmc_setup.c",
     "\"CMD13 after BUS_WIDTH for HS400\",       __Hs400EsStatusStart,",
     "\"CMD13 after BUS_WIDTH for HS400\",       __Hs200StatusStart,"),
    ("HS400 switch before BUS_WIDTH", "mmc_setup.c",
     "    __StepHs400EsBusWidth,\n    __StepHs400EsBusWidthStatus,\n    __StepHs400EsSwitch,\n",
     "    __StepHs400EsSwitch,\n    __StepHs400EsBusWidth,\n    __StepHs400EsBusWidthStatus,\n"),
    ("HS_TIMING value of HS200 for HS400", "mmc_setup.c",
     "value = (uint8_t)(MMC_HS_TIMING_HS400 | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));",
     "value = (uint8_t)(MMC_HS_TIMING_HS200 | (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT));"),
    ("HS400 HS_TIMING value 4", "mmc_commands.h",
     "#define MMC_HS_TIMING_HS400           0x3U",
     "#define MMC_HS_TIMING_HS400           0x4U"),
    ("CMD13 before the host follows HS400", "mmc_setup.c",
     "    __StepHs400EsHostTiming,\n    __StepHs400EsStatus,\n",
     "    __StepHs400EsStatus,\n    __StepHs400EsHostTiming,\n"),
    ("host stays at high speed timing for HS400", "mmc_setup.c",
     "        card->ClockHz,\n        card->Width,\n        SDBusTimingMmcHs400Es,\n",
     "        card->ClockHz,\n        card->Width,\n        SDBusTimingHighSpeed,\n"),
    ("host follows HS400 at 200 MHz before the last CMD13", "mmc_setup.c",
     "        card->ClockHz,\n        card->Width,\n        SDBusTimingMmcHs400Es,\n",
     "        SDSetupDataClockLimit(card, SD_CARD_MMC_HS400_ES_CLOCK_HZ),\n        card->Width,\n"
     "        SDBusTimingMmcHs400Es,\n"),
    ("last CMD13 of HS400 left out", "mmc_setup.c",
     "\"CMD13 after HS_TIMING to HS400\",        __Hs400EsStatusStart,",
     "\"CMD13 after HS_TIMING to HS400\",        __Hs200StatusStart,"),
    ("a CRC error of the first HS400 CMD13 passes", "mmc_setup.c",
     "__Hs400EsStatusStart,          SDSetupStatusFinish },\n"
     "    [__StepHs400EsBusWidth]",
     "__Hs400EsStatusStart,          __Hs200StatusFinish },\n"
     "    [__StepHs400EsBusWidth]"),
    ("a CRC error of the second HS400 CMD13 passes", "mmc_setup.c",
     "__Hs400EsStatusStart,          SDSetupStatusFinish },\n"
     "    [__StepHs400EsSwitch]",
     "__Hs400EsStatusStart,          __Hs200StatusFinish },\n"
     "    [__StepHs400EsSwitch]"),
    ("a CRC error of the last HS400 CMD13 passes", "mmc_setup.c",
     "__Hs400EsStatusStart,          SDSetupStatusFinish },\n"
     "    [__StepHs200Switch]",
     "__Hs400EsStatusStart,          __Hs200StatusFinish },\n"
     "    [__StepHs200Switch]"),
    ("HS400ES data clock of high speed", "mmc_setup.c",
     "            return SD_CARD_MMC_HS400_ES_CLOCK_HZ;",
     "            return SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ;"),
    ("HS400ES clock of 100 MHz", "card.h",
     "#define SD_CARD_MMC_HS400_ES_CLOCK_HZ      200000000U",
     "#define SD_CARD_MMC_HS400_ES_CLOCK_HZ      100000000U"),
    ("tuning at HS400ES", "mmc_setup.c",
     "    if (!SDSetupTuningNeeded(card)) {\n        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);",
     "    if (!SDSetupTuningNeeded(card) && card->Timing != SDBusTimingMmcHs400Es) {\n"
     "        return SDStartSkip();\n    }\n\n"
     "    SDCardPrepareTuning(card, request);"),
    ("tuning at every timing the host lists", "setup.c",
     "    return (card->Host->Limits.TuningTimings & SDBusTimingBit(card->Timing)) != 0;",
     "    return (card->Host->Limits.Timings & SDBusTimingBit(card->Timing)) != 0;"),
    ("HS400ES named HS200 in the log", "card.h",
     "            return \"HS400 with enhanced strobe\";",
     "            return \"HS200\";"),
    ("MMC setup tuning leaves no tuning result", "mmc_setup.c",
     "    card->Tuning = SDCardTuningTuned;\n    return SDVerdictNext();",
     "    (void)card;\n    return SDVerdictNext();"),
    ("MMC tuning request of an SD card", "card.h",
     "    if (card->Kind == SDCardKindMmc) {\n        request->Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;",
     "    if (card->Kind == SDCardKindSd) {\n        request->Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;"),
)


def host_flags():
    # The production sources log through OSSysLogWrite and read the control
    # buffer through DMABufferData and DMABufferSegments, which the test
    # defines.
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING", "-D__TRACE",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libddk/sd/include", "librt/libddk/sd", "testing/include", "librt/libos/include", "librt/libddk/system/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags()
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(SD_DIRECTORY / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "librt/libddk/sd/include", "librt/libddk/sd", "librt/libc/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(SD_DIRECTORY / source),
                           "-o", str(output / (source + ".o"))], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(SD_DIRECTORY / header) + '"\n')
            subprocess.run(target_flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("MMC production compilation:", arch, "passed", flush=True)


def run_test(flags, source_directory, binary, environment):
    test_source = str(ROOT / "testing/sd_mmc_test.c")
    sources = [str(source_directory / source) for source in SOURCES]
    # The test includes the headers from the directory it runs against, so a
    # mutated header reaches the test as it reaches the sources.
    include = ["-I" + str(source_directory / "include"), "-I" + str(source_directory)]
    subprocess.run(flags[:1] + include + flags[1:] + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sd-mmc-") as directory:
        output = Path(directory)
        binary = output / "sd_mmc"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, SD_DIRECTORY, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("MMC test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        # The mutant directory is named sd inside its own parent, so the
        # test's "sd/..." includes resolve to the mutant headers.
        mutant_directory = output / "mutant" / "sd"
        for name, file_name, before, after in MUTATIONS:
            if mutant_directory.exists():
                shutil.rmtree(mutant_directory)
            shutil.copytree(SD_DIRECTORY, mutant_directory)
            target = mutant_directory / ("include/ddk/sd/" + file_name if file_name in PUBLIC_HEADERS else file_name)
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            completed = run_test(flags, mutant_directory, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("MMC mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
