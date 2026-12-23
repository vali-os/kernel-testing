"""Check the event loop of services and drivers when the Gracht server has no
free receive buffer, and when an event comes for a message that is read already.

The test builds testing/crt_event_loop_test.c two times, with the start-up code
of a service (librt/libcrt/service.c) and of a driver (module.c). Each build
includes librt/libcrt/server-events.c and the real Gracht server
(librt/libgracht/runtime) with the server side of its Vali link. Each case runs in a process of its own. With
--mutation-check, each mutation below is applied to a copy of one source and
must make a case fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

EVENTS = "librt/libcrt/server-events.c"
SERVICE = "librt/libcrt/service.c"
MODULE = "librt/libcrt/module.c"
SERVER = "librt/libgracht/runtime/server.c"
LINK = "librt/libgracht/runtime/link/vali-ipc/server.c"

# The rest of the server runtime.
RUNTIME = ("server_config.c", "buffer_pool.c", "stream_pool_registry.c", "shared.c", "hashtable.c",
           "control.c", "stack.c", "dispatch_vali.c")

# Each kind of program: the flags that pick its start-up code, and that source.
KINDS = {"service": ([], SERVICE), "module": (["-DSTART_MODULE"], MODULE)}

# Seconds a case may take. The model finds a program that hangs by itself, so
# this only ends a case that loops outside the model.
CASE_TIMEOUT = 20

HANDLE_EVENT = "__crt_server_handle_event(g_server, config.set_descriptor, __crt_get_server_iod(), &events[i]);"
HANDLE_DIRECTLY = "gracht_server_handle_event(g_server, events[i].data.iod, events[i].events);"
PAUSED_WAIT = "    count = ioset_wait(setDescriptor, events, maxEvents, &until);\n"
LISTEN = "        if (__SetServerEvents(setDescriptor, serverDescriptor, IOSETIN | IOSETCTL | IOSETLVT) == 0) {\n"
PAUSE_ENDS = "        g_serverState = __SERVER_LISTENING;\n"
NO_BUFFER = "        // add a line.\n        errno = ENOMEM;\n"
FAILED_RECEIVE = """        if (errno != ENODATA) {
            GRERROR(GRSTR("handle_packet link->ops.server.recv returned %i"), errno);
        }
        server->ops->put_message(server, message);
