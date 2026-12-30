"""Run the window client test (testing/target/vioarrclient) against the Vioarr server on a Linux host.

Both programs run unchanged, at the same time, with the sessions, the requests, the surfaces and the
renderer of the Vioarr checkout, and with gracht and its link for Vali. Each message is packed, sent and
unpacked by the real code. testing/vioarr/client_test.c stands in for the engine and the screen, and
client_host.h next to it for the system: processes, rings, shared memory, handles, and a time that moves
only when every thread waits. So no result depends on the speed of the host.

Each case starts the server and the programs in one order, or with one fault, and knows how each program
must end and its last line. When a program says that a scene is ok, every pixel of the screen is compared.
After the first program has ended with abort, nothing of it may be left at the server.

Each case is a run of its own, first with AddressSanitizer and UndefinedBehaviorSanitizer, then with
ThreadSanitizer.

--mutation-check puts one fault at a time into a copy of a file of the programs or of the server, and the
named case must fail for the named reason. The files of both repositories are never written. The runner
stops if one of them changes while it runs.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import vioarr_client_build

sys.path.append(str(Path(__file__).resolve().parent / "vioarr"))
import client_picture  # noqa: E402  These are in the directory of the host tests.
import contract  # noqa: E402
import session_test  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "testing/vioarr/client_test.c"
PROGRAM = "testing/target/vioarrclient/"
GRACHT = ROOT / "librt/libgracht"

# The files of the server come from the Vioarr checkout, and those of the programs from this repository.
SERVER = session_test.BUILT
CLIENT = tuple(PROGRAM + name for name in vioarr_client_build.SOURCES if name != "main_vali.c")
ENTRY = PROGRAM + "main_vali.c"
RUNTIME = ("client.c", "client_config.c", "buffer_pool.c", "stream_pool_registry.c", "crc.c", "server.c",
           "server_config.c", "shared.c", "queue.c", "hashtable.c", "control.c", "dispatch_generic.c")
LINK = ("client.c", "server.c", "shared.c")

CONNECTION, WINDOW, SCENES, STEADY, JOB = (PROGRAM + name for name in (
    "connection.c", "window.c", "scenes.c", "steady.c", "client.c"))

# The headers of Vali that have no meaning on a host, or that differ from those of the host.
SHIMS = {
    "ddk/ddkdefs.h": "#pragma once\n#include <os/osdefs.h>\n",
    "config.h": "#pragma once\n#define HAVE_PTHREAD\n",
    "program_end.h": "#include <stdlib.h>\n_Noreturn void client_exit(int code);\n_Noreturn void client_abort(void);\n"
                     "#define exit  client_exit\n#define abort client_abort\n",
}
LINK_SHIMS = {
    "ipcontext.h": "#pragma once\n#include <time.h>\n#include <os/types/ipc.h>\nint ipcontext(unsigned int, IPCAddress_t*);\n"
                   "int ipsend(int, IPCAddress_t*, const void*, unsigned int, const struct timespec*);\n"
                   "int iprecv(int, void*, unsigned int, int, const struct timespec*, IPCMessageContext_t*);\n",
    "io.h": "int close(int);\n",
    "internal/_utils.h": "#include <os/osdefs.h>\nuuid_t GetNativeHandle(int);\n",
    "inet/socket.h": "#pragma once\n#define AF_LOCAL 1\nstruct sockaddr_storage { char data[128]; };\n",
    "inet/local.h": "#pragma once\n#define LCADDR_WM0 \"\"\n#define LCADDR_WM1 \"\"\n"
                    "struct sockaddr_lc { int slc_len; int slc_family; char slc_addr[64]; };\n"
                    "#define sstolc(address) ((struct sockaddr_lc*)(address))\n",
}

FLAGS = session_test.FLAGS
SANITIZERS = dict(session_test.SANITIZERS)
# The link keeps its functions as pointers of another type.
SANITIZERS["address"] = SANITIZERS["address"] + ["-fno-sanitize=function"]

# Far above what a case or a compiler needs. It only ends a run that hangs.
HANG_SECONDS = 600

OBJECTS, SURFACE, MANAGER = session_test.OBJECTS, session_test.SURFACE, session_test.MANAGER
BUFFER, UPLOADS = "core/engine/vioarr_buffer.c", session_test.UPLOADS
MEMORY_REQUESTS, POOL, SESSIONS = session_test.MEMORY_REQUESTS, session_test.POOL, session_test.SESSIONS
REQUEST = session_test.REQUEST

# What is wrong, the file, its text, the changed text, the case that must fail and what it must say.
# The text must be in the file exactly once. The first ones are faults of the programs. The others are
# faults of the server, which the programs or the picture must find.
MUTATIONS = (
    ("a call before the handle is taken", CONNECTION,
     "    if (__CreateConnection(client) != 0 || __Open(client, &token) != 0 || __TakeSession(client, &token) != 0) {",
     "    if (__CreateConnection(client) != 0 || __Open(client, &token) != 0 || __FindScreen(client) != 0 ||\n"
     "        __TakeSession(client, &token) != 0) {", "same-time", r"without the handle of its session"),
    ("one try", CONNECTION, "#define __OPEN_TRIES     72U", "#define __OPEN_TRIES     1U", "late-server",
     r"FAIL open: the server did not answer 1 times"),
    ("tries without an end", CONNECTION, "        if (tries == __OPEN_TRIES) {", "        if (tries == 10 * __OPEN_TRIES) {",
     "no-server", r"the last line of the program 1 is wrong"),
    ("full server not named", CONNECTION, "    if (status == OS_EBUSY) {", "    if (status == OS_EEXISTS) {", "full-server",
     r"FAIL open: the server refused the session"),
    ("full server asked again", CONNECTION, "    return __OPEN_ANSWERED;",
     "    return *statusOut == OS_EBUSY ? __OPEN_NO_ANSWER : __OPEN_ANSWERED;", "full-server",
     r"the server did not answer 72 times"),
    ("small screen accepted", CONNECTION, "client->ScreenWidth < CLIENT_LEAST_WIDTH || ", "", "small-screen",
     r"the last line of the program 1 is wrong"),
    ("first mode taken", CONNECTION, "id == client->Screen && (attributes & WM_MODE_ATTRIBUTES_CURRENT)",
     "id == client->Screen && client->ScreenWidth == 0", "same-time", r"3840 x 2160|the last line|expected"),
    ("a failure ends well", JOB, "        exit(EXIT_FAILURE);", "        exit(EXIT_SUCCESS);", "no-server",
     r"the program 1 ended with 0, expected 1"),
    ("old bar not named", SCENES, "frame == 0 ? 0 : 2) != 0 ||", "frame == 0 ? 0 : 1) != 0 ||", "same-time",
     r"small: the pixel"),
    ("old bar not painted over", SCENES, "        if (frame >= 2) {", "        if (frame >= 200) {", "same-time",
     r"small: the pixel"),
    ("full screen not changed", SCENES, "__FULL_COLOR + (uint32_t)frame * __FULL_STEP", "__FULL_COLOR", "same-time",
     r"full: the pixel"),
    ("leaves with exit", SCENES, "    abort();", "    exit(EXIT_SUCCESS);", "same-time",
     r"the program 1 ended with 0, expected 1001"),
    ("never shown again", STEADY, "__WaitForOther(client, steady) != 0 || __HideOnce(client, steady) != 0 ||", "",
     "second-is-earlier", r"FAIL hello: there is no second client"),
    ("loss of the focus before the wait forgotten", STEADY,
     "    uint64_t start = ClientNow();\n\n    while (steady->Window.FocusLosses == steady->SeenLosses) {",
     "    uint64_t start = ClientNow();\n    uint32_t seen = steady->Window.FocusLosses;\n\n"
     "    while (steady->Window.FocusLosses == seen) {", "second-10-ms-earlier", r"FAIL (hello|steady)"),
    ("a line for each frame", STEADY, "    steady->Commits++;\n", "    steady->Commits++;\n    DEBUG(\"%s: pulse\", client->Name);\n",
     "same-time", r"has more than 12 lines"),
    # the server
    ("token kept by the first call", REQUEST, "    vioarr_request_end_token(session);\n    return session;",
     "    return session;", "faulty-program", r"the last line of the program 1 is wrong"),
    ("no release", BUFFER, "    if (buffer->uses == 0 && buffer->state == BUFFER_LIVE) {", "    if (0) {", "same-time",
     r"there is no release of a buffer"),
    ("two releases", BUFFER, "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n",
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n"
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n", "same-time",
     r"was committed 1 times and released 2 times"),
    ("stride of the buffer ignored", SURFACE, "vioarr_buffer_data(buffer), vioarr_buffer_stride(buffer)",
     "vioarr_buffer_data(buffer), vioarr_buffer_width(buffer) * 4", "same-time", r"stride: the pixel"),
    ("no frame event", SURFACE, "    for (i = 0; i < item->frame_events; i++) {", "    for (i = 1; i < item->frame_events; i++) {",
     "same-time", r"there is no frame event"),
    ("one frame event for many requests", SURFACE, "    for (i = 0; i < item->frame_events; i++) {",
     "    for (i = 0; i < item->frame_events && i < 1; i++) {", "same-time", r"replace: there is no frame event"),
    ("replaced buffer kept", SURFACE,
     "    // the buffer before was not read, and will not be\n    __drop_buffer(surface, &surface->committed.buffer);\n",
     "    // the buffer before was not read, and will not be\n", "same-time", r"replace: there is no release"),
    ("release of a buffer that nobody made", BUFFER,
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n",
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n"
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id + 500);\n", "same-time",
     r"FAIL \w+: 1 unexpected events"),
    ("release sent to another client", BUFFER,
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n",
     "        wm_buffer_event_release_single(vioarr_get_server_handle(), client, buffer->id);\n"
     "        extern struct vioarr_session* vioarr_session_first(void);\n"
     "        extern int vioarr_session_client(struct vioarr_session*);\n"
     "        int other = vioarr_session_client(vioarr_session_first());\n"
     "        if (other != client) {\n"
     "            wm_buffer_event_release_single(vioarr_get_server_handle(), other, buffer->id);\n"
     "        }\n", "same-time", r"FAIL \w+: 1 unexpected events"),
    ("frame event of another surface", SURFACE,
     "        wm_surface_event_frame_single(vioarr_get_server_handle(), surface->client, surface->id);\n",
     "        wm_surface_event_frame_single(vioarr_get_server_handle(), surface->client, surface->id);\n"
     "        wm_surface_event_frame_single(vioarr_get_server_handle(), surface->client, surface->id + 500);\n",
     "same-time", r"FAIL \w+: 1 unexpected events"),
    ("answer to a sync that nobody asked for", OBJECTS,
     "    if (vioarr_uploads_are_done()) {\n        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial);\n",
     "    if (vioarr_uploads_are_done()) {\n        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial + 1);\n",
     "same-time", r"FAIL \w+: 1 unexpected events while waiting for answer to sync"),
    ("two answers to a sync", OBJECTS,
     "    if (vioarr_uploads_are_done()) {\n        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial);\n",
     "    if (vioarr_uploads_are_done()) {\n        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial);\n"
     "        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial);\n", "same-time",
     r"FAIL \w+: 1 unexpected events"),
    ("offset in the pool ignored", BUFFER, "vioarr_memory_pool_data(pool, poolIndex, size);",
     "vioarr_memory_pool_data(pool, 0 * poolIndex, size);", "same-time", r"small: the pixel|stride: the pixel"),
    ("no answer to sync", OBJECTS,
     "    if (vioarr_uploads_are_done()) {\n        wm_core_event_sync_single(vioarr_get_server_handle(), session->client, serial);\n",
     "    if (vioarr_uploads_are_done()) {\n", "same-time", r"there is no answer to sync"),
    ("another error for an ID that is not there", REQUEST, "    void* object = vioarr_objects_find(session, id, type);\n"
     "    if (!object) {\n        vioarr_request_fail(session, id, ENOENT,",
     "    void* object = vioarr_objects_find(session, id, type);\n"
     "    if (!object) {\n        vioarr_request_fail(session, id, EINVAL,", "same-time",
     r"the window of another client gave 1 errors"),
    ("used token not named", POOL, "failed to attach to the memory of a token, status %u\"), status);\n"
     "        __free_pool(pool);\n        return OsErrToErrNoCode(status);",
     "failed to attach to the memory of a token, status %u\"), status);\n        __free_pool(pool);\n        return EIO;",
     "same-time", r"a used token gave 1 errors"),
    ("buffer not announced", MEMORY_REQUESTS,
     "    wm_core_event_object_single(vioarr_get_server_handle(), message->client, bufferId, WM_OBJECT_TYPE_BUFFER);\n", "",
     "same-time", r"the server has made 2 objects of 3|the server has made 2 objects of 4|the server has made"),
    ("windows of an ended client stay", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_SURFACE);\n", "", "same-time",
     r"the first client did not end|after: the pixel|the server has 1 sessions, 2 pools|LeakSanitizer"),
    ("pools of an ended client stay", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_MEMORY_POOL);\n", "", "same-time",
     r"the server has 1 sessions, 2 pools"),
    ("session of an ended client stays", SESSIONS, "    vioarr_session_t* session = vioarr_session_find_by_handle(id);\n",
     "    vioarr_session_t* session = NULL;\n    (void)id;\n", "same-time", r"the first client did not end|pools"),
    ("focus does not come back", MANAGER, "        g_manager.focused = NULL;\n        __focus_top_surface();\n",
     "        g_manager.focused = NULL;\n", "same-time", r"the first client did not (end|come)"),
    ("full server answers with another status", SESSIONS, "        case ENOSPC: return OS_EBUSY;",
     "        case ENOSPC: return OS_EOOM;", "full-server", r"FAIL open: the server refused the session with 9"),
)


class Sources:
    """The files that are built, as they were when the runner started."""

    def __init__(self, vioarr):
        self.vioarr = vioarr
        server = list(SERVER) + [str(path.relative_to(vioarr)) for path in sorted((vioarr / "core").rglob("*.h"))]
        self.paths = {name: vioarr / name for name in server}
        self.paths.update({name: ROOT / name for name in CLIENT + (ENTRY, PROGRAM + "client.h")})
        self.content = {name: path.read_text() for name, path in self.paths.items()}

    def require_unchanged(self):
        for name, path in self.paths.items():
            if path.read_text() != self.content[name]:
                sys.exit("%s changed while the test ran. Start it again." % path)


class Build:
    """The objects of one sanitizer. A mutation compiles only the file that it changes."""

    def __init__(self, sources, directory, sanitizer):
        self.directory = directory
        self.copy = directory / "source"
        for name, text in sources.content.items():
            path = self.copy / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        for name, text in list(SHIMS.items()) + [("link/" + name, text) for name, text in LINK_SHIMS.items()]:
            path = directory / "shims" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        self.generated = directory / "generated"
        self.generated.mkdir()
        contract.generate(sources.vioarr, self.generated, ("--server", "--client"))
        contract.generate_vali_types(self.generated)

        self.flags = [os.environ.get("CC", "clang")] + FLAGS + SANITIZERS[sanitizer]
        self.vali = ["-idirafter", ROOT / "librt/libddk/system/include", "-idirafter", ROOT / "librt/libos/include",
                     "-idirafter", ROOT / "librt/libc/include"]
        self.common = ["-I", directory / "shims", "-isystem", self.generated, "-I", GRACHT / "include"]
        libraries = sources.vioarr / "libs/common/include"
        self.server = self.common + ["-I", self.copy / "core/engine", "-I", TEST.parent, "-I", libraries / "vioarr",
                                     "-I", libraries] + self.vali
        self.client = self.common + ["-I", self.copy / PROGRAM, "-include", directory / "shims/program_end.h"] + self.vali

        self.objects = {}
        for name in SERVER + CLIENT:
            self.objects[name] = self.compile(name, self.copy / name, directory)
        for role, defines in (("First", ()), ("Second", ("-DVIOARR_CLIENT_SECOND",))):
            self.objects[role] = self.run_compiler(self.client + ["-DServiceInitialize=ServiceInitialize" + role, *defines],
                                                   self.copy / ENTRY, directory / (role + ".o"))
        for name in RUNTIME:
            self.objects["gracht/" + name] = self.run_compiler(
                self.common + ["-Dtimespec_get=kernel_timespec_get"] + self.vali, GRACHT / "runtime" / name,
                directory / ("gracht-" + name + ".o"))
        for name in LINK:
            self.objects["link/" + name] = self.run_compiler(
                ["-I", directory / "shims/link", "-Dclose=ring_close", "-DTRACE(...)="] + self.common + self.vali,
                GRACHT / "runtime/link/vali-ipc" / name, directory / ("link-" + name + ".o"))
        for path in sorted(self.generated.glob("wm_*.c")):
            self.objects[path.name] = self.run_compiler(self.common + self.vali, path, directory / (path.name + ".o"))
        self.objects["test"] = self.run_compiler(self.server, TEST, directory / "test.o")

    def run_compiler(self, flags, source, output):
        session_test.run(self.flags + flags + ["-c", source, "-o", output])
        return output

    def compile(self, name, source, directory):
        """Compiles a file of the server or of the programs, which can be a changed copy."""
        flags = self.client
        if name in SERVER:
            flags = self.server + ["-Dfprintf=server_log"] + session_test.FILE_FLAGS.get(name, [])
        # a changed copy finds its neighbours where the real one has them
        return self.run_compiler(["-iquote", (self.copy / name).parent] + flags, source,
                                 directory / (name.replace("/", "-") + ".o"))

    def link(self, output, changed=None):
        """Links the test. changed is a (file, object) that takes the place of a file."""
        objects = dict(self.objects)
        if changed:
            objects[changed[0]] = changed[1]
        session_test.run(self.flags + list(objects.values()) + ["-o", output])
        return output


def execute(program, case, pictures=None):
    """Runs a case. One that hangs stops the runner. pictures names a directory that gets the screen of each
    scene."""
    environment = dict(os.environ, DEBUGINFOD_URLS="", TSAN_OPTIONS="halt_on_error=1",
                       ASAN_OPTIONS="detect_leaks=1:halt_on_error=1")
    if pictures:
        environment["VIOARR_CLIENT_PICTURES"] = str(pictures)
    try:
        return subprocess.run([str(program), case], capture_output=True, text=True, env=environment,
                              timeout=HANG_SECONDS)
    except subprocess.TimeoutExpired:
        sys.exit("The case %s hangs in %s" % (case, program))


def compare_pictures(program, directory):
    """Compares the screens of one run with client_picture.py, which testing/vioarr_client_boot.py uses. So a
    run on QEMU is held to the same pictures as this one."""
    directory.mkdir()
    result = execute(program, "second-is-earlier", directory)
    if result.returncode != 0:
        sys.exit("The run for the pictures failed:\n%s%s" % (result.stdout, result.stderr))
    for scene in client_picture.SCENES + (client_picture.AFTER,):
        width, height, pixels = client_picture.read_picture(directory / (scene + ".ppm"))
        difference = client_picture.Pictures(width, height).find_difference(pixels, scene)
        if difference:
            sys.exit("client_picture.py has another picture of the scene %s: %s" % (scene, difference))
    print("%d pictures are those of client_picture.py" % (len(client_picture.SCENES) + 1), flush=True)


def check_mutation(sources, build, directory, mutation):
    """Puts one fault into a copy of a file. The expected case must fail with the expected text."""
    name, file, before, after, case, expected = mutation
    text = sources.content[file]
    if text.count(before) != 1:
        sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), file))
    directory.mkdir()
    source = directory / Path(file).name
    source.write_text(text.replace(before, after))
    program = build.link(directory / "client_test", (file, build.compile(file, source, directory)))
    result = execute(program, case)
    output = result.stdout + result.stderr
    if result.returncode == 0 or not re.search(expected, output):
        sys.exit("Mutation was not detected: %s, expected %s in the case %s\n%s" % (name, expected, case, output[-3000:]))
    print("Rejected mutation: %s (%s)" % (name, case), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    parser.add_argument("--log", metavar="CASE", help="only run this case, and print the log of the programs")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / SERVER[0]).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / SERVER[0]))
    sources = Sources(vioarr)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-client-") as name:
        root = Path(name)
        builds = {}
        for sanitizer in SANITIZERS:
            builds[sanitizer] = Build(sources, root / sanitizer, sanitizer)
            program = builds[sanitizer].link(root / sanitizer / "client_test")
            if args.log:
                result = execute(program, args.log)
                print(result.stdout + result.stderr)
                sys.exit(result.returncode)
            cases = subprocess.run([str(program)], capture_output=True, text=True, check=True,
                                   timeout=HANG_SECONDS).stdout.split()
            for case in cases:
                result = execute(program, case)
                if result.returncode != 0:
                    sys.exit("The case %s failed with the sanitizer %s:\n%s%s" %
                             (case, sanitizer, result.stdout, result.stderr))
            print("%d cases passed with the sanitizer %s" % (len(cases), sanitizer), flush=True)

        compare_pictures(root / "address/client_test", root / "pictures")
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(sources, builds["address"], root / ("mutation-%d" % index), mutation)
            print("%d mutations rejected" % len(MUTATIONS))
        sources.require_unchanged()


if __name__ == "__main__":
    main()
