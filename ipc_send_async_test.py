"""Run IPC sends with an async context through the real kernel wait records.

kernel/ipc.c, the streambuffer with its kernel wait, kernel/sync/futex.c and
kernel/sync/async_queue.c run together. The test plays the part of the job in
userspace. Run with: python3 testing/ipc_send_async_test.py
--mutation-check also builds copies of these sources with one known mistake
each, and requires every copy to fail at an assertion.
"""
import argparse
from pathlib import Path
import tempfile

from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
IPC = "kernel/ipc.c"
STREAMBUFFER = "librt/libds/streambuffer.c"
SUPPORT = "librt/libds/support/ds.c"
SOURCES = ("testing/ipc_send_async_test.c", IPC, STREAMBUFFER, SUPPORT, "kernel/sync/futex.c",
           "kernel/sync/async_queue.c", "librt/libds/list.c")
# support/ds.c passes the text of dstrace on as a format, which clang warns about.
# testing/include/ioset.h leaves the event flags out.
FLAGS = ("-D__LIBDS_KERNEL__", "-D__LIBDS_KERNEL_BUILD", "-D_GNU_SOURCE", "-DIOSETIN=1",
         "-Wno-format-security", "-Wno-sign-compare", "-Wno-unused-parameter", "-Wno-unused-function")

MUTATIONS = (
    ("the wait forks the thread of the caller", SUPPORT,
     "    if (asyncContext != NULL) {\n        return FutexWaitAsync(\n            asyncContext,\n"
     "            params->Futex0,\n            params->Expected0,\n            params->Flags & FUTEX_FLAG_PRIVATE\n"
     "        );\n    }\n    return FutexWait(\n        NULL,\n",
     "    return FutexWait(\n        asyncContext,\n"),
    ("the record is private to the process of the sender", SUPPORT,
     "            params->Flags & FUTEX_FLAG_PRIVATE\n",
     "            FUTEX_FLAG_PRIVATE\n"),
    ("a send starts over after it got a record", IPC,
     "        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {\n",
     "        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED && oserr != OS_EFORKED) {\n"),
    ("a waiting send keeps its reference on the receiver", IPC,
     "    if (oserr != OS_EOK) {\n        ReleaseGlobalHandle(destinationGlobalHandleID);\n",
     "    if (oserr != OS_EOK) {\n        if (oserr != OS_EFORKED) {\n"
     "            ReleaseGlobalHandle(destinationGlobalHandleID);\n        }\n"),
    ("a waiting writer does not set the sleeper bit", STREAMBUFFER,
     "    expected = atomic_fetch_or(wait_word, STREAMBUFFER_WAIT_SLEEPER) | STREAMBUFFER_WAIT_SLEEPER;\n",
     "    expected = atomic_load(wait_word);\n"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("ipc-send-async-test", "async_queue.h", SOURCES, FLAGS)
    if not args.mutation_check:
        return

    for name, path, old, new in MUTATIONS:
        original = (ROOT / path).read_text()
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-ipc-send-async-mutation-") as directory:
            mutant = Path(directory) / Path(path).name
            mutant.write_text(original.replace(old, new))
            sources = tuple(str(mutant) if source == path else source for source in SOURCES)
            run_host_test("ipc-send-async-mutant", "async_queue.h", sources, FLAGS, mutation=name)
            print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
