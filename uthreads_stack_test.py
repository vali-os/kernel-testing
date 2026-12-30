"""Check demand-paged stack allocation, LIFO caching, and trimming in uthreads.

Builds uthreads_stack_test.c with the real librt/libos/uthreads/stack.c and
librt/libos/uthreads/job.c against fake memory adapters. Also verifies the
32-bit USCHED_DEFAULT_STACK_SIZE value (256 KiB). With --mutation-check,
mutated copies of stack.c must fail at an assertion.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STACK = "librt/libos/uthreads/stack.c"
JOB = "librt/libos/uthreads/job.c"
TEST = "testing/uthreads_stack_test.c"

SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
COMMON_FLAGS = [
    "-std=gnu11", "-DVALI", "-DTESTING", "-fms-extensions", "-g",
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-unused-function", "-Wno-format",
    *SANITIZE,
]

MUTATIONS = (
    ("commits pages upfront",
     "MEMORY_STACK | MEMORY_READ | MEMORY_WRITE,",
     "MEMORY_STACK | MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE,"),
    ("omits guard page flag",
     "MEMORY_STACK | MEMORY_READ | MEMORY_WRITE,",
     "MEMORY_READ | MEMORY_WRITE,"),
    ("returns stack top instead of base",
     "*stackBaseOut = (void*)((uintptr_t)stackTop - alignedSize);",
     "*stackBaseOut = stackTop;"),
    ("skips size alignment",
     "aligned = ((size_t)requestedSize + pageSize - 1) & ~(pageSize - 1);",
     "aligned = (size_t)requestedSize;"),
    ("allows zero size",
     "if (requestedSize == 0 || pageSize == 0) {",
     "if (pageSize == 0) {"),
    ("ignores cache cap",
     "if (g_cachedCount < __USCHED_STACK_CACHE_LIMIT) {",
     "if (g_cachedCount < __USCHED_STACK_CACHE_LIMIT + 1U) {"),
    ("caches committed watermark stack",
     "return (attributes & MEMORY_COMMIT) == 0;",
     "return true;"),
    ("caches on query error",
     "if (oserr != OS_EOK) {\n        WARNING(\"__stack_can_cache: querying watermark page 0x%llx failed: %u\",\n                (unsigned long long)(uintptr_t)watermarkAddress, oserr);\n        return false;\n    }",
     "if (oserr != OS_EOK) {\n        return true;\n    }"),
    ("caches discarded stacks",
     "if (mode == UschedStackRelease_REUSE &&",
     "if (true &&"),
    ("caches custom sizes on allocate",
     "if (alignedSize == USCHED_DEFAULT_STACK_SIZE) {",
     "if (true) {"),
    ("caches custom sizes on release",
     "stackSize == USCHED_DEFAULT_STACK_SIZE &&",
     "true &&"),
    ("reuses FIFO instead of LIFO",
     "entry->next = g_cachedStacks;\n        g_cachedStacks = entry;",
     "if (g_cachedStacks == NULL) { entry->next = NULL; g_cachedStacks = entry; } else { struct __cached_stack* tail = g_cachedStacks; while (tail->next != NULL) tail = tail->next; entry->next = NULL; tail->next = entry; }"),
)


def includes(option, *paths):
    return [option + str(ROOT / path) for path in paths]


def check_32bit_default():
    compiler = os.environ.get("CC", "clang")
    resource_dir = subprocess.check_output(
        [compiler, "-print-resource-dir"], text=True
    ).strip()
    with tempfile.TemporaryDirectory(prefix="vali-uthreads-stack-32-") as directory:
        source = Path(directory) / "check32.c"
        source.write_text(
            "#include <os/usched/job.h>\n"
            "_Static_assert(__BITS == 32, \"expected 32-bit __BITS\");\n"
            "_Static_assert(USCHED_DEFAULT_STACK_SIZE == 256U * 1024U, \"expected 256 KiB default\");\n"
        )
        cmd = [
            compiler,
            "-target", "i686-unknown-elf",
            "-ffreestanding", "-nostdinc", "-std=gnu11", "-fms-extensions",
            "-fsyntax-only",
            "-I" + resource_dir + "/include",
            *includes("-I", "librt/libos/include", "librt/libc/include", "librt/libddk/system/include", "librt/libds/include"),
            str(source),
        ]
        subprocess.run(cmd, check=True)
        print("stack: 32-bit default (256 KiB) verified", flush=True)


def run_once(mutation=None, mutant_path=None):
    with tempfile.TemporaryDirectory(prefix="vali-uthreads-stack-") as directory:
        output = Path(directory)
        flags = [
            *COMMON_FLAGS,
            *includes("-I", "testing/include", "librt/libos/include", "librt/libos/uthreads"),
            *includes("-isystem", "librt/libds/include", "librt/libddk/system/include"),
            "-idirafter", str(ROOT / "librt/libc/include"),
            "-Derrno_t=int",
            "-include", "time.h",
        ]
        sources = [TEST, JOB, str(mutant_path) if mutant_path else STACK]
        binary = output / "test"
        subprocess.run(
            [os.environ.get("CC", "clang"), *flags,
             *[str(ROOT / s) if not os.path.isabs(s) else s for s in sources],
             "-o", str(binary)],
            check=True,
        )
        result = subprocess.run(
            [str(binary)],
            timeout=15,
            capture_output=mutation is not None,
        )
        if mutation is None:
            result.check_returncode()
        elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
            raise AssertionError(
                f"Mutation did not fail at an assertion: {mutation}\n"
                f"Exit status: {result.returncode}\n"
                + (result.stdout + result.stderr).decode(errors="replace")
            )
        else:
            print("Rejected mutation:", mutation, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    check_32bit_default()
    run_once()
    if not args.mutation_check:
        return

    original = (ROOT / STACK).read_text()
    for name, old, new in MUTATIONS:
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-uthreads-stack-mutant-") as directory:
            mutant = Path(directory) / "stack.c"
            mutant.write_text(original.replace(old, new))
            run_once(mutation=name, mutant_path=mutant)
    print(f"Rejected {len(MUTATIONS)} uthreads stack mutations")


if __name__ == "__main__":
    main()
