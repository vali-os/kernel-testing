"""Test how cleanup waits for running interrupts (kernel/interrupts/core).

The test builds testing/interrupt_walk_test.c on the host, which includes the real
table.c, lifecycle.c and dispatch.c. The first build has ASan and UBSan, the second
has TSan. Both run every case, each in a process of its own. With --mutation-check,
each mutation below is applied to a copy of its source. It must make the named case
fail with the named check. A mutant that does not build, or that hangs, stops the
runner.

Run with: python3 testing/interrupt_walk_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE_DIR = ROOT / "kernel/interrupts/core"
SOURCES = {
    "CORE_TABLE_SOURCE": CORE_DIR / "table.c",
    "CORE_LIFECYCLE_SOURCE": CORE_DIR / "lifecycle.c",
    "CORE_DISPATCH_SOURCE": CORE_DIR / "dispatch.c",
}

# Seconds a case may take. This only ends a case that hangs. A thread of the test
# gives up after 20 seconds and names what it waited for.
CASE_TIMEOUT = 120

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

ENTER = "    InterruptReadEnter();\n"
LOAD = ("    slot = sparse_array_lookup(&g_interruptTable, tableIndex);\n    if (slot != NULL) {\n"
        "        entry = atomic_load(&slot->Descriptor);\n    }\n")
LEAVE = "    if (atomic_fetch_sub(&walks->Depth, 1) == 1) {\n"
IS_STOPPED = " &&\n           CpuCoreState(core) != CpuStateShutdown) {\n"
LOOK = "    while (atomic_load(&walks->Depth) != 0 && atomic_load(&walks->Finished) == finished" + IS_STOPPED
EACH_CORE = ("    for (core = GetMachine()->Processor.Cores; core != NULL; core = CpuCoreNext(core)) {\n"
             "        __WaitForWalk(")
CHANGE = "    status = __SetInterruptEnabledLocked(entry, enable);\n    SpinlockReleaseIrq(&g_interruptTableLock);\n"
LOCK = "    SpinlockAcquireIrq(&g_interruptTableLock);\n"
WAIT = """    if (!enable || status != OS_EOK) {
        // Clearing Enabled stops new calls but does not finish a call already
        // running on another CPU. Wait before the caller can clean up resources.
        __SynchronizeInterrupts();
    }
