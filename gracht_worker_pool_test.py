"""Test the worker threads of a gracht server on the host (librt/libgracht/runtime/dispatch_generic.c),
and the queue of their messages (queue.c).

The test builds testing/gracht_worker_pool_test.c, which includes the real worker pool, with
the real queue, once with ASan and UBSan and once with TSan. Every case runs with both, in
a process of its own. The test holds the threads back where it needs a certain order. With
--mutation-check, each mutation below is applied to a copy of its source in a directory of
its own. It must make a case fail at a check or at a sanitizer. A worker that waits for ever
fails a check too: a wait after the request, a join without a wake for all workers, or the
time limit of the test. THREAD_MUTATIONS must fail their case THREAD_RUNS times in a row
under TSan. A mutant that does not build, or that hangs, stops the runner.

Run with: python3 testing/gracht_worker_pool_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "librt/libgracht/runtime"
DISPATCH = RUNTIME / "dispatch_generic.c"
QUEUE = RUNTIME / "queue.c"

WRAPPED = ("malloc", "free")

# Seconds a case may take. This only ends a case that hangs. The test gives up a wait after
# 10 seconds by itself.
CASE_TIMEOUT = 60

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

# How often a case runs for one of the THREAD_MUTATIONS.
THREAD_RUNS = 3

LOCK = "    mtx_lock(&pool->sync_object);\n"
UNLOCK = "    mtx_unlock(&pool->sync_object);\n"

ROOM = "(unsigned int)numberOfWorkers * SERVER_MESSAGES_PER_WORKER"
NO_MESSAGES = "    if (gr_queue_construct(&pool->messages, " + ROOM + ")) {\n"
CREATE = "        if (thrd_create(&pool->workers[pool->worker_count], worker_dowork, pool) != thrd_success) {\n"
STARTED = "        pool->worker_count++;\n"
START_FAILED = """            gracht_worker_pool_destroy(pool);
            errno = EAGAIN;
            return -1;
"""

ENQUEUE = "    status = gr_queue_enqueue(&pool->messages, recvMessage);\n"
QUEUED = """    if (!status) {
        cnd_signal(&pool->signal);
        return;
    }
