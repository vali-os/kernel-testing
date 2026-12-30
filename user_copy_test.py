"""Run checked user copies and firmware syscall boundaries with host-backed pages."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# Lines of usercopy.c that several mutations change.
UNLOCK = "    MutexUnlock(&context->UserCopyLock);\n"
CODE_SYNC = "    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);\n"
PAGE_LOOP = "    for (index = 0; index < pageCount; index++) {\n"
VALIDATE = "    status = __ValidateUserCopyPages(space, address - offset, pageCount, toUser);\n"
READ = "    status = ArchCopyFromUser(kernelBuffer, userBuffer, length, mayFill);\n"
WRITE = "    return ArchCopyToUser(userBuffer, kernelBuffer, length, mayFill);\n"
TRY_WRITE = "    status = ArchCopyToUser(userBuffer, kernelBuffer, length, mayFill);\n"
READ_RANGE = "    if (!__IsRangeOfProcess(GetCurrentMemorySpace(), (uintptr_t)userBuffer, length)) {\n        return OS_EINVALPARAMS;\n    }\n\n    // The caller"
WRITE_RANGE = "    if (!__IsRangeOfProcess(GetCurrentMemorySpace(), (uintptr_t)userBuffer, length)) {\n        return OS_EINVALPARAMS;\n    }\n    return"
HOLD = "    struct MSContext* held = __MSContextGet(GetCurrentMemorySpace());\n    MutexLock(&held->UserCopyLock);\n"
RELEASE = "    MutexUnlock(&held->UserCopyLock);\n"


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
                   "librt/libos/include", "librt/libddk/system/include", "librt/libds/include",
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
                "address ranges": ("    return MemorySpaceIsUserRange(address, length);", "    return true;"),
                "kernel thread accepted": ("space == NULL || space->GroupGlobalHandleID == UUID_INVALID", "space == NULL"),
                "read without the range check": (READ_RANGE, "    // The caller"),
                "write without the range check": (WRITE_RANGE, "    return"),
                "read holds the lock": (READ, HOLD + READ.replace("mayFill", "false") + RELEASE),
                "read under the lock fills pages": (READ, HOLD + READ + RELEASE),
                "write holds the lock": (WRITE, HOLD + "    oserr_t status = ArchCopyToUser(userBuffer, kernelBuffer, length, false);\n"
                                         + RELEASE + "    return status;\n"),
                "read does not fill pages": (READ, READ.replace("mayFill", "false")),
                "write does not fill pages": (WRITE, WRITE.replace("mayFill", "false")),
                "read looks a page up": (READ, "    unsigned int unused;\n    (void)GetMemorySpaceAttributes(GetCurrentMemorySpace(), "
                                         "(uintptr_t)userBuffer, 1, &unused);\n" + READ),
                "write looks the process up": (WRITE, "    (void)__MSContextGet(GetCurrentMemorySpace());\n" + WRITE),
            }
            mutations["busy lock"] = ("} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK) {",
                                      "} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK && false) {")
            mutations.update({
                "code sync outside the lock": (
                    CODE_SYNC + UNLOCK, UNLOCK + CODE_SYNC),
                "code sync left out": (CODE_SYNC, ""),
                "code sync of a read-only page": (
                    "    bool              toUser = false;", "    bool              toUser = true;"),
                "uncommitted pages": (
                    "if ((attributes & (MAPPING_USERSPACE | MAPPING_COMMIT)) != (MAPPING_USERSPACE | MAPPING_COMMIT) ||",
                    "if (!(attributes & MAPPING_USERSPACE) ||"),
                "kernel pages": (
                    "if ((attributes & (MAPPING_USERSPACE | MAPPING_COMMIT)) != (MAPPING_USERSPACE | MAPPING_COMMIT) ||",
                    "if (!(attributes & MAPPING_COMMIT) ||"),
                "trap pages": ("MAPPING_TRAPPAGE | MAPPING_DEVICE", "MAPPING_DEVICE"),
                "missing page table reported as it is": (
                    "                return OS_EINVALPARAMS;\n            }\n            return status;",
                    "                return status;\n            }\n            return status;"),
                "lookup error ignored": (
                    "            return status;\n        }\n\n        // Only committed",
                    "        }\n\n        // Only committed"),
                "first page not checked": (PAGE_LOOP, PAGE_LOOP.replace("index = 0", "index = 1")),
                "last page not checked": (PAGE_LOOP, PAGE_LOOP.replace("index < pageCount", "index + 1 < pageCount")),
                "only the first page checked": (PAGE_LOOP, PAGE_LOOP.replace("index < pageCount", "index < 1")),
                "middle pages not checked": (
                    PAGE_LOOP, PAGE_LOOP.replace("index++", "index += pageCount > 2 ? pageCount - 1 : 1")),
                "a page checked twice": (
                    "        attributes = 0;\n",
                    "        attributes = 0;\n"
                    "        (void)GetMemorySpaceAttributes(space, pageAddress, pageSize, &attributes);\n"),
                "offset in the first page ignored": (
                    "(length - 1 + offset) / pageSize + 1", "(length - 1) / pageSize + 1"),
                "one page too many checked": (
                    "(length - 1 + offset) / pageSize + 1", "(length - 1 + offset) / pageSize + 2"),
                "refused range copied": (
                    VALIDATE, VALIDATE + "    status = OS_EOK;\n"),
                "allocation record looked up": (
                    VALIDATE, "    (void)MSAllocationLookup(context, address);\n" + VALIDATE),
                "allocation record referenced": (
                    VALIDATE, "    (void)MSAllocationAcquire(context, address);\n" + VALIDATE),
                "allocation list locked": (
                    VALIDATE, "    MutexLock(&context->SyncObject);\n    MutexUnlock(&context->SyncObject);\n" + VALIDATE),
                "allocation made for a copy": (
                    VALIDATE, "    kfree(kmalloc(pageCount));\n" + VALIDATE),
                "lock taken twice": (
                    VALIDATE, "    if (wait) {\n        MutexUnlock(&context->UserCopyLock);\n"
                    "        MutexLock(&context->UserCopyLock);\n    }\n" + VALIDATE),
                "no-wait copy waits": ("    if (wait) {\n", "    if (true) {\n"),
                "no-wait copy tries again": (
                    "} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK) {",
                    "} else if (MutexTryLock(&context->UserCopyLock) != OS_EOK &&\n"
                    "               MutexTryLock(&context->UserCopyLock) != OS_EOK) {"),
                "lock kept after a refused range": (
                    "        MutexUnlock(&context->UserCopyLock);\n        return status;", "        return status;"),
                "lock kept after a copy": (TRY_WRITE + UNLOCK, TRY_WRITE),
                "arch routine for the other direction": (
                    READ, "    status = ArchCopyToUser(kernelBuffer, userBuffer, length, mayFill);\n"),
                "failed read reported as done": (
                    "        memset(kernelBuffer, 0, length);\n    }\n    return status;",
                    "        memset(kernelBuffer, 0, length);\n    }\n    return OS_EOK;"),
                "failed write reported as done": (WRITE, WRITE.replace("return", "(void)") + "    return OS_EOK;\n"),
                "failed no-wait write reported as done": (
                    TRY_WRITE + UNLOCK + "    return status;", TRY_WRITE + UNLOCK + "    return OS_EOK;"),
                "half of a failed read kept": ("        memset(kernelBuffer, 0, length);\n", ""),
                "page filled under the lock": (
                    "    bool              mayFill = false;", "    bool              mayFill = true;"),
                "copy outside the lock": (TRY_WRITE + UNLOCK, UNLOCK + TRY_WRITE),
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
