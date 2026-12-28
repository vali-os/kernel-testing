"""Check the requests of clients to the Vioarr server on a Linux host.

Every handler of the window contract is built with the sessions, the surfaces, the buffers, the pools,
the input devices, the window list, the renderer and the state lock of the Vioarr checkout.
objects_test.c calls the handlers as two clients, and requests_host.h stands in for shared memory,
the canvas and gracht. Each case is a run of its own, first with AddressSanitizer and UndefinedBehaviorSanitizer,
then with ThreadSanitizer.

--mutation-check also puts one fault at a time into copies of the files and checks that the
expected case fails, with the text of the check that must find it. A build that fails or a case that
hangs stops the runner and never counts as a found fault.

The Vioarr checkout is only read. The runner stops if one of its files changes while it runs.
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
TEST = Path(__file__).resolve().parent / "objects_test.c"

OBJECTS = "core/engine/vioarr_objects.c"
QUOTA = "core/engine/memory/vioarr_memory_quota.c"
SURFACE = "core/engine/vioarr_surface.c"
INPUT = "core/engine/vioarr_input.c"
MANAGER = "core/engine/vioarr_manager.c"
RENDERER = "core/engine/vioarr_renderer.c"
STATE = "core/engine/vioarr_state.c"
REQUEST = "core/vioarr_request.c"
MEMORY_REQUESTS = "core/vioarr_memory.c"
SCREEN_REQUESTS = "core/vioarr_screen.c"
SURFACE_REQUESTS = "core/vioarr_surface.c"
BUILT = (OBJECTS, SURFACE, INPUT, MANAGER, RENDERER, STATE, REQUEST, MEMORY_REQUESTS, SCREEN_REQUESTS,
         SURFACE_REQUESTS, "core/vioarr_core.c", "core/vioarr_keyboard.c", "core/vioarr_pointer.c",
         "core/engine/vioarr_buffer.c", "core/engine/vioarr_frame.c", "core/engine/vioarr_region.c",
         "core/engine/vioarr_uploads.c",
         "core/engine/memory/vioarr_ram_vali.c", QUOTA, "libs/common/src/list.c")

# What each file needs besides the common flags. The names are explained in requests_host.h.
FILE_FLAGS = {
    OBJECTS: ["-Dmalloc=server_malloc", "-Dcalloc=server_calloc"],
    QUOTA: ["-Dmalloc=server_malloc"],
    "core/engine/vioarr_frame.c": ["-Drealloc=server_realloc"],
    RENDERER: ["-Dmtx_lock=plain_lock", "-Dmtx_unlock=plain_unlock"],
    STATE: ["-Dmtx_lock=tracked_lock", "-Dmtx_unlock=tracked_unlock"],
}
FLAGS = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
         "-Wno-sign-compare", "-Wno-enum-compare", "-fms-extensions", "-pthread", "-D_GNU_SOURCE"]

SANITIZERS = {
    "address": ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
    "thread": ["-fsanitize=thread"],
}

# Far above what a case or a compiler needs. It only ends a run that hangs.
HANG_SECONDS = 300

# What is wrong, the file, its text, the changed text, the case that must fail, and a pattern for
# its line. The text must be in the file exactly once.
MUTATIONS = (
    # who may name an object
    ("client not checked", OBJECTS, "    vioarr_session_t* session = list_find_value(&g_sessions, (void*)(intptr_t)client);\n"
     "    if (!session || ", "    vioarr_session_t* session = list_front(&g_sessions) ? list_front(&g_sessions)->value : NULL;\n"
     "    if (!session || (intptr_t)session == client || ", "no-session", r"g_eventCount == 0"),
    ("process not checked", OBJECTS, "    if (!session || session->principal != principal) {", "    if (!session) {",
     "no-session", r"g_eventCount == 0|g_draws == 1"),
    ("type not checked", OBJECTS, "    if (!entry || entry->type != type) {", "    if (!entry) {", "other-types",
     r"Sanitizer|runtime error|there are \d+ events"),
    ("two sessions of a client", OBJECTS, "    if (list_find(&g_sessions, (void*)(intptr_t)client)) {", "    if (0) {",
     "no-session", r"== EEXIST"),
    ("missing object not told", REQUEST,
     "    void* object = vioarr_objects_find(session, id, type);\n    if (!object) {",
     "    void* object = vioarr_objects_find(session, id, type);\n    if (0) {", "foreign-objects",
     r"there are 0 events"),
    ("lock kept without a session", REQUEST, "    if (!session) {\n        vioarr_state_unlock();\n",
     "    if (!session) {\n", "no-session", r"g_locksHeld == 0"),
    # the IDs
    ("ID of 0", OBJECTS, "    if (id == 0 || id >= VIOARR_SERVER_ID_START) {", "    if (id >= VIOARR_SERVER_ID_START) {",
     "ids", r"there are"),
    ("ID of the server", OBJECTS, "id >= VIOARR_SERVER_ID_START) {", "id > VIOARR_SERVER_ID_START) {", "ids",
     r"there are"),
    ("ID in use", OBJECTS, "    if (list_find(&session->objects, (void*)(uintptr_t)id)) {", "    if (0) {", "ids",
     r"there are"),
    ("token used up by a bad ID", MEMORY_REQUESTS,
     "    if (vioarr_request_check_new(session, poolId, WM_OBJECT_TYPE_MEMORY_POOL)) {", "    if (0) {", "ids",
     r"there are"),
    # the end of an object
    ("object kept in the table", OBJECTS, "    (void)list_remove(&session->objects, &entry->link);\n", "",
     "destroyed-objects", r"Sanitizer|runtime error|there are"),
    ("record of an object kept", OBJECTS, "            break;\n    }\n    free(entry);\n}",
     "            break;\n    }\n}", "destroyed-objects", r"LeakSanitizer"),
    ("surfaces kept at the end of a session", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_SURFACE);\n", "",
     "session-ends", r"g_draws == 1"),
    ("pools kept at the end of a session", OBJECTS, "    __destroy_all(session, WM_OBJECT_TYPE_MEMORY_POOL);\n", "",
     "session-ends", r"g_attachments == 1"),
    ("session kept", OBJECTS, "    (void)list_remove(&g_sessions, &session->link);\n", "", "session-ends",
     r"Sanitizer|== NULL"),
    ("pool leaked without memory", MEMORY_REQUESTS, "        vioarr_memory_destroy_pool(pool);\n", "", "no-memory",
     r"g_attachments == 1"),
    ("buffer leaked without memory", MEMORY_REQUESTS, "        vioarr_buffer_destroy(buffer);\n", "", "no-memory",
     r"g_attachments == 0|LeakSanitizer"),
    ("surface leaked without memory", SCREEN_REQUESTS, "        vioarr_surface_destroy(surface);\n", "", "no-memory",
     r"LeakSanitizer"),
    # the objects of the server
    ("only one client hears of a device", OBJECTS, "session->client, entry->id, type);\n    }\n    return",
     "session->client, entry->id, type);\n        break;\n    }\n    return", "server-objects", r"g_eventCount == 2"),
    ("nobody hears that a device is gone", OBJECTS,
     "        wm_core_event_destroy_single(vioarr_get_server_handle(), session->client, id);\n", "        (void)session;\n",
     "server-objects", r"g_eventCount == 4"),
    ("scale changed by a client", SCREEN_REQUESTS, "vioarr_request_fail(session, id, EPERM,",
     "vioarr_request_fail(session, id, ENOENT,", "server-objects", r"there are 1 events"),
    # surfaces inside others
    ("surface inside itself", SURFACE, "    if (vioarr_surface_parent(parent, 1) == child) {", "    if (0) {",
     "subsurfaces", r"there are 0 events|Sanitizer"),
    ("only the next parent checked", SURFACE, "    if (vioarr_surface_parent(parent, 1) == child) {",
     "    if (vioarr_surface_parent(parent, 0) == child) {", "subsurfaces", r"there are 0 events|Sanitizer"),
    ("two parents", SURFACE, "    if (child->parent) {", "    if (0) {", "subsurfaces", r"there are 0 events"),
    ("child that waits is forgotten", SURFACE,
     "        !__remove_from_list(&PENDING_PROPERTIES(surface).children, child)) {", "        1) {", "subsurfaces",
     r"Sanitizer|runtime error|g_draws"),
    ("children keep a parent that is gone", SURFACE, "    __remove_all_children(surface);\n\n    // handle",
     "\n    // handle", "subsurfaces", r"Sanitizer|EVENT_ERROR\) == 0"),
    ("child stays a window", SURFACE_REQUESTS, "    vioarr_manager_unregister_surface(child);\n", "", "subsurfaces",
     r"g_draws == 3"),
    # surfaces
    ("unknown buffer hides the window", SURFACE_REQUESTS, "        if (!buffer) {\n            goto exit;\n        }\n", "",
     "surface-requests", r"g_draws == 1"),
    ("window at the level of the cursor", SURFACE_REQUESTS, "level >= SURFACE_LEVELS - 1) {", "level >= SURFACE_LEVELS) {",
     "surface-requests", r"there are 0 events"),
    ("window without a size", SCREEN_REQUESTS, "    if (width <= 0 || height <= 0) {", "    if (0) {",
     "surface-requests", r"there are 1 events"),
    ("shadow overflows", SURFACE, "vioarr_region_add_positions(item->window.width, vioarr_region_width(shadow));",
     "item->window.width + vioarr_region_width(shadow);", "surface-requests", r"signed integer overflow"),
    ("maximized twice", SURFACE, "    if (surface->size == SURFACE_SIZE_NORMAL) {\n        vioarr_region_copy",
     "    if (1) {\n        vioarr_region_copy", "maximize", r"there are 1 events"),
    ("normal size not restored", SURFACE,
     "        vioarr_region_copy(surface->dimensions, surface->normal_dimensions);\n", "", "maximize",
     r"there are 1 events"),
    # input devices
    ("pointer keeps a picture that is gone", INPUT, "                input->state.pointer.surface = NULL;\n", "",
     "input-devices", r"Sanitizer"),
    ("hook of a surface kept", INPUT, "    list_remove(&input->state.keyboard.hooks, hook);\n    free(hook);\n",
     "    list_remove(&input->state.keyboard.hooks, hook);\n", "input-devices", r"LeakSanitizer"),
    ("hooks of a device kept", INPUT, "        list_clear(&source->state.keyboard.hooks, __free_hook, NULL);\n", "",
     "input-devices", r"LeakSanitizer|unused"),
    # shadow and input region
    ("shadow joined with nothing", SURFACE, "    vioarr_region_set_position(region, x, y);\n    vioarr_region_set_size("
     "region, width > 0 ? width : 0, height > 0 ? height : 0);\n",
     "    vioarr_region_zero(region);\n    vioarr_region_add(region, x, y, width, height);\n", "surface-regions",
     r"g_lastShadow.x == 6|g_shadows == 1"),
    ("negative size of a shadow kept", SURFACE, "width > 0 ? width : 0, height > 0 ? height : 0", "width, height",
     "surface-regions", r"g_lastShadow.width == 100"),
    ("shadow in the input region", SURFACE, "__set_region(PENDING_PROPERTIES(surface).input_region, x",
     "__set_region(PENDING_PROPERTIES(surface).drop_shadow, x", "surface-regions", r"g_lastShadow.x == 17"),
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
    program = directory / "objects_test"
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

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-objects-") as name:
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
