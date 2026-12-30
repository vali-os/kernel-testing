"""Check how the start-up code reads the messages of the runtime's client.

The test builds testing/client_reader_test.c three times, with the start-up
code of a console program (librt/libcrt/console.c), of a service (service.c)
and of a driver (module.c). Each build includes librt/libcrt/client.c. Each case
runs in a process of its own, as a case ends with the modelled program. With
--mutation-check, each mutation below is applied to a copy of one source and
must make a case fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

CLIENT = "librt/libcrt/client.c"
CONSOLE = "librt/libcrt/console.c"
SERVICE = "librt/libcrt/service.c"
MODULE = "librt/libcrt/module.c"

# Each source with the macro that selects a copy of it.
SOURCE_MACROS = {CLIENT: "CLIENT_SOURCE", CONSOLE: "CONSOLE_SOURCE", SERVICE: "SERVICE_SOURCE", MODULE: "MODULE_SOURCE"}

# Each kind of program: the flags that pick its start-up code, and that source.
KINDS = {"console": ([], CONSOLE), "service": (["-DSTART_SERVICE"], SERVICE), "module": (["-DSTART_MODULE"], MODULE)}

# Seconds a case may take. The model finds a program that hangs by itself, so
# this only ends a case that loops outside the model.
CASE_TIMEOUT = 20

READ = "__crt_client_read_message();\n"
YIELD = "        usched_job_yield();\n"
YIELD_BUSY = YIELD + "    } else if (errno == ENOMEM) {\n"
YIELD_NO_BUFFER = YIELD + "    } else if (errno != ENODATA"
ADD_CLIENT = """    if (ioset_ctrl(
            setDescriptor, IOSET_ADD,
"""

# name, source, text, replacement
MUTATIONS = (
    ("the reader job is not started", CONSOLE,
     "    if (usched_job_queue(__ClientReaderMain, NULL) == UUID_INVALID) {", "    if (0) {"),
    ("a reader that cannot be queued is ignored", CONSOLE, "        ThreadsFastExit(-ENOMEM);\n", ""),
    ("the client is not added to the set", CONSOLE, ADD_CLIENT, ADD_CLIENT.replace("if (", "if (0 && ")),
    ("the client is not level-triggered", CONSOLE, "IOSETIN | IOSETCTL | IOSETLVT", "IOSETIN | IOSETCTL"),
    ("a set that cannot be created is ignored", CONSOLE, "    if (setDescriptor < 0) {", "    if (0) {"),
    ("the message of an event is not read", CONSOLE, "            " + READ, ""),
    ("the reader does not end with its set", CONSOLE, "            break;\n", "            continue;\n"),
    ("the end of the set is logged as an error", CONSOLE,
     "            if (errno != EBADF && errno != ENOENT) {", "            if (1) {"),
    ("a failed wait is not logged", CONSOLE,
     "            if (errno != EBADF && errno != ENOENT) {", "            if (0) {"),
    ("the reader does not end when it is cancelled", CONSOLE,
     "    while (usched_is_cancelled(cancellationToken) == false) {", "    while (1) {"),
    ("a service does not yield on EBUSY", SERVICE,
     "                " + READ, "                gracht_client_wait_message(GetGrachtClient(), NULL, 0);\n"),
    ("a driver does not yield on EBUSY", MODULE,
     "                " + READ, "                gracht_client_wait_message(GetGrachtClient(), NULL, 0);\n"),
    ("the reader does not yield on EBUSY", CLIENT, YIELD_BUSY, YIELD_BUSY.replace(YIELD, "")),
    ("a busy client is logged", CLIENT, YIELD_BUSY,
     YIELD_BUSY.replace(YIELD, YIELD + "        ERROR(\"the client is busy\");\n")),
    ("the reader does not yield without a buffer", CLIENT, YIELD_NO_BUFFER, YIELD_NO_BUFFER.replace(YIELD, "")),
    ("a missing buffer is logged", CLIENT, YIELD_NO_BUFFER,
     YIELD_NO_BUFFER.replace(YIELD, YIELD + "        ERROR(\"no buffer\");\n")),
    ("an empty client is logged", CLIENT, "errno != ENODATA && errno != ENOENT", "errno != ENOENT"),
    ("the answer to a given up request is logged", CLIENT, "errno != ENODATA && errno != ENOENT", "errno != ENODATA"),
    ("a broken message is not logged", CLIENT, "errno != ENODATA && errno != ENOENT", "0"),
)


def build(output, kind, replaced=None, replacement=None):
    """Compiles the test for a kind of program. replaced is a source that replacement is used for."""
    options, _ = KINDS[kind]
    binary = output / "test"
    command = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
               "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG", "-DVALI",
               "-DMOLLENOS", "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-I" + str(output)]
    command += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    command += options
    if replaced is not None:
        command.append(f'-D{SOURCE_MACROS[replaced]}="{replacement}"')
    subprocess.run(command + [str(ROOT / "testing/client_reader_test.c"), "-o", str(binary)], check=True)
    return binary


def run_cases(binary):
    """Runs every case. Returns the name and the result of the first that failed, or None."""
    environment = {**os.environ, "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "") + ":detect_leaks=0"}
    names = subprocess.run([str(binary)], check=True, capture_output=True, text=True, env=environment,
                           timeout=CASE_TIMEOUT).stdout.split()
    if not names:
        raise AssertionError("the test has no cases")
    for name in names:
        result = subprocess.run([str(binary), name], capture_output=True, text=True, env=environment,
                                timeout=CASE_TIMEOUT)
        if result.returncode != 0:
            return name, result
    return None


def check_mutation(output, name, source, before, after):
    """Every kind of program that uses the source must reject the mutation."""
    original = (ROOT / source).read_text()
    if original.count(before) != 1:
        raise AssertionError(f"mutation text is not found exactly once: {name}")
    mutant = output / "mutant.c"
    mutant.write_text(original.replace(before, after))
    for kind, (_, start) in KINDS.items():
        if source not in (CLIENT, start):
            continue
        failure = run_cases(build(output, kind, source, mutant))
        if failure is None or failure[1].returncode != 1 or "line " not in failure[1].stdout:
            raise AssertionError(f"mutation was not rejected by a check: {name} ({kind}): {failure}")
        print(f"mutation rejected: {name} ({kind}, case {failure[0]})", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-client-reader-") as directory:
        output = Path(directory)
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/device.gr"),
                        "--out", directory, "--lang-c", "--client"], check=True)
        for kind in KINDS:
            failure = run_cases(build(output, kind))
            if failure is not None:
                raise SystemExit(f"{kind}: case {failure[0]} failed: {failure[1].stdout}{failure[1].stderr}")
            print(f"Client reader of a {kind}: every case passed", flush=True)

        if args.mutation_check:
            for mutation in MUTATIONS:
                check_mutation(output, *mutation)
            print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