"""

ENDS_EARLY = "a wait ends while a handler runs on a core"
NEVER_ENDS = "a wait does not end while the cores are never idle together"
INNER_WALK = "a wait ends with an inner walk"
STOPPED_CORE = "a wait does not end for a core that is stopped for good"
RECLAIMS = "a reclaim runs while a core is inside a walk"
USE_AFTER_FREE = "heap-use-after-free"

# name, macro of the source, text, replacement, case, check, sanitizer
MUTATIONS = (
    ("a walk is counted after it loaded the entry", "CORE_DISPATCH_SOURCE", ENTER + LOAD, LOAD + ENTER,
     "count-first", USE_AFTER_FREE, ADDRESS),
    ("the end of a walk is not counted", "CORE_TABLE_SOURCE",
     "        atomic_fetch_add(&walks->Finished, 1);\n", "", "never-idle", NEVER_ENDS, ADDRESS),
    ("a wait needs a core that is outside a walk when it looks", "CORE_LIFECYCLE_SOURCE", LOOK,
     "    (void)finished;\n    while (atomic_load(&walks->Depth) != 0" + IS_STOPPED, "never-idle", NEVER_ENDS, ADDRESS),
    ("a disable looks at the cores before its change", "CORE_LIFECYCLE_SOURCE", LOCK + CHANGE + WAIT,
     WAIT.replace(" || status != OS_EOK", "") + LOCK + CHANGE,
     "change-first", "a wait looks at the cores before the change", ADDRESS),
    ("a core inside the same walk counts as past the change", "CORE_LIFECYCLE_SOURCE", LOOK,
     LOOK.replace("== finished", "!= finished"), "wait", ENDS_EARLY, ADDRESS),
    ("a wait does not look for a stopped core", "CORE_LIFECYCLE_SOURCE", LOOK, LOOK.replace(IS_STOPPED, ") {\n"),
     "halted", STOPPED_CORE, ADDRESS),
    ("every core counts as stopped", "CORE_LIFECYCLE_SOURCE", LOOK, LOOK.replace(IS_STOPPED, " && 0) {\n"),
     "wait", ENDS_EARLY, ADDRESS),
    ("a wait looks for a stopped core only once", "CORE_LIFECYCLE_SOURCE", LOOK,
     "    if (CpuCoreState(core) == CpuStateShutdown) {\n        return;\n    }\n" + LOOK.replace(IS_STOPPED, ") {\n"),
     "halted", STOPPED_CORE, ADDRESS),
    ("a wait skips the first core", "CORE_LIFECYCLE_SOURCE", EACH_CORE,
     EACH_CORE.replace("core = GetMachine()->Processor.Cores;", "core = CpuCoreNext(GetMachine()->Processor.Cores);"),
     "wait", ENDS_EARLY, ADDRESS),
    ("a wait skips the last core", "CORE_LIFECYCLE_SOURCE", EACH_CORE,
     EACH_CORE.replace("core != NULL;", "CpuCoreNext(core) != NULL;"), "wait", ENDS_EARLY, ADDRESS),
    ("a reclaim does not look at the cores", "CORE_TABLE_SOURCE", "    if (__IsAnyCpuWalking()) {", "    if (0) {",
     "reclaim", RECLAIMS, ADDRESS),
    ("a reclaim looks at the first core only", "CORE_TABLE_SOURCE",
     "core != NULL; core = CpuCoreNext(core)) {\n        if (atomic_load(",
     "core != NULL; core = NULL) {\n        if (atomic_load(", "reclaim", RECLAIMS, ADDRESS),
    ("a wait frees an entry that was retired later", "CORE_TABLE_SOURCE",
     "        if (retired->RetiredNumber > lastNumber) {", "        if (0) {",
     "retired-later", "a wait frees an entry that was retired after it looked at the cores", ADDRESS),
    ("a wait reads the last number after it looked at the cores", "CORE_LIFECYCLE_SOURCE",
     "    InterruptReclaimRetiredUpTo(lastRetired);",
     "    (void)lastRetired;\n    InterruptReclaimRetiredUpTo(InterruptGetLastRetired());",
     "retired-later", "a wait frees an entry that was retired after it looked at the cores", ADDRESS),
    ("the end of an inner walk clears Depth", "CORE_TABLE_SOURCE", LEAVE,
     "    if (atomic_exchange(&walks->Depth, 0) != 0) {\n", "nested", INNER_WALK, ADDRESS),
    ("the end of an inner walk counts as finished", "CORE_TABLE_SOURCE", LEAVE,
     LEAVE.replace("== 1)", "!= 0)"), "nested", INNER_WALK, ADDRESS),
    ("the penalty is not given back", "CORE_TABLE_SOURCE", "        InterruptReleasePenaltyLocked(retired);\n", "",
     "reclaim", "the penalty of a freed entry is not given back", ADDRESS),
    ("an entry with a reference is freed", "CORE_TABLE_SOURCE",
     "        if (atomic_load(&retired->References) == 0) {", "        if (1) {",
     "reference", "an entry is freed while it has a reference", ADDRESS),
    ("the end of a walk gives no order to the memory it used", "CORE_TABLE_SOURCE", LEAVE,
     "    if (atomic_fetch_sub_explicit(&walks->Depth, 1, memory_order_relaxed) == 1) {\n",
     "stress", "ThreadSanitizer: data race", THREAD),
)


def build(directory, sanitizer, sources):
    """Builds the test with the given sources in directory."""
    binary = directory / "test"
    command = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
               "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
               "-DSERVICEABI=", "-fms-extensions", "-fasm-blocks", "-Wall", "-Wextra", "-Werror",
               "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare", "-g", "-O1", "-pthread",
               *sanitizer, "-fno-sanitize-recover=all"]
    command += ["-I" + str(ROOT / path) for path in
                ("testing/include", "kernel/include", "kernel/interrupts/resources/include",
                 "kernel/interrupts/controller/include", "kernel/interrupts/bus_handler/include",
                 "kernel/interrupts/core/include", "kernel/interrupts/core", "librt/libos/include")]
    command += ["-isystem" + str(ROOT / path) for path in
                ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
    command += ["-idirafter", str(ROOT / "librt/libc/include")]
    command += [f'-D{macro}="{path}"' for macro, path in sources.items()]
    subprocess.run(command + [str(ROOT / "testing/interrupt_walk_test.c"), "-o", str(binary)], check=True)
    return binary


def run_case(binary, name):
    """Runs one case. Returns its output when it failed, or None."""
    result = subprocess.run([str(binary), name], capture_output=True, text=True, timeout=CASE_TIMEOUT)
    return None if result.returncode == 0 else result.stdout + result.stderr


def find_reason(output):
    """Returns the line with the failed check or the report of a sanitizer."""
    for line in output.splitlines():
        if (line.startswith("line ") or "ERROR: AddressSanitizer" in line or "ERROR: LeakSanitizer" in line
                or "WARNING: ThreadSanitizer" in line or "runtime error:" in line):
            return line
    raise AssertionError("a case failed without a check or a sanitizer:\n" + output)


def check_mutation(directory, mutation):
    """Requires the named case to fail with the named check."""
    name, macro, before, after, case, check, sanitizer = mutation
    directory.mkdir()
    text = SOURCES[macro].read_text()
    mutant = directory / SOURCES[macro].name
    mutant.write_text(text.replace(before, after).replace(
        '#include "internal.h"', f'#include "{CORE_DIR / "internal.h"}"'))
    output = run_case(build(directory, sanitizer, {**SOURCES, macro: mutant}), case)
    if output is None:
        raise AssertionError("mutation was not rejected: " + name)
    reason = find_reason(output)
    if check not in reason:
        raise AssertionError(f"mutation was rejected by another check: {name}: {reason}")
    print(f"mutation rejected: {name} ({case}: {reason})", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    if args.mutation_check:
        for name, macro, before, *_ in MUTATIONS:
            if SOURCES[macro].read_text().count(before) != 1:
                raise AssertionError("mutation text is not found exactly once: " + name)
    with tempfile.TemporaryDirectory(prefix="vali-interrupt-walk-") as temporary:
        temporary = Path(temporary)
        for name, sanitizer in (("address", ADDRESS), ("thread", THREAD)):
            directory = temporary / name
            directory.mkdir()
            binary = build(directory, sanitizer, SOURCES)
            cases = subprocess.run([str(binary)], check=True, capture_output=True, text=True,
                                   timeout=CASE_TIMEOUT).stdout.split()
            assert cases, "the test does not have its cases"
            for case in cases:
                output = run_case(binary, case)
                if output is not None:
                    raise SystemExit(f"case {case} failed in the {name} build:\n{output}")
        print(f"Interrupt walks: {len(cases)} cases passed with ASan and with TSan", flush=True)
        if not args.mutation_check:
            return

        for number, mutation in enumerate(MUTATIONS):
            check_mutation(temporary / f"mutant-{number}", mutation)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
