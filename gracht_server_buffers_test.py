"""Test the message buffers and the state of a gracht server (librt/libgracht/runtime/server.c),
and its jobs on Vali (dispatch_vali.c).

The test builds testing/gracht_server_buffers_test.c on the host, with ASan and UBSan.
It includes the two sources and links the real buffer pools. The link and the scheduler
are models. malloc and free are wrapped to find a leak, a free of the wrong memory
and a changed errno. pthread_mutex_lock is wrapped to count how often the lock of the
stream pools is taken. Each case runs in a process of its own. A second build with TSan
runs the case where one thread requests the shutdown while another one handles events. The
cases about the creation of a server also run with the real worker threads of the host
(dispatch_generic.c and queue.c), with both sanitizers.

With --mutation-check, each mutation below is applied to a copy of its source in a
directory of its own. It must make a case fail at a check or at a sanitizer. The
THREAD_MUTATIONS must fail the case with two threads THREAD_RUNS times in a row under
TSan. A mutant that does not build, or that hangs, stops the runner.

Run with: python3 testing/gracht_server_buffers_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "librt/libgracht/runtime"
SERVER = RUNTIME / "server.c"
DISPATCH = RUNTIME / "dispatch_vali.c"
HOST_DISPATCH = RUNTIME / "dispatch_generic.c"

# The rest of the server runtime.
SOURCES = ("server_config.c", "buffer_pool.c", "stream_pool_registry.c", "shared.c", "hashtable.c", "control.c",
           "queue.c")

WRAPPED = ("malloc", "calloc", "realloc", "free", "pthread_mutex_lock", "pthread_mutex_init",
           "pthread_mutex_destroy", "pthread_create", "pthread_join", "epoll_create1")

# Seconds a case may take. This only ends a case that hangs.
CASE_TIMEOUT = 60

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

# The case with two threads, and how often it runs for a mutation.
THREAD_CASE = "threads"
THREAD_RUNS = 3

# The model of the scheduler takes the place of these headers of Vali.
XUNIT_HEADER = "#pragma once\n"
JOB_HEADER = """
#pragma once
#define UUID_INVALID 0
#define _CRT_UNUSED(x) (void)x
typedef unsigned int uuid_t;
typedef void (*usched_task_fn)(void*, void*);
uuid_t usched_job_queue(usched_task_fn entry, void* argument);
"""

POOL_FIRST = """    if (gracht_buffer_pool_release(server->recv_pool, recvMessage)) {
        return;
    }
"""
LOCK = "    mtx_lock(&server->stream_pools_lock);\n"
UNLOCK = "    mtx_unlock(&server->stream_pools_lock);\n"
STREAM_RETURN = "    isReturned = gracht_stream_pool_registry_release(&server->stream_recv_pools, recvMessage);\n"
FOREIGN = '        GRERROR(GRSTR("server_cleanup_message: message %p belongs to no pool"), (void*)recvMessage);\n'
RETURN_SEND = "!gracht_buffer_pool_release(server->send_pool, data)"
INSIDE = "        if (gracht_buffer_pool_owns(server->send_pool, data)) {\n"
INSIDE_LOG = '            GRERROR(GRSTR("gracht_server: %p is not the start of a send buffer"), data);\n'
GONE = """            errno = ENODEV;
            __release_send_buffer(messageContext->server, message->data, stream);
"""
ANSWERED = """    __release_send_buffer(messageContext->server, message->data, stream);
    return status;
"""
EVENT_SENT = """    rwlock_r_unlock(&server->clients_lock);

    __release_send_buffer(server, message->data, stream);
    return status;
"""
BROADCAST_SENT = EVENT_SENT.replace("return status;", "return 0;")
UNKNOWN = "        errno = ENOENT;\n        __release_send_buffer(server, message->data, stream);\n"
RETURN_EVENT = "    __release_send_buffer(server, message->data, stream);\n"
EVENT_SEND = "    status = clientEntry->link->ops.server.send_client(clientEntry->client, message, flags);\n"
ANSWER_REFUSED = """        __release_send_buffer(messageContext->server, message->data, stream);
        errno = error;
