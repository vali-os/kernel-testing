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
# of a fault is only used for tracing.
FLAGS = ("-include", "stdarg.h", '-DPRIuIN="zu"', '-DPRIiIN="zi"', "-Wno-format",
         "-Wno-unused-parameter", "-Wno-unused-function")

CLEAN = "    } else if (descriptor->Attributes & MAPPING_CLEAN) {\n"
COMMIT_CLEAN = "        oserr = __CommitZeroedPage(memorySpace, pageAddress, descriptor->Attributes);\n"
ZERO = """    oserr = ArchMmuZeroFrame(frame, attributes);
    if (oserr != OS_EOK) {
        ERROR("__CommitZeroedPage: ArchMmuZeroFrame 0x%" PRIxIN " failed: %u", frame, oserr);
        FreePhysicalMemory(1, &frame);
        return oserr;
    }
"""
RESULT = "        // OS_EEXISTS means that another thread was first, and its page stays\n        FreePhysicalMemory(1, &frame);\n"
END = "        }\n    }\n    return oserr;\n}\n\nstatic oserr_t\n__MapFaultingAddress("
FIXED = "            MAPPING_PHYSICAL_FIXED\n"

# Each mutation breaks one rule: (name, (replaced text, new text), ...). Every replaced
# text occurs exactly once in debug.c.
MUTATIONS = (
    ("committed first and zeroed through the address of the program (the code from before 2026-12-28)",
     (COMMIT_CLEAN, """        uintptr_t physicalAddress;
        oserr = MemorySpaceCommit(memorySpace, pageAddress, &physicalAddress, pageSize, 0, 0);
        if (oserr == OS_EOK && !(descriptor->Attributes & MAPPING_READONLY)) {
            memset((void*)pageAddress, 0, pageSize);
        }
""")),
    ("frame zeroed after the commit", (ZERO, ""),
     (END, END.replace("    return oserr;", "    (void)ArchMmuZeroFrame(frame, attributes);\n    return oserr;"))),
    ("clean page not zeroed", (ZERO, "    (void)attributes;\n")),
    ("read-only page not zeroed", (CLEAN, CLEAN.replace("MAPPING_CLEAN)", "MAPPING_CLEAN && !(descriptor->Attributes & MAPPING_READONLY))"))),
    ("every page zeroed", (CLEAN, "    } else if (true) {\n")),
    ("memory type not passed on", (COMMIT_CLEAN, COMMIT_CLEAN.replace("descriptor->Attributes", "0"))),
    ("another frame committed than the one that was zeroed", (FIXED, "            0\n")),
    ("frame lost when another thread was first", (RESULT, RESULT.replace("FreePhysicalMemory", "if (oserr != OS_EEXISTS) FreePhysicalMemory"))),
    ("frame lost when the page is gone", (RESULT, RESULT.replace("FreePhysicalMemory", "if (oserr == OS_EEXISTS) FreePhysicalMemory"))),
    ("frame given back although it is in use", (END, END.replace("    return oserr;", "    if (oserr == OS_EOK) FreePhysicalMemory(1, &frame);\n    return oserr;"))),
    ("frame lost when it cannot be zeroed", (ZERO, ZERO.replace("        FreePhysicalMemory(1, &frame);\n", ""))),
    ("frame committed although it was not zeroed", (ZERO, "    (void)ArchMmuZeroFrame(frame, attributes);\n")),
    ("fault address committed for a clean page", (COMMIT_CLEAN, COMMIT_CLEAN.replace("pageAddress", "address"))),
    ("fault address committed for another page", ("                memorySpace,\n                pageAddress,\n",
                                                 "                memorySpace,\n                address,\n")),
    ("trap page committed before its handler runs (the code from before 2026-12-27)",
     ("        return OSPAGEFAULT_RESULT_TRAP;", "        result = OSPAGEFAULT_RESULT_TRAP;")),
    ("trap page not reported", ("        return OSPAGEFAULT_RESULT_TRAP;", "        return OSPAGEFAULT_RESULT_MAPPED;")),
    ("trap page treated like any other", ("descriptor->Attributes & MAPPING_TRAPPAGE", "false")),
    ("page of another thread is a fault", ("    if (oserr == OS_EEXISTS) {", "    if (false) {")),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("page-fault-commit-test", HEADER, SOURCES, FLAGS)
    if not args.mutation_check:
        return

    original = (ROOT / HANDLER).read_text()
    for name, *replacements in MUTATIONS:
        mutated = original
        for old, new in replacements:
            assert mutated.count(old) == 1, name
            mutated = mutated.replace(old, new)
        with tempfile.TemporaryDirectory(prefix="vali-page-fault-mutation-") as directory:
            source = Path(directory) / "debug.c"
            source.write_text(mutated)
            run_host_test("page-fault-commit-mutant", HEADER, (*SOURCES, str(source)), FLAGS,
                          mutation=name, replaced=HANDLER)
            print("Rejected mutation:", name, flush=True)
    print(f"Rejected {len(MUTATIONS)} page fault commit mutations")


if __name__ == "__main__":
    main()
