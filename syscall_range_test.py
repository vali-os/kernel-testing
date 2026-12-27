"""Check that the shared memory system calls only take user memory.

Builds syscall_range_test.c with the real system calls, SHM mapping code and user
range check, and with the shared sanitizer flags of shm_device_test.
With --mutation-check, mutated copies of the production sources must stop the
test at an assertion. A mutation that survives, or fails in another way, fails
the run.
"""
import argparse
from pathlib import Path
import tempfile
from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
HEADER = "memoryspace.h"
SYSCALLS = "kernel/api/memory.c"
MAPPING = "kernel/memory/shm/mapping.c"
SOURCES = ("testing/syscall_range_test.c", SYSCALLS, MAPPING, "kernel/memory/space/usercopy.c")

# The test replaces the copies between the kernel and user memory.
FLAGS = ("-Wl,--wrap=MemorySpaceCopyToUser", "-Wl,--wrap=MemorySpaceCopyFromUser")

REFUSAL = "        return OS_EINVALPARAMS;\n    }\n"
ARGUMENT_CHECK = "    if (!MemorySpaceIsUserRange((uintptr_t)address, length)) {\n" + REFUSAL
HANDLE_CHECK = "    if (!__HasUserMapping(&handleCopy)) {\n" + REFUSAL
UNMAP = "    status = SHMUnmap(&handleCopy, (vaddr_t)address, length);\n"
COMMIT = ("    return SHMCommit(\n        handleCopy.ID,\n        handleCopy.Buffer,\n"
          "        address,\n        length\n    );\n")
DETACH = "    status = SHMDetach(&handleCopy);\n"
MAP = "    status = SHMMap(&handleCopy, offset, length, flags);\n"
FIXED_CHECK = "    if (!MemorySpaceIsUserRange((uintptr_t)handle->Buffer, length)) {\n" + REFUSAL
LIST_CHECK = "!MemorySpaceIsUserRange((uintptr_t)sgOut, (size_t)count * sizeof(SHMSG_t))"
COMMIT_INDEX = "    index = (address - baseAddress) / pageSize;\n"
COMMIT_BOUNDS = ("    if (address >= baseAddress && index < (size_t)shmBuffer->PageCount &&\n"
                 "        index * pageSize < shmBuffer->Length) {\n")
COMMIT_REFUSAL = "    if (clampedLength == 0) {\n"
COMMIT_PAGES = "    oserr = SHMEnsurePhysicalPages(shmBuffer, (int)index, (int)DIVUP(clampedLength, pageSize));\n"
OFFSET_CHECK = "    if (offset >= shmBuffer->Length) {\n"
OFFSET_REFUSAL = (OFFSET_CHECK +
                  "        WARNING(\"SHMMap: id %u, offset 0x%zx is not below the length 0x%zx\",\n"
                  "                shmBuffer->ID, offset, shmBuffer->Length);\n"
                  "        oserr = OS_EINVALPARAMS;\n"
                  "        goto exit;\n"
                  "    }\n")
CLAMP = ("\n    // Calculate the actual length of the mapping.\n"
         "    clampedLength = __ClampLength(shmBuffer, offset, length);\n")
PAGES_COMMENT = ("\n    // Allocate missing pages for MAPPING_PHYSICAL_FIXED only when\n"
                 "    // SHM_ACCESS_COMMIT is set.\n")
ENSURE_PAGES = ("    if (flags & SHM_ACCESS_COMMIT) {\n"
                "        oserr = SHMEnsurePhysicalPages(shmBuffer, (int)pageIndex, (int)pageCount);\n"
                "        if (oserr != OS_EOK) {\n"
                "            return oserr;\n"
                "        }\n"
                "    }\n")