"""
STREAM_SEND = "        gracht_stream_pool_registry_release(&server->stream_send_pools, data);\n"
CLOSE = """        if (server->set_handle != GRACHT_HANDLE_INVALID && !server->set_handle_provided) {
            gracht_aio_destroy(server->set_handle);
        }
"""

REQUEST = """    if (!__change_state(server, RUNNING, SHUTDOWN_REQUESTED)) {
        errno = EPERM;
    }
"""
SHUT_DOWN = """    if (!__change_state(server, SHUTDOWN_REQUESTED, SHUTDOWN)) {
        errno = EALREADY;
        return -1;
    }
"""
EVENT_STATE = "    state = atomic_load(&server->state);\n    if (state != RUNNING) {\n"
EXCHANGE = "    return atomic_compare_exchange_strong(&server->state, &expected, to);\n"
QUEUE = "    if (usched_job_queue(__handle_message, recvMessage) != UUID_INVALID) {\n        return;\n    }\n"
JOB_LOG = '    GRERROR(GRSTR("gracht_worker_pool_dispatch: failed to queue a job for a message"));\n'
REPORT = "    server_report_error(recvMessage, ENOMEM);\n"
RETURN_MESSAGE = "    server_cleanup_message(pool->server, recvMessage);\n"
HANDLE = "    server_invoke_action(message->server, message);\n    server_cleanup_message(message->server, message);\n"
FAILURE = """
    // No job will handle the request. Its client waits for an answer, and the
    // receive pool has a fixed number of buffers, so neither may be forgotten.
""" + JOB_LOG + REPORT + RETURN_MESSAGE

# The code from before the change, with a context for each message.
OLD_JOB = """    struct handle_context* handleContext = context;
    _CRT_UNUSED(cancellationToken);
    if (handleContext == NULL) {
        GRERROR(GRSTR("__handle_message: context was NULL, ran out of memory?"));
        return;
    }

    server_invoke_action(handleContext->server, handleContext->message);
    server_cleanup_message(handleContext->server, handleContext->message);
    free(handleContext);
"""
OLD_CONTEXT = """struct handle_context {
    struct gracht_server*  server;
    struct gracht_message* message;
};

static struct handle_context* __handle_context_new(struct gracht_server* server, struct gracht_message* recvMessage)
{
    struct handle_context* context = malloc(sizeof(struct handle_context));

    if (context == NULL) {
        return NULL;
    }
    context->server = server;
    context->message = recvMessage;
    return context;
}

