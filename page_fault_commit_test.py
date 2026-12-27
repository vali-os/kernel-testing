"""Check how a page fault commits and zeroes a reserved page.

Builds page_fault_commit_test.c with the real page fault handler of
kernel/debug.c, and with the shared sanitizer flags of shm_device_test.
With --mutation-check, mutated copies of debug.c must stop the test at an
assertion. A mutation that survives, or fails in another way, fails the run.
"""
import argparse
from pathlib import Path
import tempfile
from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
HEADER = "memoryspace.h"
HANDLER = "kernel/debug.c"
SOURCES = ("testing/page_fault_commit_test.c", HANDLER)

# debug.c gets these from the kernel's own C library headers. The panic code in
# it prints int and handle values with the native integer formats. The context
# of a fault is only used for tracing. The test replaces memset to see the range
# before it is written. That function checks for NULL, so the sanitizer must not.
FLAGS = ("-include", "stdarg.h", '-DPRIuIN="zu"', '-DPRIiIN="zi"', "-Wno-format",
         "-Wno-unused-parameter", "-Dmemset=TestMemset",
         "-fno-sanitize=nonnull-attribute")

COMMIT = ("                memorySpace,\n"
          "                pageAddress,\n")
ZERO = "                memset((void*)pageAddress, 0, pageSize);"

# Each mutation breaks one rule. The name says which. Every replaced text occurs
# exactly once in debug.c.
MUTATIONS = (
    ("the offset in the page zeroed as an address", ZERO,
     "                memset((void*)(address & (pageSize - 1)), 0, pageSize);"),
    ("zeroed from the fault address", ZERO,
     "                memset((void*)address, 0, pageSize);"),
    ("only the rest of the page zeroed", ZERO,
     "                memset((void*)address, 0, pageSize - (address - pageAddress));"),
    ("fault address committed", COMMIT, COMMIT.replace("pageAddress", "address")),
    ("page of another thread zeroed", "        if (oserr == OS_EOK) {\n            // If the mapping",
     "        if (oserr == OS_EOK || oserr == OS_EEXISTS) {\n            // If the mapping"),
    ("read-only page zeroed", "if (!readOnly && shouldClean) {", "(void)readOnly;\n            if (shouldClean) {"),
    ("every page zeroed", "if (!readOnly && shouldClean) {", "(void)shouldClean;\n            if (!readOnly) {"),
    ("clean page not zeroed", "if (!readOnly && shouldClean) {", "if (!readOnly && shouldClean && false) {"),
    ("trap page committed before its handler runs (the code from before 2026-12-27)",
     "        return OSPAGEFAULT_RESULT_TRAP;", "        result = OSPAGEFAULT_RESULT_TRAP;"),
    ("trap page not reported", "        return OSPAGEFAULT_RESULT_TRAP;", "        return OSPAGEFAULT_RESULT_MAPPED;"),
    ("trap page treated like any other", "descriptor->Attributes & MAPPING_TRAPPAGE", "false"),
    ("page of another thread is a fault", "    if (oserr == OS_EEXISTS) {", "    if (false) {"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("page-fault-commit-test", HEADER, SOURCES, FLAGS)
    if not args.mutation_check:
        return

    original = (ROOT / HANDLER).read_text()
    for name, old, new in MUTATIONS:
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-page-fault-mutation-") as directory:
            source = Path(directory) / "debug.c"
            source.write_text(original.replace(old, new))
            run_host_test("page-fault-commit-mutant", HEADER, (*SOURCES, str(source)), FLAGS,
                          mutation=name, replaced=HANDLER)
            print("Rejected mutation:", name, flush=True)
    print(f"Rejected {len(MUTATIONS)} page fault commit mutations")


if __name__ == "__main__":
    main()
