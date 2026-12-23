"""Test the send mode of gracht's Vali link (librt/libgracht/runtime/link/vali-ipc),
and that the receive of a server never waits.

The link's production code runs on the host with the ring calls and the send queues replaced.
Run with: python3 testing/gracht_vali_link_test.py
--mutation-check changes the link code in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LINK = ROOT / "librt/libgracht/runtime/link/vali-ipc"
MUTATIONS = (
    ("shared.c", " || link->send_mode == GRACHT_LINK_VALI_SEND_NO_WAIT", "",
     "a link that never waits uses the queue"),
    ("shared.c", " || errno != EBUSY", "",
     "a message to a receiver that is gone is kept"),
    ("shared.c", "        !gracht_vali_has_queue(link, address)) {", "        1) {",
     "a message does not join the queue of its receiver"),
    ("shared.c", "memory_order_acquire) == 0 ||", "memory_order_acquire) == 9 ||",
     "every send looks for a queue"),
    ("shared.c", "    link->send_mode = mode;\n", "",
     "the mode is not stored"),
    ("client.c", "    gracht_vali_queue_close(link);\n", "",
     "a client link leaves its queues behind"),
    ("server.c", "    gracht_vali_queue_close(link);\n", "",
     "a server link leaves its queues behind"),
    ("server.c", "        IPC_DONTWAIT,\n", "        0,\n",
     "a server waits for a message"),
)
HEADERS = {
    "ipcontext.h": """
#pragma once
#include <time.h>
#include <os/types/ipc.h>
int ipcontext(unsigned int, IPCAddress_t*);
int ipsend(int, IPCAddress_t*, const void*, unsigned int, const struct timespec*);
int iprecv(int, void*, unsigned int, int, const struct timespec*, IPCMessageContext_t*);
""",
    "io.h": "int close(int);\n",
    "internal/_utils.h": "#include <os/osdefs.h>\nuuid_t GetNativeHandle(int);\n",
    "ioset.h": """
#pragma once
#define IOSET_ADD 1
#define IOSET_DEL 3
#define IOSETIN   1
#define IOSETCTL  2
#define IOSETLVT  4
struct ioset_event {
    unsigned int events;
    union { int iod; } data;
};
int ioset_ctrl(int, int, int, struct ioset_event*);
""",
    "inet/socket.h": """
#pragma once
#define AF_LOCAL 1
struct sockaddr_storage { char data[128]; };
""",
    "inet/local.h": """
#pragma once
#define LCADDR_WM0 "/lc/wm0"
#define LCADDR_WM1 "/lc/wm1"
struct sockaddr_lc { int slc_len; int slc_family; char slc_addr[64]; };
#define sstolc(address) ((struct sockaddr_lc*)(address))
""",
    "os/syslog.h": "#define TRACE(...)\n#define WARNING(...)\n#define ERROR(...)\n",
}


def build_and_run(directory, sources, check):
    """Build the test with the given link sources and return the exit code of its run."""
    binary = Path(directory) / "test"
    # The link keeps its functions as pointers of another type, so that check is off.
    command = [os.environ.get("CC", "clang"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
               "-Wno-unused-parameter", "-Wno-unused-function",
               "-DMOLLENOS", "-DVALI", "-UNDEBUG",
               "-fsanitize=address,undefined", "-fno-sanitize=function", "-fno-sanitize-recover=all", "-g",
               "-I" + directory, "-I" + str(LINK)]
    command += ["-I" + str(ROOT / path) for path in
                ("librt/libgracht/include", "testing/include", "librt/libos/include")]
    command += [str(ROOT / "testing/gracht_vali_link_test.c"), *map(str, sources), "-o", str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], check=check, capture_output=not check, timeout=60).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    names = ("client.c", "server.c", "shared.c")
    with tempfile.TemporaryDirectory(prefix="vali-gracht-link-") as directory:
        for name, content in HEADERS.items():
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
        build_and_run(directory, [LINK / name for name in names], True)
        if not args.mutation_check:
            return
        for changed, before, after, reason in MUTATIONS:
            text = (LINK / changed).read_text()
            assert text.count(before) == 1, reason
            mutant = Path(directory) / changed
            mutant.write_text(text.replace(before, after))
            sources = [mutant if name == changed else LINK / name for name in names]
            if build_and_run(directory, sources, False) == 0:
                raise RuntimeError("Undetected regression: " + reason)
            print("Rejected mutation: " + reason, flush=True)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