# Each mutation breaks one rule. The name says which. Every replaced text occurs
# exactly once in its file.
MUTATIONS = (
    ("any range unmapped", SYSCALLS, ARGUMENT_CHECK + "\n" + UNMAP, UNMAP),
    ("range checked after the unmap", SYSCALLS, ARGUMENT_CHECK + "\n" + UNMAP, UNMAP + ARGUMENT_CHECK),
    ("only the first byte of an unmap checked", SYSCALLS, ARGUMENT_CHECK + "\n" + UNMAP,
     ARGUMENT_CHECK.replace("length", "1") + UNMAP),
    ("only the last byte of an unmap checked", SYSCALLS, ARGUMENT_CHECK + "\n" + UNMAP,
     ARGUMENT_CHECK.replace("address, length", "address + length - 1, 1") + UNMAP),
    ("any range committed", SYSCALLS, ARGUMENT_CHECK + "\n" + COMMIT, COMMIT),
    ("range checked after the commit", SYSCALLS, ARGUMENT_CHECK + "\n" + COMMIT,
     COMMIT.replace("return", "status =") + ARGUMENT_CHECK + "    return status;\n"),
    ("only the first byte of a commit checked", SYSCALLS, ARGUMENT_CHECK + "\n" + COMMIT,
     ARGUMENT_CHECK.replace("length", "1") + COMMIT),
    ("any mapping detached", SYSCALLS, HANDLE_CHECK + "\n" + DETACH, DETACH),
    ("mapping checked after the detach", SYSCALLS, HANDLE_CHECK + "\n" + DETACH,
     "    SHMHandle_t old = handleCopy;\n" + DETACH + HANDLE_CHECK.replace("handleCopy", "old")),
    ("any mapping replaced", SYSCALLS, HANDLE_CHECK + "\n" + MAP, MAP),
    ("mapping checked after it was replaced", SYSCALLS, HANDLE_CHECK + "\n" + MAP,
     "    SHMHandle_t old = handleCopy;\n" + MAP + HANDLE_CHECK.replace("handleCopy", "old")),
    ("only the first byte of a mapping checked", SYSCALLS,
     "MemorySpaceIsUserRange((uintptr_t)handle->Buffer, handle->Length)",
     "MemorySpaceIsUserRange((uintptr_t)handle->Buffer, 1)"),
    ("handle without a mapping refused", SYSCALLS, "    return handle->Buffer == NULL ||\n", "    return\n"),
    ("any fixed address mapped", MAPPING, FIXED_CHECK, ""),
    ("only the first byte of a fixed address checked", MAPPING, FIXED_CHECK, FIXED_CHECK.replace("length", "1")),
    ("fixed address checked after pages were added", MAPPING, FIXED_CHECK + PAGES_COMMENT + ENSURE_PAGES,
     PAGES_COMMENT + ENSURE_PAGES + FIXED_CHECK),
    ("pages of a committed mapping attached at the first touch (the code from before 2026-12-27)", MAPPING,
     "        mapFlags |= MAPPING_COMMIT;\n", ""),
    ("pages without memory attached", MAPPING, "    unsigned int mapFlags     = __RecalculateFlags(shmBuffer, flags);\n",
     "    unsigned int mapFlags     = __RecalculateFlags(shmBuffer, flags) | MAPPING_COMMIT;\n"),
    ("last page of a mapping inside a page left without memory", MAPPING,
     "DIVUP(length + (actualOffset % pageSize), pageSize)", "DIVUP(length, pageSize)"),
    ("commit without a bound", MAPPING, COMMIT_BOUNDS, "    if (true) {\n"),
    ("commit index not checked against the pages", MAPPING, COMMIT_BOUNDS, "    if (address >= baseAddress) {\n"),
    ("commit one page behind the buffer", MAPPING, COMMIT_BOUNDS,
     "    if (address >= baseAddress && index <= (size_t)shmBuffer->PageCount) {\n"),
    ("last page of the buffer refused", MAPPING, COMMIT_BOUNDS,
     COMMIT_BOUNDS.replace("index < (size_t)shmBuffer->PageCount", "index + 1 < (size_t)shmBuffer->PageCount")),
    ("commit index cut to an int", MAPPING, COMMIT_INDEX,
     "    index = (size_t)(int)((address - baseAddress) / pageSize);\n"),
    ("commit below the base uses its distance", MAPPING, COMMIT_INDEX + COMMIT_BOUNDS,
     "    index = (address >= baseAddress ? address - baseAddress : baseAddress - address) / pageSize;\n" +
     COMMIT_BOUNDS.replace("address >= baseAddress && ", "")),
    ("empty commit accepted", MAPPING, COMMIT_REFUSAL, "    if (clampedLength == 0 && length != 0) {\n"),
    ("commit refused after pages were added", MAPPING, COMMIT_REFUSAL,
     COMMIT_PAGES + COMMIT_REFUSAL),
    ("partial last page left without a page", MAPPING, COMMIT_PAGES,
     COMMIT_PAGES.replace("DIVUP(clampedLength, pageSize)", "(clampedLength / pageSize)")),
    ("any offset mapped", MAPPING, OFFSET_CHECK, "    if (false) {\n"),
    ("offset of the end mapped", MAPPING, OFFSET_CHECK, OFFSET_CHECK.replace(">=", ">")),
    ("offset one page behind the buffer mapped", MAPPING, OFFSET_CHECK,
     "    if (offset / GetMemorySpacePageSize() > (size_t)shmBuffer->PageCount) {\n"),
    ("unused end of the last page mapped", MAPPING, OFFSET_CHECK,
     "    if (offset / GetMemorySpacePageSize() >= (size_t)shmBuffer->PageCount) {\n"),
    ("last page not mapped", MAPPING, OFFSET_CHECK,
     "    if (offset + GetMemorySpacePageSize() > shmBuffer->Length || offset >= shmBuffer->Length) {\n"),
    ("only new mappings checked", MAPPING, OFFSET_CHECK,
     "    if (offset >= shmBuffer->Length && (handle->Buffer == NULL || handle->Offset != offset)) {\n"),
    ("only updates checked", MAPPING, OFFSET_CHECK,
     "    if (offset >= shmBuffer->Length && handle->Buffer != NULL && handle->Offset == offset) {\n"),
    ("offset checked after pages were added", MAPPING, OFFSET_REFUSAL + CLAMP,
     CLAMP + "    if (flags & SHM_ACCESS_COMMIT) {\n"
     "        (void)SHMEnsurePhysicalPages(\n"
     "            shmBuffer,\n"
     "            (int)(offset / GetMemorySpacePageSize()),\n"
     "            (int)DIVUP(clampedLength, GetMemorySpacePageSize())\n"
     "        );\n"
     "    }\n" + OFFSET_REFUSAL),
    ("offset clamped instead of refused", MAPPING, OFFSET_REFUSAL,
     "    if (offset >= shmBuffer->Length) {\n        length = 1;\n    }\n"),
    ("mapping not cut at the end", MAPPING, CLAMP, "    clampedLength = length;\n"),
    ("segments written anywhere", SYSCALLS, LIST_CHECK, "false"),
    ("only the first segment checked", SYSCALLS, LIST_CHECK, LIST_CHECK.replace("(size_t)count * ", "")),
    ("only the last segment checked", SYSCALLS, LIST_CHECK,
     LIST_CHECK.replace("(uintptr_t)sgOut, (size_t)count * ", "(uintptr_t)(sgOut + count - 1), ")),
    ("count written directly", SYSCALLS, "    return MemorySpaceCopyToUser(sgCountOut, &count, sizeof(int));",
     "    *sgCountOut = count;\n    return OS_EOK;"),
    ("request read directly", SYSCALLS, "    status = SHMCreate(&request, &result);", "    status = SHMCreate(shm, &result);"),
    ("new buffer written directly", SYSCALLS, "    status = SHMCreate(&request, &result);",
     "    status = SHMCreate(&request, &result);\n    *handle = result;"),
    ("unreported buffer kept", SYSCALLS, "        cleanupStatus = SHMDetach(&result);", "        cleanupStatus = OS_EOK;"),
)


def _run_mutant(name, path, old, new):
    original = (ROOT / path).read_text()
    assert original.count(old) == 1, name
    with tempfile.TemporaryDirectory(prefix="vali-syscall-range-mutation-") as directory:
        source = Path(directory) / Path(path).name
        source.write_text(original.replace(old, new))
        # The copy includes its private headers relative to its own folder.
        run_host_test("syscall-range-mutant", HEADER, (*SOURCES, str(source)),
                      (*FLAGS, "-I" + str((ROOT / path).parent)), mutation=name, replaced=path)
    print("Rejected mutation:", name, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("syscall-range-test", HEADER, SOURCES, FLAGS)
    if not args.mutation_check:
        return

    for name, path, old, new in MUTATIONS:
        _run_mutant(name, path, old, new)
    print(f"Rejected {len(MUTATIONS)} syscall range mutations")


if __name__ == "__main__":
    main()