"""

# name, source, text, replacement
MUTATIONS = (
    ("no pause", EVENTS, "    if (__SetServerEvents(setDescriptor, serverDescriptor, 0) != 0) {", "    if (1) {"),
    ("the loop keeps listening in the pause", EVENTS,
     "    if (__SetServerEvents(setDescriptor, serverDescriptor, 0) != 0) {", "    if (0) {"),
    ("no listening after the pause", EVENTS, LISTEN, "        if (1) {\n"),
    ("a failed listen is ignored", EVENTS, LISTEN, LISTEN.replace("== 0", "<= 0")),
    ("no deadline in the pause", EVENTS, PAUSED_WAIT, PAUSED_WAIT.replace("&until", "NULL")),
    ("the pause is too long", EVENTS, "MICROSECONDS 1000\n", "MICROSECONDS 100000\n"),
    ("the pause also stops other descriptors", EVENTS, PAUSED_WAIT, "    usched_job_sleep(&until);\n    count = 0;\n"),
    ("the end of a wait is logged as an error", EVENTS, "count < 0 && errno != ETIME", "count < 0"),
    ("the pause ends with each request", EVENTS,
     "    } else if (!__HasServerEvent(serverDescriptor, events, count)) {", "    } else {"),
    ("the pause never ends", EVENTS, PAUSE_ENDS, ""),
    ("a service handles requests without the pause", SERVICE, HANDLE_EVENT, HANDLE_DIRECTLY),
    ("a driver handles requests without the pause", MODULE, HANDLE_EVENT, HANDLE_DIRECTLY),
    ("a stopped driver gets a request", MODULE, "            if (__ModuleStopped()) {", "            if (0) {"),
    ("the server logs each try", SERVER, NO_BUFFER, NO_BUFFER + '        GRERROR(GRSTR("no buffer"));\n'),
    ("the receive waits for a message", LINK, "        IPC_DONTWAIT,\n", "        0,\n"),
    ("an empty ring looks like a missing buffer", SERVER, FAILED_RECEIVE,
     FAILED_RECEIVE + "        errno = errno == ENODATA ? ENOMEM : errno;\n"),
    ("an empty ring is logged as an error", SERVER, FAILED_RECEIVE,
     FAILED_RECEIVE.replace("errno != ENODATA", "1")),
    ("a failed receive is not logged", SERVER, FAILED_RECEIVE,
     FAILED_RECEIVE.replace("errno != ENODATA", "0")),
    ("an empty ring costs a receive buffer", SERVER, FAILED_RECEIVE,
     FAILED_RECEIVE.replace("        server->ops->put_message(server, message);\n", "")),
)


def build(output, kind, replaced=None, replacement=None):
    """Compiles the test for a kind of program. replaced is a source that replacement is used for."""
    # The link keeps its functions as pointers of another type, so that check is off.
    options, start = KINDS[kind]
    binary = output / "test"
    command = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
               "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG", "-DVALI",
               "-DMOLLENOS", "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
               "-fsanitize=address,undefined", "-fno-sanitize=function", "-fno-sanitize-recover=all", "-g", "-I" + str(output)]
    command += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/include",
        "librt/libds/include", "librt/libgracht/include", "librt/libgracht/runtime",
        "librt/libgracht/runtime/link/vali-ipc")]
    command += options
    for source, macro in ((start, "START_SOURCE"), (EVENTS, "EVENTS_SOURCE")):
        if source == replaced:
            command.append(f'-D{macro}="{replacement}"')
    command += [str(replacement if replaced == source else ROOT / source) for source in (SERVER, LINK)]
    command += [str(ROOT / "librt/libgracht/runtime" / name) for name in RUNTIME]
    subprocess.run(command + [str(ROOT / "testing/crt_event_loop_test.c"), "-o", str(binary)], check=True)
    return binary


def run_cases(binary):
    """Runs every case. Returns the name and the result of each that failed."""
    environment = {**os.environ, "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "") + ":detect_leaks=0"}
    names = subprocess.run([str(binary)], check=True, capture_output=True, text=True, env=environment,
                           timeout=CASE_TIMEOUT).stdout.split()
    if not names:
        raise AssertionError("the test has no cases")
    results = [(name, subprocess.run([str(binary), name], capture_output=True, text=True, env=environment,
                                     timeout=CASE_TIMEOUT)) for name in names]
    return [(name, result) for name, result in results if result.returncode != 0]


def check_mutation(output, name, source, before, after):
    """Every kind of program that uses the source must reject the mutation."""
    original = (ROOT / source).read_text()
    if original.count(before) != 1:
        raise AssertionError(f"mutation text is not found exactly once: {name}")
    mutant = output / "mutant.c"
    mutant.write_text(original.replace(before, after))
    for kind, (_, start) in KINDS.items():
        if source in (SERVICE, MODULE) and source != start:
            continue
        failures = run_cases(build(output, kind, source, mutant))
        if not failures or any(result.returncode != 1 or "line " not in result.stdout for _, result in failures):
            raise AssertionError(f"mutation was not rejected by a check: {name} ({kind}): {failures}")
        cases = ", ".join(case for case, _ in failures)
        print(f"mutation rejected: {name} ({kind}, {cases})", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-event-loop-") as directory:
        output = Path(directory)
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/device.gr"),
                        "--out", directory, "--lang-c", "--client"], check=True)
        # CMake normally writes this header of libgracht.
        (output / "config.h").write_text("#define HAVE_C11_THREADS\n")
        failed = False
        for kind in KINDS:
            failures = run_cases(build(output, kind))
            for name, result in failures:
                print(f"{kind}: case {name} failed: {result.stdout}{result.stderr}", flush=True)
            failed = failed or bool(failures)
            if not failures:
                print(f"Event loop of a {kind}: every case passed", flush=True)
        if failed:
            raise SystemExit(1)

        if args.mutation_check:
            for mutation in MUTATIONS:
                check_mutation(output, *mutation)
            print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
