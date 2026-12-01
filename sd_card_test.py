"""Check the SD card layer: register decoding, the step sequence runner and card setup."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "modules/storage/sd"
SOURCES = ("sequence.c", "sd_registers.c", "mmc_registers.c", "setup.c", "sd_setup.c")
HEADERS = ("sd_commands.h", "host.h", "csd_layout.h", "sd_registers.h", "sequence.h", "card.h", "sd_setup.h", "setup.h")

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
     "    card->Setup.Part = SDCardSetupPartBasic;\n    return SDVerdictGoTo(__StepSwitchCheck, 0);",
     "    (void)card;\n    return SDVerdictGoTo(__StepSwitchCheck, 0);"),
    ("high speed without the host timing bit", "setup.c",
     "return (card->Host->Limits.Timings & timingBit) != 0 &&",
     "return true &&"),
    ("high speed without checking the SCR version", "sd_setup.c",
     "card->SDRegisters.Scr.SpecVersion >= SD_SCR_SPEC_VERSION_1_10 &&",
     "(card->SDRegisters.Scr.SpecVersion | 1U) != 0 &&"),
    ("high speed without command class 10", "sd_setup.c",
     "(card->SDRegisters.Csd.CommandClasses & SD_CSD_CLASS_SWITCH) != 0;",
     "true;"),
    ("blocked timing ignored", "setup.c",
     "(card->Setup.Options.BlockedTimings & timingBit) == 0;",
     "true;"),
    ("any blocked bit blocks every timing", "setup.c",
     "(card->Setup.Options.BlockedTimings & timingBit) == 0;",
     "card->Setup.Options.BlockedTimings == 0;"),
    ("SD setup asks the shared check for default timing", "sd_setup.c",
     "return SDSetupTimingAllowed(card, SDBusTimingHighSpeed) &&\n           card->SDRegisters",
     "return SDSetupTimingAllowed(card, SDBusTimingDefault) &&\n           card->SDRegisters"),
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
     "SDSwitchGroup1Argument(SD_SWITCH_MODE_CHECK, SD_SWITCH_ACCESS_HIGH_SPEED)",
     "SDSwitchGroup1Argument(SD_SWITCH_MODE_SWITCH, SD_SWITCH_ACCESS_HIGH_SPEED)"),
    ("check mode support bits not read", "sd_setup.c",
     "if ((status.Group1Support & (1U << SD_SWITCH_ACCESS_HIGH_SPEED)) == 0 ||",
     "if (false ||"),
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
     "        timingClockHz = SD_CARD_HIGH_SPEED_CLOCK_HZ;",
     "        timingClockHz = SD_CARD_DEFAULT_SPEED_CLOCK_HZ;"),
    ("default speed after high speed counted as plain failure", "sd_setup.c",
     "card->Setup.Part = card->Width == SDBusWidth4 ? SDCardSetupPartBusWidth : SDCardSetupPartBasic;",
     "card->Setup.Part = SDCardSetupPartBasic;"),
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
              ("modules/storage", "testing/include", "librt/libos/include", "librt/libddk/include")]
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
        "modules/storage", "librt/libc/include", "librt/libos/include",
        "librt/libddk/include", "librt/libds/include")]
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
    subprocess.run(flags + [test_source] + sources + ["-o", str(binary)], check=True)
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
            target = mutant_directory / file_name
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
