"""Test the threads that gracht makes with pthreads (librt/libgracht/include/thread_api.h).

The test builds testing/gracht_threads_test.c on the host with the real header, once with
ASan and UBSan and once with TSan. malloc, free, pthread_create and pthread_join are
wrapped. Each case runs in a process of its own. With --mutation-check, each mutation
below is applied to a copy of the header in a directory of its own. It must make a case
fail at a check or at a sanitizer. A mutant that does not build, or that hangs, stops the
runner.

Run with: python3 testing/gracht_threads_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "librt/libgracht/include/thread_api.h"

WRAPPED = ("malloc", "free", "pthread_create", "pthread_join")

# Seconds a case may take. This only ends a case that hangs.
CASE_TIMEOUT = 60

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

START = "struct gracht_thread_start {\n"
JOIN = "// exitCode can be NULL when the caller does not need the result.\n"
END = "\n#elif defined(_WIN32)\n"
OLD_JOIN = "#define thrd_join(thr, ret)          pthread_join(thr, (void**)ret)\n"
OLD_CREATE = "#define thrd_create(thrp, func, arg) pthread_create(thrp, NULL, func, arg)\n"
FREE = "        free(start);\n"


def replace_part(first, last, new):
    """Returns a function that replaces the text from first up to last."""
    def change(text):
        start = text.index(first)
        return text[:start] + new + text[text.index(last, start):]
    return change


# name, text, replacement. A function takes the text and returns the mutant.
MUTATIONS = (
    ("both macros from before the change", replace_part(START, END, OLD_JOIN + OLD_CREATE)),
    ("the join from before the change", replace_part(JOIN, END, OLD_JOIN)),
    ("the create from before the change", replace_part(START, JOIN, OLD_CREATE)),
    ("the result of the thread is lost", "    return (void*)(intptr_t)start.function(start.argument);\n",
     "    (void)start.function(start.argument);\n    return NULL;\n"),
    ("the result has 8 bits", "(int)(intptr_t)result", "(int)(uint8_t)(intptr_t)result"),
    ("the thread gets no argument", "    start->argument = argument;\n",
     "    (void)argument;\n    start->argument = NULL;\n"),
    ("the record is not freed", "    free(context);\n", ""),
    ("the record is freed after the function has returned", replace_part(
        "    free(context);\n", "}\n", "    void* result = (void*)(intptr_t)start.function(start.argument);\n"
        "    free(context);\n    return result;\n")),
    ("the record is read after it was freed",
     "    struct gracht_thread_start start = *(struct gracht_thread_start*)context;\n"
     "\n    free(context);\n    return (void*)(intptr_t)start.function(start.argument);\n",
     "    struct gracht_thread_start* start = context;\n\n    free(context);\n"
     "    return (void*)(intptr_t)start->function(start->argument);\n"),
    ("the record is not freed when there is no thread", FREE, ""),
    ("a thread that was not made is not noticed", "start) != 0) {", "start) == -1) {"),
    ("missing memory for the record is not noticed", "    if (start == NULL) {", "    if (0) {"),
    ("a join without a place for the result writes it",
     "    if (exitCode != NULL) {\n        *exitCode = (int)(intptr_t)result;\n",
     "    if (1) {\n        *exitCode = (int)(intptr_t)result;\n"),
    ("a broadcast wakes one thread only", "#define cnd_broadcast pthread_cond_broadcast\n",
     "#define cnd_broadcast pthread_cond_signal\n"),
    ("a failed join is not noticed", "    if (pthread_join(thr, &result) != 0) {",
     "    result = NULL;\n    if (pthread_join(thr, &result) == -1) {"),
)


def build(directory, sanitizer):
    """Builds the test in directory. A copy of the header there is used instead of the real one."""
    (directory / "config.h").write_text("#define HAVE_PTHREAD\n")
    binary = directory / ("test" + sanitizer[0].replace("=", "-").replace(",", "-"))
    # The code from before the change passes a function of another type.
    subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-Wno-incompatible-function-pointer-types", "-pthread", *sanitizer, "-fno-sanitize-recover=all",
                    "-I" + str(directory), "-I" + str(ROOT / "librt/libgracht/include"),
                    str(ROOT / "testing/gracht_threads_test.c"),
                    "-Wl," + ",".join("--wrap=" + name for name in WRAPPED), "-o", str(binary)], check=True)
    return binary


def run_case(binary, name):
    """Runs one case. Returns its output when it failed, or None."""
    result = subprocess.run([str(binary), name], capture_output=True, text=True, timeout=CASE_TIMEOUT)
    return None if result.returncode == 0 else result.stdout + result.stderr


def run_cases(binary):
    """Runs every case. Returns the name and the output of the first that failed, or None."""
    names = subprocess.run([str(binary)], check=True, capture_output=True, text=True,
                           timeout=CASE_TIMEOUT).stdout.split()
    if not names:
        raise AssertionError("the test has no cases")
    for name in names:
        output = run_case(binary, name)
        if output is not None:
            return name, output
    return None


def find_reason(output):
    """Returns the line with the failed check or the report of a sanitizer."""
    for line in output.splitlines():
        if (line.startswith("line ") or "ERROR: AddressSanitizer" in line or "ERROR: LeakSanitizer" in line
                or "WARNING: ThreadSanitizer" in line or "runtime error:" in line):
            return line
    raise AssertionError("a case failed without a check or a sanitizer:\n" + output)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-gracht-threads-") as temporary:
        directory = Path(temporary) / "production"
        directory.mkdir()
        for sanitizer in (ADDRESS, THREAD):
            failure = run_cases(build(directory, sanitizer))
            if failure is not None:
                raise SystemExit("case %s failed (%s):\n%s" % (failure[0], sanitizer[0], failure[1]))
        print("Gracht threads: every case passed", flush=True)
        if not args.mutation_check:
            return

        for number, (reason, *change) in enumerate(MUTATIONS):
            text = HEADER.read_text()
            if len(change) == 1:
                text = change[0](text)
            else:
                before, after = change
                if text.count(before) != 1:
                    raise AssertionError("mutation text is not found exactly once: " + reason)
                text = text.replace(before, after)
            directory = Path(temporary) / f"mutant-{number}"
            directory.mkdir()
            (directory / HEADER.name).write_text(text)
            failure = run_cases(build(directory, ADDRESS))
            if failure is None:
                raise AssertionError("mutation was not rejected: " + reason)
            print(f"mutation rejected: {reason} ({failure[0]}: {find_reason(failure[1])})", flush=True)
        print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
