"""Check that code written by a program loader is synced when its mapping goes.

Builds code_mapping_test.c with the real memory system calls and memory space
code, and with the shared sanitizer flags of shm_device_test.
With --mutation-check, mutated copies of the production sources must stop the
test at an assertion. A mutation that survives, or fails in another way, fails
the run.
"""
import argparse
from pathlib import Path
import shutil
import tempfile
from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
HEADER = "memoryspace.h"
# The test replaces the copies between the kernel and user memory.
FLAGS = ("-Wl,--wrap=MemorySpaceCopyToUser", "-Wl,--wrap=MemorySpaceCopyFromUser")
SOURCES = ("testing/code_mapping_test.c", "kernel/api/memory.c",
           "kernel/memory/space/map.c", "kernel/memory/space/mapping.c",
           "kernel/memory/space/allocations.c", "kernel/memory/space/unmap.c",
           "kernel/memory/space/usercopy.c", "librt/libds/list.c")

SYNC = ("    if (codeLength != 0) {\n"
        "        ArchMmuSyncCode(memorySpace, address, codeLength);\n"
        "    }\n")
CLEAR = "    oserr = cleared ? OS_EOK : __ClearPhysicalPages(memorySpace, address, length);\n"

RANGE_CHECK = ("    if (!MemorySpaceIsUserRange(\n"
               "            parameters.VirtualAddress & ~(GetMemorySpacePageSize() - 1),\n"
               "            parameters.Length)) {\n"
               "        return OS_EINVALPARAMS;\n"
               "    }\n")
TARGET_MAPPED = ("        ERROR(\"ScCreateMemorySpaceMapping::Failed the create mapping in original space\");\n"
                 "        return oserr;\n"
                 "    }\n")
REMOVE_COPY = "    status = MemorySpaceUnmap(GetCurrentMemorySpace(), copyPlacement, parameters.Length);\n"
REMOVE_TARGET = "    status = MemorySpaceUnmap(memorySpace, parameters.VirtualAddress, parameters.Length);\n"
COPY_ADDRESS = "        oserr = MemorySpaceCopyToUser(addressOut, &copyPlacement, sizeof(copyPlacement));\n"

# Each mutation breaks one rule. The name says which. Every replaced text occurs
# exactly once in its file.
MUTATIONS = (
    ("flag never set", "kernel/api/memory.c",
     (("        copyFlags |= MAPPING_XHWSYNC;\n", ""),)),
    ("flag set for every target", "kernel/api/memory.c",
     (("    if (memoryFlags & MAPPING_EXECUTABLE) {\n        // The caller writes",
       "    if (true) {\n        // The caller writes"),)),
    ("flag set for read-only targets", "kernel/api/memory.c",
     (("    if (memoryFlags & MAPPING_EXECUTABLE) {\n        // The caller writes",
       "    if (memoryFlags & MAPPING_READONLY) {\n        // The caller writes"),)),
    ("flag set on the target", "kernel/api/memory.c",
     (("        memoryFlags |= MAPPING_EXECUTABLE;\n    }\n    if (!(parameters",
       "        memoryFlags |= MAPPING_EXECUTABLE | MAPPING_XHWSYNC;\n    }\n    if (!(parameters"),)),
    ("flag not kept in the record", "kernel/memory/space/mapping.c",
     (("MSAllocationCreate(memorySpace, options->SHMTag, address, length, options->Flags);",
       "MSAllocationCreate(memorySpace, options->SHMTag, address, length, options->Flags & ~MAPPING_XHWSYNC);"),)),
    ("no sync", "kernel/memory/space/unmap.c", ((SYNC, "    (void)codeLength;\n"),)),
    ("sync after the entries are cleared", "kernel/memory/space/unmap.c",
     ((SYNC, ""), (CLEAR, CLEAR + SYNC))),
    ("sync for every mapping", "kernel/memory/space/unmap.c",
     (("        if (allocation->Flags & MAPPING_XHWSYNC) {", "        if (true) {"),)),
    ("sync for a refused removal", "kernel/memory/space/unmap.c",
     ((SYNC, ""), ("        oserr = MSAllocationFree(\n", SYNC + "        oserr = MSAllocationFree(\n"))),
    ("a partial removal syncs to the end", "kernel/memory/space/unmap.c",
     (("            codeLength = length;",
       "            codeLength = allocation->Address + allocation->Length - address;"),)),
    ("a partial removal syncs from the start", "kernel/memory/space/unmap.c",
     (("        ArchMmuSyncCode(memorySpace, address, codeLength);",
       "        ArchMmuSyncCode(memorySpace, startAddress, codeLength);"),)),
    ("a removal past the end accepted", "kernel/memory/space/allocations.c",
     (("    if (!RangeContains(allocation->Address, allocation->Length, address, alignedLength)) {",
       "    if (false) {"),)),
    ("sync for a removal past the end", "kernel/memory/space/unmap.c",
     (("            if (oserr != OS_EINCOMPLETE) {\n",
       "            if (oserr == OS_EINVALPARAMS) {\n"
       "                ArchMmuSyncCode(memorySpace, address, pageSize);\n            }\n"
       "            if (oserr != OS_EINCOMPLETE) {\n"),)),
    ("any target address mapped", "kernel/api/memory.c", ((RANGE_CHECK, ""),)),
    ("target checked after it was mapped", "kernel/api/memory.c",
     ((RANGE_CHECK, ""), (TARGET_MAPPED, TARGET_MAPPED + RANGE_CHECK))),
    ("only the first byte of the target checked", "kernel/api/memory.c",
     ((RANGE_CHECK, RANGE_CHECK.replace("parameters.Length", "1")),)),
    ("target checked from its first byte", "kernel/api/memory.c",
     ((RANGE_CHECK, RANGE_CHECK.replace(" & ~(GetMemorySpacePageSize() - 1)", "")),)),
    ("address written directly", "kernel/api/memory.c",
     ((COPY_ADDRESS, "        *addressOut = (void*)copyPlacement;\n"),)),
    ("copy not removed", "kernel/api/memory.c", ((REMOVE_COPY, "    status = OS_EOK;\n"),)),
    ("target not removed", "kernel/api/memory.c", ((REMOVE_TARGET, "    status = OS_EOK;\n"),)),
    ("no sync for a partial removal", "kernel/memory/space/unmap.c",
     (("    if (codeLength != 0) {", "    if (codeLength != 0 && !incomplete) {"),)),
)


def _run_mutant(directory, name, path, replacements):
    # The memory sources include their neighbours by relative paths, so the
    # whole memory tree is copied and the build uses the copies of all its files.
    copy = Path(directory) / name.replace(" ", "-")
    shutil.copytree(ROOT / "kernel/memory", copy / "kernel/memory")
    target = copy / path
    if not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / path, target)
    source = target.read_text()
    for old, new in replacements:
        assert source.count(old) == 1, (name, old)
        source = source.replace(old, new)
    target.write_text(source)
    sources = [str(copy / item) if (copy / item).exists() else item for item in SOURCES]
    run_host_test("code-mapping-mutant", HEADER, tuple(sources), FLAGS, mutation=name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("code-mapping-test", HEADER, SOURCES, FLAGS)
    if not args.mutation_check:
        return

    with tempfile.TemporaryDirectory(prefix="vali-code-mapping-mutation-") as directory:
        for name, path, replacements in MUTATIONS:
            _run_mutant(directory, name, path, replacements)
            print("Rejected mutation:", name, flush=True)
    print(f"Rejected {len(MUTATIONS)} code mapping mutations")


if __name__ == "__main__":
    main()
