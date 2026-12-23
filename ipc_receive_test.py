"""Build the actual libos IPC functions with only their OS dependencies stubbed.

--mutation-check also builds copies of librt/libos/ipc.c with one known mistake
each in the loop of a send that waits, and requires every copy to fail at an
assertion.
"""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IPC = ROOT / "librt/libos/ipc.c"
AWAIT = "            (void)__SyscallAwaitForkUntil(oserr, asyncContext, deadline);\n"
RESET = "        OSAsyncContextInitialize(asyncContext);\n"
MUTATIONS = (
    ("a send does not reset its context", RESET, ""),
    ("a send that waited is not made again", AWAIT, AWAIT + "            return OS_EOK;\n"),
    ("a send returns the result of its wait", AWAIT,
     "            oserr = __SyscallAwaitForkUntil(oserr, asyncContext, deadline);\n"
     "            if (oserr != OS_EOK) {\n                return oserr;\n            }\n"),
    ("a wait does not get the deadline", AWAIT, AWAIT.replace("deadline", "NULL")),
    ("a send that must wait is reported as failed",
     "(oserr != OS_EFORKED && oserr != OS_EBUSY)", "oserr != OS_EBUSY"),
    ("a send without a free record is reported as failed",
     "(oserr != OS_EFORKED && oserr != OS_EBUSY)", "oserr != OS_EFORKED"),
    ("a job sleeps on a full ring without a deadline",
     "        if (oserr == OS_EBUSY && deadline == NULL) {\n            return oserr;\n        }\n", ""),
    ("a missing record ends a send with a deadline",
     "if (oserr == OS_EBUSY && deadline == NULL) {", "if (oserr == OS_EBUSY) {"),
    ("a thread waits as if it were a job", "if (asyncContext == NULL || (oserr", "if ((oserr"),
    ("a sleep goes past the deadline",
     "if (deadline != NULL && OSTimestampCompare(deadline, &wakeUp) < 0) {",
     "if (deadline == NULL && OSTimestampCompare(&wakeUp, &wakeUp) < 0) {"),
    ("a failed clock is ignored", "            if (oserr != OS_EOK) {\n                return oserr;\n            }\n", ""),
)


def build_and_run(output, ipc_source, mutation=None):
    """Build and run the test with the given ipc.c. A mutation must fail at an assertion."""
    command = [os.environ.get("CC", "cc"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
               "-DVALI", "-fsanitize=address,undefined", "-UNDEBUG", "-ffunction-sections", "-fdata-sections",
               "-I" + str(output), "-I" + str(ROOT / "testing/include"),
               "-I" + str(ROOT / "librt/libos/include"), "-I" + str(ROOT / "librt/libds/include"),
               str(ROOT / "testing/ipc_receive_test.c"), str(ipc_source),
               str(ROOT / "librt/libds/streambuffer.c"),
               "-Wl,--gc-sections", "-o", str(output / "test")]
    command.extend(shlex.split(os.environ.get("IPC_TEST_CFLAGS", "")))
    subprocess.run(command, check=True)
    result = subprocess.run([str(output / "test")], capture_output=mutation is not None)
    if mutation is None:
        result.check_returncode()
    elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
        raise AssertionError(
            f"Mutation did not fail at an assertion: {mutation}\n"
            f"Exit status: {result.returncode}\n"
            + (result.stdout + result.stderr).decode(errors="replace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-ipc-receive-") as directory:
        output = Path(directory)
        (output / "os").mkdir()
        (output / "internal").mkdir()
        (output / "os/syslog.h").write_text("""
#include <errno.h>
#define TRACE(...)
#define ERROR(...)
#define _set_errno(value) (errno=(value))
""")
        (output / "internal/_syscalls.h").write_text("""
#include <os/ipc.h>
oserr_t Syscall_IPCSend(IPCMessage_t**, int, OSTimestamp_t*, OSAsyncContext_t*);
""")
        shutil.copy(ROOT / "librt/libc/include/internal/_async.h", output / "internal/_async.h")
        build_and_run(output, IPC)
        if not args.mutation_check:
            return

        original = IPC.read_text()
        for name, old, new in MUTATIONS:
            assert original.count(old) == 1, name
            mutant = output / "ipc.c"
            mutant.write_text(original.replace(old, new))
            build_and_run(output, mutant, name)
            print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
