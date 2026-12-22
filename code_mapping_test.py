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
SOURCES = ("testing/code_mapping_test.c", "kernel/api/memory.c",
           "kernel/memory/space/map.c", "kernel/memory/space/mapping.c",
           "kernel/memory/space/allocations.c", "kernel/memory/space/unmap.c",
           "librt/libds/list.c")

SYNC = ("    if (codeLength != 0) {\n"
        "        ArchMmuSyncCode(memorySpace, address, codeLength);\n"
        "    }\n")
CLEAR = "    oserr = cleared ? OS_EOK : __ClearPhysicalPages(memorySpace, address, length);\n"

# Each mutation breaks one rule. The name says which. Every replaced text occurs
# exactly once in its file.
MUTATIONS = (
    ("flag never set", "kernel/api/memory.c",
     (("        copyFlags |= MAPPING_WRITES_CODE;\n", ""),)),
    ("flag set for every target", "kernel/api/memory.c",
     (("    if (memoryFlags & MAPPING_EXECUTABLE) {\n        // The caller writes",
       "    if (true) {\n        // The caller writes"),)),
    ("flag set for read-only targets", "kernel/api/memory.c",
     (("    if (memoryFlags & MAPPING_EXECUTABLE) {\n        // The caller writes",
       "    if (memoryFlags & MAPPING_READONLY) {\n        // The caller writes"),)),
    ("flag set on the target", "kernel/api/memory.c",
     (("        memoryFlags |= MAPPING_EXECUTABLE;\n    }\n    if (!(mappingParameters",
       "        memoryFlags |= MAPPING_EXECUTABLE | MAPPING_WRITES_CODE;\n    }\n    if (!(mappingParameters"),)),
    ("flag not kept in the record", "kernel/memory/space/mapping.c",
     (("MSAllocationCreate(memorySpace, options->SHMTag, address, length, options->Flags);",
       "MSAllocationCreate(memorySpace, options->SHMTag, address, length, options->Flags & ~MAPPING_WRITES_CODE);"),)),
    ("no sync", "kernel/memory/space/unmap.c", ((SYNC, "    (void)codeLength;\n"),)),
    ("sync after the entries are cleared", "kernel/memory/space/unmap.c",
     ((SYNC, ""), (CLEAR, CLEAR + SYNC))),
    ("sync for every mapping", "kernel/memory/space/unmap.c",
     (("        if (allocation->Flags & MAPPING_WRITES_CODE) {", "        if (true) {"),)),
    ("sync for a refused removal", "kernel/memory/space/unmap.c",
     ((SYNC, ""), ("        oserr = MSAllocationFree(\n", SYNC + "        oserr = MSAllocationFree(\n"))),
    ("a partial removal syncs to the end", "kernel/memory/space/unmap.c",
     (("            if (codeLength > length) {\n                codeLength = length;\n            }\n", ""),)),
    ("a partial removal syncs from the start", "kernel/memory/space/unmap.c",
     (("        ArchMmuSyncCode(memorySpace, address, codeLength);",
       "        ArchMmuSyncCode(memorySpace, startAddress, codeLength);"),)),
    ("sync past the end of the mapping", "kernel/memory/space/unmap.c",
     (("            codeLength = allocation->Address + allocation->Length - address;",
       "            codeLength = length;"),)),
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
    run_host_test("code-mapping-mutant", HEADER, tuple(sources), mutation=name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("code-mapping-test", HEADER, SOURCES)
    if not args.mutation_check:
        return

    with tempfile.TemporaryDirectory(prefix="vali-code-mapping-mutation-") as directory:
        for name, path, replacements in MUTATIONS:
            _run_mutant(directory, name, path, replacements)
            print("Rejected mutation:", name, flush=True)
    print(f"Rejected {len(MUTATIONS)} code mapping mutations")


if __name__ == "__main__":
    main()
