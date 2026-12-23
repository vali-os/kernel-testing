"""Test the send queues of gracht's Vali link (librt/libgracht/runtime/link/vali-ipc/queue.c).

The test builds testing/gracht_send_queue_test.c with the real link, client,
server and generated code on the host. The kernel's rings, the jobs and the clock
are models. Each case runs in a process of its own, first with ASan and UBSan
and then with TSan. With --mutation-check, each mutation below is applied to a
copy of one source and must make a case fail at a check.

Run with: python3 testing/gracht_send_queue_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "librt/libgracht/runtime"
LINK = RUNTIME / "link/vali-ipc"
QUEUE = "queue.c"
SHARED = "shared.c"
LINK_SOURCES = ("client.c", "server.c", SHARED)
RUNTIME_SOURCES = ("client.c", "client_config.c", "server.c", "server_config.c", "buffer_pool.c",
                   "stream_pool_registry.c", "shared.c", "hashtable.c", "control.c", "stack.c",
                   "queue.c", "dispatch_generic.c")

# Seconds a case may take. A case that hangs has failed.
CASE_TIMEOUT = 60
MUTANT_TIMEOUT = 15

FIND = "    queue = __find_queue_locked(link, receiver);\n    if (queue != NULL) {"
TYPE_LIMIT = "queue->bytes[message->type] + size <= g_typeLimits[message->type]"
REPORT = "    queue->report = SLOW_REPORT_LOGGED;\n    __get_numbers_locked(queue, numbers);\n"

# name, source, text, replacement
MUTATIONS = (
    ("the ring is tried first with a queue in use", SHARED,
     "        !gracht_vali_has_queue(link, address)) {", "        1) {"),
    ("every send looks at the queues", SHARED,
     "if (atomic_load_explicit(&link->queues_in_use, memory_order_acquire) == 0 ||", "if (0 ||"),
    ("a receiver without a queue gets one because another has one", SHARED,
     "        !gracht_vali_has_queue(link, address)) {", "        0) {"),
    ("a thread without a job takes the lock", QUEUE,
     "    if (__tls_current()->async_context == NULL || address->Type", "    if (address->Type"),
    ("a link that never waits uses the queue", SHARED,
     " || link->send_mode == GRACHT_LINK_VALI_SEND_NO_WAIT", ""),
    ("a failed send is queued for a receiver that is gone", SHARED, " || errno != EBUSY", ""),
    ("a refused answer gets no error event", QUEUE,
     "    if (status && MESSAGE_FLAG_TYPE(", "    if (0 && MESSAGE_FLAG_TYPE("),
    ("a refused request gets an error event", QUEUE, "[MSG_INDEX_FLG]) == MESSAGE_FLAG_RESPONSE) {\n        error",
     "[MSG_INDEX_FLG]) != MESSAGE_FLAG_EVENT) {\n        error"),
    ("the error event names no request", QUEUE,
     "gracht_control_write_error(&buffer, message_id, error);", "gracht_control_write_error(&buffer, 0, error);"),
    ("a failed request gets no error event", QUEUE,
     "if (oserr != OS_EOK && __is_request(message)) {", "if (0) {"),
    ("the error event of a failed request does not wait for room", QUEUE,
     "oserr = __send_from_job(queue, queue->sender, &event[0], sizeof(event));",
     "oserr = __send(queue->sender, &(IPCAddress_t)IPC_ADDRESS_HANDLE_INIT(queue->sender), &event[0], "
     "sizeof(event), __NO_WAIT);"),
    ("the lock is held over a send", QUEUE,
     "        oserr = __send_from_job(queue, queue->receiver, &message->data[0], message->length);\n",
     "        MutexLock(&g_table.lock);\n"
     "        oserr = __send_from_job(queue, queue->receiver, &message->data[0], message->length);\n"
     "        MutexUnlock(&g_table.lock);\n"),
    ("no limit for a type of message", QUEUE, TYPE_LIMIT, "1"),
    ("events use the limit of the answers", QUEUE, "[QUEUED_MESSAGE_EVENT] = 32 * 1024", "[QUEUED_MESSAGE_EVENT] = 48 * 1024"),
    ("answers use the limit of the events", QUEUE, "[QUEUED_MESSAGE_CALL]  = 48 * 1024", "[QUEUED_MESSAGE_CALL]  = 32 * 1024"),
    ("error events have no room of their own", QUEUE, "        return QUEUED_MESSAGE_ERROR;", "        return QUEUED_MESSAGE_EVENT;"),
    ("no limit for a program, with a queue", QUEUE, "g_table.bytes + size <= __MAX_QUEUED_BYTES;", "1;"),
    ("no limit for a program, without a queue", QUEUE,
     "} else if (g_table.bytes + __get_message_size(message) <= __MAX_QUEUED_BYTES) {", "} else {"),
    ("one queue too few", QUEUE, "#define __MAX_QUEUES 32", "#define __MAX_QUEUES 31"),
    ("the queue stays after its receiver is gone", QUEUE,
     "    queue->state = SEND_QUEUE_IDLE;\n    queue->link = NULL;", "    queue->link = NULL;"),
    ("the link still counts a queue that ended", QUEUE,
     "        atomic_fetch_sub(&queue->link->queues_in_use, 1);\n", ""),
    ("bytes are not counted back", QUEUE, "    queue->bytes[message->type] -= size;\n    g_table.bytes -= size;\n",
     "    queue->bytes[message->type] -= size;\n"),
    ("a second queue for the same receiver", QUEUE, FIND, "    queue = NULL;\n    if (queue != NULL) {"),
    ("a queue is shared by all receivers", QUEUE, " && queue->receiver == receiver) {", ") {"),
    ("new messages go to the front", QUEUE, "    if (queue->last != NULL) {\n        queue->last->next = message;\n    } else {",
     "    if (queue->last != NULL) {\n        message->next = queue->first;\n        queue->first = message;\n"
     "        message = queue->last;\n    } else {"),
    ("the job gives up after its first wait", QUEUE, "        if (oserr != OS_ETIMEOUT) {\n            return oserr;",
     "        if (1) {\n            return oserr;"),
    ("the job waits without an end", QUEUE, "#define __QUEUE_WAIT_NS (10LL", "#define __QUEUE_WAIT_NS (10000LL"),
    ("the slow receiver is logged each time", QUEUE, REPORT, "    __get_numbers_locked(queue, numbers);\n"),
    ("the slow receiver is never logged", QUEUE, REPORT, REPORT.replace("}", "") + "    return 0;\n"),
    ("receivers without a queue are logged each time", QUEUE,
     "is_line_needed = g_table.report == SLOW_REPORT_NONE;", "is_line_needed = 1;"),
    ("the queues of a destroyed link go on", QUEUE,
     "            queue->state = SEND_QUEUE_CLOSING;\n            queue->link = NULL;\n", ""),
    ("a thread without a job uses the queue", QUEUE, "    if (__tls_current()->async_context == NULL) {", "    if (0) {"),
    ("a thread without a job does not wait", QUEUE, "data, length, __THREAD_WAIT_NS);", "data, length, __NO_WAIT);"),
    ("a thread without a job waits too long", QUEUE, "#define __THREAD_WAIT_NS (5LL", "#define __THREAD_WAIT_NS (6LL"),
    ("a job that did not start is ignored", QUEUE,
     "if (started != NULL && usched_job_queue(__send_queued_messages, started) == UUID_INVALID) {",
     "if (started != NULL && usched_job_queue(__send_queued_messages, started) == 12345) {"),
    ("messages behind a job that did not start are lost", QUEUE,
     "        if (__is_request(message)) {\n            __send_error_event(", "        if (0) {\n            __send_error_event("),
)


class Builder:
    def __init__(self, directory, sanitizer):
        self.output = Path(directory) / sanitizer.split(",")[0]
        self.output.mkdir()
        self.generated = Path(directory)
        # The link keeps its functions as pointers of another type, so that check is off.
        self.sanitize = ["-fsanitize=" + sanitizer, "-fno-sanitize-recover=all"]
        if "undefined" in sanitizer:
            self.sanitize.append("-fno-sanitize=function")
        self.flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-pthread", "-UNDEBUG", "-Wall",
                      "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
                      "-Wno-ignored-attributes", "-Wno-missing-field-initializers", "-D_GNU_SOURCE", "-DMOLLENOS", "-DVALI", "-DEOK=0",
                      "-DTIME_MONOTONIC=3", "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Dclose=TestClose",
                      *self.sanitize, "-I" + directory]
        self.flags += ["-I" + str(path) for path in (LINK, ROOT / "librt/libgracht/include",
                                                      ROOT / "testing/include", ROOT / "librt/libos/include")]
        # The rest of the runtime is checked for warnings by its own builds.
        self.common = [self.compile(RUNTIME / name, "runtime-" + name,
                                    ("-w", "-Wno-incompatible-function-pointer-types")) for name in RUNTIME_SOURCES]
        self.common += [self.compile(self.generated / f"test_ringfull_service_{side}.c", side)
                        for side in ("client", "server")]
        self.common.append(self.compile(ROOT / "librt/libos/error_codes.c", "error_codes",
                                        ("-D_set_errno(value)=(errno = (value))",)))
        self.link = {name: self.compile(LINK / name, "link-" + name) for name in LINK_SOURCES}

    def compile(self, source, name, options=()):
        target = str(self.output / (name + ".o"))
        subprocess.run([*self.flags, *options, "-c", str(source), "-o", target], check=True)
        return target

    def build(self, replaced=None, mutant=None):
        """Links the test. mutant takes the place of the link source replaced."""
        link = dict(self.link)
        options = []
        if replaced == QUEUE:
            options = [f'-DQUEUE_SOURCE="{mutant}"']
        elif replaced is not None:
            link[replaced] = self.compile(mutant, "mutant-link")
        test = self.compile(ROOT / "testing/gracht_send_queue_test.c", "test", options)
        binary = self.output / "test"
        subprocess.run([self.flags[0], "-pthread", *self.sanitize, *self.common, *link.values(), test,
                        "-o", str(binary)], check=True)
        return binary


def run_cases(binary, timeout, stop_at_first=False):
    """Runs every case. Returns the name and the output of each that failed."""
    environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}
    names = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=timeout).stdout.split()
    failures = []
    if not names:
        raise AssertionError("the test has no cases")
    for name in names:
        try:
            result = subprocess.run([str(binary), name], capture_output=True, text=True, env=environment,
                                    timeout=timeout)
        except subprocess.TimeoutExpired:
            failures.append((name, "timed out"))
        else:
            if result.returncode == 0:
                continue
            failures.append((name, result.stdout + result.stderr))
        if stop_at_first:
            break
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-gracht-queue-") as directory:
        subprocess.run(["python3", "-B", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "testing/target/ringfull/ringfull.gr"),
                        "--out", directory, "--lang-c", "--client", "--server"], check=True)
        for name, content in HEADERS.items():
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)

        for sanitizer in ("thread", "address,undefined"):
            builder = Builder(directory, sanitizer)
            failures = run_cases(builder.build(), CASE_TIMEOUT)
            for name, output in failures:
                print(f"{sanitizer}: case {name} failed:\n{output}", flush=True)
            if failures:
                raise SystemExit(1)
            print(f"Gracht send queue: every case passed ({sanitizer})", flush=True)
        if not args.mutation_check:
            return

        for reason, source, before, after in MUTATIONS:
            text = (LINK / source).read_text()
            if text.count(before) != 1:
                raise AssertionError(f"mutation text is not found exactly once: {reason}")
            mutant = Path(directory) / ("mutant-" + source)
            mutant.write_text(text.replace(before, after))
            failures = run_cases(builder.build(source, mutant), MUTANT_TIMEOUT, stop_at_first=True)
            if not failures:
                raise AssertionError("mutation was not rejected: " + reason)
            name, output = failures[0]
            line = next((line for line in output.splitlines() if line.startswith(("line ", "timed")) or "ERROR:" in line), output[-200:])
            print(f"mutation rejected: {reason} ({name}: {line})", flush=True)
        print(f"{len(MUTATIONS)} mutations rejected")


# Small headers in place of those of libc, which cannot be used on the host.
HEADERS = {
    "config.h": "#pragma once\n#define HAVE_PTHREAD\n",
    "ipcontext.h": """
