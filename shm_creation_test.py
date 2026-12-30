"""Run SHM creation failures against the production handle table.

--mutation-check also builds copies of kernel/memory/shm/shm.c with one known
mistake each in the wake of waiting senders, and requires every copy to fail at
an assertion.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile
from handle_lifetime_test import SHIMS

ROOT = Path(__file__).resolve().parents[1]
SHM = "kernel/memory/shm/shm.c"
IPC = "kernel/memory/shm/ipc.c"
WAKE_CONDITION = "    if (SHM_KIND(shmBuffer->Flags) == SHM_IPC && shmBuffer->KernelMapping != 0) {\n"
WAKE_BLOCK = WAKE_CONDITION + "        SHMIPCWakeSenders(shmBuffer);\n    }\n"
UNMAPPED = "        shmBuffer->KernelMapping = 0;\n"
WAKE = "    oserr = FutexWake(&stream->producer_wait_word, INT_MAX, 0);\n"
# The mutant without the check for a kernel mapping reads through a null pointer,
# and UBSan stops it with this report and exit status 1.
NULL_MAPPING = "wake without a kernel mapping"
NULL_MAPPING_REPORT = b"runtime error: member access within null pointer"
MUTATIONS = (
    ("no wake for the senders of a ring that goes away", SHM, ((WAKE_BLOCK, ""),)),
    ("wake after the ring was unmapped", SHM,
     ((WAKE_BLOCK, ""),
      (UNMAPPED, "        if (SHM_KIND(shmBuffer->Flags) == SHM_IPC) {\n            SHMIPCWakeSenders(shmBuffer);\n        }\n"
       + UNMAPPED))),
    ("wake for every kind of buffer", SHM,
     ((WAKE_CONDITION, "    if (shmBuffer->KernelMapping != 0) {\n"),)),
    (NULL_MAPPING, SHM,
     ((WAKE_CONDITION, "    if (SHM_KIND(shmBuffer->Flags) == SHM_IPC) {\n"),)),
    ("wake only when the sleeper bit is set", IPC,
     ((WAKE, "    if ((atomic_load(&stream->producer_wait_word) & 1) == 0) {\n        return;\n    }\n" + WAKE),)),
    ("wake one sender", IPC, ((WAKE, WAKE.replace("INT_MAX", "1")),)),
    ("wake the readers", IPC, ((WAKE, WAKE.replace("producer", "consumer")),)),
)


def run_test(shm_source, ipc_source=IPC, mutation=None):
    """Build and run the test with the given shm.c/ipc.c. A mutation must fail at an assertion."""
    with tempfile.TemporaryDirectory(prefix="vali-shm-creation-") as directory:
        output = Path(directory)
        for name, source in SHIMS.items():
            if name == "memoryspace.h":
                continue
            if name == "threading.h":
                source = "#pragma once\n" + source
                source += "\n#include <os/types/time.h>\ntypedef struct Thread Thread_t;\n"
            path = output / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
                 "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=",
                 "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror",
                 "-fms-extensions", "-fasm-blocks", "-ffunction-sections", "-fdata-sections",
                 "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
                 "-g", "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in
                  ("testing/include", "kernel/include", "librt/libos/include")]
        flags += ["-isystem" + str(ROOT / path) for path in
                  ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
        # A mutant of shm.c lies in another directory than its private headers.
        flags += ["-iquote", str(ROOT / "kernel/memory/shm")]
        binary = str(output / "shm-creation")
        sources = ("testing/shm_creation_test.c", shm_source,
                   "kernel/memory/shm/backing.c", "kernel/memory/shm/mapping.c", ipc_source,
                   "kernel/memory/shm/view.c",
                   "kernel/memory/space/mapping.c",
                   "librt/libds/hashtable.c", "librt/libds/queue.c", "librt/libds/streambuffer.c")
        subprocess.run(flags + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        result = subprocess.run([binary], env=environment, timeout=10, capture_output=mutation is not None)
        if mutation is None:
            result.check_returncode()
        elif mutation == NULL_MAPPING and result.returncode == 1 and NULL_MAPPING_REPORT in result.stderr:
            return
        elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
            raise AssertionError(
                f"Mutation did not fail at an assertion: {mutation}\n"
                f"Exit status: {result.returncode}\n"
                + (result.stdout + result.stderr).decode(errors="replace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_test(SHM)
    if not args.mutation_check:
        return

    for name, target_path, changes in MUTATIONS:
        text = (ROOT / target_path).read_text()
        for old, new in changes:
            assert text.count(old) == 1, name
            text = text.replace(old, new)
        with tempfile.TemporaryDirectory(prefix="vali-shm-creation-mutation-") as directory:
            mutant = Path(directory) / Path(target_path).name
            mutant.write_text(text)
            if target_path == SHM:
                run_test(str(mutant), IPC, name)
            else:
                run_test(SHM, str(mutant), name)
        print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
