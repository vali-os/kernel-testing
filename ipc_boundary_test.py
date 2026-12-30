"""Build memory/futex syscall forwarding and supported guards with backend fixtures.

--mutation-check changes the deadline copy of ScFutexWait (kernel/api/sync.c)
in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SYNC = ROOT / "kernel/api/sync.c"

MUTATIONS = (
    ("        if (asyncContext == NULL) {\n            deadline = &deadlineCopy;\n        }\n", "",
     "a synchronous wait reads the user deadline"),
    ("        if (asyncContext == NULL) {\n            deadline = &deadlineCopy;", "        if (1) {\n            deadline = &deadlineCopy;",
     "a wait that can fork gets a pointer into the system call's stack"),
    ("        status = MemorySpaceCopyFromUser(&deadlineCopy, deadline, sizeof(OSTimestamp_t));\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n        if (asyncContext",
     "        (void)MemorySpaceCopyFromUser(&deadlineCopy, deadline, sizeof(OSTimestamp_t));\n        if (asyncContext",
     "a deadline that cannot be read is ignored"),
)


def build_and_run(directory, sync_source, check):
    command = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-fasm-blocks", "-DVALI", "-DKERNELAPI=", "-DKERNELABI=",
               '-DPRIxIN="lx"', "-I" + directory,
               "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror",
               "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare", "-ffunction-sections", "-fdata-sections",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    command += ["-I" + str(ROOT / path) for path in
                ("testing/include", "kernel/include", "librt/libos/include")]
    command += ["-isystem" + str(ROOT / path) for path in
                ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
    command += [str(ROOT / "testing/ipc_boundary_test.c"), str(ROOT / "kernel/api/memory.c"), str(sync_source)]
    command += ["-Wl,--gc-sections", "-o", str(Path(directory) / "test")]
    subprocess.run(command, check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(Path(directory) / "test")], check=check, env=environment,
                          capture_output=not check).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-ipc-boundary-") as directory:
        (Path(directory) / "internal").mkdir()
        (Path(directory) / "internal/_utils.h").write_text("/* No libc internals needed by these syscalls. */\n")
        (Path(directory) / "event.h").write_text((ROOT / "librt/libc/include/event.h").read_text())
        build_and_run(directory, SYNC, True)
        if not args.mutation_check:
            return
        rejected = 0
        for before, after, reason in MUTATIONS:
            text = SYNC.read_text()
            assert text.count(before) == 1, reason
            mutant = Path(directory) / "sync.c"
            mutant.write_text(text.replace(before, after))
            if build_and_run(directory, mutant, False) == 0:
                raise RuntimeError("Undetected regression: " + reason)
            rejected += 1
            print("Rejected mutation: " + reason, flush=True)
        print(f"{rejected} mutations rejected")


if __name__ == "__main__":
    main()