"""
REFUSED_LOG = '    GRERROR(GRSTR("gracht_worker_pool_dispatch: no room in the queue for a message"));\n'
REPORT = "    server_report_error(recvMessage, EBUSY);\n"
RETURN_REFUSED = "    server_cleanup_message(pool->server, recvMessage);\n"

LOOP = "    while (pool->state != WORKER_POOL_SHUTDOWN_REQUESTED) {\n"
WAIT = "            cnd_wait(&pool->signal, &pool->sync_object);\n            continue;\n"
TAKEN = "        mtx_unlock(&pool->sync_object);\n\n        GRTRACE"
HANDLE = "        server_invoke_action(pool->server, message);\n"
RETURN_HANDLED = "        server_cleanup_message(pool->server, message);\n        mtx_lock(&pool->sync_object);\n"

STATE = "    pool->state = WORKER_POOL_SHUTDOWN_REQUESTED;\n"
BROADCAST = "    cnd_broadcast(&pool->signal);\n"
REQUEST = LOCK + STATE + BROADCAST + UNLOCK
LEFT = """    while (message) {
        server_cleanup_message(pool->server, message);
"""

# name, source, text, replacement
MUTATIONS = (
    # The faults from before the shared queue.
    ("a message without room is lost", DISPATCH, REFUSED_LOG + REPORT + RETURN_REFUSED, ""),
    ("the pool is created without a worker that did not start", DISPATCH, START_FAILED, "            break;\n"),

    # A message that finds no room.
    ("the client is not told", DISPATCH, REPORT, ""),
    ("the client is told twice", DISPATCH, REPORT, REPORT + REPORT),
    ("the client gets another error", DISPATCH, "recvMessage, EBUSY)", "recvMessage, ENOMEM)"),
    ("a refused message is not returned", DISPATCH, REPORT + RETURN_REFUSED, REPORT),
    ("a refused message is returned twice", DISPATCH, REPORT + RETURN_REFUSED,
     REPORT + RETURN_REFUSED + RETURN_REFUSED),
    ("a refused message is returned before the client is told", DISPATCH, REPORT + RETURN_REFUSED,
     RETURN_REFUSED + REPORT),
    ("a refused message is not logged", DISPATCH, REFUSED_LOG, ""),
    ("a refused message is reported with the lock held", DISPATCH, UNLOCK + QUEUED,
     "    if (status) {\n        server_report_error(recvMessage, EBUSY);\n    }\n" + UNLOCK + QUEUED),
    ("a refused message is logged with the lock held", DISPATCH, UNLOCK + QUEUED,
     '    if (status) {\n        GRERROR(GRSTR("no room"));\n    }\n' + UNLOCK + QUEUED),
    ("a queued message is refused as well", DISPATCH, QUEUED,
     "    if (!status) {\n        cnd_signal(&pool->signal);\n    }\n"),
    ("the queue has room for one worker only", DISPATCH, ROOM, "SERVER_MESSAGES_PER_WORKER"),
    ("the queue has room for one message more", DISPATCH, ROOM, ROOM + " + 1"),

    # The workers.
    ("a new message is not signalled", DISPATCH, QUEUED, QUEUED.replace("        cnd_signal(&pool->signal);\n", "")),
    ("a new message wakes every worker", DISPATCH, QUEUED, QUEUED.replace("cnd_signal", "cnd_broadcast")),
    ("a new message is signalled twice", DISPATCH, QUEUED, QUEUED.replace(
        "        cnd_signal(&pool->signal);\n", "        cnd_signal(&pool->signal);\n" * 2)),
    ("a dispatch takes the lock twice", DISPATCH, UNLOCK + QUEUED, UNLOCK + LOCK + UNLOCK + QUEUED),
    ("a wake without a message is handled", DISPATCH, WAIT, WAIT.replace("            continue;\n", "")),
    ("a wake is taken for a message", DISPATCH, WAIT, WAIT.replace(
        "continue;", "message = gr_queue_dequeue(&pool->messages);")),
    ("a worker holds the lock while it handles a message", DISPATCH,
     TAKEN, "        GRTRACE"),
    ("a message is returned with the lock held", DISPATCH, RETURN_HANDLED,
     "        mtx_lock(&pool->sync_object);\n        server_cleanup_message(pool->server, message);\n"),
    ("a handled message is not returned", DISPATCH, RETURN_HANDLED, "        mtx_lock(&pool->sync_object);\n"),
    ("a message is handled twice", DISPATCH, HANDLE, HANDLE + HANDLE),
    ("a worker ends after one message", DISPATCH, RETURN_HANDLED, RETURN_HANDLED + "        break;\n"),

    # The shutdown.
    ("the shutdown wakes one worker only", DISPATCH, BROADCAST, "    cnd_signal(&pool->signal);\n"),
    ("the shutdown wakes nobody", DISPATCH, BROADCAST, ""),
    ("the workers are not asked to stop", DISPATCH, STATE, ""),
    ("a worker waits before it looks at the request", DISPATCH, LOOP,
     "    cnd_wait(&pool->signal, &pool->sync_object);\n" + LOOP),
    ("a worker does not look at the request", DISPATCH, LOOP, "    while (1) {\n"),
    ("a worker that starts forgets the request", DISPATCH, LOOP, "    pool->state = WORKER_POOL_RUNNING;\n" + LOOP),
    ("the workers handle the messages behind the request", DISPATCH, LOOP,
     "    while (pool->state != WORKER_POOL_SHUTDOWN_REQUESTED || pool->messages.count) {\n"),
    ("the messages behind the request are lost", DISPATCH, LEFT, LEFT.replace("while (message)", "while (0)")),
    ("one message behind the request is returned", DISPATCH, LEFT, LEFT.replace("while (message) {", "if (message) {")
     .replace("    if (message) {", "    for (; message; message = NULL) {")),
    ("the last worker is not joined", DISPATCH, "    for (i = 0; i < pool->worker_count; i++) {",
     "    for (i = 0; i < pool->worker_count - 1; i++) {"),

    # The create.
    ("a worker that did not start is not noticed", DISPATCH, CREATE,
     CREATE.replace(") != thrd_success) {", ") == -100) {")),
    ("the started workers are not stopped", DISPATCH, START_FAILED,
     START_FAILED.replace("            gracht_worker_pool_destroy(pool);\n", "")),
    ("a failed start has no errno", DISPATCH, START_FAILED, START_FAILED.replace("            errno = EAGAIN;\n", "")),
    ("a failed start gives a pool", DISPATCH, CREATE, CREATE + "            *poolOut = pool;\n"),
    ("a missing queue is not noticed", DISPATCH, NO_MESSAGES, NO_MESSAGES.replace(")) {", ") && 0) {")),
    ("the pool leaks without a queue", DISPATCH, "free_pool:\n    free(pool);\n", "free_pool:\n"),
    ("the threads leak without a queue", DISPATCH, "free_workers:\n    free(pool->workers);\n", "free_workers:\n"),
    ("the queue leaks without a lock", DISPATCH, "free_messages:\n    gr_queue_destroy(&pool->messages);\n",
     "free_messages:\n"),
    ("the lock stays without a condition", DISPATCH, "destroy_lock:\n    mtx_destroy(&pool->sync_object);\n",
     "destroy_lock:\n"),
    ("a missing lock is not noticed", DISPATCH, "mtx_init(&pool->sync_object, mtx_plain) != thrd_success",
     "mtx_init(&pool->sync_object, mtx_plain) == -100"),
    ("a missing condition is not noticed", DISPATCH, "cnd_init(&pool->signal) != thrd_success",
     "cnd_init(&pool->signal) == -100"),
    ("a new pool has no state", DISPATCH, "    pool->state        = WORKER_POOL_RUNNING;\n", ""),
    ("a pool without a worker is accepted", DISPATCH, "numberOfWorkers <= 0", "numberOfWorkers < 0"),
    ("the condition is not destroyed", DISPATCH, "    cnd_destroy(&pool->signal);\n", ""),
    ("the queue is not freed", DISPATCH,
     "    gr_queue_destroy(&pool->messages);\n    free(pool->workers);\n    free(pool);\n}\n",
     "    free(pool->workers);\n    free(pool);\n}\n"),

    # The queue.
    ("the first index grows without a bound (the code before the change)", QUEUE,
     "    if (queue->first_index == queue->capacity) {\n        queue->first_index = 0;\n    }\n", ""),
    ("the first index starts again too late", QUEUE, "    if (queue->first_index == queue->capacity) {",
     "    if (queue->first_index > queue->capacity) {"),
    ("the queue takes one pointer less", QUEUE, "queue->count == queue->capacity",
     "queue->count + 1 >= queue->capacity"),
    ("the queue takes one pointer more", QUEUE, "queue->count == queue->capacity", "queue->count > queue->capacity"),
    ("a full queue takes a pointer", QUEUE, "queue->count == queue->capacity", "0"),
    ("the slot behind the last one is used", QUEUE, "queue->count < until_end ?", "queue->count <= until_end ?"),
    ("the position of a new pointer passes 32 bits", QUEUE,
     "queue->count < until_end ? queue->first_index + queue->count : queue->count - until_end",
     "until_end ? (queue->first_index + queue->count) % queue->capacity : 0"),
    ("an empty queue gives a pointer", QUEUE, "    if (!queue->count) {", "    if (0) {"),
    ("a pointer stays in the queue", QUEUE, "    queue->count--;\n", ""),
)

# name, case, text, replacement. Each case makes the order certain, and it failed in 20 of
# 20 runs. In another case the first mutation can hang, as its request can be lost.
THREAD_MUTATIONS = (
    ("the request is written without the lock", "request-before-wait", REQUEST, STATE + BROADCAST),
    ("a worker looks at the request without the lock", "request-in-handler", RETURN_HANDLED,
     "        server_cleanup_message(pool->server, message);\n"
     "        if (pool->state == WORKER_POOL_SHUTDOWN_REQUESTED) {\n            return 0;\n        }\n"
     "        mtx_lock(&pool->sync_object);\n"),
    ("a worker looks at the request before it takes the lock", "request-before-wait", LOCK + LOOP,
     "    if (pool->state == WORKER_POOL_SHUTDOWN_REQUESTED) {\n        return 0;\n    }\n" + LOCK + LOOP),
)


def build(directory, sanitizer, dispatch=DISPATCH, queue=QUEUE):
    """Builds the test with the given sources in directory."""
    (directory / "config.h").write_text("#define HAVE_PTHREAD\n")
    binary = directory / ("test" + sanitizer[0].replace("=", "-").replace(",", "-"))
    subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-label", "-Wno-unused-function", "-pthread", *sanitizer, "-fno-sanitize-recover=all",
                    f'-DDISPATCH_SOURCE="{dispatch}"',
                    "-I" + str(directory), "-I" + str(ROOT / "librt/libgracht/include"),
                    str(ROOT / "testing/gracht_worker_pool_test.c"), str(queue),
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


def write_mutant(directory, reason, source, before, after):
    """Writes a copy of the source with the change to directory."""
    text = source.read_text()
    if text.count(before) != 1:
        raise AssertionError("mutation text is not found exactly once: " + reason)
    directory.mkdir()
    mutant = directory / source.name
    mutant.write_text(text.replace(before, after))
    return mutant


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-gracht-workers-") as temporary:
        temporary = Path(temporary)
        directory = temporary / "production"
        directory.mkdir()
        for sanitizer in (ADDRESS, THREAD):
            failure = run_cases(build(directory, sanitizer))
            if failure is not None:
                raise SystemExit("case %s failed (%s):\n%s" % (failure[0], sanitizer[0], failure[1]))
        print("Gracht worker pool: every case passed", flush=True)
        if not args.mutation_check:
            return

        for number, (reason, source, before, after) in enumerate(MUTATIONS):
            directory = temporary / f"mutant-{number}"
            mutant = write_mutant(directory, reason, source, before, after)
            failure = run_cases(build(directory, ADDRESS, **{"queue" if source is QUEUE else "dispatch": mutant}))
            if failure is None:
                raise AssertionError("mutation was not rejected: " + reason)
            print(f"mutation rejected: {reason} ({failure[0]}: {find_reason(failure[1])})", flush=True)
        for number, (reason, case, before, after) in enumerate(THREAD_MUTATIONS):
            directory = temporary / f"thread-mutant-{number}"
            binary = build(directory, THREAD, dispatch=write_mutant(directory, reason, DISPATCH, before, after))
            for _ in range(THREAD_RUNS):
                output = run_case(binary, case)
                if output is None:
                    raise AssertionError("mutation was not rejected by TSan: " + reason)
                line = find_reason(output)
            print(f"mutation rejected {THREAD_RUNS} times: {reason} ({case}: {line})", flush=True)
        print(f"{len(MUTATIONS) + len(THREAD_MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
