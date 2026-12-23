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
FIRST_TRY = "        bytesReserved = streambuffer_write_packet_start(stream, length, &tryOptions, packetCtx);\n"
MUTATIONS = (
    ("tryOptions = { .flags = STREAMBUFFER_NO_BLOCK };", "tryOptions = { .flags = 0 };", "the first try waits"),
    (COMPARE, "            if (0) {\n", "a send with a passed deadline waits"),
    (COMPARE, "            if (1) {\n", "a send with a future deadline does not wait"),
    (COMPARE, COMPARE.replace(">= 0", "> 0"), "a deadline that passes right now waits"),
    (COMPARE, COMPARE.replace("if (", "if (wait->Options.async_context == NULL && "),
     "a caller that can fork still forks"),
    (COMPARE, COMPARE.replace("if (", "if (!OSTimestampIsZero(&wait->Deadline) && "), "a zero deadline waits"),
    (FIRST_TRY, "        SystemTimerGetMonotonicTime(&now);\n" + FIRST_TRY, "the clock is read for every send"),
    ("        if (wait->DeadlineState == __DEADLINE_NOT_CHECKED) {\n", "        if (1) {\n",
     "the clock is read once per message"),
    ("    if (wait->Options.deadline != NULL) {\n", "    if (1) {\n", "a send without a deadline tries twice"),
    ("                    .flags = 0,\n", "                    .flags = STREAMBUFFER_NO_BLOCK,\n",
     "a send without a deadline does not wait"),
    ("        ReleaseGlobalHandle(destinationGlobalHandleID);\n        return OS_ENOENT;\n",
     "        return OS_ENOENT;\n", "a refused send keeps its reference on the receiver"),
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
