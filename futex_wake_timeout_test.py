"""Run a futex wake against a timeout, a signal and a thread that is about to block.

The real kernel/sync/futex.c and kernel/components/scheduler.c run together on the
host. The steps of both sides happen in a fixed order, without real threads. Set CC
to the compiler. The test switches stacks with ucontext.h, so it needs Linux.
--case NAME runs only the case with that name.
--mutation-check also builds copies of the two files with one known mistake each.
Every copy must fail in the named case, at the check for the broken rule.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "testing/futex_wake_timeout_test.c"
FUTEX = "kernel/sync/futex.c"
SCHEDULER = "kernel/components/scheduler.c"
SOURCE_DEFINES = {FUTEX: "FUTEX_SOURCE", SCHEDULER: "SCHEDULER_SOURCE"}

MAKE_READY = "            readyResult     = SchedulerMakeReady(schedulerObject);\n"
WAKE_UNLOCK = ("        }\n        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);\n\n"
               "        if (element == NULL) {\n")
NOT_ASKED = "        if (readyResult != SchedulerReadyResult_SEND_NEEDED) {\n            continue;\n        }\n"
SEND = "        sendStatus = SchedulerSendReadyObject(schedulerObject);\n"
SEND_ERROR = "                firstError = sendStatus;\n            }\n"
END_LOCK = ("    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);\n"
            "    if (waiter->State == __FUTEX_WAITER_QUEUED) {\n")
END_UNLOCK = "    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);\n    return status;\n"
REMOVE_ITSELF = "        if (list_remove(&futexItem->BlockQueue, &waiter->Header)) {\n"
APPEND = "    list_append(&futexItem->BlockQueue, &waiter.Header);\n"
OPERATION = ("    if (flags & FUTEX_FLAG_OP) {\n        FutexPerformOperation(futex2, operation);\n"
             "        FutexWake(futex2, count, flags);\n    }\n")
BLOCK_START = "    // The scheduler gets no queue, so a timeout or a signal leaves the futex queue\n"
BLOCK_UNLOCK = APPEND + "    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);\n"
YIELD = "    ArchThreadYield();\n"

# Name, source, replacements, the case that must fail and a part of the failed check.
MUTATIONS = (
    ("the state changes after the unlock", FUTEX,
     ((MAKE_READY, ""),
      (WAKE_UNLOCK, WAKE_UNLOCK.replace(
          "        if (element", "        if (schedulerObject != NULL) {\n"
          "            readyResult = SchedulerMakeReady(schedulerObject);\n        }\n        if (element"))),
     "lock-order", "the state changes under the futex lock"),
    ("a thread times out and leaves before its state changes", FUTEX,
     ((MAKE_READY, ""),
      (WAKE_UNLOCK, WAKE_UNLOCK.replace(
          "        if (element", "        if (schedulerObject != NULL) {\n"
          "            readyResult = SchedulerMakeReady(schedulerObject);\n        }\n        if (element"))),
     "later-wait", "the thread cannot leave the wait before it is sent"),
    ("a thread that is already ready ends the wake", FUTEX,
     ((NOT_ASKED, NOT_ASKED.replace("continue", "break")),),
     "wake-all", "the wake goes on after a timed out thread"),
    ("a thread that is already ready does not count", FUTEX,
     ((NOT_ASKED, NOT_ASKED.replace("continue;", "i--;\n            continue;")),),
     "timeout-before-take", "the timed out thread counts"),
    ("the reason of the scheduler wins over the wake", FUTEX,
     (("    oserr_t status = OS_EOK;\n\n    SpinlockAcquireIrq",
       "    oserr_t status = SchedulerGetTimeoutReason();\n\n    SpinlockAcquireIrq"),),
     "timeout-before-take", "a thread that a waker took was woken"),
    ("the waker does not mark the record", FUTEX,
     (("            waiter->State   = __FUTEX_WAITER_WOKEN;\n", ""),),
     "timeout-before-take", "a thread that a waker took was woken"),
    ("the thread does not remove itself", FUTEX,
     ((REMOVE_ITSELF, "        if (false) {\n"),),
     "timeout", "the thread took itself off the queue"),
    ("the thread removes itself without the lock", FUTEX,
     ((END_LOCK, END_LOCK.split("\n", 1)[1]), (END_UNLOCK, "    return status;\n")),
     "timeout", "the futex queue changed without the futex lock"),
    ("the scheduler removes from the futex queue", FUTEX,
     (("SchedulerBlock(NULL, deadline)", "SchedulerBlock(&futexItem->BlockQueue, deadline)"), (APPEND, "")),
     "scheduler-leaves-queue", "the futex queue changed without the futex lock"),
    ("a thread is sent although this was not asked for", FUTEX,
     ((NOT_ASKED, ""),),
     "timeout-before-take", "only a thread that was made ready is sent"),
    ("a cancelled block asks for the send", SCHEDULER,
     (("    return SchedulerReadyResult_BLOCK_CANCELLED;\n", "    return SchedulerReadyResult_SEND_NEEDED;\n"),),
     "wake-before-switch", "only a thread that was made ready is sent"),
    ("a thread is not sent although this was asked for", FUTEX,
     ((NOT_ASKED, "        if (readyResult == SchedulerReadyResult_SEND_NEEDED) {\n            continue;\n        }\n"),),
     "wake", "g_sentCount == 1"),
    ("a thread is sent under the futex lock", FUTEX,
     ((MAKE_READY, MAKE_READY + "            if (readyResult == SchedulerReadyResult_SEND_NEEDED) {\n"
       "                (void)SchedulerSendReadyObject(schedulerObject);\n"
       "                readyResult = SchedulerReadyResult_NOT_BLOCKED;\n            }\n"),),
     "lock-order", "a thread is sent without the futex lock"),
    ("the record is read after the unlock", FUTEX,
     ((SEND, SEND.replace("schedulerObject", "((struct __FutexWaiter*)element->value)->SchedulerObject")),),
     "later-wait", "the record is not read after the unlock"),
    ("a failed send ends the wake", FUTEX,
     ((SEND_ERROR, SEND_ERROR + "            break;\n"),),
     "send-failure", "the wake goes on after a failed send"),
    ("the operation of a wait is left out", FUTEX,
     ((OPERATION, ""),),
     "operation", "the operation is applied before the switch"),
    ("the operation comes before the thread is queued", FUTEX,
     ((OPERATION, ""), (BLOCK_START, OPERATION + BLOCK_START)),
     "operation", "!__IsFutexLocked()"),
    ("the operation comes before the unlock", FUTEX,
     ((OPERATION, ""), (BLOCK_UNLOCK, APPEND + OPERATION + BLOCK_UNLOCK[len(APPEND):])),
     "operation", "!__IsFutexLocked()"),
    ("the thread is queued after the operation, with the lock released in between", FUTEX,
     ((OPERATION, ""),
      (BLOCK_START, "    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);\n" + OPERATION +
       "    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);\n" + BLOCK_START)),
     "operation", "the thread is queued before the operation"),
    ("the operation comes after the switch", FUTEX,
     ((OPERATION, ""), (YIELD, YIELD + OPERATION)),
     "operation", "the operation is applied before the switch"),
    ("the wake of the operation comes before the change", FUTEX,
     ((OPERATION, OPERATION.replace("        FutexPerformOperation(futex2, operation);\n", "").replace(
         "    }\n", "        FutexPerformOperation(futex2, operation);\n    }\n")),),
     "operation", "the operation is applied before its wake"),
    ("the operation wakes nobody", FUTEX,
     (("        FutexWake(futex2, count, flags);\n", ""),),
     "operation", "the operation wakes a waiter before the switch"),
)


def build_and_run(output, case=None, source=None, mutant=None):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions", "-g",
             "-DMOLLENOS", "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=",
             "-DKERNELABI=", "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t",
             "-DNDEBUG", "-Wno-macro-redefined",
             "-fsanitize=undefined", "-fno-sanitize-recover=all"]
    for include in ("kernel/include", "boot/include", "librt/libc/include",
                    "librt/libos/include", "librt/libddk/system/include", "librt/libds/include",
                    "librt/libgracht/include", "librt/libacpi/source/include"):
        flags += ["-I", str(ROOT / include)]
    if mutant is not None:
        flags += [f'-D{SOURCE_DEFINES[source]}="{mutant.as_posix()}"']
    binary = output / "test"
    subprocess.run([*flags, str(TEST), "-o", str(binary)], check=True)
    return subprocess.run([str(binary)] + ([case] if case else []), timeout=30,
                          capture_output=mutant is not None, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    parser.add_argument("--case")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-futex-wake-timeout-") as directory:
        output = Path(directory)
        build_and_run(output, args.case).check_returncode()
        if not args.mutation_check:
            return

        for name, source, replacements, case, expected in MUTATIONS:
            text = (ROOT / source).read_text()
            for old, new in replacements:
                assert text.count(old) == 1, f"{name}: {old}"
                text = text.replace(old, new)
            mutant = output / Path(source).name
            mutant.write_text(text)
            result = build_and_run(output, case, source, mutant)
            failure = result.stdout.strip()
            if result.returncode != 1 or not failure.startswith(f"{case}, line") or expected not in failure:
                raise AssertionError(f"Mutation did not fail at its check: {name}\nExit status: {result.returncode}\n"
                                     f"{result.stdout}{result.stderr}")
            print("Rejected mutation:", name, "at", failure, flush=True)


if __name__ == "__main__":
    main()
