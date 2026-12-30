"""Break a block with SchedulerExpediteObject from the thread's own core and from another one.

The real kernel/components/scheduler.c runs on the host. Two host threads play the core
of the thread and the core of the caller, because a caller on another core waits in a
busy loop until the thread was switched out. Every case runs under ASan and UBSan, and
then under TSan. Set CC to the compiler. The test needs pthreads and Linux.
--case NAME runs only the case with that name.
--mutation-check also builds copies of scheduler.c with one known mistake each. Every
copy must fail in the named case, at the check for the broken rule. A call that hangs
fails at the check "the caller returns" after 10 seconds. One copy uses a queue that is
not there, and fails at the report of UBSan.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "testing/scheduler_expedite_test.c"
SCHEDULER = ROOT / "kernel/components/scheduler.c"
ADDRESS = ["-fsanitize=address,undefined"]
THREAD = ["-fsanitize=thread"]
CASE_TIMEOUT = 60

CORE_CHECK = "    if (object->CoreId == ArchProcessorCoreId()) {\n"
WAIT_START = "        while (state == STATE_BLOCKING) {\n"
WAIT = WAIT_START + "            state = atomic_load(&object->State);\n        }\n"
NOT_BLOCKED = "        if (state != STATE_BLOCKED) {\n            return STATE_INVALID;\n        }\n"
EXCHANGE = "atomic_compare_exchange_strong(&object->State, &state, STATE_QUEUEING)"
EXCHANGE_LOOP = "    } while (!" + EXCHANGE + ");\n"
BROKEN = EXCHANGE_LOOP + "    return STATE_QUEUEING;\n"
QUEUE_CHECK = "        if (object->WaitQueueHandle != NULL) {\n            (void)list_remove("
REMOVAL = "            (void)list_remove(object->WaitQueueHandle, &object->Header);\n"
REASON = "        object->TimeoutReason = OS_EINTERRUPTED;\n"
SEND = "        if (resultState == STATE_QUEUEING) {\n            __QueueObjectImmediately(object);\n        }\n"
NOTHING = "    else {\n        TRACE(\"SchedulerExpediteObject object"

RUNS = "the thread cannot run while a caller on another core breaks its block"
STILL_WAITS = "the caller still waits for the switch"
RETURNS = "the caller returns"
# UBSan stops the list code at the missing queue, before a check of the test is reached.
NULL_QUEUE = "runtime error: member access within null pointer of type 'list_t'"

# Name, replacements, the case that must fail and the check that must report it.
MUTATIONS = (
    ("the core check is removed (the old code)",
     ((CORE_CHECK, "    if (1) {\n"),), "no-step-while-running", RUNS),
    ("the core check is inverted",
     ((CORE_CHECK, CORE_CHECK.replace("==", "!=")),), "other-core-waits-then-breaks", RUNS),
    ("the core check accepts a caller on a lower core",
     ((CORE_CHECK, CORE_CHECK.replace("==", ">=")),), "no-step-while-running-on-core-1", RUNS),
    ("the core check accepts a caller on a higher core",
     ((CORE_CHECK, CORE_CHECK.replace("==", "<=")),), "no-step-while-running", RUNS),
    ("the core check only looks for a caller on core 0",
     ((CORE_CHECK, "    if (ArchProcessorCoreId() == 0) {\n"),), "other-core-waits-then-breaks-on-core-1", RUNS),
    ("the own core only counts when it is core 0",
     ((CORE_CHECK, CORE_CHECK.replace(") {", " && object->CoreId == 0) {")),), "own-core-blocking-on-core-1", RETURNS),
    ("the wait is a return",
     ((WAIT, "        if (state == STATE_BLOCKING) {\n            return STATE_INVALID;\n        }\n"),),
     "other-core-waits-then-breaks", STILL_WAITS),
    ("the wait ends at once",
     ((WAIT_START, WAIT_START.replace("STATE_BLOCKING", "STATE_BLOCKED")),),
     "other-core-waits-then-breaks", STILL_WAITS),
    ("the wait goes on until the thread is blocked",
     ((WAIT_START, WAIT_START.replace("== STATE_BLOCKING", "!= STATE_BLOCKED")),),
     "other-core-own-cancel", RETURNS),
    ("the block is cancelled in any state after the wait",
     ((NOT_BLOCKED, ""), (BROKEN, "    } while (0);\n    return ExecuteEvent(object, EVENT_QUEUE);\n")),
     "reblock-before-exchange", RUNS),
    ("a failed exchange is ignored",
     ((EXCHANGE_LOOP, "        (void)" + EXCHANGE + ";\n    } while (0);\n"),),
     "other-core-woken-meanwhile", "the caller removes nothing"),
    ("a failed exchange ends the call",
     ((EXCHANGE_LOOP, "        if (!" + EXCHANGE + ") {\n            return STATE_INVALID;\n        }\n    } while (0);\n"),),
     "reblock-before-exchange", STILL_WAITS),
    ("the reason is stored without a block",
     ((NOTHING, NOTHING.replace("    else {\n", "    else {\n" + REASON)),),
     "other-core-not-blocked", "the reason is left alone"),
    ("the queue is changed without a block",
     ((NOTHING, NOTHING.replace("    else {\n", "    else {\n" + REMOVAL)),),
     "other-core-own-cancel", RUNS),
    ("the thread stays on its queue",
     ((REMOVAL, ""),), "other-core-blocked", "the thread is off its queue before the send"),
    ("the reason is not stored",
     ((REASON, ""),), "other-core-blocked", "the reason is stored before the send"),
    ("the reason is stored after the send",
     ((REASON, ""), (SEND, SEND + REASON)), "other-core-blocked", "the reason is stored before the send"),
    ("the thread is not sent",
     ((SEND, ""),), "other-core-waits-then-breaks", "one wake is sent"),
    ("a block without a queue is not checked for",
     ((QUEUE_CHECK, QUEUE_CHECK.replace("object->WaitQueueHandle != NULL", "1")),),
     "no-queue", NULL_QUEUE),
    ("the own core waits for itself",
     ((CORE_CHECK, "    if (0) {\n"),), "own-core-blocking", RETURNS),
)


def build(directory, sanitizer, source):
    """Builds the test with the given copy of scheduler.c in directory."""
    binary = directory / "test"
    command = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
               "-fms-extensions", "-DMOLLENOS", "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=",
               "-DSERVICEAPI=", "-DSERVICEABI=", "-DNDEBUG", "-Wno-macro-redefined", "-g", "-O1", "-pthread",
               *sanitizer, "-fno-sanitize-recover=all", f'-DSCHEDULER_SOURCE="{source.as_posix()}"']
    for include in ("kernel/include", "boot/include", "librt/libos/include", "librt/libddk/system/include",
                    "librt/libds/include", "librt/libgracht/include", "librt/libacpi/source/include"):
        command += ["-I", str(ROOT / include)]
    # The host's own headers come first, as the test uses pthreads.
    command += ["-idirafter", str(ROOT / "librt/libc/include")]
    subprocess.run([*command, str(TEST), "-o", str(binary)], check=True)
    return binary


def run_case(binary, case):
    """Runs one case. Returns its exit status and its output."""
    try:
        result = subprocess.run([str(binary), case], timeout=CASE_TIMEOUT, capture_output=True, text=True)
    except subprocess.TimeoutExpired:
        raise SystemExit(f"case {case} did not end within {CASE_TIMEOUT} seconds")
    return result.returncode, (result.stdout + result.stderr).strip()


def check_mutation(directory, original, mutation):
    """Requires the named case to fail at the named check."""
    name, replacements, case, expected = mutation
    text = original
    for old, new in replacements:
        assert text.count(old) == 1, f"{name}: {old}"
        text = text.replace(old, new)
    mutant = directory / "scheduler.c"
    mutant.write_text(text)
    status, output = run_case(build(directory, ADDRESS, mutant), case)
    at_check = output.startswith(f"{case}, line") or expected == NULL_QUEUE
    if status != 1 or not at_check or expected not in output:
        raise AssertionError(f"Mutation did not fail at its check: {name}\nExit status: {status}\n{output}")
    print("Rejected mutation:", name, "at", output, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    parser.add_argument("--case")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-scheduler-expedite-") as temporary:
        directory = Path(temporary)
        for name, sanitizer in (("ASan and UBSan", ADDRESS), ("TSan", THREAD)):
            binary = build(directory, sanitizer, SCHEDULER)
            cases = subprocess.run([str(binary)], check=True, capture_output=True, text=True,
                                   timeout=CASE_TIMEOUT).stdout.split()
            if args.case:
                assert args.case in cases, f"there is no case {args.case}"
                cases = [args.case]
            for case in cases:
                status, output = run_case(binary, case)
                if status != 0:
                    raise SystemExit(f"case {case} failed with {name}, exit status {status}:\n{output}")
                if output:
                    print(output)
            print(f"Scheduler expedite: {len(cases)} cases passed with {name}", flush=True)
        if not args.mutation_check:
            return

        original = SCHEDULER.read_text()
        for mutation in MUTATIONS:
            check_mutation(directory, original, mutation)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
