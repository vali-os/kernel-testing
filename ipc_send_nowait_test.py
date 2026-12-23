"""Test when an IPC send waits and when it reads the clock (kernel/ipc.c).

The kernel's send runs with the real streambuffer. The wait, the clock and the
handles are replaced by the test. Run with: python3 testing/ipc_send_nowait_test.py
--mutation-check changes the rules of the send in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IPC = ROOT / "kernel/ipc.c"
COMPARE = "            if (OSTimestampCompare(&now, &wait->Deadline) >= 0) {\n"
TRY = "        if (streambuffer_write_packet_start(stream, length, &tryOptions, packetCtx) != 0) {\n"
DEADLINE_CHECK = "        if (wait->DeadlineState == __DEADLINE_NOT_CHECKED) {\n"
NO_DEADLINE = "        if (wait->Options.deadline == NULL) {\n            return OS_EBUSY;\n        }\n\n"
SEND_AGAIN = "(status == OS_EFORKED || status == OS_EBUSY || status == OS_ETIMEOUT)"
WAIT = "        oserr = streambuffer_wait_packet_room(stream, length, &wait->Options);\n"
MUTATIONS = (
    ("tryOptions = { .flags = STREAMBUFFER_NO_BLOCK };", "tryOptions = { .flags = 0 };", "the first try waits"),
    (COMPARE, "            if (0) {\n", "a send with a passed deadline waits"),
    (COMPARE, "            if (1) {\n", "a send with a future deadline does not wait"),
    (COMPARE, COMPARE.replace(">= 0", "> 0"), "a deadline that passes right now waits"),
    (COMPARE, COMPARE.replace("if (", "if (wait->Options.async_context == NULL && "),
     "a caller with an async context waits after its deadline"),
    (COMPARE, COMPARE.replace("if (", "if (!OSTimestampIsZero(&wait->Deadline) && "), "a zero deadline waits"),
    (TRY, "        SystemTimerGetMonotonicTime(&now);\n" + TRY, "the clock is read for every send"),
    (DEADLINE_CHECK, "        if (1) {\n", "the clock is read once per message"),
    (NO_DEADLINE + DEADLINE_CHECK, DEADLINE_CHECK.replace("if (", "if (wait->Options.deadline != NULL && "),
     "a send without a deadline waits"),
    (NO_DEADLINE, "        if (wait->Options.deadline == NULL) {\n            SystemTimerGetMonotonicTime(&now);\n"
     "            return OS_EBUSY;\n        }\n\n", "a send without a deadline reads the clock"),
    (NO_DEADLINE, NO_DEADLINE.replace("OS_EBUSY", "OS_EINCOMPLETE"), "a full ring is reported as a failed send"),
    (WAIT, WAIT + "        if (oserr == OS_EFORKED) {\n            continue;\n        }\n",
     "a send starts over after its wait got a record"),
    ("        if (oserr == OS_ENOTSUPPORTED) {\n            return OS_EBUSY;\n        }\n", "",
     "a send without a free record fails for good"),
    ("        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {\n", "        if (oserr != OS_EOK) {\n",
     "room that comes right before the wait fails the send"),
    ("        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {\n",
     "        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED && oserr != OS_EINVALPARAMS) {\n",
     "a send that is refused for good starts over"),
    (SEND_AGAIN, "(status == OS_EBUSY || status == OS_ETIMEOUT)",
     "a wait record is reported as a failed send"),
    (SEND_AGAIN, "(status == OS_EFORKED || status == OS_ETIMEOUT)",
     "a missing record is reported as a failed send"),
    (SEND_AGAIN, "(status == OS_EFORKED || status == OS_EBUSY)",
     "a passed deadline is reported as a failed send"),
    ("i == 0 && " + SEND_AGAIN, SEND_AGAIN, "a batch that was sent in part is reported as not sent"),
    ("            wait.Options.flags = STREAMBUFFER_NO_BLOCK;\n", "", "a later message of an async batch waits"),
    ("        if (asyncContext != NULL) {\n            wait.Options.flags", "        if (1) {\n            wait.Options.flags",
     "a later message of a thread's batch does not wait"),
    (".flags = 0,", ".flags = STREAMBUFFER_NO_BLOCK,",
     "a send does not wait"),
    ("        ReleaseGlobalHandle(destinationGlobalHandleID);\n        return oserr;\n",
     "        return oserr;\n", "a refused send keeps its reference on the receiver"),
    ("    if (request.SenderHandleID != UUID_INVALID) {\n        ReleaseGlobalHandle(request.SenderHandleID);\n",
     "    if (oserr != OS_EFORKED && request.SenderHandleID != UUID_INVALID) {\n"
     "        ReleaseGlobalHandle(request.SenderHandleID);\n", "a waiting send keeps its reference on the sender"),
    ("            return OS_EINCOMPLETE;\n", "            continue;\n", "a batch goes on after a refused message"),
)
HEADERS = {
    "debug.h": "#define TRACE(...)\n#define ERROR(...)\n",
    "memoryspace.h": """
#include <os/types/ipc.h>
typedef struct MSContextSecurity {
    uuid_t GlobalHandleID;
    uint32_t Capabilities;
} MSContextSecurity_t;
MSContextSecurity_t* MemorySpaceGetSecurityContext(void);
oserr_t MemorySpaceCopyFromUser(void*, const void*, size_t);
""",
    "ioset.h": "#define IOSETIN 1\n",
}


def build_and_run(directory, ipc_source, check):
    """Build the test with the given ipc.c and return the exit code of its run."""
    binary = Path(directory) / "test"
    command = [os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare",
               "-Wno-unused-parameter", "-Wno-unused-function", "-DVALI", "-DKERNELAPI=", "-DKERNELABI=", "-UNDEBUG",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-I" + directory]
    command += ["-I" + str(ROOT / path) for path in
                ("testing/include", "kernel/include", "librt/libos/include", "librt/libds/include")]
    # Only ipc.c calls the counting stand-in of the test, which calls the real function.
    ipc_object = Path(directory) / "ipc.o"
    subprocess.run(command + ["-Dstreambuffer_write_packet_start=TestWritePacketStart", "-c", str(ipc_source),
                              "-o", str(ipc_object)], check=True)
    subprocess.run(command + [str(ROOT / "testing/ipc_send_nowait_test.c"), str(ipc_object),
                              str(ROOT / "librt/libds/streambuffer.c"), "-o", str(binary)], check=True)
    return subprocess.run([str(binary)], check=check, capture_output=not check, timeout=60).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-ipc-send-nowait-") as directory:
        for name, content in HEADERS.items():
            (Path(directory) / name).write_text(content)
        build_and_run(directory, IPC, True)
        if not args.mutation_check:
            return
        text = IPC.read_text()
        for before, after, reason in MUTATIONS:
            assert text.count(before) == 1, reason
            mutant = Path(directory) / "ipc.c"
            mutant.write_text(text.replace(before, after))
            if build_and_run(directory, mutant, False) == 0:
                raise RuntimeError("Undetected regression: " + reason)
            print("Rejected mutation: " + reason, flush=True)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