#pragma once
#include <time.h>
#include <os/types/ipc.h>
int ipcontext(unsigned int, IPCAddress_t*);
int ipsend(int, IPCAddress_t*, const void*, unsigned int, const struct timespec*);
int iprecv(int, void*, unsigned int, int, const struct timespec*, IPCMessageContext_t*);
""",
    "io.h": "#pragma once\nint close(int);\n",
    "ioset.h": """
#pragma once
#include <time.h>
#define IOSET_ADD 1
#define IOSET_DEL 3
#define IOSETIN   1
#define IOSETCTL  2
#define IOSETLVT  4
struct ioset_event {
    unsigned int events;
    union { int iod; } data;
};
int ioset(int);
int ioset_ctrl(int, int, int, struct ioset_event*);
int ioset_wait(int, struct ioset_event*, int, const struct timespec*);
""",
    "inet/socket.h": "#pragma once\n#define AF_LOCAL 1\nstruct sockaddr_storage { char data[128]; };\n",
    "inet/local.h": """
#pragma once
#define LCADDR_WM0 "/lc/wm0"
#define LCADDR_WM1 "/lc/wm1"
struct sockaddr_lc { int slc_len; int slc_family; char slc_addr[64]; };
#define sstolc(address) ((struct sockaddr_lc*)(address))
""",
    "internal/_tls.h": """
#pragma once
#include <errno.h>
#include <os/types/async.h>
struct thread_storage { OSAsyncContext_t* async_context; };
struct thread_storage* __tls_current(void);
""",
    "internal/_utils.h": "#pragma once\n#include <os/osdefs.h>\nuuid_t GetNativeHandle(int);\n",
    "os/syslog.h": """
#pragma once
void TestLog(const char*, ...);
#define TRACE(...)
#define WARNING(...) TestLog(__VA_ARGS__)
#define ERROR(...) TestLog(__VA_ARGS__)
""",
}


if __name__ == "__main__":
    main()
