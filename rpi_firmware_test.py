"""Check the Raspberry Pi firmware driver: mailbox transport, property layer, GPIO, clock and display
services, setup and teardown, against a fake mailbox and firmware on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/platform/rpi-firmware"
COMMON = ROOT / "librt/libddk/platform"
# Sources linked into the test. device.c is included by the test file, so it
# can reach its file-local state. The shared controller host, its module part
# and the adapters of the module's contracts (modules/platform/common) are
# linked in as well. The time helpers of
# ddk/time.h and usched are replaced by the fake clock.
TEST_SOURCES = ("clock.c", "display.c", "firmware.c", "gpio.c", "log.c", "mailbox.c", "property.c")
# Every module source must also build for each Vali target.
TARGET_SOURCES = TEST_SOURCES + ("device.c",)
# The shared host, the module and the adapters of the contracts the module
# serves, linked from the copy next to the module.
COMMON_SOURCES = ("controller-host.c", "controller-module.c", "contract-clock.c", "contract-firmware.c",
                  "contract-gpio.c")
HEADERS = ("firmware.h", "log.h", "mailbox.h", "property.h")
CONTRACTS = ("driver", "gpio", "clock", "firmware")

# Each mutation must make an assertion in rpi_firmware_test.c fail. The path
# is relative to the module directory, inside a copy of it. The shared host
# is copied next to it, as ../common.
MUTATIONS = (
    ("slot of a timed-out call used again before its answer", "mailbox.c",
     "        mailbox->WaitingSlots |= 1ULL << slot;\n",
     ""),
    ("write without room in MAIL1", "mailbox.c",
     "        if (!(status & RPI_MAILBOX_STATUS_FULL)) {",
     "        if (true) {"),
    ("stale answers not drained at setup", "mailbox.c",
     "    // A boot loader may have left answers behind. No slot waits yet, so\n"
     "    // every word read here is dropped.\n"
     "    RpiMailboxDrain(mailbox);\n",
     ""),
    ("deadline never passes", "mailbox.c",
     "    return DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs >= deadlineUs;",
     "    return DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs >= 4 * (uint64_t)deadlineUs;"),
    ("setup call with the deadline of a request", "firmware.c",
     "        RPI_MAILBOX_SETUP_DEADLINE_US,\n",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n"),
    ("GPIO request with the deadline of setup", "gpio.c",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n",
     "        RPI_MAILBOX_SETUP_DEADLINE_US,\n"),
    ("clock request with the deadline of setup", "clock.c",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n",
     "        RPI_MAILBOX_SETUP_DEADLINE_US,\n"),
    ("answer wait ignores the deadline it was given", "mailbox.c",
     "    oserr = __WaitForAnswer(mailbox, word, startUs, deadlineUs, failureOut);",
     "    oserr = __WaitForAnswer(mailbox, word, startUs, RPI_MAILBOX_CALL_DEADLINE_US, failureOut);"),
    ("no sleep after the busy phase", "mailbox.c",
     "    if (usched_job_sleep_us(RPI_MAILBOX_SLEEP_INTERVAL_US) != 0) {",
     "    if (DDKStallUs(RPI_MAILBOX_SLEEP_INTERVAL_US) != OS_EOK) {"),
    ("oversized answer accepted", "property.c",
     "    if (length > request->ValueWords * sizeof(uint32_t)) {",
     "    if (false) {"),
    ("short answer refused", "property.c",
     "    request->AnswerLength = length;\n",
     "    request->AnswerLength = length;\n"
     "    if (length < request->AnswerWords * sizeof(uint32_t)) {\n"
     "        *failureOut = (RpiFailure_t) { RpiFailureLongAnswer, length };\n"
     "        return OS_EPROTOCOL;\n"
     "    }\n"),
    ("disable_turbo word not cleared", "clock.c",
     "    request->Value[__VALUE_DISABLE_TURBO] = 0;\n",
     "    request->Value[__VALUE_DISABLE_TURBO] = clock;\n"),
    ("old clock state still refused", "clock.c",
     "    if (((request.Value[__VALUE_STATE] & __STATE_ON) != 0) != enabled) {\n"
     "        if (RpiLogFirstTime(&firmware->Notes, request.Tag, RpiNoteClockUnchanged)) {",
     "    if (((request.Value[__VALUE_STATE] & __STATE_ON) != 0) != enabled) {\n"
     "        usched_mtx_unlock(&firmware->CallLock);\n"
     "        return OS_EDEVFAULT;\n"
     "        if (RpiLogFirstTime(&firmware->Notes, request.Tag, RpiNoteClockUnchanged)) {"),
    ("tag code bit 31 not checked", "property.c",
     "    if (!request->Answered && !request->AcceptUnanswered) {",
     "    if (false) {"),
    ("tag code bit 31 not answered with OS_EPROTOCOL", "property.c",
     "        *failureOut = (RpiFailure_t) { RpiFailureNotAnswered, tagCode };\n        return OS_EPROTOCOL;",
     "        *failureOut = (RpiFailure_t) { RpiFailureNotAnswered, tagCode };\n        return OS_ENOTSUPPORTED;"),
    ("GPIO answers need tag code bit 31", "gpio.c",
     "    request->AcceptUnanswered = true;",
     "    request->AcceptUnanswered = false;"),
    ("length checked without tag code bit 31", "property.c",
     "    if (!request->Answered) {\n        request->AnswerLength = 0;\n    } else {",
     "    if (false) {\n    } else {"),
    ("missing bit 31 noted on every answer", "property.c",
     "        if (RpiLogFirstTime(notes, request->Tag, RpiNoteTagNotAnswered)) {",
     "        if (true) {"),
    ("missing bit 31 noted at trace level", "property.c",
     "            WARNING(\"RPI-FW: tag 0x%08x answered with tag code",
     "            NOTICE(\"RPI-FW: tag 0x%08x answered with tag code"),
    ("length note for an answer without bit 31", "property.c",
     "        }\n        return OS_EOK;\n    }\n\n    // Linux checks no answer lengths.",
     "        }\n    }\n\n    // Linux checks no answer lengths."),
    ("slot not cleared before a request", "property.c",
     "    for (uint32_t i = 0; i < __SLOT_WORDS; i++) {\n"
     "        words[i] = 0;\n"
     "    }\n",
     ""),
    ("gpio field not checked", "gpio.c",
     "    if (request->Value[__VALUE_GPIO] != 0) {",
     "    if (false) {"),
    ("polarity not kept", "gpio.c",
     "    request.Value[__VALUE_POLARITY] = polarity;",
     "    request.Value[__VALUE_POLARITY] = 0 * polarity;"),
    ("line 8 sent to the firmware", "gpio.c",
     "    if (line >= RPI_GPIO_LINE_COUNT) {\n        return OS_EINVALPARAMS;\n    }\n\n    request.Tag = RPI_TAG_GET_GPIO_STATE;",
     "    request.Tag = RPI_TAG_GET_GPIO_STATE;"),
    ("missing clock not reported", "clock.c",
     "(request->Value[__VALUE_STATE] & __STATE_MISSING)",
     "false"),
    ("page freed while the firmware owes an answer", "firmware.c",
     "        answerOwed = RpiMailboxHasWaitingSlots(&firmware->Mailbox);",
     "        answerOwed = false;"),
    ("cleanup-only DMA context not closed", "firmware.c",
     "    if (firmware->Dma != NULL) {\n        oserr = DMAClose(&firmware->Dma);",
     "    if (firmware->Dma != NULL && firmware->Buffer != NULL) {\n        oserr = DMAClose(&firmware->Dma);"),
    ("device served only after the enable returned", "../common/controller-host.c",
     "    __SetServe(device, PlatformControllerServeOn);\n\n    if (device->ControllerKinds != 0) {\n"
     "        oserr = __EnableController(host, device);\n        if (oserr != OS_EOK) {\n            return oserr;\n"
     "        }\n    }\n",
     "    if (device->ControllerKinds != 0) {\n        oserr = __EnableController(host, device);\n"
     "        if (oserr != OS_EOK) {\n            return oserr;\n        }\n    }\n"
     "    __SetServe(device, PlatformControllerServeOn);\n"),
    ("busy Disable ignored", "../common/controller-host.c",
     "        if (oserr != OS_EOK && oserr != OS_ENOENT) {",
     "        if (false) {"),
    ("one kind missing fails the device", "../common/controller-host.c",
     "        if (oserr == OS_ENOENT) {\n            NOTICE(",
     "        if (false) {\n            NOTICE("),
    ("clock rate set although it is fast enough", "clock.c",
     "    if (request.Value[__VALUE_RATE] >= minimum) {",
     "    if (false) {"),
    ("rate below the asked one accepted after a set", "clock.c",
     "    if (request.Value[__VALUE_RATE] < minimum) {",
     "    if (false) {"),
    ("asked rate returned, answered rate dropped", "clock.c",
     "    *rateOut = request.Value[__VALUE_RATE];\n    return OS_EOK;\n}\n\noserr_t\nRpiClockSetMinRate(",
     "    *rateOut = minimum;\n    return OS_EOK;\n}\n\noserr_t\nRpiClockSetMinRate("),
    ("set clock rate answer read as a state", "clock.c",
     "    bool         stateTag = request->Tag == RPI_TAG_GET_CLOCK_STATE || request->Tag == RPI_TAG_SET_CLOCK_STATE;",
     "    bool         stateTag = request->Tag != RPI_TAG_GET_CLOCK_RATE;"),
    ("minimum rate of 0 accepted", "clock.c",
     "    if (!__ValidClock(clock) || minimum == 0 || minimum > UINT32_MAX) {",
     "    if (!__ValidClock(clock) || minimum > UINT32_MAX) {"),
    ("minimum rate above 32 bits cut off", "clock.c",
     "    if (!__ValidClock(clock) || minimum == 0 || minimum > UINT32_MAX) {",
     "    if (!__ValidClock(clock) || minimum == 0) {"),
    ("repeated failures not held back", "log.c",
     "        now - limit->LastUs < RPI_LOG_REPEAT_INTERVAL_US) {",
     "        false) {"),
    ("display stop with the deadline of setup", "display.c",
     "        RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US,\n",
     "        RPI_MAILBOX_SETUP_DEADLINE_US,\n"),
    ("display stop with the deadline of a request", "display.c",
     "        RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US,\n",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n"),
    ("clock request with the deadline of the display stop", "clock.c",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n",
     "        RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US,\n"),
    ("GPIO request with the deadline of the display stop", "gpio.c",
     "        RPI_MAILBOX_CALL_DEADLINE_US,\n",
     "        RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US,\n"),
    ("time of an answered display stop not logged", "display.c",
     "        NOTICE(\"RPI-FW %u: the firmware answered display stop tag 0x%08x after %u ms\",\n"
     "            firmware->DeviceId, request.Tag, (uint32_t)elapsedMs);\n",
     "        (void)elapsedMs;\n"),
    ("time of an answered display stop in microseconds", "display.c",
     "    elapsedMs = (DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs) / 1000U;",
     "    elapsedMs = DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs;"),
    ("display stop sends a value word", "display.c",
     "    request.ValueWords = 0;",
     "    request.ValueWords = 1;"),
    ("display stop sent without CallLock", "display.c",
     "    usched_mtx_lock(&firmware->CallLock);\n",
     ""),
    ("refused display stop logged as a transport failure", "display.c",
     "RpiPropertyTagRefused(&failure) ? \"refused\" : \"failed\"",
     "\"failed\""),
    ("display stop failure not logged", "display.c",
     "        if (RpiLogShouldWrite(&firmware->LogLimit, request.Tag,",
     "        if (!RpiLogShouldWrite(&firmware->LogLimit, request.Tag,"),
    ("display stop with tag code bit 31 clear refused", "display.c",
     "            }\n            return true;\n        case RpiFailureLongAnswer:",
     "            }\n            return false;\n        case RpiFailureLongAnswer:"),
    ("display stop with a long answer refused", "display.c",
     "            }\n            return true;\n        default:",
     "            }\n            return false;\n        default:"),
    ("display stop accepts every failure", "display.c",
     "        default:\n            return false;",
     "        default:\n            return true;"),
    ("accepted display stop still reported as failed", "display.c",
     "    if (oserr != OS_EOK && __DisplayStopAccepted(firmware, request.Tag, &failure)) {\n        oserr = OS_EOK;\n",
     "    if (oserr != OS_EOK && __DisplayStopAccepted(firmware, request.Tag, &failure)) {\n"),
    ("display stop bit 31 note on every answer", "display.c",
     "            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteTagNotAnswered)) {",
     "            if (true) {"),
    ("display stop bit 31 note not written", "display.c",
     "            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteTagNotAnswered)) {",
     "            if (false) {"),
    ("display stop long answer note on every answer", "display.c",
     "            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteLongAnswer)) {",
     "            if (true) {"),
    ("display stop long answer note not written", "display.c",
     "            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteLongAnswer)) {",
     "            if (false) {"),
    ("display stop answers accepted for every tag", "property.c",
     "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n    // An accepted answer without bit 31",
     "    if (oserr != OS_EOK && failureOut->Reason != RpiFailureNotAnswered &&\n"
     "        failureOut->Reason != RpiFailureLongAnswer) {\n        return oserr;\n    }\n"
     "    if (oserr != OS_EOK) {\n        request->Answered = true;\n        request->AnswerLength = 0;\n    }\n\n"
     "    // An accepted answer without bit 31"),
    ("unanswered tag not seen as refused", "property.c",
     "    return failure->Reason == RpiFailureParseError || failure->Reason == RpiFailureNotAnswered;",
     "    return failure->Reason == RpiFailureParseError;"),
    ("firmware requests not enabled", "device.c",
     "        .Clock = &g_clockOperations,\n        .Firmware = &g_firmwareOperations\n",
     "        .Clock = &g_clockOperations\n"),
    ("firmware protocol not registered", "device.c",
     "    PLATFORM_FIRMWARE_PROTOCOL,",
     "    PLATFORM_CLOCK_PROTOCOL,"),
    ("firmware kind not tried on its own", "../common/controller-host.c",
     "kind != 0 && kind <= wanted;",
     "kind != 0 && kind * 2 <= wanted;"),
    ("device that does DMA never started", "device.c",
     "        .StartMode = PlatformControllerStartDma,",
     "        .StartMode = PlatformControllerStartNone,"),
    ("message page kept after the teardown", "device.c",
     "            .CloseDma = __CloseDma\n",
     "            .CloseDma = NULL\n"),
    ("kinds tried on their own only for a set", "device.c",
     "        .EnableMode = PlatformControllerEnableEachKind,",
     "        .EnableMode = PlatformControllerEnableAll,"),
    ("firmware table without the display stop", "device.c",
     "    .StopDisplay = __FirmwareStopDisplay\n", ""),
    ("clock table without its rate", "device.c",
     "    .GetRate = __FirmwareClockGetRate,\n", ""),
    ("GPIO table without its read", "device.c",
     "    .GetValue = __GpioGetValue\n", ""),
)


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, module_root):
    # The generated protocol headers carry helpers a source may not use, and
    # loops that compare signed and unsigned counts.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread",
             "-I" + str(output), "-I" + str(module_root), "-I" + str(COMMON / "include" if module_root == MODULE else module_root.parent / "common/include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags(output, MODULE)
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(MODULE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(output), "-I" + str(MODULE), "-I" + str(COMMON / "include")]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(MODULE / source),
                           "-o", str(output / "target.o")], check=True)
        print("rpi-firmware production compilation:", arch, "passed", flush=True)


def run_test(output, module_root, binary, environment):
    flags = host_flags(output, module_root)
    flags.append('-DRPI_FIRMWARE_DEVICE_SOURCE="' + str(module_root / "device.c") + '"')
    sources = [str(module_root / source) for source in TEST_SOURCES]
    sources += [str((COMMON if module_root == MODULE else module_root.parent / "common") / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing/rpi_firmware_test.c"), str(ROOT / "librt/libds/list.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-rpi-firmware-") as directory:
        output = Path(directory)
        binary = output / "rpi_firmware"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, MODULE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("rpi-firmware test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            shutil.copytree(MODULE, mutant_root / MODULE.name)
            shutil.copytree(COMMON, mutant_root / "common")
            target = mutant_root / MODULE.name / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            try:
                completed = run_test(output, mutant_root / MODULE.name, binary, environment)
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing an assertion: {name}")
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("rpi-firmware mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
