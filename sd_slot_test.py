"""Check the SD slot (card detection, setup, disk, recovery and removal) against a fake host, DMA and IPC."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "librt/libddk/sd"
# disks.c is replaced by a fake in sd_slot_test.c, and has its own suite
# (sd_disks_teardown_test.py).
SOURCES = ("sequence.c", "sd_registers.c", "setup.c", "sd_setup.c", "card_identity.c", "mmc_registers.c", "mmc_setup.c",
           "sectors.c", "storage.c", "storage_identity.c", "storage_registration.c", "slot.c", "slot_leaving.c",
           "slot_recovery.c")
HEADERS = ("include/ddk/sd/card.h", "include/ddk/sd/storage.h", "include/ddk/sd/slot.h", "slot_private.h")
PUBLIC_HEADERS = ("card.h", "disks.h", "firmware.h", "host.h", "mmc_commands.h", "mmc_registers.h",
                  "sd_commands.h", "sd_registers.h", "sectors.h", "sequence.h", "slot.h", "storage.h", "teardown.h")
# Protocols whose generated headers the adapter files include, directly or
# through the DDK storage helper.
PROTOCOLS = ("process", "storage", "contracts/storage")

# Each mutation must make an assertion in sd_slot_test.c fail. The whole sd
# directory is copied and the named file is changed in the copy.
MUTATIONS = (
    ("second recovery blocks SDR12 instead of halving the clock", "slot_recovery.c",
     "    if (slot->DataTiming != SDBusTimingDefault && slot->DataTiming != SDBusTimingSdSdr12) {",
     "    if (slot->DataTiming != SDBusTimingDefault) {"),
    ("failed switch to 1.8 V lowers no limit", "slot_recovery.c",
     "    } else if (result == SDCardSetupSignalFailed) {\n        return __LimitSignalAfterFailure(slot);",
     "    } else if (result == SDCardSetupSignalFailed) {\n        return false;"),
    ("failed switch to 1.8 V blocks SDR104 alone", "slot_recovery.c",
     "    slot->BlockedTimings |= SD_HOST_TIMINGS_SD_UHS;",
     "    slot->BlockedTimings |= SD_HOST_TIMING_SD_SDR104;"),
    ("failed switch to 1.8 V counted", "slot_recovery.c",
     "    slot->BlockedTimings |= SD_HOST_TIMINGS_SD_UHS;\n    return true;",
     "    slot->BlockedTimings |= SD_HOST_TIMINGS_SD_UHS;\n    return false;"),
    ("old storage device ID reused for a new card", "slot.c",
     "parameters.DeviceId = SDDisksAllocateId();",
     "parameters.DeviceId = slot->StorageId != 0 ? slot->StorageId : SDDisksAllocateId();"),
    ("write sent again after reinitialisation", "storage.c",
     "return request->Direction == SDDataRead && !request->RecoveryRetried;",
     "return !request->RecoveryRetried;"),
    ("new disk registered before the old one is unregistered", "slot_leaving.c",
     "        case SDSlotLeavingUnregister:\n            return __UnregisterDisk(slot);\n",
     "        case SDSlotLeavingUnregister:\n            slot->LeavingStep = SDSlotLeavingDestroy;\n"
     "            return __LeavingNext;\n"),
    ("idle check while a request runs", "slot.c",
     "    if (oserr == OS_EBUSY) {\n        return;\n    }\n    if (oserr != OS_EOK) {",
     "    if (false) {"),
    ("third recovery does not fail the disk", "slot_recovery.c",
     "if (slot->RecoveryCount >= __RECOVERY_LIMIT) {",
     "if (slot->RecoveryCount > __RECOVERY_LIMIT) {"),
    ("second recovery keeps the data clock", "slot_recovery.c",
     "    clockHz /= 2U;\n",
     ""),
    ("eleven fast probes instead of ten", "slot.c",
     "if (slot->ProbeCount < __FAST_PROBE_COUNT) {\n                return __FAST_PROBE_INTERVAL_US;",
     "if (slot->ProbeCount <= __FAST_PROBE_COUNT) {\n                return __FAST_PROBE_INTERVAL_US;"),
    ("stopped reported twice", "slot.c",
     "    slot->Callbacks->Stopped(slot, status, slot->Context);\n",
     "    slot->Callbacks->Stopped(slot, status, slot->Context);\n"
     "    slot->Callbacks->Stopped(slot, status, slot->Context);\n"),
    ("same card gets a new media generation", "slot.c",
     "    slot->Card.MediaGeneration = slot->DiskGeneration;\n",
     ""),
    ("setup that failed in the host counted as a card failure", "slot.c",
     "        case SDCardSetupHostFailed:\n            // The runner has logged the step and the host's error. Another\n"
     "            // probe would fail the same way, so this is a host failure.\n"
     "            __Leave(slot, SDSlotLeaveSetupHostFailed);\n",
     "        case SDCardSetupHostFailed:\n            __OnSetupFailed(slot, result, status);\n"),
    ("second reset after setup failed in the host again", "slot.c",
     "if (slot->HostCondition == SDSlotHostFailedAfterReset) {",
     "if (false) {"),
    ("a ready card does not bring the reset back", "slot.c",
     "    // The host has set a card up from power off, so it works again.\n"
     "    slot->HostCondition = SDSlotHostWorking;\n",
     ""),
    ("width failure does not limit the next setup", "slot_recovery.c",
     "        slot->WidthLimit = SDCardWidthLimitOneLine;\n",
     ""),
    ("speed failure does not limit the next setup", "slot_recovery.c",
     "        slot->BlockedTimings |= timingBit;\n",
     ""),
    ("speed failure blocks another timing than the one that failed", "slot_recovery.c",
     "    timing = SDCardSetupFailedTiming(&slot->Card);",
     "    timing = SDBusTimingDefault;"),
    ("probe ignores the width limit", "slot.c",
     "        .WidthLimit = slot->WidthLimit,",
     "        .WidthLimit = SDCardWidthLimitNone,"),
    ("limits kept for the next card", "slot.c",
     "    slot->WidthLimit = SDCardWidthLimitNone;\n    slot->BlockedTimings = 0;\n",
     ""),
    ("second recovery from high speed halves the clock", "slot_recovery.c",
     "    if (slot->DataTiming != SDBusTimingDefault && slot->DataTiming != SDBusTimingSdSdr12) {",
     "    if (false) {"),
    ("second recovery blocks another timing than the card ran at", "slot_recovery.c",
     "        slot->BlockedTimings |= SDBusTimingBit(slot->DataTiming);",
     "        slot->BlockedTimings |= SDBusTimingBit(SDBusTimingDefault);"),
    ("slot does not pass the blocked timings to setup", "slot.c",
     "        .BlockedTimings = slot->BlockedTimings,",
     "        .BlockedTimings = 0,"),
    ("timing of a ready card not remembered", "slot.c",
     "    slot->DataTiming = slot->Card.Timing;\n    slot->RecoveryCount = 0;",
     "    slot->RecoveryCount = 0;"),
    ("module not told when setup failed in the host", "slot.c",
     "if (reason == SDSlotLeaveHostFailed || reason == SDSlotLeaveSetupHostFailed) {",
     "if (reason == SDSlotLeaveHostFailed) {"),
    ("no MMC setup after the SD setup found no card", "slot.c",
     "if (result == SDCardSetupNoCard && card->Kind == SDCardKindSd &&",
     "if (result == SDCardSetupNoCard && card->Kind == SDCardKindMmc &&"),
    ("MMC setup also after an SD card failed", "slot.c",
     "if (result == SDCardSetupNoCard && card->Kind == SDCardKindSd &&",
     "if (result != SDCardSetupReady && card->Kind == SDCardKindSd &&"),
    ("idle check with the SD card error mask", "card.h",
     "request->CardErrorMask = SDCardR1ErrorMask(card);\n    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n}",
     "request->CardErrorMask = SD_R1_ERROR_MASK;\n    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n}"),
    ("MMC width ladder skips four lines", "slot_recovery.c",
     "        slot->WidthLimit = SDCardWidthLimitFourLines;",
     "        slot->WidthLimit = SDCardWidthLimitOneLine;"),
    ("MMC width ladder on a host without eight lines", "slot_recovery.c",
     "if (slot->Card.Kind == SDCardKindMmc && eightLines && slot->WidthLimit == SDCardWidthLimitNone) {",
     "if (slot->Card.Kind == SDCardKindMmc && (eightLines || true) && slot->WidthLimit == SDCardWidthLimitNone) {"),
    ("disk listed after the register request", "slot.c",
     "    oserr = SDDisksAdd(&slot->DiskEntry, slot->Disk, slot->StorageId, slot->LogId);\n"
     "    if (oserr != OS_EOK) {\n",
     "    oserr = SDStorageRegister(slot->Disk, __OnRegistered, slot);\n"
     "    (void)SDDisksAdd(&slot->DiskEntry, slot->Disk, slot->StorageId, slot->LogId);\n"
     "    if (false) {\n"),
    ("disk left on the list when the slot leaves", "slot_leaving.c",
     "    SDDisksRemove(&slot->DiskEntry);\n",
     ""),
    ("another eMMC device taken for the same one", "card_identity.c",
     "        return __SameMmcDevice(identity, card);",
     "        return __SameMmcDevice(identity, card) || true;"),
    ("a reset after a host failure is repeated before a card is ready", "slot.c",
     "    slot->HostCondition = SDSlotHostWorkingAfterReset;\n",
     "    slot->HostCondition = SDSlotHostWorking;\n"),
    ("a refused unregister retry leaves the slot leaving for ever", "slot_leaving.c",
     "    } else if (SDSlotStartTimer(slot, SD_SLOT_UNREGISTER_RETRY_US, \"unregister retry\") == OS_EOK) {",
     "    } else if ((SDSlotStartTimer(slot, SD_SLOT_UNREGISTER_RETRY_US, \"unregister retry\"), true)) {"),
    ("a refused destroy retry leaves the slot leaving for ever", "slot_leaving.c",
     "        SDSlotStartTimer(slot, __DESTROY_RETRY_US, \"destroy retry\") != OS_EOK) {",
     "        (SDSlotStartTimer(slot, __DESTROY_RETRY_US, \"destroy retry\"), false)) {"),
    ("a refused event handler is not reported", "slot.c",
     "        __StartFailed(slot, oserr);\n        return;",
     "        return;"),
    ("a host without a reset operation is accepted", "slot.c",
     "operations->Reset != NULL && ",
     ""),
    ("a disk the list refused is still registered", "slot.c",
     "        ERROR(\"SD slot %u: listing storage device %u failed: %u, the card stays unused\",\n"
     "              slot->LogId, slot->StorageId, oserr);\n"
     "        __LeaveDiskCardUnused(slot);\n        __Leave(slot, SDSlotLeaveDiskFailed);\n        return;\n",
     "        ERROR(\"SD slot %u: listing storage device %u failed: %u, the card stays unused\",\n"
     "              slot->LogId, slot->StorageId, oserr);\n"),
    ("a refused card unregister answer is retried", "storage_registration.c",
     "    if (result == OS_EOK || result == OS_ENOENT) {\n        return SDStorageNotRegistered;",
     "    if (result == OS_EOK) {\n        return SDStorageNotRegistered;"),
    ("a request without stop proof is not a host failure", "slot.c",
     "    if (result == SDCardSetupNoStopProof) {\n        __Leave(slot, SDSlotLeaveHostFailed);",
     "    if (false) {\n        __Leave(slot, SDSlotLeaveHostFailed);"),
    ("second recovery from HS200 blocks high speed", "slot_recovery.c",
     "        slot->BlockedTimings |= SDBusTimingBit(slot->DataTiming);",
     "        slot->BlockedTimings |= SD_HOST_TIMING_HIGH_SPEED;"),
    ("second recovery treats HS200 as default timing", "slot_recovery.c",
     "    if (slot->DataTiming != SDBusTimingDefault && slot->DataTiming != SDBusTimingSdSdr12) {",
     "    if (slot->DataTiming == SDBusTimingHighSpeed) {"),
    ("failed timing blocked by its enum value", "slot_recovery.c",
     "    timingBit = SDBusTimingBit(timing);",
     "    timingBit = (uint32_t)timing;"),
    ("tuning before the data clock", "mmc_setup.c",
     "    __StepDataClock,\n    __StepTuning,\n",
     "    __StepTuning,\n    __StepDataClock,\n"),
    ("HS200 named high speed in the slot log", "card.h",
     "            return \"HS200\";",
     "            return \"high speed\";"),
    ("second recovery from HS400ES blocks HS200", "slot_recovery.c",
     "        slot->BlockedTimings |= SDBusTimingBit(slot->DataTiming);",
     "        slot->BlockedTimings |= SD_HOST_TIMING_MMC_HS200;"),
    ("failed HS400ES setup blocks HS200", "slot_recovery.c",
     "    timing = SDCardSetupFailedTiming(&slot->Card);\n",
     "    timing = SDCardSetupFailedTiming(&slot->Card);\n"
     "    if (timing == SDBusTimingMmcHs400Es) {\n        timing = SDBusTimingMmcHs200;\n    }\n"),
    ("HS400ES never chosen in the slot", "mmc_setup.c",
     "    if (__Hs400EsAllowed(card)) {",
     "    if (__Hs400EsAllowed(card) && false) {"),
    ("HS400ES part not started in the slot", "mmc_setup.c",
     "    SDSetupBeginTimingPart(card, SDBusTimingMmcHs400Es);\n",
     ""),
    ("HS400ES named HS200 in the slot log", "card.h",
     "            return \"HS400 with enhanced strobe\";",
     "            return \"HS200\";"),
    ("a stopping slot unregisters its card as gone", "slot_leaving.c",
     "        case SDSlotLeaveStop:\n            return SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;",
     "        case SDSlotLeaveStop:\n            return SYS_STORAGE_UNREGISTER_REASON_DISK_GONE;"),
    ("a card that is gone or failed is unregistered as a stopping driver", "slot_leaving.c",
     "        default:\n            return SYS_STORAGE_UNREGISTER_REASON_DISK_GONE;",
     "        default:\n            return SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;"),
    ("a setup failure that lowered a limit is counted again", "slot.c",
     "    if (SDSlotLimitAfterSetupFailure(slot, result)) {\n        __EnterEmpty(slot);\n        return;\n    }\n",
     "    (void)SDSlotLimitAfterSetupFailure(slot, result);\n"),
    ("a setup failure that lowered a limit resets the count", "slot.c",
     "    if (SDSlotLimitAfterSetupFailure(slot, result)) {\n        __EnterEmpty(slot);",
     "    if (SDSlotLimitAfterSetupFailure(slot, result)) {\n        slot->SetupFailures = 0;\n        __EnterEmpty(slot);"),
    ("every setup failure reported as a lowered limit", "slot_recovery.c",
     "    } else if (result != SDCardSetupTimingFailed) {\n        return false;\n    }",
     "    } else if (result != SDCardSetupTimingFailed) {\n        return true;\n    }"),
    ("a blocked timing is counted as a failed setup", "slot_recovery.c",
     "        slot->BlockedTimings |= timingBit;\n        return true;",
     "        slot->BlockedTimings |= timingBit;\n        return false;"),
    ("the step from eight lines to four is counted as a failed setup", "slot_recovery.c",
     "        slot->WidthLimit = SDCardWidthLimitFourLines;\n        return true;",
     "        slot->WidthLimit = SDCardWidthLimitFourLines;\n        return false;"),
    ("the step to one data line is counted as a failed setup", "slot_recovery.c",
     "        slot->WidthLimit = SDCardWidthLimitOneLine;\n        return true;",
     "        slot->WidthLimit = SDCardWidthLimitOneLine;\n        return false;"),
    ("request to tune again not handed to the slot", "slot.c",
     "        case SDHostEventRetuneWanted:\n            __OnRetuneWanted(slot);\n            return;\n",
     ""),
    ("request to tune again ignored in Ready", "slot.c",
     "            if (SDCardWantRetune(&slot->Card)) {",
     "            if (false && SDCardWantRetune(&slot->Card)) {"),
    ("request to tune again ignored in Checking", "slot.c",
     "        case SDSlotStateChecking:\n            // The disk's next chunk tunes first",
     "            // The disk's next chunk tunes first"),
    ("request to tune again unexpected during setup and leaving", "slot.c",
     "        case SDSlotStateEmpty:\n"
     "        case SDSlotStateSettingUp:\n"
     "        case SDSlotStateReinitialising:\n"
     "        case SDSlotStateLeaving:\n"
     "        case SDSlotStateFailed:\n"
     "            // No card is in use, or card setup runs, which tunes anyway.\n"
     "            return;\n",
     ""),
    ("DDR50 card without a tuning result tuned again", "sd_setup.c",
     "        card->Tuning = SDCardTuningTuned;\n        return SDVerdictNext();\n    }\n    if (card->Timing == SDBusTimingSdDdr50) {",
     "        card->Tuning = SDCardTuningTuned;\n        return SDVerdictNext();\n    }\n    if (card->Timing == SDBusTimingSdDdr50) {\n"
     "        card->Tuning = SDCardTuningTuned;"),
    ("SD card not tuned again after its setup tuning", "sd_setup.c",
     "        card->Tuning = SDCardTuningTuned;\n        return SDVerdictNext();",
     "        return SDVerdictNext();"),
    ("MMC device not tuned again after its setup tuning", "mmc_setup.c",
     "    card->Tuning = SDCardTuningTuned;\n    return SDVerdictNext();",
     "    (void)card;\n    return SDVerdictNext();"),
    ("failed new tuning not taken to recovery", "sectors.c",
     "    return SDVerdictFail(result->Status);\n}",
     "    return SDVerdictEnd(OS_EOK);\n}"),
)


def generate_protocols(output):
    directory = output / "protocols"
    directory.mkdir()
    for protocol in PROTOCOLS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols" / (protocol + ".gr")),
                        "--out", str(directory), "--lang-c", "--client", "--server"],
                       check=True, stdout=subprocess.DEVNULL)
    return directory


def host_flags(protocols):
    # The fake StorageAttachTransfer header comes first. The generated
    # protocol headers are system headers, so their own warnings do not count.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / "testing/sd_storage_include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libddk/sd/include", "librt/libddk/sd", "testing/include", "librt/libos/include",
               "librt/libddk/system/include", "librt/libddk/storage/include",
               "librt/libgracht/include", "librt/libds/include")]
    flags += ["-isystem", str(protocols), "-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(flags, output):
    # Each header must compile on its own, and twice in a row.
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(SD_DIRECTORY / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def target_flags(compiler, arch):
    flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
             "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
             "-Wall", "-Wextra", "-Werror"]
    if arch == "aarch64":
        flags += ["-march=armv8-a", "-mno-outline-atomics"]
    return flags


def cross_compile(protocols, output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "librt/libddk/sd/include", "librt/libddk/sd", "librt/libc/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libddk/storage/include", "librt/libds/include", "librt/libgracht/include")]
    includes += ["-isystem", str(protocols)]
    for arch in ("i386", "amd64", "aarch64"):
        flags = target_flags(compiler, arch)
        for source in SOURCES:
            subprocess.run(flags + includes + ["-c", str(SD_DIRECTORY / source),
                           "-o", str(output / (source + ".o"))], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(SD_DIRECTORY / header) + '"\n')
            subprocess.run(flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("SD slot production compilation:", arch, "passed", flush=True)


def run_test(flags, source_directory, binary, environment):
    test_source = str(ROOT / "testing/sd_slot_test.c")
    sources = [str(source_directory / source) for source in SOURCES]
    include = ["-I" + str(source_directory / "include"), "-I" + str(source_directory)]
    subprocess.run(flags[:1] + include + flags[1:] + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=300)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sd-slot-") as directory:
        output = Path(directory)
        binary = output / "sd_slot"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        protocols = generate_protocols(output)
        flags = host_flags(protocols)

        check_headers(flags, output)
        completed = run_test(flags, SD_DIRECTORY, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SD slot test failed: " + completed.stderr.decode())
        cross_compile(protocols, output)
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
            print("SD slot mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