"""
OLD_QUEUE = "    usched_job_queue(__handle_message, __handle_context_new(pool->server, recvMessage));\n"

# name, text, replacement. A list of pairs replaces more than one text.
MUTATIONS = (
    ("a message takes the lock before the receive pool is asked", POOL_FIRST, LOCK + UNLOCK + POOL_FIRST),
    ("the stream pools are asked first (the order before the change)",
     POOL_FIRST + "\n" + LOCK + STREAM_RETURN + UNLOCK,
     LOCK + STREAM_RETURN + UNLOCK + "    if (!isReturned) {\n"
     "        isReturned = gracht_buffer_pool_release(server->recv_pool, recvMessage);\n    }\n"),
    ("a message is not returned to the receive pool", POOL_FIRST, ""),
    ("a stream message is returned without the lock", LOCK + STREAM_RETURN + UNLOCK, STREAM_RETURN),
    ("a stream message is not returned", STREAM_RETURN, "    isReturned = 1;\n"),
    ("a message is returned twice", POOL_FIRST,
     "    gracht_buffer_pool_release(server->recv_pool, recvMessage);\n" + POOL_FIRST),
    ("a refused message is freed", FOREIGN, FOREIGN + "        free(recvMessage);\n"),
    ("a refused message is not logged", FOREIGN, ""),
    ("the receive buffer of a single server is handled like a message of a pool",
     "if (!server || !recvMessage || recvMessage == server->recv_buffer) {", "if (!server || !recvMessage) {"),
    ("a failed receive loses its buffer", "{\n    server_cleanup_message(server, message);\n}",
     "{\n    (void)server;\n    (void)message;\n}"),
    ("the pool has seven send buffers", "#define GRACHT_SERVER_SEND_BUFFERS 8", "#define GRACHT_SERVER_SEND_BUFFERS 7"),
    ("the pool has nine send buffers", "#define GRACHT_SERVER_SEND_BUFFERS 8", "#define GRACHT_SERVER_SEND_BUFFERS 9"),
    ("a send buffer is too small", "gracht_buffer_pool_create(server->allocation_size, GRACHT_SERVER",
     "gracht_buffer_pool_create(server->allocation_size - 512, GRACHT_SERVER"),
    ("a ninth send buffer is refused", "        data = malloc(server->allocation_size);\n", "        data = NULL;\n"),
    ("the ninth send buffer is too small", "        data = malloc(server->allocation_size);\n",
     "        data = malloc(server->allocation_size - 512);\n"),
    ("a new send buffer keeps an old error",
     "    buffer->limit = (uint32_t)server->allocation_size;\n    buffer->error = 0;\n",
     "    buffer->limit = (uint32_t)server->allocation_size;\n"),
    ("missing memory for a ninth send buffer is not noticed",
     "        data = malloc(server->allocation_size);\n        if (!data) {",
     "        data = malloc(server->allocation_size);\n        if (0) {"),
    ("an allocated send buffer is not freed", "            free(data);\n", ""),
    ("a send buffer of the pool is freed", RETURN_SEND, "1"),
    ("an address inside a send buffer is freed", INSIDE, "        if (0) {\n"),
    ("an address inside a send buffer is not logged", INSIDE_LOG, ""),
    ("a send buffer is returned twice", RETURN_SEND,
     "(gracht_buffer_pool_release(server->send_pool, data), " + RETURN_SEND + ")"),
    ("a release changes errno", "    errno = error;\n}\n", "    (void)error;\n}\n"),
    ("a release clears errno", "    errno = error;\n}\n", "    (void)error;\n    errno = 0;\n}\n"),
    ("a stream buffer is not returned", STREAM_SEND, ""),
    ("an answer without a link is lost (the code before the change)", GONE,
     GONE.replace("            __release", "            if (stream) __release")),
    ("an answer without a link has no errno", GONE, GONE.replace("            errno = ENODEV;\n", "")),
    ("an answer that was sent is lost", ANSWERED, "    return status;\n"),
    ("an answer that could not be sent is lost", ANSWERED, "    if (!status) {\n    " + ANSWERED.replace(
        "    return status;\n", "    }\n    return status;\n")),
    ("an answer with an error is lost", ANSWER_REFUSED, "        errno = error;\n"),
    ("an answer is returned before it is sent and after",
     "        status = link->ops.server.send(link, messageContext, message);\n",
     "        __release_send_buffer(messageContext->server, message->data, stream);\n"
     "        status = link->ops.server.send(link, messageContext, message);\n"),
    ("an event is returned before it is sent", EVENT_SEND, RETURN_EVENT + EVENT_SEND),
    ("an event is lost", EVENT_SENT, EVENT_SENT.replace(RETURN_EVENT, "")),
    ("an event to an unknown client is lost", UNKNOWN, "        errno = ENOENT;\n"),
    ("a broadcast is lost", BROADCAST_SENT,
     BROADCAST_SENT.replace(RETURN_EVENT, "")),
    ("the send pool is not freed at a shutdown",
     "    // destroy all our allocated resources\n    gracht_buffer_pool_destroy(server->send_pool);\n", ""),
    ("a missing send pool is not noticed", """    if (status) {
        GRERROR(GRSTR("configure_server: failed to create the send buffer pool"));
""", """    if (0) {
        GRERROR(GRSTR("configure_server: failed to create the send buffer pool"));
"""),
)

RECEIVE_BUFFER = """memory for incoming messages"));
            errno = ENOMEM;
"""
RELEASE_NOTE = "        // The receive buffers are made in the last step, so there are none here.\n"
RELEASE_WORKERS = RELEASE_NOTE + "        gracht_worker_pool_destroy(server->worker_pool);\n"
RELEASE_SEND = "        gracht_buffer_pool_destroy(server->send_pool);\n"
RELEASE = RELEASE_WORKERS + RELEASE_SEND
RELEASE_LOCK = "        mtx_destroy(&server->stream_pools_lock);\n"
RELEASE_SERVER = "        free(server);\n        errno = error;\n        return -1;\n"
CREATE_LOG = '        GRERROR(GRSTR("gracht_server_start: invalid configuration provided"));\n'
SAVE_ERROR = "        // below can change it.\n        error = errno;\n"

# These mutations run in the build with the worker threads of the host.
CREATE_MUTATIONS = (
    ("the workers live on when a create fails (the code before the change)", RELEASE_WORKERS, ""),
    ("the workers stop after the send pool is freed", RELEASE, RELEASE_SEND + RELEASE_WORKERS),
    ("the workers stop after the server is freed", [
        (RELEASE_WORKERS, "        struct gracht_worker_pool* workers = server->worker_pool;\n"),
        (RELEASE_SERVER, RELEASE_SERVER.replace(
            "        errno", "        gracht_worker_pool_destroy(workers);\n        errno"))]),
    ("the workers are stopped twice", RELEASE_WORKERS, RELEASE_WORKERS * 2),
    ("the send pool is not freed when a create fails", RELEASE_SEND, ""),
    ("the send pool is freed twice when a create fails", RELEASE, RELEASE + RELEASE_SEND),
    ("the lock stays when a create fails", RELEASE_LOCK, ""),
    ("the lock is destroyed twice when a create fails", RELEASE_LOCK, RELEASE_LOCK * 2),
    ("the server is not freed when a create fails", RELEASE_SERVER,
     RELEASE_SERVER.replace("        free(server);\n", "")),
    ("the descriptor stays open when a create fails", CLOSE, ""),
    ("the descriptor of the caller is closed when a create fails", CLOSE,
     "        gracht_aio_destroy(server->set_handle);\n"),
    ("a failed create does not keep errno", RELEASE_SERVER, RELEASE_SERVER.replace("errno = error;", "(void)error;")),
    ("a failed create takes errno after the releases", [
        (SAVE_ERROR, ""),
        (RELEASE_SERVER, RELEASE_SERVER.replace("        errno", "        error = errno;\n        errno"))]),
    ("a failed create takes errno after its log line", SAVE_ERROR + CREATE_LOG, CREATE_LOG + SAVE_ERROR),
    ("the lock is destroyed before the workers stop", [
        (RELEASE_LOCK, ""), (RELEASE_WORKERS, RELEASE_LOCK + RELEASE_WORKERS)]),
    ("the lock is destroyed after the server is freed", [
        (RELEASE_LOCK, ""), (RELEASE_SERVER, RELEASE_SERVER.replace("        errno", RELEASE_LOCK + "        errno"))]),
    ("a failed create gives a server", SAVE_ERROR, SAVE_ERROR + "        *serverOut = server;\n"),
    ("a missing receive buffer has no errno", RECEIVE_BUFFER,
     RECEIVE_BUFFER.replace("            errno = ENOMEM;\n", "")),
)

STATE_MUTATIONS = (
    ("two requests succeed (the code before the change)", REQUEST, """    if (!__is_running(server)) {
        errno = EPERM;
        return;
    }
    atomic_store(&server->state, SHUTDOWN_REQUESTED);
"""),
    ("a request is always accepted", REQUEST, "    atomic_store(&server->state, SHUTDOWN_REQUESTED);\n"),
    ("a refused request has no errno", REQUEST, "    (void)__change_state(server, RUNNING, SHUTDOWN_REQUESTED);\n"),
    ("a request shuts down at once", REQUEST, REQUEST.replace("SHUTDOWN_REQUESTED", "SHUTDOWN")),
    ("two shutdowns free the server (the code before the change)", SHUT_DOWN,
     """    if (atomic_load(&server->state) == SHUTDOWN) {
        errno = EALREADY;
        return -1;
    }
    atomic_store(&server->state, SHUTDOWN);
"""),
    ("a second shutdown has no errno", SHUT_DOWN, SHUT_DOWN.replace("        errno = EALREADY;\n", "")),
    ("an event does not shut the server down", "        if (state == SHUTDOWN_REQUESTED) {", "        if (0) {"),
    ("an event after the request is handled", EVENT_STATE,
     EVENT_STATE.replace("state != RUNNING", "state == SHUTDOWN")),
    ("a server that was asked to stop counts as running", "    return atomic_load(&server->state) == RUNNING;\n",
     "    return atomic_load(&server->state) != SHUTDOWN;\n"),
    ("the main loop looks for one more event after the request", "    while (__is_running(server)) {\n",
     "    while (atomic_load(&server->state) != SHUTDOWN) {\n"),
    ("the main loop does not free the server", "    return gracht_server_shutdown(server);\n", "    return 0;\n"),
    ("every change of the state succeeds", EXCHANGE, EXCHANGE.replace("return", "(void)") + "    return 1;\n"),
)

DISPATCH_MUTATIONS = (
    ("each message has a context (the code before the change)", [
        ("static void __handle_message(", OLD_CONTEXT + "static void __handle_message("),
        ("""    struct gracht_message* message = context;
    _CRT_UNUSED(cancellationToken);
    GRTRACE(GRSTR("__handle_message: handling message"));

""" + HANDLE, OLD_JOB),
        (QUEUE + FAILURE, OLD_QUEUE)]),
    ("a job that could not be queued is not noticed", QUEUE + FAILURE,
     "    usched_job_queue(__handle_message, recvMessage);\n"),
    ("a queued message is returned at once", QUEUE, "    usched_job_queue(__handle_message, recvMessage);\n"),
    ("the client is not told", REPORT, ""),
    ("the client is told twice", REPORT, REPORT + REPORT),
    ("the client gets another error", REPORT, REPORT.replace("ENOMEM", "ENOENT")),
    ("the message is returned before the client is told", REPORT + RETURN_MESSAGE, RETURN_MESSAGE + REPORT),
    ("a job returns its message before it is handled", HANDLE,
     "    server_cleanup_message(message->server, message);\n    server_invoke_action(message->server, message);\n"),
    ("the message is not returned", RETURN_MESSAGE, "    (void)pool->server;\n"),
    ("the message is returned twice", RETURN_MESSAGE, RETURN_MESSAGE + RETURN_MESSAGE),
    ("the failure is not logged", JOB_LOG, ""),
    ("the message is handled without a job", REPORT, "    server_invoke_action(pool->server, recvMessage);\n"),
    ("a job does not return its message", HANDLE, "    server_invoke_action(message->server, message);\n"),
    ("a job does not handle its message", HANDLE, "    server_cleanup_message(message->server, message);\n"),
)

REPORT_MUTATIONS = (
    ("the event reads the data of the link", "&message->payload[message->index + MSG_INDEX_ID]",
     "&message->payload[MSG_INDEX_ID]"),
    ("the event names another request", "&message->payload[message->index + MSG_INDEX_ID]",
     "&message->payload[message->index + MSG_INDEX_LEN]"),
    ("an event that was not sent is not logged", """    if (status) {
        GRERROR(GRSTR("gracht_server: failed to report error""", """    if (status && !error) {
        GRERROR(GRSTR("gracht_server: failed to report error"""),
)

THREAD_MUTATIONS = (
    ("a request writes the state without an atomic operation", REQUEST,
     "    *(volatile intptr_t*)&server->state = SHUTDOWN_REQUESTED;\n"),
    ("the main loop reads the state without an atomic operation",
     "    return atomic_load(&server->state) == RUNNING;\n",
     "    intptr_t state = *(volatile intptr_t*)&server->state;\n    __RunGap();\n    return state == RUNNING;\n"),
    ("an event reads the state without an atomic operation", "    state = atomic_load(&server->state);\n",
     "    state = *(volatile intptr_t*)&server->state;\n    __RunGap();\n"),
)


def compile_runtime(directory, sanitizer):
    """Compiles the sources that no mutation changes. Returns the object files."""
    (directory / "os/usched").mkdir(parents=True)
    (directory / "os/usched/xunit.h").write_text(XUNIT_HEADER)
    (directory / "os/usched/job.h").write_text(JOB_HEADER)
    (directory / "config.h").write_text("#define HAVE_PTHREAD\n")
    objects = []
    for name in SOURCES:
        target = directory / (name + ".o")
        subprocess.run(get_flags(directory, sanitizer) + ["-c", str(RUNTIME / name), "-o", str(target)], check=True)
        objects.append(str(target))
    return objects


def get_flags(directory, sanitizer):
    return [os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-function", "-pthread", "-D_GNU_SOURCE", *sanitizer,
            "-fno-sanitize-recover=all", "-I" + str(directory), "-I" + str(ROOT / "librt/libgracht/include")]


def build(directory, runtime, objects, sanitizer=ADDRESS, server=SERVER, dispatch=DISPATCH):
    """Builds the test with the given sources in directory. With the worker threads of the host as
    dispatch, the test has only the cases about the creation of a server."""
    binary = directory / "test"
    subprocess.run(get_flags(runtime, sanitizer) + [
        f'-DSERVER_SOURCE="{server}"', f'-DDISPATCH_SOURCE="{dispatch}"',
        *(["-DHOST_WORKERS"] if dispatch == HOST_DISPATCH else []),
        str(ROOT / "testing/gracht_server_buffers_test.c"), *objects,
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
        raise AssertionError("the test does not have its cases")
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


def write_mutant(directory, source, mutation):
    """Writes a copy of the source with the mutation to directory."""
    reason, *change = mutation
    edits = change[0] if len(change) == 1 else [tuple(change)]
    text = source.read_text()
    for before, after in edits:
        if text.count(before) != 1:
            raise AssertionError("mutation text is not found exactly once: " + reason)
        text = text.replace(before, after)
    directory.mkdir()
    mutant = directory / source.name
    mutant.write_text(text)
    return mutant


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-gracht-server-") as temporary:
        temporary = Path(temporary)
        builds = {}
        for name, sanitizer in (("address", ADDRESS), ("thread", THREAD)):
            runtime = temporary / name
            runtime.mkdir()
            builds[sanitizer] = (runtime, compile_runtime(runtime, sanitizer), sanitizer)
        failure = run_cases(build(builds[ADDRESS][0], *builds[ADDRESS]))
        if failure is not None:
            raise SystemExit("case %s failed:\n%s" % failure)
        output = run_case(build(builds[THREAD][0], *builds[THREAD]), THREAD_CASE)
        if output is not None:
            raise SystemExit("case %s failed with TSan:\n%s" % (THREAD_CASE, output))
        for sanitizer in (ADDRESS, THREAD):
            failure = run_cases(build(builds[sanitizer][0], *builds[sanitizer], dispatch=HOST_DISPATCH))
            if failure is not None:
                raise SystemExit("case %s failed with the workers of the host (%s):\n%s"
                                 % (failure[0], sanitizer[0], failure[1]))
        print("Gracht server buffers: every case passed", flush=True)
        if not args.mutation_check:
            return

        count = 0
        for source, argument, mutations in ((SERVER, "server", MUTATIONS + STATE_MUTATIONS + REPORT_MUTATIONS),
                                            (DISPATCH, "dispatch", DISPATCH_MUTATIONS)):
            for mutation in mutations:
                directory = temporary / f"mutant-{count}"
                mutant = write_mutant(directory, source, mutation)
                failure = run_cases(build(directory, *builds[ADDRESS], **{argument: mutant}))
                if failure is None:
                    raise AssertionError("mutation was not rejected: " + mutation[0])
                print(f"mutation rejected: {mutation[0]} ({failure[0]}: {find_reason(failure[1])})", flush=True)
                count += 1
        for mutation in CREATE_MUTATIONS:
            directory = temporary / f"mutant-{count}"
            mutant = write_mutant(directory, SERVER, mutation)
            failure = run_cases(build(directory, *builds[ADDRESS], server=mutant, dispatch=HOST_DISPATCH))
            if failure is None:
                raise AssertionError("mutation was not rejected: " + mutation[0])
            print(f"mutation rejected: {mutation[0]} ({failure[0]}: {find_reason(failure[1])})", flush=True)
            count += 1
        for mutation in THREAD_MUTATIONS:
            directory = temporary / f"mutant-{count}"
            binary = build(directory, *builds[THREAD], server=write_mutant(directory, SERVER, mutation))
            for _ in range(THREAD_RUNS):
                output = run_case(binary, THREAD_CASE)
                if output is None:
                    raise AssertionError("mutation was not rejected with two threads: " + mutation[0])
                reason = find_reason(output)
            print(f"mutation rejected {THREAD_RUNS} times: {mutation[0]} ({THREAD_CASE}: {reason})", flush=True)
            count += 1
        print(f"{count} mutations rejected")


if __name__ == "__main__":
    main()
