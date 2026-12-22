"""Run checked user copies and firmware syscall boundaries with host-backed pages."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-user-copy-") as directory:
        output = Path(directory)
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions",
                 "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
                 "-D__time64_t=int64_t", "-DNDEBUG", "-Wno-macro-redefined",
                 "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
        flags += ["-I" + str(ROOT / path) for path in
                  ("kernel/include", "kernel/memory/space", "boot/include", "librt/libc/include",
                   "librt/libos/include", "librt/libddk/include", "librt/libds/include",
                   "librt/libgracht/include", "librt/libacpi/source/include")]
        test = str(ROOT / "testing/firmware/user_copy_test.c")
        binary = str(output / "user-copy")
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        # Without and with ACPI support.
        for config in ([], ["-D__OSCONFIG_ACPI_SUPPORT"]):
            subprocess.run(flags + config + [test, "-o", binary], check=True)
            subprocess.run([binary], check=True, env=environment, timeout=10)

        if args.mutation_check:
            source = (ROOT / "kernel/memory/space/usercopy.c").read_text()
            mutations = {
                "write permission": ("if (toUser && (attributes & MAPPING_READONLY))",
                                     "if (!toUser && (attributes & MAPPING_READONLY))"),
                "device memory": ("MAPPING_TRAPPAGE | MAPPING_DEVICE", "MAPPING_TRAPPAGE"),
                "address ranges": ("if (!MemorySpaceIsUserRange(address, length))", "if (false)"),
            }
            mutations["busy lock"] = ("} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK) {",
                                      "} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK && false) {")
            mutations.update({
                "code sync outside the lock": (
                    "    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);\n    __EndUserAccess(context, allocation);",
                    "    __EndUserAccess(context, allocation);\n    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);"),
                "code sync left out": (
                    "    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);\n", ""),
                "code sync of a read-only page": (
                    "    bool                 toUser = false;", "    bool                 toUser = true;"),
                "uncommitted pages": (
                    "if ((attributes & (MAPPING_USERSPACE | MAPPING_COMMIT)) != (MAPPING_USERSPACE | MAPPING_COMMIT) ||",
                    "if (!(attributes & MAPPING_USERSPACE) ||"),
                "lock kept after a refused range": (
                    "error:\n    __EndUserAccess(context, allocation);", "error:"),
            })
            check_mutations(flags, test, binary, environment, output, source, mutations,
                              "USER_COPY_SOURCE", "usercopy-mutant.c")

            source = (ROOT / "kernel/memory/space/utils.c").read_text()
            mutations = {
                "protection keeps attributes": (
                    "attributes = (attributes & ~__PROTECTION_ATTRIBUTES) | protection;",
                    "attributes = protection | MAPPING_USERSPACE;"),
                "protection user pages": ("if (!(attributes & MAPPING_USERSPACE)) {", "if (false) {"),
                "protection device pages": (
                    "if ((attributes & MAPPING_DEVICE) && (protection & MAPPING_EXECUTABLE)) {",
                    "if (false) {"),
                "protection checks first": (
                    "status = __ValidateProtectionPages(memorySpace, address, pageCount, protection, previousAttributes);",
                    "status = OS_EOK;"),
            }
            check_mutations(flags, test, binary, environment, output, source, mutations,
                              "MEMORY_UTILS_SOURCE", "utils-mutant.c")

            source = (ROOT / "kernel/api/misc.c").read_text()
            mutations = {
                "code sync without a check": (
                    "        status = MemorySpaceSyncUserCode(Start, Length);",
                    "        status = OS_EOK;\n        ArchMmuSyncCode(GetCurrentMemorySpace(), (vaddr_t)Start, Length);"),
                "refused code sync reported as done": (
                    "bytes failed: %u\",\n                    (uintptr_t)Start, Length, status);\n        }\n        return status;",
                    "bytes failed: %u\",\n                    (uintptr_t)Start, Length, status);\n        }\n        return OS_EOK;"),
            }
            check_mutations(flags, test, binary, environment, output, source, mutations,
                              "SYSTEM_CALL_SOURCE", "misc-mutant.c")


def check_mutations(flags, test, binary, environment, output, source, mutations, macro, name):
    for label, (before, after) in mutations.items():
        assert source.count(before) == 1, label
        mutant = output / name
        mutant.write_text(source.replace(before, after))
        define = "-D" + macro + '="' + str(mutant) + '"'
        subprocess.run(flags + [define, test, "-o", binary], check=True)
        result = subprocess.run([binary], capture_output=True, env=environment, timeout=10)
        if result.returncode == 0:
            raise AssertionError("mutation survived: " + label)
        print("mutation rejected:", label)


if __name__ == "__main__":
    main()
