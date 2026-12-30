"""Exercise DMA and CPU kernel handles in the shared syscall path.

With --mutation-check, mutated copies of kernel/api/dma.c must make the test
fail. A mutation that survives, or that breaks the build, fails the run.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from handle_lifetime_test import SHIMS

ROOT = Path(__file__).resolve().parents[1]


# Each mutation breaks one rule of the storage system call. Every entry
# replaces text that occurs exactly once in kernel/api/dma.c.
MUTATIONS = (
    ("storage kept after a failed copy",
     "    if (status != OS_EOK) {\n        cleanupStatus = SHMDetach(&handle);",
     "    if (false) {\n        cleanupStatus = SHMDetach(&handle);"),
    ("storage call ignores a stopped binding",
     "    } else {\n        status = SHMDeviceOperationCheck(operation);\n        if (status != OS_EOK) {",
     "    } else {\n        if (status != OS_EOK) {"),
)


def _build_and_run(output, flags, environment, extra):
    objects = []
    for index, source in enumerate(("testing/dma_handle_runtime.c", "librt/libds/hashtable.c",
                                    "librt/libds/queue.c", "testing/dma_syscall_test.c")):
        obj = output / (str(index) + ".o")
        subprocess.run(flags + extra + ["-c", str(ROOT / source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    binary = str(output / "dma-syscalls")
    subprocess.run(flags + objects + ["-Wl,--gc-sections", "-o", binary], check=True)
    return subprocess.run([binary], env=environment, capture_output=bool(extra))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-dma-syscall-") as directory:
        output = Path(directory)
        (output / "ioset.h").write_text((ROOT / "librt/libc/include/ioset.h").read_text())
        # Keep the real security context layout and IRQ lock interfaces.
        for name in ("ds/mstring.h", "threading.h", "os/volatile.h"):
            path = output / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(SHIMS[name])
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
                 "-DVALI", "-D__LIBDS_KERNEL__", "-fms-extensions", "-fasm-blocks",
                 "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
                 "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections", "-g",
                 "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in
                  ("testing/include", "kernel/include", "librt/libos/include")]
        flags += ["-isystem" + str(ROOT / path) for path in
                  ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        _build_and_run(output, flags, environment, []).check_returncode()
        if not args.mutation_check:
            return

        original = (ROOT / "kernel/api/dma.c").read_text()
        for name, old, new in MUTATIONS:
            assert original.count(old) == 1, name
            mutant = output / "dma-mutant.c"
            mutant.write_text(original.replace(old, new))
            result = _build_and_run(output, flags, environment,
                                    ['-DKERNEL_API_DMA_SOURCE="' + str(mutant) + '"'])
            # The test's CHECK prints "line N: ..." and exits with 1. A sanitizer
            # report or any other failure does not count as a rejection.
            if (result.returncode != 1 or not result.stdout.startswith(b"line ")
                    and b"\nline " not in result.stdout
                    or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
                raise AssertionError("Undetected mutation: " + name + ": " + str(result))
            print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
