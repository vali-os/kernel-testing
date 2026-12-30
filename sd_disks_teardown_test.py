"""Check the SD disk list (IDs, serial check, ctt_storage handlers, removal under the lock) and the slot teardown."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SD_DIRECTORY = ROOT / "librt/libddk/sd"
SOURCES = ("disks.c", "teardown.c")
HEADERS = ("include/ddk/sd/disks.h", "include/ddk/sd/teardown.h")
PUBLIC_HEADERS = ("card.h", "disks.h", "firmware.h", "host.h", "mmc_commands.h", "mmc_registers.h",
                  "sd_commands.h", "sd_registers.h", "sectors.h", "sequence.h", "slot.h", "storage.h", "teardown.h")
# The list library is linked as it is. It is never mutated.
LIBRARY_SOURCES = ("librt/libds/list.c",)
# Protocols whose generated headers disks.c includes, directly or through
# ddk/convert/device.h.
PROTOCOLS = ("process", "file", "device", "storage", "usb", "contracts/filesystem", "contracts/usbhost",
             "contracts/storage")

# Each mutation must make an assertion in sd_disks_teardown_test.c fail. The
# whole sd directory is copied and the named file is changed in the copy.
MUTATIONS = (
    ("storage device ID handed out twice", "disks.c",
     "    storageId = g_nextStorageId++;\n",
     "    storageId = g_nextStorageId;\n"),
    ("serial check ignores the listed disks", "disks.c",
     "            return true;\n        }\n    }\n    return false;",
     "            return false;\n        }\n    }\n    return false;"),
    ("serial check counts a disk whose description failed", "disks.c",
     "        if (SDStorageDescribe(other->Adapter, &descriptor) == OS_EOK &&\n"
     "            strcmp(descriptor.Serial, serial) == 0) {",
     "        if (SDStorageDescribe(other->Adapter, &descriptor) == OS_EOK ||\n"
     "            strcmp(descriptor.Serial, serial) == 0) {"),
    ("third card with the same CID reuses the generation serial", "disks.c",
     "        SDStorageSerialSuffixDeviceId\n    };",
     "        SDStorageSerialSuffixGeneration\n    };"),
    ("serial checked outside the disk lock", "disks.c",
     "    usched_mtx_lock(&g_diskLock);\n    oserr = __ChooseSerial(adapter, storageId, logId);\n"
     "    if (oserr == OS_EOK) {\n",
     "    oserr = __ChooseSerial(adapter, storageId, logId);\n    usched_mtx_lock(&g_diskLock);\n"
     "    if (oserr == OS_EOK) {\n"),
    ("disk listed although its serial could not be chosen", "disks.c",
     "    if (oserr == OS_EOK) {\n        ELEMENT_INIT(",
     "    if (oserr == OS_EOK || true) {\n        ELEMENT_INIT("),
    ("removal without the disk lock", "disks.c",
     "    usched_mtx_lock(&g_diskLock);\n    list_remove(&g_disks, &entry->Header);\n"
     "    entry->Adapter = NULL;\n    usched_mtx_unlock(&g_diskLock);\n",
     "    list_remove(&g_disks, &entry->Header);\n    entry->Adapter = NULL;\n"),
    ("removal leaves the disk listed", "disks.c",
     "    list_remove(&g_disks, &entry->Header);\n",
     ""),
    ("stat calls the adapter after the disk lock is dropped", "disks.c",
     "    if (entry != NULL) {\n        oserr = SDStorageDescribe(entry->Adapter, &descriptor);\n    }\n"
     "    usched_mtx_unlock(&g_diskLock);\n",
     "    usched_mtx_unlock(&g_diskLock);\n"
     "    if (entry != NULL) {\n        oserr = SDStorageDescribe(entry->Adapter, &descriptor);\n    }\n"),
    ("transfer calls the adapter after the disk lock is dropped", "disks.c",
     "    if (entry != NULL) {\n"
     "        SDStorageTransfer(entry->Adapter, message, direction, firstSector, sectorCount, buffer);\n"
     "    }\n    usched_mtx_unlock(&g_diskLock);\n",
     "    usched_mtx_unlock(&g_diskLock);\n    if (entry != NULL) {\n"
     "        SDStorageTransfer(entry->Adapter, message, direction, firstSector, sectorCount, buffer);\n"
     "    }\n"),
    ("transfer loses the high sector word", "disks.c",
     "uint64_t       firstSector = ((uint64_t)sectorHigh << 32) | sectorLow;",
     "uint64_t       firstSector = sectorLow + 0U * sectorHigh;"),
    ("transfer for an unknown ID left unanswered", "disks.c",
     "    status = ctt_storage_transfer_response(message, OS_ENOENT, 0);\n",
     "    status = 0;\n"),
    ("flush for an unknown ID answered as stored", "disks.c",
     "    oserr_t        oserr = OS_ENOENT;\n    int            status;\n\n    // SDStorageFlush",
     "    oserr_t        oserr = OS_EOK;\n    int            status;\n\n    // SDStorageFlush"),
    ("flush calls the adapter after the disk lock is dropped", "disks.c",
     "    if (entry != NULL) {\n        oserr = SDStorageFlush(entry->Adapter);\n    }\n"
     "    usched_mtx_unlock(&g_diskLock);\n",
     "    usched_mtx_unlock(&g_diskLock);\n"
     "    if (entry != NULL) {\n        oserr = SDStorageFlush(entry->Adapter);\n    }\n"),
    ("every teardown pass waits again", "teardown.c",
     "    if (state == SDSlotTeardownNotStarted) {\n        status = __StopFirstTime(teardown, *slot);",
     "    if (state == SDSlotTeardownNotStarted || state == SDSlotTeardownLate) {\n"
     "        status = __StopFirstTime(teardown, *slot);"),
    ("a stop that could not be scheduled is not asked for again", "teardown.c",
     "        teardown->State = SDSlotTeardownNotStarted;\n        usched_mtx_unlock(&teardown->Lock);\n"
     "        return status;",
     "        teardown->State = SDSlotTeardownLate;\n        usched_mtx_unlock(&teardown->Lock);\n"
     "        return status;"),
    ("a callback after the wait is overwritten by late", "teardown.c",
     "    if (teardown->State == SDSlotTeardownStopping) {\n        teardown->State = SDSlotTeardownLate;",
     "    if (teardown->State != SDSlotTeardownLate) {\n        teardown->State = SDSlotTeardownLate;"),
    ("a late slot is logged on every pass", "teardown.c",
     "            // Still no Stopped callback. Logged by the first attempt.\n            return OS_ETIMEOUT;",
     "            ERROR(\"SD slot %u: the slot did not report stopped\", teardown->LogId);\n"
     "            return OS_ETIMEOUT;"),
    ("a kept slot is logged on every pass", "teardown.c",
     "        case SDSlotTeardownKept:\n            // Logged when the callback was first seen.\n            return status;",
     "        case SDSlotTeardownKept:\n            break;"),
    ("a slot that keeps memory is destroyed", "teardown.c",
     "    if (status != OS_EOK) {\n        ERROR(\"SD slot %u: the slot keeps DMA memory",
     "    if (false) {\n        ERROR(\"SD slot %u: the slot keeps DMA memory"),
    ("a kept slot is not reported to the retry pass", "teardown.c",
     "    return state == SDSlotTeardownKept;",
     "    return state == SDSlotTeardownKept && false;"),
    ("the slot pointer is kept after the destroy", "teardown.c",
     "    *slot = NULL;\n",
     ""),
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
    # The generated protocol headers are system headers, so their own
    # warnings do not count. ddk/convert/device.h, which disks.c includes, compares
    # signed and unsigned counters, hence -Wno-sign-compare.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions", "-DVALI", "-DTESTING",
             "-D_POSIX_C_SOURCE=200809L", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread"]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libddk/sd/include", "librt/libddk/sd", "testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libddk/storage/include", "librt/libgracht/include", "librt/libds/include", "librt/libusb/include")]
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
    # ddk/convert/device.h compares signed and unsigned counters and defines static
    # functions that disks.c does not use, hence the two -Wno flags.
    flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
             "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
             "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-Wno-unused-function"]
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
        "librt/libddk/system/include", "librt/libddk/storage/include", "librt/libds/include",
        "librt/libgracht/include", "librt/libusb/include")]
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
        print("SD disk list and teardown production compilation:", arch, "passed", flush=True)


def run_test(flags, source_directory, binary, environment):
    test_source = str(ROOT / "testing/sd_disks_teardown_test.c")
    sources = [str(source_directory / source) for source in SOURCES]
    sources += [str(ROOT / source) for source in LIBRARY_SOURCES]
    include = ["-I" + str(source_directory / "include"), "-I" + str(source_directory)]
    subprocess.run(flags[:1] + include + flags[1:] + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sd-disks-teardown-") as directory:
        output = Path(directory)
        binary = output / "sd_disks_teardown"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        protocols = generate_protocols(output)
        flags = host_flags(protocols)

        check_headers(flags, output)
        completed = run_test(flags, SD_DIRECTORY, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SD disk list and teardown test failed: " + completed.stderr.decode())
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
            print("SD disk list and teardown mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
