"""Run the waits of a job through the real libos, scheduler and kernel futex code.

A job that waits several times in one call must really wait each time, and may
leave no wait record behind. Waits that end at their deadline and waits of a
cancelled job are covered as well. Run with: python3 testing/futex_async_wait_test.py
--mutation-check also builds copies of the sources with one known mistake
each, and requires every copy to fail at an assertion.
--case NAME runs only the test with that name.
The scheduler enters a job with x86-64 assembly, so the test needs such a host.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FUTEX = "librt/libos/futex.c"
SCHEDULER = "librt/libos/uthreads/scheduler.c"
SYNC = "kernel/api/sync.c"
JOB = "librt/libos/uthreads/job.c"
STACK = "librt/libos/uthreads/stack.c"
USER_SOURCES = ("testing/futex_async_wait_test.c", FUTEX, SCHEDULER, JOB, STACK, "librt/libos/uthreads/mutex.c",
                "librt/libos/uthreads/cond.c", "librt/libos/async_queue.c", "librt/libos/event.c",
                "librt/libos/syscalls.c", "librt/libds/streambuffer.c", "librt/libds/support/ds.c",
                "librt/libds/hashtable.c")
KERNEL_SOURCES = ("testing/futex_async_wait_kernel.c", SYNC, "kernel/sync/futex.c",
                  "kernel/sync/async_queue.c", "librt/libds/list.c")
# Jobs switch between stacks that the address sanitizer does not know, so it
# would report false errors.
SANITIZE = ["-fsanitize=undefined"]
COMMON_FLAGS = ["-std=gnu11", "-DVALI", "-DTESTING", "-fms-extensions", "-fasm-blocks", "-g",
                "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
                "-Wno-sign-compare", "-Wno-format-security", "-Wno-format",
                *SANITIZE, "-fno-sanitize-recover=all",
                "-ffunction-sections", "-fdata-sections"]
SOURCE_FLAGS = {
    # The assembly that enters a job overwrites rcx without telling the compiler.
    # Optimized code, as the system is built with, does not use rcx there.
    SCHEDULER: ["-O2"],
    # The test calls the entry of a job itself, see __usched_task_main there.
    JOB: ["-D__usched_task_main=TestTaskMain"],
    # The test counts the records that are linked.
    SYNC: ["-DFutexWaitAsync=TestFutexWaitAsync", "-include", "futex.h"],
}

RESET = ("        if (asyncContext != NULL) {\n            OSAsyncContextInitialize(asyncContext);\n        }\n")
MUTATIONS = (
    ("the reset is removed", FUTEX, RESET, ""),
    ("the reset leaves out the queue", FUTEX,
     "            OSAsyncContextInitialize(asyncContext);\n",
     "            asyncContext->ErrorCode = OS_ESCSTARTED;\n"),
    ("a wake resets the context", FUTEX,
     "        return Syscall_FutexWake(parameters);\n",
     "        if (asyncContext != NULL) {\n            OSAsyncContextInitialize(asyncContext);\n        }\n"
     "        return Syscall_FutexWake(parameters);\n"),
    ("a timed out wait leaves its record", SCHEDULER,
     "        oserr = OSAsyncQueueCancel(&scheduler->queue, syscall->async_context);\n",
     "        syscall->async_context->ErrorCode = OS_ETIMEOUT;\n        oserr = OS_EOK;\n"),
    ("a cancelled job leaves its wait", SCHEDULER,
     "if (__atomic_load_n(&syscall->async_context->ErrorCode, __ATOMIC_ACQUIRE) != OS_ESCSTARTED) {",
     "if (__atomic_load_n(&syscall->async_context->ErrorCode, __ATOMIC_ACQUIRE) != OS_ESCSTARTED ||\n"
     "            (syscall->job->state & JobState_CANCELLED)) {"),
)


def compile_sources(output, sources, flags, replaced, mutant):
    objects = []
    for path in sources:
        source = mutant if path == replaced else ROOT / path
        binary = output / (path.replace("/", "-") + ".o")
        subprocess.run([os.environ.get("CC", "clang"), *COMMON_FLAGS, *flags, *SOURCE_FLAGS.get(path, []),
                        "-c", str(source), "-o", str(binary)], check=True)
        objects.append(str(binary))
    return objects


def includes(option, *paths):
    return [option + str(ROOT / path) for path in paths]


def build_and_run(case=None, mutation=None, replaced=None, mutant=None):
    with tempfile.TemporaryDirectory(prefix="vali-futex-async-wait-") as directory:
        output = Path(directory)
        user = includes("-I", "testing/include", "librt/libos/include", "librt/libos/uthreads")
        user += includes("-isystem", "librt/libds/include", "librt/libddk/system/include")
        user += ["-idirafter", str(ROOT / "librt/libc/include"), "-DTIME_MONOTONIC=3", "-DIOSETSYN=0x8", "-Derrno_t=int"]
        # The headers of Vali expect the types of time.h, and the test sets the clock.
        user += ["-include", "time.h", "-Dtimespec_get=TestGetTime"]
        kernel = includes("-I", "testing/include", "kernel/include", "librt/libos/include")
        kernel += includes("-isystem", "librt/libds/include", "librt/libddk/system/include", "boot/include")
        # kernel/api/sync.c includes a header of libc that it needs nothing from.
        (output / "internal").mkdir()
        (output / "internal/_utils.h").write_text("/* Nothing is needed here. */\n")
        kernel += ["-I" + directory, "-DKERNELAPI=", "-DKERNELABI=", "-D__LIBDS_KERNEL__"]

        objects = compile_sources(output, USER_SOURCES, user, replaced, mutant)
        objects += compile_sources(output, KERNEL_SOURCES, kernel, replaced, mutant)
        binary = output / "test"
        subprocess.run([os.environ.get("CC", "clang"), *SANITIZE, "-Wl,--gc-sections",
                        *objects, "-o", str(binary)], check=True)

        result = subprocess.run([str(binary)] + ([case] if case else []), timeout=30,
                                capture_output=mutation is not None)
        if mutation is None:
            result.check_returncode()
        elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
            raise AssertionError(f"Mutation did not fail at an assertion: {mutation}\n"
                                 f"Exit status: {result.returncode}\n"
                                 + (result.stdout + result.stderr).decode(errors="replace"))
        else:
            print("Rejected mutation:", mutation, "at", result.stderr.decode(errors="replace").split("Assertion")[-1].strip(),
                  flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    parser.add_argument("--case")
    args = parser.parse_args()
    build_and_run(args.case)
    if not args.mutation_check:
        return

    for name, path, old, new in MUTATIONS:
        original = (ROOT / path).read_text()
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-futex-async-wait-mutation-") as directory:
            mutant = Path(directory) / Path(path).name
            mutant.write_text(original.replace(old, new))
            build_and_run(mutation=name, replaced=path, mutant=mutant)


if __name__ == "__main__":
    main()
