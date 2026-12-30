"""Check the SD card layer: register decoding, the step sequence runner and card setup."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "librt/libddk/sd"
SOURCES = ("sequence.c", "sd_registers.c", "mmc_registers.c", "setup.c", "sd_setup.c")
HEADERS = ("include/ddk/sd/sd_commands.h", "include/ddk/sd/host.h", "csd_layout.h",
           "include/ddk/sd/sd_registers.h", "include/ddk/sd/sequence.h", "include/ddk/sd/card.h",
           "sd_setup.h", "setup.h")
PUBLIC_HEADERS = ("card.h", "disks.h", "firmware.h", "host.h", "mmc_commands.h", "mmc_registers.h",
                  "sd_commands.h", "sd_registers.h", "sectors.h", "sequence.h", "slot.h", "storage.h", "teardown.h")

# Each mutation must make an assertion in sd_card_test.c fail. The whole sd
# directory is copied and the named file is changed in the copy.
MUTATIONS = (
    ("repeat ACMD41 without CMD55 in front", "sd_setup.c",
     "return SDSetupRetryOperatingCondition(card, __StepAppCommand);",
     "return SDSetupRetryOperatingCondition(card, __StepOperatingCondition);"),
    ("set HCS after a CMD8 timeout", "sd_setup.c",
     "highCapacity = card->Setup.InterfaceConditionAnswered;",
     "highCapacity = true;"),
    ("compute version 2 capacity as C_SIZE * 1024", "sd_registers.c",
     "(uint64_t)csd->DeviceSize + 1U,\n        __CSD2_SECTORS_PER_UNIT",
     "(uint64_t)csd->DeviceSize,\n        __CSD2_SECTORS_PER_UNIT"),
    ("call the done callback twice", "sequence.c",
     "    done(context, status);\n",
     "    done(context, status);\n    done(context, status);\n"),
    ("failed command logged without the command and its result", "sequence.c",
     "        case SDVerdictKindFail:\n            __FailCommand(sequence, verdict.Status);",
     "        case SDVerdictKindFail:\n            (void)__FailCommand;\n            __Fail(sequence, verdict.Status);"),
    ("treat every CMD8 timeout as a legacy card", "host.h",
     "result->TransportErrors == SD_TRANSPORT_COMMAND_TIMEOUT;",
     "(result->TransportErrors & SD_TRANSPORT_COMMAND_TIMEOUT) != 0;"),
    ("failed host step reported as a failed card command", "sequence.c",
     "    ERROR(\"%s: step %s failed: %u\", sequence->Name, __CurrentStepName(sequence), status);\n"
     "    __EndFailed(sequence, SDSequenceFailureHost, status);",
     "    ERROR(\"%s: step %s failed: %u\", sequence->Name, __CurrentStepName(sequence), status);\n"
     "    __EndFailed(sequence, SDSequenceFailureCommand, status);"),
    ("step table error reported as a failed card command", "sequence.c",
     "    __EndFailed(sequence, SDSequenceFailureHost, OS_EINVALPARAMS);",
     "    __EndFailed(sequence, SDSequenceFailureCommand, OS_EINVALPARAMS);"),
    ("a failed step reported as success", "sequence.c",
     "    __End(sequence, status == OS_EOK ? OS_EUNKNOWN : status);",
     "    __End(sequence, status);"),
    ("request without stop proof reported with a made-up status", "sequence.c",
     "    __EndFailed(sequence, SDSequenceFailureNoStopProof, result->Status);",
     "    __EndFailed(sequence, SDSequenceFailureNoStopProof, OS_EINPROGRESS);"),
    ("failed command logged without its response", "sequence.c",
     "\"card errors 0x%08x, response 0x%08x\",",
     "\"card errors 0x%08x, answer 0x%08x\","),
    ("cancel waits for a delay the host no longer holds", "sequence.c",
     "    if (oserr != OS_EOK && oserr != OS_ENOENT) {\n        ERROR(\"%s: removing the delay",
     "    if (oserr != OS_EOK) {\n        ERROR(\"%s: removing the delay"),
    ("cancel waits for a request the host no longer holds", "sequence.c",
     "    if (oserr != OS_ENOENT) {\n        ERROR(\"%s: stopping the request",
     "    if (oserr != OS_EUNKNOWN) {\n        return OS_EOK;\n    }\n    if (oserr != OS_ENOENT) {\n"
     "        ERROR(\"%s: stopping the request"),
    ("cancel hides the host's error", "sequence.c",
     "        sequence->State = SDSequenceStateDelayStopping;\n        return oserr;",
     "        sequence->State = SDSequenceStateDelayStopping;\n        return OS_EOK;"),
    ("setup without stop proof reported as a plain failure", "setup.c",
     "        result = SDCardSetupNoStopProof;",
     "        result = SDCardSetupFailed;"),
    ("control buffer refusal without its cause", "setup.c",
     "        ERROR(\"%s: CMD%u needs the host's control buffer, and the host has none\", SDCardLogName(card), opcode);\n",
     ""),
    ("setup ignores where the sequence failed", "setup.c",
     "card->Setup.Sequence.Failure == SDSequenceFailureHost",
     "false"),
    ("ACMD6 asks for one data line", "sd_setup.c",
     "SD_ACMD_SET_BUS_WIDTH, SD_BUS_WIDTH_ARGUMENT_4,",
     "SD_ACMD_SET_BUS_WIDTH, SD_BUS_WIDTH_ARGUMENT_1,"),
    ("host switched to four lines before the card", "sd_setup.c",
     "{ \"ACMD6 SET_BUS_WIDTH\",      __BusWidthStart,           __BusWidthFinish },\n"
     "    [__StepHostBusWidth]       = { \"host bus width\",           __HostBusWidthStart,       NULL },",
     "{ \"ACMD6 SET_BUS_WIDTH\",      __HostBusWidthStart,       NULL },\n"
     "    [__StepHostBusWidth]       = { \"host bus width\",           __BusWidthStart,           __BusWidthFinish },"),
    ("four lines without checking the host wiring", "sd_setup.c",
     "(card->Host->Limits.BusWidths & SD_HOST_BUS_WIDTH_4) != 0 &&",
     "true &&"),
    ("four lines without checking the SCR", "sd_setup.c",
     "(card->SDRegisters.Scr.BusWidths & SD_SCR_BUS_WIDTH_4) != 0 &&",
     "true &&"),
    ("width limit ignored", "sd_setup.c",
     "card->Setup.Options.WidthLimit != SDCardWidthLimitOneLine;",
     "true;"),
    ("SD status width not checked", "sd_setup.c",
     "if (status.BusWidth != SD_SSR_BUS_WIDTH_4) {",
     "if (false) {"),
    ("refused ACMD6 fails setup", "sd_setup.c",
     "return __KeepOneLine(card, \"ACMD6\", result);",
     "return ((void)card, SDVerdictFail(oserr));"),
    ("refused width still counted against the width", "sd_setup.c",
     "    card->Setup.Part = __BasePart(card);\n    return SDVerdictGoTo(__StepSwitchCheck, 0);",
     "    (void)card;\n    return SDVerdictGoTo(__StepSwitchCheck, 0);"),
    ("high speed without the host timing bit", "setup.c",
     "return (card->Host->Limits.Timings & timingBit) != 0 &&",
     "return true &&"),
    ("high speed without checking the SCR version", "sd_setup.c",
     "if (card->SDRegisters.Scr.SpecVersion < SD_SCR_SPEC_VERSION_1_10 ||",
     "if (false ||"),
    ("high speed without command class 10", "sd_setup.c",
     "(card->SDRegisters.Csd.CommandClasses & SD_CSD_CLASS_SWITCH) == 0) {",
     "false) {"),
    ("blocked timing ignored", "setup.c",
     "(card->Setup.Options.BlockedTimings & timingBit) == 0;",
     "true;"),
    ("any blocked bit blocks every timing", "setup.c",
     "(card->Setup.Options.BlockedTimings & timingBit) == 0;",
     "card->Setup.Options.BlockedTimings == 0;"),
    ("SD setup asks the shared check for default timing", "sd_setup.c",
     "        if (SDSetupTimingAllowed(card, choices[i])) {\n            return choices[i];",
     "        if (SDSetupTimingAllowed(card, SDBusTimingDefault)) {\n            return choices[i];"),
    ("failed timing not recorded", "setup.c",
     "    card->Setup.SwitchTiming = timing;",
     "    (void)timing;"),
    ("bus settings without the signaling voltage", "setup.c",
     "        .Signal = card->Signal",
     "        .Signal = SDBusSignal330"),
    ("setup starts at 1.8 V on a host that lists 3.3 V", "setup.c",
     "        card->Signal = SDBusSignal330;",
     "        card->Signal = SDBusSignal180;"),
    ("switch mode instead of check mode", "sd_setup.c",
     "SDSwitchGroup1Argument(SD_SWITCH_MODE_CHECK, __SwitchFunction(wanted))",
     "SDSwitchGroup1Argument(SD_SWITCH_MODE_SWITCH, __SwitchFunction(wanted))"),
    ("check mode support bits not read", "sd_setup.c",
     "if ((status->Group1Support & (1U << function)) == 0) {",
     "if (false) {"),
    ("switch error value fails setup", "sd_setup.c",
     "if (status.Group1Selection == SD_SWITCH_FUNCTION_ERROR) {",
     "if (false) {"),
    ("host timing before the card switched", "sd_setup.c",
     "{ \"CMD6 SWITCH_FUNC switch\",  __SwitchStart,             __SwitchFinish },\n"
     "    [__StepSwitchWait]         = { \"switch wait\",              __SwitchWaitStart,         NULL },\n"
     "    [__StepHostTiming]         = { \"host timing\",              __HostTimingStart,         NULL },",
     "{ \"CMD6 SWITCH_FUNC switch\",  __HostTimingStart,         NULL },\n"
     "    [__StepSwitchWait]         = { \"switch wait\",              __SwitchWaitStart,         NULL },\n"
     "    [__StepHostTiming]         = { \"host timing\",              __SwitchStart,             __SwitchFinish },"),
    ("no wait after the switch", "sd_setup.c",
     "return SDStartDelay(__ClockCyclesUs(__SWITCH_CLOCKS, card->ClockHz));",
     "return SDStartSkip();"),
    ("high speed keeps the default speed clock", "sd_setup.c",
     "            return SD_CARD_HIGH_SPEED_CLOCK_HZ;",
     "            return SD_CARD_DEFAULT_SPEED_CLOCK_HZ;"),
    ("default speed after high speed counted as plain failure", "sd_setup.c",
     "card->Setup.Part = card->Width == SDBusWidth4 ? SDCardSetupPartBusWidth : __BasePart(card);",
     "card->Setup.Part = __BasePart(card);"),
    ("width failure reported as a plain failure", "setup.c",
     "return SDCardSetupBusWidthFailed;",
     "return SDCardSetupFailed;"),
    ("speed failure reported as a plain failure", "setup.c",
     "return SDCardSetupTimingFailed;",
     "return SDCardSetupFailed;"),
    ("SD status width read from the wrong bits", "sd_registers.c",
     "#define __SD_SSR_BUS_WIDTH_START    510U",
     "#define __SD_SSR_BUS_WIDTH_START    508U"),
    ("switch status selection read from group 2", "sd_registers.c",
     "#define __SWITCH_GROUP1_SELECTED_START 376U",
     "#define __SWITCH_GROUP1_SELECTED_START 380U"),
    ("switch status accepts any version", "sd_registers.c",
     "    if (status.StructureVersion != SD_SWITCH_STATUS_VERSION_0 &&\n"
     "        status.StructureVersion != SD_SWITCH_STATUS_VERSION_1) {",
     "    if (false) {"),
    ("CMD6 argument changes group 2", "sd_commands.h",
     "return mode | (SD_SWITCH_KEEP_ALL & ~SD_SWITCH_GROUP_1_MASK) | (function & SD_SWITCH_GROUP_1_MASK);",
     "return mode | (0x00FFFF0FU & ~SD_SWITCH_GROUP_1_MASK) | (function & SD_SWITCH_GROUP_1_MASK);"),
    ("stopped host clock accepted", "setup.c",
     "if (clockHz != 0 && selectedClockHz == 0) {",
     "if (false) {"),
    ("bus settings name the wrong device kind", "setup.c",
     "? SDBusDeviceMmc : SDBusDeviceSd",
     "? SDBusDeviceMmc : SDBusDeviceMmc"),
    # Runner: a check that found the card in the wrong state.
    ("failed check reported as a host failure", "sequence.c",
     "    __EndFailed(sequence, SDSequenceFailureCommand, status);\n}\n\n// Ends the sequence after a request that",
     "    __EndFailed(sequence, SDSequenceFailureHost, status);\n}\n\n// Ends the sequence after a request that"),
    ("failed check handled as a host start failure", "sequence.c",
     "            case SDStartKindCheckFailed:\n                __FailCheck(sequence, start.Status);",
     "            case SDStartKindCheckFailed:\n                (void)__FailCheck;\n                __Fail(sequence, start.Status);"),
    ("failed check runs the next step", "sequence.c",
     "            case SDStartKindCheckFailed:\n                __FailCheck(sequence, start.Status);\n                return;",
     "            case SDStartKindCheckFailed:\n                (void)__FailCheck;\n                index++;\n                continue;"),
    # SD UHS-I: when ACMD41 asks for 1.8 V.
    ("S18R never sent", "sd_setup.c",
     "SDOpCondArgument(voltages, highCapacity, __SignalSwitchAllowed(card))",
     "SDOpCondArgument(voltages, highCapacity, false)"),
    ("S18R on a host with one voltage", "sd_setup.c",
     "    if ((limits->SignalVoltages & bothVoltages) != bothVoltages) {",
     "    if ((limits->SignalVoltages & bothVoltages) == 0) {"),
    ("S18R without a CMD8 answer", "sd_setup.c",
     "    if (!card->Setup.InterfaceConditionAnswered) {\n        return false;",
     "    if (false) {\n        return false;"),
    ("S18R on a slot wired for one line", "sd_setup.c",
     "    if ((limits->BusWidths & SD_HOST_BUS_WIDTH_4) == 0 ||",
     "    if (false ||"),
    ("S18R with the width limited to one line", "sd_setup.c",
     "        card->Setup.Options.WidthLimit == SDCardWidthLimitOneLine) {",
     "        false) {"),
    ("S18R for SDR25", "sd_setup.c",
     "    return SDSetupTimingAllowed(card, SDBusTimingSdSdr50) ||",
     "    return SDSetupTimingAllowed(card, SDBusTimingSdSdr25) ||"),
    ("no S18R for DDR50 alone", "sd_setup.c",
     "           SDSetupTimingAllowed(card, SDBusTimingSdDdr50) ||",
     "           false ||"),
    ("no S18R for SDR104 alone", "sd_setup.c",
     "           SDSetupTimingAllowed(card, SDBusTimingSdSdr104);",
     "           false;"),
    ("switch without S18A", "sd_setup.c",
     "    if (__SignalSwitchAllowed(card) && (ocr & SD_OCR_S18A) != 0) {",
     "    if (__SignalSwitchAllowed(card)) {"),
    ("switch only with CCS", "sd_setup.c",
     "    if (__SignalSwitchAllowed(card) && (ocr & SD_OCR_S18A) != 0) {",
     "    if (__SignalSwitchAllowed(card) && (ocr & SD_OCR_S18A) != 0 && (ocr & SD_OCR_CCS) != 0) {"),
    ("S18A bit read from the wrong place", "sd_commands.h",
     "#define SD_OCR_S18A         (1U << 24)",
     "#define SD_OCR_S18A         (1U << 25)"),
    # SD UHS-I: the switch rows.
    ("no wait after CMD11", "sd_setup.c",
     "    return SDVerdictGoTo(__StepLinesLow, __VOLTAGE_SWITCH_LOW_WAIT_US);",
     "    return SDVerdictNext();"),
    ("DAT0 not checked after CMD11", "sd_setup.c",
     "    if ((lines & SD_DATA_LINE_DAT0) != 0) {",
     "    if (false) {"),
    ("DAT0 not checked at 1.8 V", "sd_setup.c",
     "    if ((lines & SD_DATA_LINE_DAT0) == 0) {",
     "    if (false) {"),
    ("DAT0 low after CMD11 counted as a host failure", "sd_setup.c",
     "did not start the switch to 1.8 V\", lines);\n        return SDStartCheckFailed(OS_EPROTOCOL);",
     "did not start the switch to 1.8 V\", lines);\n        return SDStartFail(OS_EPROTOCOL);"),
    ("DAT0 high at 1.8 V counted as a host failure", "sd_setup.c",
     "the switch to 1.8 V failed\", lines);\n        return SDStartCheckFailed(OS_EPROTOCOL);",
     "the switch to 1.8 V failed\", lines);\n        return SDStartFail(OS_EPROTOCOL);"),
    ("clock runs during the voltage switch", "sd_setup.c",
     "    oserr = SDSetupSetBus(card, 0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);",
     "    oserr = SDSetupSetBus(card, card->ClockHz, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);"),
    ("clock stopped for 5 ms only", "sd_setup.c",
     "#define __VOLTAGE_SWITCH_CLOCK_OFF_US  10000U",
     "#define __VOLTAGE_SWITCH_CLOCK_OFF_US  5000U"),
    ("no wait before the DAT0 high check", "sd_setup.c",
     "    return SDStartDelay(__VOLTAGE_SWITCH_HIGH_WAIT_US);",
     "    return SDStartNoCommand();"),
    ("host lines left at 3.3 V", "sd_setup.c",
     "    card->Signal = SDBusSignal180;\n",
     ""),
    ("clock at 1.8 V restarted at the data rate", "sd_setup.c",
     "    clockHz = SDSetupClockLimit(card);\n",
     "    clockHz = SD_CARD_DEFAULT_SPEED_CLOCK_HZ;\n"),
    ("CMD11 not counted against the switch", "sd_setup.c",
     "    card->Setup.Part = SDCardSetupPartSignal;\n",
     ""),
    ("failures at 1.8 V before the width counted as plain failures", "sd_setup.c",
     "    if (__SwitchedTo180(card)) {\n        return SDCardSetupPartSignal;",
     "    if (__SwitchedTo180(card) && false) {\n        return SDCardSetupPartSignal;"),
    ("signal failure reported as a plain failure", "setup.c",
     "            return SDCardSetupSignalFailed;",
     "            return SDCardSetupFailed;"),
    # SD UHS-I: the timing choice.
    ("UHS timing on one data line", "sd_setup.c",
     "    if (card->Width != SDBusWidth4) {\n        return NULL;",
     "    if (false) {\n        return NULL;"),
    ("SDR50 tried before DDR50", "sd_setup.c",
     "    SDBusTimingSdDdr50,\n    SDBusTimingSdSdr50,\n",
     "    SDBusTimingSdSdr50,\n    SDBusTimingSdDdr50,\n"),
    ("SDR104 switched as DDR50", "sd_setup.c",
     "            return SD_SWITCH_ACCESS_SDR104;",
     "            return SD_SWITCH_ACCESS_DDR50;"),
    ("SDR12 switched as SDR25", "sd_setup.c",
     "            return SD_SWITCH_ACCESS_SDR12;",
     "            return SD_SWITCH_ACCESS_SDR25;"),
    ("check mode selection ignored", "sd_setup.c",
     "        if (choices[i] == wanted && status->Group1Selection != function) {",
     "        if (choices[i] == wanted && false) {"),
    ("switch mode asks for the wanted timing", "sd_setup.c",
     "__SwitchFunction(card->Setup.SwitchTiming)",
     "__SwitchFunction(__WantedTiming(card))"),
    ("chosen timing not recorded after check mode", "sd_setup.c",
     "    SDSetupBeginTimingPart(card, offered);\n",
     "    (void)offered;\n"),
    ("SDR104 at the SDR50 clock", "sd_setup.c",
     "            return SD_CARD_UHS_SDR104_CLOCK_HZ;",
     "            return SD_CARD_UHS_SDR50_CLOCK_HZ;"),
    ("SDR50 at the DDR50 clock", "sd_setup.c",
     "            return SD_CARD_UHS_SDR50_CLOCK_HZ;",
     "            return SD_CARD_UHS_DDR50_CLOCK_HZ;"),
    ("DDR50 at the SDR50 clock", "sd_setup.c",
     "            return SD_CARD_UHS_DDR50_CLOCK_HZ;",
     "            return SD_CARD_UHS_SDR50_CLOCK_HZ;"),
    ("SDR12 at the high speed clock", "sd_setup.c",
     "            return SD_CARD_UHS_SDR12_CLOCK_HZ;",
     "            return SD_CARD_HIGH_SPEED_CLOCK_HZ;"),
    # SD UHS-I: tuning.
    ("tuning left out", "sd_setup.c",
     "    if (!SDSetupTuningNeeded(card)) {\n        return SDStartSkip();\n    }\n\n    SDCardPrepareTuning(card, request);",
     "    if (true) {\n        return SDStartSkip();\n    }\n\n    SDCardPrepareTuning(card, request);"),
    ("tuning at every timing faster than default", "sd_setup.c",
     "    if (!SDSetupTuningNeeded(card)) {\n        return SDStartSkip();\n    }\n\n    SDCardPrepareTuning(card, request);",
     "    if (card->Timing == SDBusTimingDefault) {\n        return SDStartSkip();\n    }\n\n    SDCardPrepareTuning(card, request);"),
    ("tuning at every timing the host lists", "setup.c",
     "    return (card->Host->Limits.TuningTimings & SDBusTimingBit(card->Timing)) != 0;",
     "    return (card->Host->Limits.Timings & SDBusTimingBit(card->Timing)) != 0;"),
    ("tuning before the data clock", "sd_setup.c",
     "    __StepDataClock,\n    __StepTuning,\n",
     "    __StepTuning,\n    __StepDataClock,\n"),
    ("tuning block of eight lines", "sd_commands.h",
     "#define SD_TUNING_BLOCK_SIZE 64U",
     "#define SD_TUNING_BLOCK_SIZE 128U"),
    ("tuning sent as a read", "card.h",
     "    request->Direction = SDDataTuning;",
     "    request->Direction = SDDataRead;"),
    ("failed tuning at DDR50 fails setup", "sd_setup.c",
     "    if (card->Timing == SDBusTimingSdDdr50) {",
     "    if (false) {"),
    ("every failed tuning passes", "sd_setup.c",
     "    if (card->Timing == SDBusTimingSdDdr50) {",
     "    if (true) {"),
    # Tuning state for tuning again while the card runs.
    ("SetBus keeps the tuning result", "setup.c",
     "    card->Tuning = SDCardTuningNone;\n",
     ""),
    ("a failed SetBus keeps the tuning result", "setup.c",
     "    card->Tuning = SDCardTuningNone;\n"
     "    oserr = card->Host->Operations->SetBus(card->Host, &settings, &selectedClockHz);\n"
     "    if (oserr != OS_EOK) {\n"
     "        return oserr;\n"
     "    }\n",
     "    oserr = card->Host->Operations->SetBus(card->Host, &settings, &selectedClockHz);\n"
     "    if (oserr != OS_EOK) {\n"
     "        return oserr;\n"
     "    }\n"
     "    card->Tuning = SDCardTuningNone;\n"),
    ("SD setup tuning leaves no tuning result", "sd_setup.c",
     "        card->Tuning = SDCardTuningTuned;\n        return SDVerdictNext();",
     "        return SDVerdictNext();"),
    ("failed tuning at DDR50 leaves a tuning result", "sd_setup.c",
     "        WARNING(\"SD: tuning at UHS DDR50 failed: %u, going on without tuning\", result->Status);\n",
     "        WARNING(\"SD: tuning at UHS DDR50 failed: %u, going on without tuning\", result->Status);\n"
     "        card->Tuning = SDCardTuningTuned;\n"),
    ("SD tuning block of 128 bytes", "card.h",
     "    request->BlockSize = SD_TUNING_BLOCK_SIZE;\n",
     "    request->BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;\n"),
)


def host_flags():
    # The production sources log through OSSysLogWrite and read the control
    # buffer through DMABufferData and DMABufferSegments, which the test
    # defines. __TRACE turns on the TRACE line that setup logs when it starts.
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
        print("SD card production compilation:", arch, "passed", flush=True)


def run_test(flags, source_directory, binary, environment):
    test_source = str(ROOT / "testing/sd_card_test.c")
    sources = [str(source_directory / source) for source in SOURCES]
    include = ["-I" + str(source_directory / "include"), "-I" + str(source_directory)]
    subprocess.run(flags[:1] + include + flags[1:] + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sd-card-") as directory:
        output = Path(directory)
        binary = output / "sd_card"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, SD_DIRECTORY, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SD card test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        # The mutant sources include their headers from their own directory,
        # so the whole directory is copied. The test itself keeps using the
        # original headers, which the mutations never change.
        mutant_directory = output / "mutant"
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
            print("SD card mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
