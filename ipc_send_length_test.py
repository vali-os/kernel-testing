"""Test production IPC length handling with stubbed kernel/queue dependencies.

The reservation fixture mutates the caller's descriptor at the point where a
full queue would wait. This isolates the send contract from queue scheduling.
Run with: python3 testing/ipc_send_length_test.py
--mutation-check changes the deadline copy of IpcContextSendMultiple
(kernel/ipc.c) in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IPC = ROOT / "kernel/ipc.c"
MUTATIONS = (
    ("        if (asyncContext == NULL) {\n            wait.Options.deadline = &wait.Deadline;\n        }\n", "",
     "a synchronous send reads the user deadline"),
    ("        if (asyncContext == NULL) {\n            wait.Options.deadline = &wait.Deadline;",
     "        if (1) {\n            wait.Options.deadline = &wait.Deadline;",
     "a send that can fork gets a pointer into the system call's stack"),
    ("        if (oserr != OS_EOK) {\n            return oserr;\n        }\n        if (asyncContext",
     "        if (oserr != OS_EOK) {\n            oserr = OS_EOK;\n        }\n        if (asyncContext",
     "a deadline that cannot be read is ignored"),
)
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true")
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix="vali-ipc-send-length-") as directory:
    output = Path(directory)
    headers = {
        "os/barrier.h": "",
        "debug.h": "#define TRACE(...)\n#define ERROR(...)\n",
        "handle.h": """
#include <os/types/ipc.h>
oserr_t LookupHandleByPath(const char*, uuid_t*);
oserr_t ReleaseGlobalHandle(uuid_t);
""",
        "handle_set.h": """
#include <os/types/ipc.h>
oserr_t MarkHandle(uuid_t, unsigned int);
""",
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
        "shm.h": """
#include <os/types/ipc.h>
oserr_t SHMAcquireGlobalIPCBuffer(uuid_t, void**);
oserr_t SHMAcquireIPCBufferReference(uuid_t, void**);
""",
    }
    for name, content in headers.items():
        path = output / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)

    binary = output / "test"
    command = [os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-DVALI", "-DKERNELAPI=", "-DKERNELABI=", "-UNDEBUG",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
               "-I" + directory]
    command += ["-I" + str(ROOT / path) for path in
                ("testing/include", "kernel/include", "librt/libos/include", "librt/libds/include")]
    subprocess.run(command + [str(ROOT / "testing/ipc_send_length_test.c"), str(IPC), "-o", str(binary)],
                   check=True)
    subprocess.run([str(binary)], check=True)
    if args.mutation_check:
        rejected = 0
        for before, after, reason in MUTATIONS:
            text = IPC.read_text()
            assert text.count(before) == 1, reason
            mutant = output / "ipc.c"
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [str(ROOT / "testing/ipc_send_length_test.c"), str(mutant),
                                      "-o", str(binary)], check=True)
            if subprocess.run([str(binary)], capture_output=True).returncode == 0:
                raise RuntimeError("Undetected regression: " + reason)
            rejected += 1
            print("Rejected mutation: " + reason, flush=True)
        print(f"{rejected} mutations rejected")
