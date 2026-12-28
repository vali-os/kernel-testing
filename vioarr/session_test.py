"""Check how a client of the Vioarr server gets its session and loses it again, on a Linux host.

The files are those of objects_test.py, with the sessions and the handle service of the server
(core/vioarr_session_vali.c and core/vioarr_session_handles.c). session_test.c opens sessions as the
processes of clients, and ends these in every state that a client can be in. It checks that nothing of
an ended client is left, that no other sender gets the session, and the limits of the server.
session_host.h stands in for the handle service of the kernel, and vali_sender.h gives a message the
sender that it has on Vali. Each case is a run of its own, first with AddressSanitizer and
UndefinedBehaviorSanitizer, then with ThreadSanitizer.

--mutation-check puts one fault at a time into a copy of the Vioarr files, and the named case must fail
for the named reason. The checkout is never written. The runner stops if one of the files changes while
it runs.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import contract

ROOT = Path(__file__).resolve().parents[2]
TEST = Path(__file__).resolve().parent / "session_test.c"

OBJECTS = "core/engine/vioarr_objects.c"
QUOTA = "core/engine/memory/vioarr_memory_quota.c"
SURFACE = "core/engine/vioarr_surface.c"
INPUT = "core/engine/vioarr_input.c"
MANAGER = "core/engine/vioarr_manager.c"
RENDERER = "core/engine/vioarr_renderer.c"
STATE = "core/engine/vioarr_state.c"
POOL = "core/engine/memory/vioarr_ram_vali.c"
UPLOADS = "core/engine/vioarr_uploads.c"
SESSIONS = "core/vioarr_session_vali.c"
HANDLES = "core/vioarr_session_handles.c"
REQUEST = "core/vioarr_request.c"
MEMORY_REQUESTS = "core/vioarr_memory.c"
SCREEN_REQUESTS = "core/vioarr_screen.c"
SURFACE_REQUESTS = "core/vioarr_surface.c"
BUILT = (OBJECTS, SURFACE, INPUT, MANAGER, RENDERER, STATE, REQUEST, MEMORY_REQUESTS, SCREEN_REQUESTS,
         SURFACE_REQUESTS, "core/vioarr_core.c", "core/vioarr_keyboard.c", "core/vioarr_pointer.c",
         "core/engine/vioarr_buffer.c", "core/engine/vioarr_frame.c", "core/engine/vioarr_region.c",
         UPLOADS, POOL, QUOTA, SESSIONS, HANDLES, "libs/common/src/list.c")

# What each file needs besides the common flags. The names are explained in requests_host.h and
# session_host.h.
FILE_FLAGS = {
    OBJECTS: ["-Dmalloc=server_malloc", "-Dcalloc=server_calloc"],
    QUOTA: ["-Dmalloc=server_malloc"],
    HANDLES: ["-Dclose=server_close"],
    "core/engine/vioarr_frame.c": ["-Drealloc=server_realloc"],
    RENDERER: ["-Dmtx_lock=plain_lock", "-Dmtx_unlock=plain_unlock"],
    STATE: ["-Dmtx_lock=tracked_lock", "-Dmtx_unlock=tracked_unlock"],
}
FLAGS = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
         "-Wno-sign-compare", "-Wno-enum-compare", "-fms-extensions", "-pthread", "-D_GNU_SOURCE", "-include", str(TEST.parent / "vali_sender.h")]

SANITIZERS = {
    "address": ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
    "thread": ["-fsanitize=thread"],
}

# Far above what a case or a compiler needs. It only ends a run that hangs.
HANG_SECONDS = 300

# What is wrong, the file, its text, the changed text, the case that must fail, and a pattern for
# its line. The text must be in the file exactly once.
MUTATIONS = (
    # who the sender is
    ("sender without a source of the kernel", SESSIONS, "sender->source != GRACHT_SECURITY_KERNEL || ", "", "senders",
     r"the sender got"),
    ("process not compared", OBJECTS, "    if (!session || session->principal != principal) {", "    if (!session) {",
     "senders", r"the sender got"),
    ("client number of another process", SESSIONS, "        case EEXIST: return OS_EPERMISSIONS;",
     "        case EEXIST: return OS_EBUSY;", "senders", r"the sender got the status"),
    ("two sessions of a client", OBJECTS, "    if (list_find(&g_sessions, (void*)(intptr_t)client)) {", "    if (0) {",
     "senders", r"the sender got the status"),
    ("long principal cut", HANDLES, "principal == 0 || principal > UINT32_MAX", "principal == 0", "senders",
     r"the sender got the status"),
    ("token for any process", HANDLES, "    options.TargetGlobalHandleID = (uuid_t)principal;\n",
     "    options.TargetGlobalHandleID = 1;\n", "open", r"ImportToken\(PRINCIPAL"),
    ("token for many uses", HANDLES, "    options.Flags                = GrantTokenFlagsSingleUse;\n", "", "open",
     r"OS_ECANCELLED"),
    # the answer
    ("another session for a second call", SESSIONS, "        (void)__answer(message, session);\n        goto exit;\n",
     "        __end_session(session);\n        if (0) goto exit;\n", "open", r"memcmp|OS_EOK"),
    ("no server handle", SESSIONS, "    g_serverHandle = serverHandle;\n", "", "open", r"SERVER_HANDLE"),
    ("client not registered", SESSIONS, "    if (gracht_server_register_client(message)) {", "    if (0) {", "open",
     r"IsRegistered"),
    ("handle kept by a refused client", SESSIONS, "    if (wm_core_open_response(message, status, UUID_INVALID, &token)) {",
     "    if (wm_core_open_response(message, status, g_serverHandle, &token)) {", "open-fails",
     r"a refused client got a handle"),
    # an open that fails
    ("session kept without a registration", SESSIONS, "message->client, errno);\n        vioarr_session_destroy(session);\n",
     "message->client, errno);\n", "open-fails", r"the status is"),
    ("session kept without a handle", SESSIONS, "    if (status != OS_EOK) {\n        vioarr_session_destroy(session);\n",
     "    if (status != OS_EOK) {\n", "open-fails", r"the status is"),
    ("session kept without an answer", SESSIONS, "        __end_session(session);\n    }\n\nexit:", "    }\n\nexit:",
     "open-fails", r"the status is"),
    ("session without a quota kept", OBJECTS, "    if (!session->quota) {\n        free(session);\n",
     "    if (!session->quota) {\n", "open-fails", r"LeakSanitizer"),
    ("handle without a token kept", HANDLES,
     "        (void)__release_handle(&resource, \"a handle without a token\");\n", "", "open-fails", r"handles and"),
    ("token kept when the handle stays", HANDLES, "        vioarr_session_handles_revoke(tokenOut->ControlHandleID);\n",
     "", "handle-stays", r"CountTokens\(\) == 0"),
    # the end of a client
    ("handle of the server kept", HANDLES, "    status = __release_handle(&resource, \"the handle of the server\");\n",
     "    status = OS_EOK;\n", "ends", r"the session is left"),
    ("session not found by its handle", SESSIONS, "    vioarr_session_set_handle(session, &handle);\n", "    (void)session;\n",
     "ends", r"the session is left|OS_EOK|SERVER_HANDLE"),
    ("another session ends", OBJECTS, "        if (session->handle.id == id) {", "        if (session->handle.id != id) {",
     "ends", r"the session is left"),
    ("token not ended with its session", SESSIONS, "    vioarr_request_end_token(session);\n    vioarr_session_destroy(session);\n",
     "    vioarr_session_destroy(session);\n", "ends", r"tokens are left"),
    # the first call
    ("token not ended by the first call", REQUEST, "    vioarr_request_end_token(session);\n    return session;",
     "    return session;", "calls-without-import", r"CountTokens\(\) == 0"),
    ("token ended by open", SESSIONS, "    session = vioarr_session_find(message->client, principal);\n    if (session) {\n        (void)",
     "    session = vioarr_session_find(message->client, principal);\n    if (session) {\n"
     "        vioarr_request_end_token(session);\n        (void)", "open", r"ImportToken"),
    ("clients let in without a line", SESSIONS, "    vioarr_utils_notice(VISTR(\"[vioarr_session] clients can come\"));\n", "",
     "open", r"g_readyLines == 1"),
    ("line before the contract is registered", SESSIONS, "    g_serverHandle = serverHandle;\n",
     "    g_serverHandle = serverHandle;\n    vioarr_utils_notice(VISTR(\"[vioarr_session] clients can come\"));\n",
     "open", r"g_protocols == PROTOCOLS"),
    ("closed handle without a line", SESSIONS,
     "        vioarr_utils_notice(VISTR(\"[vioarr_session] the kernel closed the handle of client %i\"),\n"
     "            vioarr_session_client(session));\n", "", "ends", r"g_closedLines == lines \+ 1"),
    ("every end is a closed handle", SESSIONS, "[vioarr_session] the session of client %i ends",
     "[vioarr_session] the kernel closed the handle of client %i", "stop", r"g_closedLines == 0"),
    ("token ended by every call", OBJECTS, "    session->handle.control = UUID_INVALID;\n", "", "imports-and-calls",
     r"status == OS_EOK"),
    ("another number ended", SESSIONS, "    handle.control = token.ControlHandleID;\n", "    handle.control = handle.id;\n",
     "imports-and-calls", r"status == OS_EOK"),
    ("no number kept", SESSIONS, "    handle.control = token.ControlHandleID;\n", "    handle.control = UUID_INVALID;\n",
     "calls-without-import", r"CountTokens\(\) == 0"),
    ("surfaces kept", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_SURFACE);\n", "", "ends", r"shown: \d (surfaces|events)"),
    ("buffers kept", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_BUFFER);\n", "", "ends", r"pools|Sanitizer"),
    ("pools kept", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_MEMORY_POOL);\n", "", "ends", r"\d pools"),
    ("sync requests kept", OBJECTS, "    list_clear(&session->syncs, __free_sync, NULL);\n", "    (void)__free_sync;\n",
     "ends", r"LeakSanitizer"),
    ("session kept in the list", OBJECTS, "    (void)list_remove(&g_sessions, &session->link);\n", "", "ends",
     r"Sanitizer|the session is left"),
    ("upload of a surface that is gone", SURFACE, "    vioarr_uploads_remove(surface);\n", "", "ends", r"Sanitizer|events"),
    ("child keeps a parent that is gone", SURFACE, "    __remove_all_children(surface);\n\n    // handle",
     "\n    // handle", "ends-without-screen", r"Sanitizer"),
    ("parent keeps a child that is gone", SURFACE, "        __remove_child(surface->parent, surface);\n",
     "", "ends-without-screen", r"Sanitizer"),
    # the cleanup job
    ("only the first ID of a batch", HANDLES, "running && i < count; i++", "running && i < count && i < 1; i++", "two-end",
     r"HasSession"),
    ("IDs of a failed read used", HANDLES, "        count = 0;\n", "", "cleanup-fails",
     r"Sanitizer|runtime error|FailReads|HasSession"),
    ("no pause after a failed wait", HANDLES, "        if (usched_job_sleep_us(FAILED_WAIT_PAUSE_US)) {", "        if (0) {",
     "cleanup-fails", r"g_sleeps"),
    ("job ends sessions without the lock", HANDLES,
     "    vioarr_state_lock();\n    running = g_handles.state == HANDLES_RUNNING;\n",
     "    vioarr_state_lock();\n    vioarr_state_unlock();\n    running = g_handles.state == HANDLES_RUNNING;\n",
     "ends", r"g_locksHeld"),
    # the limits
    ("one session more", OBJECTS, "list_count(&g_sessions) >= VIOARR_LIMIT_SESSIONS",
     "list_count(&g_sessions) > VIOARR_LIMIT_SESSIONS", "session-limit", r"OS_EBUSY"),
    ("one session less", OBJECTS, "list_count(&g_sessions) >= VIOARR_LIMIT_SESSIONS",
     "list_count(&g_sessions) >= VIOARR_LIMIT_SESSIONS - 1", "session-limit", r"== OS_EOK"),
    ("another status without room", SESSIONS, "        case ENOSPC: return OS_EBUSY;", "        case ENOSPC: return OS_EOOM;",
     "session-limit", r"OS_EBUSY"),
    ("one object more", OBJECTS, "__count_objects(session, type) >= __object_limit(type)",
     "__count_objects(session, type) > __object_limit(type)", "object-limits", r"there are 1 events"),
    ("one object less", OBJECTS, "__count_objects(session, type) >= __object_limit(type)",
     "__count_objects(session, type) >= __object_limit(type) - 1", "object-limits", r"there are 1 events"),
    ("all types counted together", OBJECTS, "        if (entry->type == type) {\n            count++;", "        if (entry->type == type || 1) {\n            count++;",
     "object-limits", r"there are 1 events"),
    ("limit of the buffers for pools", OBJECTS, "return VIOARR_LIMIT_POOLS;", "return VIOARR_LIMIT_BUFFERS;",
     "object-limits", r"there are 1 events"),
    ("token used up at the limit", MEMORY_REQUESTS,
     "    if (vioarr_request_check_new(session, poolId, WM_OBJECT_TYPE_MEMORY_POOL)) {", "    if (0) {", "object-limits",
     r"there are 1 events"),
    ("limit not told", REQUEST, "        vioarr_request_fail(session, id, status, status == ENOSPC ?",
     "        if (status != ENOSPC) vioarr_request_fail(session, id, status, status == ENOSPC ?", "object-limits",
     r"there are 0 events"),
    ("memory of one byte more", QUOTA, "        if (size > left) {", "        if (size > left + 1) {", "memory-limit",
     r"there are 1 events"),
    ("memory of one byte less", QUOTA, "        if (size > left) {", "        if (size >= left) {", "memory-limit",
     r"there are 1 events"),
    ("memory without a limit", MEMORY_REQUESTS, "vioarr_session_memory_quota(session), &pool)", "NULL, &pool)",
     "memory-limit", r"there are 1 events"),
    ("memory of a failed pool counts", POOL, "status %u\"), status);\n        __free_pool(pool);\n        return OsErrToErrNoCode(status);\n    }\n\n    // The server only",
     "status %u\"), status);\n        free(pool);\n        return OsErrToErrNoCode(status);\n    }\n\n    // The server only",
     "memory-limit", r"there are 1 events"),
    ("memory of a pool that is gone counts", QUOTA, "    atomic_fetch_add(&quota->left, size);\n", "", "memory-limit",
     r"there are 1 events"),
    ("quota freed with the session", QUOTA, "    atomic_fetch_add(&quota->references, 1);\n    return 0;\n",
     "    return 0;\n", "memory-limit", r"Sanitizer"),
    ("quota kept", OBJECTS, "    vioarr_memory_quota_destroy(session->quota);\n", "", "memory-limit", r"LeakSanitizer"),
    ("wide picture accepted", MEMORY_REQUESTS, "    if (width > vioarr_engine_largest_picture() || ", "    if (", "largest-picture",
     r"there are 1 events"),
    ("high picture accepted", MEMORY_REQUESTS, " || height > vioarr_engine_largest_picture()) {", ") {", "largest-picture",
     r"there are 1 events"),
    ("largest picture refused", MEMORY_REQUESTS, "    if (width > vioarr_engine", "    if (width >= vioarr_engine",
     "largest-picture", r"there are 1 events"),
    # the start and the end of the server
    ("core registered first", SESSIONS, "g_protocols[i])) {\n            vioarr_utils_error(VISTR(\"[vioarr_session] failed to register the",
     "g_protocols[PROTOCOL_COUNT - 1 - i])) {\n            vioarr_utils_error(VISTR(\"[vioarr_session] failed to register the",
     "open", r"wm_core_server_protocol"),
    ("clients come before the cleanup job", SESSIONS,
     "    if (vioarr_session_handles_start(__end_session_of_handle)) {\n        return -1;\n    }\n\n    g_server       = server;",
     "    g_server       = server;\n    (void)gracht_server_register_protocol(server, g_protocols[0]);\n"
     "    if (vioarr_session_handles_start(__end_session_of_handle)) {\n        return -1;\n    }\n", "open", r"g_jobs == 1"),
    ("protocols kept", SESSIONS, "        gracht_server_unregister_protocol(g_server, g_protocols[i]);\n", "", "stop",
     r"g_protocols == 0"),
    ("sessions kept at the stop", SESSIONS, "    while ((session = vioarr_session_first()) != NULL) {",
     "    while (0 && (session = vioarr_session_first()) != NULL) {", "stop", r"CountTokens\(\) == 0"),
    ("session opened after the stop", HANDLES, "    if (g_handles.state != HANDLES_RUNNING) {\n        vioarr_utils_error",
     "    if (0) {\n        vioarr_utils_error", "stop", r"OS_EBUSY"),
    ("job not woken", HANDLES, "    status = OSNotificationQueuePost(&g_handles.registration, IOSETIN);\n", "    status = OS_EOK;\n",
     "ends", r"g_host.Waiting \|\| g_host.Posted"),
    ("wait for a job that was not woken", HANDLES, "        g_handles.state = HANDLES_STUCK;\n", "", "stop-fails",
     r"g_host.Waiting \|\| g_host.Posted"),
    ("queue closed before the registration", HANDLES,
     "    (void)__release_handle(&g_handles.registration, \"the registration\");\n    __close_queue();\n    g_handles.state",
     "    __close_queue();\n    (void)__release_handle(&g_handles.registration, \"the registration\");\n    g_handles.state", "stop",
     r"g_host.Registration != HOST_OBJECT_LIVE"),
    ("queue kept without a registration", HANDLES, "failed to register, status %u\"), status);\n        __close_queue();\n",
     "failed to register, status %u\"), status);\n", "start-fails", r"something is left"),
    ("queue kept without a handle", HANDLES, "has no handle, status %u\"), status);\n        __close_queue();\n",
     "has no handle, status %u\"), status);\n", "start-fails", r"something is left"),
    ("registration kept without a job", HANDLES,
     "        (void)__release_handle(&g_handles.registration, \"the registration\");\n        __close_queue();\n        return -1;\n",
     "        __close_queue();\n        return -1;\n", "start-fails", r"g_host.Registration|something is left"),
    ("failed registration ignored", SESSIONS, "g_protocols[i]->name, errno);\n            return -1;\n",
     "g_protocols[i]->name, errno);\n", "start-fails", r"the start did not fail|g_protocols == PROTOCOLS"),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=HANG_SECONDS,
                            **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s%s" % (Path(command[0]).name, result.stdout, result.stderr))


class Checkout:
    """The files that are built and their headers, as they were when the runner started."""

    def __init__(self, vioarr):
        self.root = vioarr
        names = list(BUILT) + [str(path.relative_to(vioarr)) for path in sorted((vioarr / "core").rglob("*.h"))]
        self.content = {name: (vioarr / name).read_text() for name in names}

    def require_unchanged(self):
        for name, content in self.content.items():
            if (self.root / name).read_text() != content:
                sys.exit("%s changed while the test ran. Start it again." % (self.root / name))


def build(checkout, generated, directory, sanitizer, changed=None):
    """Builds the test in a directory of its own. changed is a (file, text) that takes the place
    of a file of the checkout. Returns the program."""
    copy = directory / "vioarr"
    for name, content in checkout.content.items():
        path = copy / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(changed[1] if changed and changed[0] == name else content)
    flags = [os.environ.get("CC", "clang")] + FLAGS + SANITIZERS[sanitizer] + [
        "-I", copy / "core/engine", "-I", TEST.parent, "-isystem", generated, "-I", checkout.root / "libs/common/include/vioarr",
        "-I", checkout.root / "libs/common/include", "-I", ROOT / "librt/libgracht/include",
        "-idirafter", ROOT / "librt/libos/include", "-idirafter", ROOT / "librt/libc/include"]
    objects = []
    for source in [copy / name for name in BUILT] + [TEST]:
        name = "test" if source == TEST else str(source.relative_to(copy))
        extra = [] if source == TEST else ["-Dfprintf=server_log"] + FILE_FLAGS.get(name, [])
        objects.append(directory / (name.replace("/", "-") + ".o"))
        run(flags + extra + ["-c", source, "-o", objects[-1]])
    program = directory / "session_test"
    run(flags + objects + ["-o", program])
    return program


def execute(program, case):
    """Runs a case. One that hangs stops the runner."""
    environment = dict(os.environ, DEBUGINFOD_URLS="", ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                       TSAN_OPTIONS="halt_on_error=1")
    try:
        return subprocess.run([str(program), case], capture_output=True, text=True, env=environment,
                              timeout=HANG_SECONDS)
    except subprocess.TimeoutExpired:
        sys.exit("The case %s hangs in %s" % (case, program))


def check_mutation(checkout, generated, directory, mutation):
    """Puts one fault into the copy. The expected case must fail with the expected text."""
    name, file, before, after, case, expected = mutation
    text = checkout.content[file]
    if text.count(before) != 1:
        sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), file))
    result = execute(build(checkout, generated, directory, "address", (file, text.replace(before, after))), case)
    output = result.stdout + result.stderr
    if result.returncode == 0 or not re.search(expected, output):
        sys.exit("Mutation was not detected: %s, expected %s in the case %s\n%s" % (name, expected, case, output))
    print("Rejected mutation: %s (%s)" % (name, case), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / OBJECTS).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / OBJECTS))
    checkout = Checkout(vioarr)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-session-") as name:
        root = Path(name)
        generated = root / "generated"
        generated.mkdir()
        contract.generate(vioarr, generated)
        contract.generate_vali_types(generated)

        for sanitizer in SANITIZERS:
            program = build(checkout, generated, root / sanitizer, sanitizer)
            cases = subprocess.run([str(program)], capture_output=True, text=True, check=True,
                                   timeout=HANG_SECONDS).stdout.split()
            for case in cases:
                result = execute(program, case)
                if result.returncode != 0:
                    sys.exit("The case %s failed with the sanitizer %s:\n%s%s" %
                             (case, sanitizer, result.stdout, result.stderr))
            print("%d cases passed with the sanitizer %s" % (len(cases), sanitizer), flush=True)

        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(checkout, generated, root / ("mutation-%d" % index), mutation)
            print("%d mutations rejected" % len(MUTATIONS))
        checkout.require_unchanged()


if __name__ == "__main__":
    main()
