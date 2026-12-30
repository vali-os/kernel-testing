"""Test how operations on one interrupt group wait for each other (kernel/interrupts/group).

The test builds testing/interrupt_group_lock_test.c on the host, which includes the
real group.c, bus.c and reap.c. The first build has ASan and UBSan, the second has
TSan. Both run every case, each in a process of its own. With --mutation-check, each
mutation below is applied to a copy of its source. It must make the named case fail
with the named check. A mutant that does not build, or that hangs, stops the runner.

Run with: python3 testing/interrupt_group_lock_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GROUP_DIR = ROOT / "kernel/interrupts/group"
SOURCES = {
    "GROUP_SOURCE": GROUP_DIR / "group.c",
    "GROUP_BUS_SOURCE": GROUP_DIR / "bus.c",
    "GROUP_REAP_SOURCE": GROUP_DIR / "reap.c",
}

# Seconds a case may take. This only ends a case that hangs. A thread of the test
# gives up after 20 seconds and names what it waited for.
CASE_TIMEOUT = 90

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

COUNT = "    group->Users++;\n    SpinlockReleaseIrq(&g_groupLock);\n"
WAIT = "\n    status = __WaitForGroup(group);\n"
LET_GO = "    SpinlockAcquireIrq(&g_groupLock);\n    group->Users--;\n"
UNLOCK = "    MutexUnlock(&group->Lock);\n\n"
IS_LAST = "    isLast = group->Users == 0 && group->Listing == __InterruptGroupReleased;\n    SpinlockReleaseIrq(&g_groupLock);\n"
CALLER = """    status = __CheckGroupCaller(group, caller);
    if (status != OS_EOK) {
        SpinlockReleaseIrq(&g_groupLock);
        return status;
    }
""" + "    \n"
COUNT_COMMENT = """    // Count this thread before dropping the spinlock. The group then stays
    // allocated while we wait, even if another thread releases it.
"""
FAILED_WAIT = "    if (status != OS_EOK) {\n        return status;\n    }\n\n    *groupOut = group;\n"
REAP_WAIT = "        status = __WaitForGroup(group);\n"
REAP_COUNT = "        next->Users++;\n"
CLEAR_ID = """        // The acknowledge reads the ID without the group's mutex (__FindHeldVector).
        SpinlockAcquireIrq(&g_groupLock);
        group->Vectors[i].Id = UUID_INVALID;
        SpinlockReleaseIrq(&g_groupLock);
