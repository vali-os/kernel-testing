"""Check SD sector I/O and the SD storage adapter against a fake host, fake DMA and fake IPC."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "librt/libddk/sd"
SOURCES = ("sequence.c", "sd_registers.c", "sectors.c", "storage.c", "storage_identity.c", "storage_registration.c")
HEADERS = ("include/ddk/sd/sectors.h", "include/ddk/sd/storage.h", "storage_private.h")
PUBLIC_HEADERS = ("card.h", "disks.h", "firmware.h", "host.h", "mmc_commands.h", "mmc_registers.h",
                  "sd_commands.h", "sd_registers.h", "sectors.h", "sequence.h", "slot.h", "storage.h", "teardown.h")
# Protocols whose generated headers the adapter files include, directly or
# through the DDK storage helper.
PROTOCOLS = ("process", "storage", "contracts/storage")

# Each mutation must make an assertion in sd_storage_test.c fail. The whole sd
# directory is copied and the named file is changed in the copy.
MUTATIONS = (
    ("unregister sends another reason than it is given", "storage_registration.c",
     "        adapter->Descriptor.DeviceID,\n        reason\n    );",
     "        adapter->Descriptor.DeviceID,\n        ((void)reason, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE)\n    );"),
    ("send a failed write a second time", "sectors.c",
     "    return SDVerdictFail(oserr);\n}\n\n/////////////////////////////////////////////////////////////////////////////\n"
     "// Programming check after a write.",
     "    if (io->Direction == SDDataWrite && io->ProgramWaitedUs++ == 0) {\n"
     "        return SDVerdictGoTo(__StepData, 0);\n    }\n"
     "    return SDVerdictFail(oserr);\n}\n\n/////////////////////////////////////////////////////////////////////////////\n"
     "// Programming check after a write."),
    ("answer before DMAUnmap", "storage.c",
     "    if (request->ChunkStage == __ChunkStageMapped) {\n        oserr = DMAUnmap(&request->Mapping);",
     "    __Answer(adapter, request);\n    if (request->ChunkStage == __ChunkStageMapped) {\n"
     "        oserr = DMAUnmap(&request->Mapping);"),
    ("sector number used on a byte addressed card", "sectors.c",
     "*addressOut = (uint32_t)(firstSector * SD_SECTOR_SIZE);",
     "*addressOut = (uint32_t)firstSector;"),
    ("queue limit off by one", "storage.c",
     "if (queued >= SD_STORAGE_QUEUE_LIMIT) {",
     "if (queued > SD_STORAGE_QUEUE_LIMIT) {"),
    ("one more device pool attempt than the 1 second budget", "storage.c",
     "if (request->WaitedUs >= __POOL_WAIT_BUDGET_US) {",
     "if (request->WaitedUs > __POOL_WAIT_BUDGET_US) {"),
    ("end the transfer with the whole chunk instead of the confirmed bytes", "storage.c",
     "DMAEndTransfer(request->Mapping, (size_t)request->ChunkConfirmed * SD_STORAGE_SECTOR_SIZE);",
     "DMAEndTransfer(request->Mapping, (size_t)request->ChunkSectors * SD_STORAGE_SECTOR_SIZE);"),
    ("explicit CMD12 on a host that requires Auto CMD12", "sectors.c",
     "        return SDStopAutoCmd12;",
     "        return SDStopCmd12;"),
    ("queue place kept by a request that was turned away", "storage.c",
     "    free(request);\n    __FreeQueueSpot(adapter);\n    __TransferEnd(adapter, message, status);\n",
     "    free(request);\n    __TransferEnd(adapter, message, status);\n"),
    ("repeat DMAEndTransfer after it succeeded", "storage.c",
     "        request->ChunkStage = __ChunkStageMapped;\n        request->SectorsDone += request->ChunkConfirmed;\n",
     "        request->SectorsDone += request->ChunkConfirmed;\n"),
    ("retry a read without the CMD13 check", "sectors.c",
     "return SDVerdictGoTo(__StepReadStatus, 0);",
     "return SDVerdictGoTo(__StepData, 0);"),
    ("SD card error mask for an eMMC data command", "sectors.c",
     "    request->CardErrorMask = SDCardR1ErrorMask(io->Card);\n    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n"
     "    request->DataTimeoutUs",
     "    request->CardErrorMask = SD_R1_ERROR_MASK;\n    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n"
     "    request->DataTimeoutUs"),
    ("SD card error mask for the eMMC CMD13 after a write", "card.h",
     "    request->ResponseType = SDResponseR1;\n    request->CardErrorMask = SDCardR1ErrorMask(card);\n"
     "    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n}",
     "    request->ResponseType = SDResponseR1;\n    request->CardErrorMask = SD_R1_ERROR_MASK;\n"
     "    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;\n}"),
    ("eMMC limits with the SD multiplier", "sectors.c",
     "    accessUs = typicalUs * __MMC_ACCESS_TIME_MULTIPLIER;",
     "    accessUs = typicalUs * __ACCESS_TIME_MULTIPLIER;"),
    ("eMMC write limit without R2W_FACTOR", "sectors.c",
     "        accessUs <<= factor;",
     "        accessUs <<= 0U * factor;"),
    ("no high capacity floor for a sector addressed eMMC device", "sectors.c",
     "    if (card->Addressing == SDCardAddressingSectors && accessUs < floorUs) {",
     "    if (false && accessUs < floorUs) {"),
    ("high capacity floor for a byte addressed eMMC device", "sectors.c",
     "    if (card->Addressing == SDCardAddressingSectors && accessUs < floorUs) {",
     "    if (accessUs < floorUs) {"),
    ("eMMC timed as an SD card", "sectors.c",
     "    if (card->Kind == SDCardKindMmc) {\n        return __MmcBlockAccessUs(card, direction);",
     "    if (card->Kind == SDCardKindMmc && false) {\n        return __MmcBlockAccessUs(card, direction);"),
    ("eMMC model named as an SD card", "storage_identity.c",
     "snprintf(model, size, \"eMMC %s\", product);",
     "snprintf(model, size, \"SD card %s\", product);"),
    ("eMMC serial from the SD CID", "storage_identity.c",
     "    if (card->Kind == SDCardKindMmc) {\n        prefix = \"M\";",
     "    if (card->Kind == SDCardKindMmc && false) {\n        prefix = \"M\";"),
    ("eMMC product name cut at five characters", "storage_identity.c",
     "__CopyCidText(card->MMCRegisters.Cid.ProductName, sizeof(card->MMCRegisters.Cid.ProductName) - 1U, true,",
     "__CopyCidText(card->MMCRegisters.Cid.ProductName, sizeof(card->MMCRegisters.Cid.ProductName) - 2U, true,"),
    ("removable flag sent for every host", "storage_registration.c",
     "    if ((adapter->Host->Limits.Flags & SD_HOST_FLAG_REMOVABLE) != 0) {",
     "    if (true) {"),
    ("removable flag never sent", "storage_registration.c",
     "        flags = SYS_STORAGE_FLAGS_REMOVABLE;",
     "        flags = 0;"),
    ("queued requests that fail at once end in nested calls", "storage.c",
     "    if (adapter->StartLoop == SDStorageStartLoopRunning) {\n        return;\n    }\n",
     ""),
    ("flush ignores a stopped adapter", "storage.c",
     "    // left to flush. A stopped adapter answers with its stop cause, as a\n"
     "    // transfer would.\n    return __StopCause(adapter);",
     "    // left to flush. A stopped adapter answers with its stop cause, as a\n"
     "    // transfer would.\n    return OS_EOK;"),
    ("a request without an adapter is not answered", "storage.c",
     "        sent = ctt_storage_transfer_response(message, OS_EINVALPARAMS, 0);",
     "        sent = 0;"),
    ("a chunk without stop proof released like a cancelled one", "storage.c",
     "    if (SDSectorIoNoStopProof(io)) {\n        __HoldChunk(adapter, request);",
     "    if ((void)io, status == OS_EINPROGRESS) {\n        __HoldChunk(adapter, request);"),
    ("sector refusals without their cause", "sectors.c",
     "        ERROR(\"%s: refused a sector operation, the card is not ready (state %u, clock %u Hz)\",\n"
     "              SDCardLogName(card), (unsigned int)card->State, card->ClockHz);\n",
     ""),
    ("a second card with the same CID keeps the plain serial", "storage_identity.c",
     "\"%s%02X-%s-%08X-G%u\"",
     "\"%s%02X-%s-%08X-X%u\""),
    ("the storage device ID suffix uses the media generation", "storage_identity.c",
     "        suffixNumber = (uint32_t)adapter->Descriptor.DeviceID;",
     "        suffixNumber = adapter->MediaGeneration;"),
    ("a wanted tuning skipped", "sectors.c",
     "    if (io->Card->Tuning != SDCardTuningWanted) {\n        return SDStartSkip();",
     "    if (true) {\n        return SDStartSkip();"),
    ("tuning before every data command", "sectors.c",
     "    if (io->Card->Tuning != SDCardTuningWanted) {\n        return SDStartSkip();",
     "    if (false) {\n        return SDStartSkip();"),
    ("tuning row after the data row", "sectors.c",
     "    __StepTuning,\n    __StepData,\n",
     "    __StepData,\n    __StepTuning,\n"),
    ("read sent again without the tuning row", "sectors.c",
     "    return SDVerdictGoTo(__StepTuning, 0);",
     "    return SDVerdictGoTo(__StepData, 0);"),
    ("tuning that succeeded leaves a new tuning wanted", "sectors.c",
     "        io->Card->Tuning = SDCardTuningTuned;\n        return SDVerdictNext();",
     "        return SDVerdictNext();"),
    ("failed tuning keeps the tuning result", "sectors.c",
     "    io->Card->Tuning = SDCardTuningNone;\n",
     ""),
    ("failed tuning goes on with the data command", "sectors.c",
     "    return SDVerdictFail(result->Status);\n}",
     "    return SDVerdictNext();\n}"),
    ("CRC errors ask for no new tuning", "sectors.c",
     "    if (!SDResultHasCrcError(result)) {\n        return;\n    }",
     "    if (!SDResultHasCrcError(result) || true) {\n        return;\n    }"),
    ("CRC error of a data command not noted", "sectors.c",
     "    __NoteCrcError(io, result);\n    oserr = SDResultR1Status(result);\n    if (oserr == OS_EOK) {",
     "    oserr = SDResultR1Status(result);\n    if (oserr == OS_EOK) {"),
    ("CRC error of the CMD13 after a write not noted", "sectors.c",
     "    oserr_t       oserr;\n\n    __NoteCrcError(io, result);\n    oserr = SDResultR1Status(result);\n"
     "    if (oserr != OS_EOK) {\n        ERROR(",
     "    oserr_t       oserr;\n\n    oserr = SDResultR1Status(result);\n"
     "    if (oserr != OS_EOK) {\n        ERROR("),
    ("CRC error of the CMD13 before a new read not noted", "sectors.c",
     "    __NoteCrcError(io, result);\n    oserr = SDResultR1Status(result);\n"
     "    if (oserr != OS_EOK || !SDCardReadyForData",
     "    oserr = SDResultR1Status(result);\n"
     "    if (oserr != OS_EOK || !SDCardReadyForData"),
    ("command CRC with a command timeout counted", "host.h",
     "        (errors & SD_TRANSPORT_COMMAND_TIMEOUT) == 0) {",
     "        true) {"),
    ("command end bit error not counted", "host.h",
     "    if ((errors & (SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_END_BIT | SD_TRANSPORT_COMMAND_INDEX)) != 0 &&",
     "    if ((errors & (SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_INDEX)) != 0 &&"),
    ("command index error not counted", "host.h",
     "    if ((errors & (SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_END_BIT | SD_TRANSPORT_COMMAND_INDEX)) != 0 &&",
     "    if ((errors & (SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_END_BIT)) != 0 &&"),
    ("data CRC with a data timeout counted", "host.h",
     "           (errors & SD_TRANSPORT_DATA_TIMEOUT) == 0;",
     "           true;"),
    ("data end bit error not counted", "host.h",
     "    return (errors & (SD_TRANSPORT_DATA_CRC | SD_TRANSPORT_DATA_END_BIT)) != 0 &&",
     "    return (errors & SD_TRANSPORT_DATA_CRC) != 0 &&"),
    ("a failed stop command counted as a CRC error", "host.h",
     "    return (errors & (SD_TRANSPORT_DATA_CRC | SD_TRANSPORT_DATA_END_BIT)) != 0 &&",
     "    return (errors & (SD_TRANSPORT_DATA_CRC | SD_TRANSPORT_DATA_END_BIT | SD_TRANSPORT_STOP)) != 0 &&"),
    ("a card without a tuning result asked to tune again", "card.h",
     "    if (card->Tuning != SDCardTuningTuned) {\n        return false;\n    }",
     "    if (card->Tuning == SDCardTuningWanted) {\n        return false;\n    }"),
    ("SD card tuned with CMD21", "card.h",
     "    if (card->Kind == SDCardKindMmc) {\n        request->Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;",
     "    if (card->Kind != SDCardKindMmc) {\n        request->Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;"),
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
              ("librt/libddk/sd/include", "librt/libddk/sd", "testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libddk/storage/include", "librt/libgracht/include", "librt/libds/include")]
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
        print("SD storage production compilation:", arch, "passed", flush=True)


def run_test(flags, source_directory, binary, environment):
    test_source = str(ROOT / "testing/sd_storage_test.c")
    sources = [str(source_directory / source) for source in SOURCES]
    include = ["-I" + str(source_directory / "include"), "-I" + str(source_directory)]
    subprocess.run(flags[:1] + include + flags[1:] + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sd-storage-") as directory:
        output = Path(directory)
        binary = output / "sd_storage"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        protocols = generate_protocols(output)
        flags = host_flags(protocols)

        check_headers(flags, output)
        completed = run_test(flags, SD_DIRECTORY, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SD storage test failed: " + completed.stderr.decode())
        cross_compile(protocols, output)
        if not args.mutation_check:
            return

        # The mutant sources include their headers from their own directory,
        # so the whole directory is copied. The test itself keeps using the
        # original headers. A mutation of a header changes only the body of
        # an inline function there, which the mutant sources compile.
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
            print("SD storage mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
