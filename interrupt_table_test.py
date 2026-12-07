"""Build the interrupt registration test on the sparse interrupt table and reject table mutations."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "kernel/interrupts/interrupts.c"
GROUP_SOURCE = ROOT / "kernel/interrupts/group.c"
SIZES = (256, 2048, 10240)
MUTATION_SIZE = 10240

# Each mutation breaks one rule of the interrupt table. The test is built
# with the generic AArch64 table size (10240), where leaves past the first
# are allocated, and must fail.
MUTATIONS = (
    ("reserve looks up instead of reserving",
     "    status = __ReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    status = OS_EOK;\n"),
    ("reserve after the table lock is taken",
     "    status = __ReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     ""),
    ("penalty increase looks up instead of reserving",
     "        WARNING(\"InterruptIncreasePenalty: invalid source %d\", Source);\n        return INTERRUPT_NONE;\n    }\n\n"
     "    status = __ReserveTableEntry((uuid_t)Source, &slot);",
     "        WARNING(\"InterruptIncreasePenalty: invalid source %d\", Source);\n        return INTERRUPT_NONE;\n    }\n\n"
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)Source);\n    status = OS_EOK;"),
    ("penalty read treats a missing leaf as present",
     "    if (slot != NULL) {\n        penalty = slot->Penalty;", "    {\n        penalty = slot->Penalty;"),
    ("dispatch treats a missing leaf as present",
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);\n    if (slot != NULL) {",
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);\n    if (1) {"),
    ("update lookup treats a missing leaf as present",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    if (slot != NULL) {",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    if (1) {"),
    ("get treats a missing leaf as present", "    if (Slot != NULL) {", "    if (1) {"),
    ("leaf size", "#define __INTERRUPT_LEAF_ENTRIES 256U", "#define __INTERRUPT_LEAF_ENTRIES 128U"),
    ("leaf count",
     "#define __INTERRUPT_LEAF_COUNT   ((MAX_SUPPORTED_INTERRUPTS + __INTERRUPT_LEAF_ENTRIES - 1U) / __INTERRUPT_LEAF_ENTRIES)",
     "#define __INTERRUPT_LEAF_COUNT   (MAX_SUPPORTED_INTERRUPTS / __INTERRUPT_LEAF_ENTRIES - 1U)"),
    ("static first leaf installed",
     "    if (sparse_array_set(&g_interruptTable, 0, g_interruptTableFirstLeaf) != 0) {",
     "    if (0) {"),
    ("table index bound checked in the reserve helper",
     "    if (index >= MAX_SUPPORTED_INTERRUPTS) {\n        ERROR(\"__ReserveTableEntry: invalid",
     "    if (0) {\n        ERROR(\"__ReserveTableEntry: invalid"),
)

# Mutations of group.c: how a group handle is told apart from an interrupt ID.
GROUP_MUTATIONS = (
    ("group tag in the low 16 bits", "(++g_groupGeneration << 16U) | INTERRUPT_GROUP_TAG",
     "(++g_groupGeneration << 10U) | 1023U"),
    ("group generation limit", "if (g_groupGeneration == (UINT32_MAX >> 16U)) {",
     "if (g_groupGeneration == (UINT32_MAX >> 10U)) {"),
)

# The step that must be moved for "reserve after the table lock is taken".
LOCKED_ANCHOR = "    SpinlockAcquireIrq(&g_interruptTableLock);\n    \n    // Retired handlers"
LOCKED_RESERVE = ("    SpinlockAcquireIrq(&g_interruptTableLock);\n    status = __ReserveTableEntry(index, &slot);\n"
                  "    if (status != OS_EOK) {\n        SpinlockReleaseIrq(&g_interruptTableLock);\n"
                  "        goto rollback;\n    }\n    \n    // Retired handlers")


def flags(size):
    result = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
              "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG", "-Wno-macro-redefined",
              "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
              "-DINTERRUPT_TEST_TABLE_SIZE=" + str(size)]
    for include in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                    "librt/libddk/include", "librt/libds/include", "librt/libgracht/include",
                    "librt/libacpi/source/include"):
        result += ["-I", str(ROOT / include)]
    return result


def build_and_run(output, name, size, source=None, capture=False, group_source=None):
    binary = output / name
    command = flags(size)
    if source is not None:
        command.append('-DINTERRUPTS_SOURCE="' + source.as_posix() + '"')
    if group_source is not None:
        command.append('-DGROUP_SOURCE="' + group_source.as_posix() + '"')
    subprocess.run(command + [str(ROOT / "testing/interrupt_registration_test.c"), "-o", str(binary)],
                   check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(binary)], capture_output=capture, text=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-interrupt-table-") as directory:
        output = Path(directory)
        for size in SIZES:
            result = build_and_run(output, "interrupt-table-" + str(size), size, capture=True)
            if result.returncode != 0:
                raise RuntimeError("Interrupt table test failed with " + str(size) + " entries:\n"
                                   + result.stdout + result.stderr)
            print("Interrupt table: " + str(size) + " entries passed")
        if not args.mutation_check:
            return
        original = SOURCE.read_text()
        for name, before, after in MUTATIONS:
            assert original.count(before) == 1, name
            mutant = original.replace(before, after, 1)
            if name == "reserve after the table lock is taken":
                assert mutant.count(LOCKED_ANCHOR) == 1, name
                mutant = mutant.replace(LOCKED_ANCHOR, LOCKED_RESERVE, 1)
            path = output / "interrupts_mutant.c"
            path.write_text(mutant)
            result = build_and_run(output, "interrupt-table-mutant", MUTATION_SIZE, path, capture=True)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt table: " + name + " mutation rejected")
        original = GROUP_SOURCE.read_text()
        for name, before, after in GROUP_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "group_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-group-mutant", MUTATION_SIZE, capture=True,
                                   group_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt groups: " + name + " mutation rejected")


if __name__ == "__main__":
    main()