"""

NOT_EXCLUSIVE = "a vector is changed without the mutex of its group"
MUST_NOT_WAIT = "a call that must not wait locks the mutex"
STILL_LOCKED = "a call returns with the mutex of its group locked"
FREED_EARLY = "a group is freed while a thread waits for it"
NOT_GUARDED = "Users changed outside g_groupLock"
NO_LAST_FREE = "the last thread does not free a released group"

# name, macro of the source, text, replacement, case, check
MUTATIONS = (
    ("a busy group is refused", "GROUP_SOURCE", COUNT_COMMENT + COUNT,
     "    if (group->Users != 0) {\n        SpinlockReleaseIrq(&g_groupLock);\n        return OS_EBUSY;\n    }\n" + COUNT,
     "wait", "a call does not wait for a group that another thread holds"),
    ("the state is not looked at again after the wait", "GROUP_SOURCE",
     "    if (listing == __InterruptGroupReleased) {", "    (void)listing;\n    if (0) {",
     "released", "does not get OS_ENOENT"),
    ("a released group is not marked", "GROUP_SOURCE", "    group->Listing = __InterruptGroupReleased;\n", "",
     "released", "does not get OS_ENOENT"),
    ("the last thread does not free a released group", "GROUP_SOURCE",
     "    if (listing == __InterruptGroupReleased) {\n        __EndGroup(group);\n",
     "    if (listing == __InterruptGroupReleased) {\n        MutexUnlock(&group->Lock);\n",
     "released", NO_LAST_FREE),
    ("nobody frees a released group", "GROUP_SOURCE", "    if (isLast) {", "    (void)isLast;\n    if (0) {","released", NO_LAST_FREE),
    ("a released group is freed while a thread still waits", "GROUP_SOURCE",
     "    isLast = group->Users == 0 && ", "    isLast = ", "released", FREED_EARLY),
    ("a thread that finds the group is not counted", "GROUP_SOURCE", COUNT, "    SpinlockReleaseIrq(&g_groupLock);\n",
     "released", NO_LAST_FREE),
    ("the thread lets go before it unlocks", "GROUP_SOURCE", UNLOCK + LET_GO + IS_LAST,
     LET_GO + IS_LAST + UNLOCK, "unlock", "a group is freed while a thread is still in MutexUnlock"),
    ("the count rises outside g_groupLock", "GROUP_SOURCE", COUNT,
     "    SpinlockReleaseIrq(&g_groupLock);\n    group->Users++;\n", "wait", NOT_GUARDED),
    ("the count falls outside g_groupLock", "GROUP_SOURCE", LET_GO,
     "    group->Users--;\n    SpinlockAcquireIrq(&g_groupLock);\n", "wait", NOT_GUARDED),
    ("the mutex is taken with g_groupLock held", "GROUP_SOURCE", COUNT + WAIT,
     "    group->Users++;\n    status = __WaitForGroup(group);\n    SpinlockReleaseIrq(&g_groupLock);\n",
     "wait", "a mutex is locked with g_groupLock held"),
    ("a failed unbind leaves the group locked", "GROUP_SOURCE",
     "        if (status != OS_EOK) {\n            __EndGroup(group);\n            return status;\n        }\n    }\n",
     "        if (status != OS_EOK) {\n            return status;\n        }\n    }\n",
     "release-fails", STILL_LOCKED),
    ("a failed release of a vector leaves the group locked", "GROUP_SOURCE",
     "        if (status != OS_EOK) {\n            __EndGroup(group);\n            return status;\n        }\n\n" + CLEAR_ID,
     "        if (status != OS_EOK) {\n            return status;\n        }\n\n" + CLEAR_ID,
     "release-fails", STILL_LOCKED),
    ("a vector loses its ID outside g_groupLock", "GROUP_SOURCE", CLEAR_ID,
     "        group->Vectors[i].Id = UUID_INVALID;\n", "acknowledge-order",
     "a vector loses its ID while an acknowledge holds g_groupLock"),
    ("the acknowledge finds a vector without an ID", "GROUP_SOURCE",
     " && group->Vectors[0].Id != UUID_INVALID) {", ") {", "acknowledge-gone",
     "an acknowledge uses the ID of a vector that is gone"),
    ("the acknowledge takes the mutex", "GROUP_SOURCE", "        return InterruptEndHold(heldVector);\n",
     "        status = __BeginGroup(caller, handle, &group);\n        if (status != OS_EOK) {\n"
     "            return status;\n        }\n        __EndGroup(group);\n        return InterruptEndHold(heldVector);\n",
     "acknowledge", MUST_NOT_WAIT),
    ("the caller is checked behind the wait", "GROUP_SOURCE",
     CALLER + COUNT_COMMENT + COUNT + WAIT + FAILED_WAIT,
     COUNT + WAIT + "    if (status != OS_EOK) {\n        return status;\n    }\n"
     "    status = __CheckGroupCaller(group, caller);\n    if (status != OS_EOK) {\n        __EndGroup(group);\n"
     "        return status;\n    }\n    *groupOut = group;\n",
     "refused", MUST_NOT_WAIT),
    ("an interrupt handler may wait", "GROUP_SOURCE",
     "    // An interrupt handler can't wait, so refuse it before anything else.\n    if (InterruptGetActiveStatus()) {",
     "    if (0) {", "refused", MUST_NOT_WAIT),
    ("the cleanup works on a group that another thread holds", "GROUP_REAP_SOURCE", REAP_WAIT,
     "        status = OS_EOK;\n", "process-end", NOT_EXCLUSIVE),
    ("the cleanup is not counted", "GROUP_REAP_SOURCE", REAP_COUNT, "", "process-end-released",
     "__GetUsers(handle) == 2"),
    ("the cleanup is counted outside g_groupLock", "GROUP_REAP_SOURCE",
     REAP_COUNT + "        *groupOut = next;\n    }\n    SpinlockReleaseIrq(&g_groupLock);\n",
     "        *groupOut = next;\n    }\n    SpinlockReleaseIrq(&g_groupLock);\n    if (next != NULL) {\n"
     "        next->Users++;\n    }\n", "process-end", NOT_GUARDED),
    ("the cleanup ends at a group that was released meanwhile", "GROUP_REAP_SOURCE",
     "handle, process);\n            continue;\n        }\n\n        // The operation",
     "handle, process);\n            return;\n        }\n\n        // The operation",
     "process-end", "the cleanup ends at a group that another thread released"),
    ("the cleanup works on an attachment that was closed meanwhile", "GROUP_REAP_SOURCE",
     "        if (!__IsProcessGroup(group, process, kind)) {", "        if (0) {",
     "process-end", "the cleanup works on a group that its bus has closed"),
    ("a detached group stays locked", "GROUP_REAP_SOURCE",
     "            status = __DetachEndedBus(group);\n            __EndGroup(group);\n",
     "            status = __DetachEndedBus(group);\n", "process-end", "a thread locks a second group mutex"),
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
                 "kernel/interrupts/core/include", "kernel/interrupts/group", "librt/libos/include")]
    command += ["-isystem" + str(ROOT / path) for path in
                ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
    command += ["-idirafter", str(ROOT / "librt/libc/include")]
    command += [f'-D{macro}="{path}"' for macro, path in sources.items()]
    subprocess.run(command + [str(ROOT / "testing/interrupt_group_lock_test.c"), "-o", str(binary)], check=True)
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
    name, macro, before, after, case, check = mutation
    directory.mkdir()
    text = SOURCES[macro].read_text()
    mutant = directory / SOURCES[macro].name
    mutant.write_text(text.replace(before, after).replace(
        '#include "internal.h"', f'#include "{GROUP_DIR / "internal.h"}"'))
    output = run_case(build(directory, ADDRESS, {**SOURCES, macro: mutant}), case)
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
    with tempfile.TemporaryDirectory(prefix="vali-interrupt-group-lock-") as temporary:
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
        print(f"Interrupt group lock: {len(cases)} cases passed with ASan and with TSan", flush=True)
        if not args.mutation_check:
            return

        for number, mutation in enumerate(MUTATIONS):
            check_mutation(temporary / f"mutant-{number}", mutation)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
