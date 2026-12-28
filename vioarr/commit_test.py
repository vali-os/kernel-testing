"""Check what a commit does in the Vioarr server on a Linux host.

The files are those of objects_test.py. commit_test.c sets, damages and commits buffers as a client and
checks which pixels the server reads and when, and that the events release, frame and sync come as often
and in the order that the contract says. requests_host.h stands in for shared memory, the canvas and
gracht. Each case is a run of its own, first with AddressSanitizer and UndefinedBehaviorSanitizer, then
with ThreadSanitizer.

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
TEST = Path(__file__).resolve().parent / "commit_test.c"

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
BUFFER = "core/engine/vioarr_buffer.c"
FRAME = "core/engine/vioarr_frame.c"
UPLOADS = "core/engine/vioarr_uploads.c"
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
    # commit
    ("buffer shown without a commit", SURFACE, "    surface->next.state  = NEXT_BUFFER_SET;\n",
     "    surface->next.state  = NEXT_BUFFER_SET;\n    vioarr_surface_commit(surface);\n", "set-and-commit",
     r"g_draws == 0"),
    ("commit without a new buffer hides the window", SURFACE, "    if (surface->next.state == NEXT_BUFFER_NONE) {\n"
     "        return;\n    }\n", "", "frame-event", r"EVENT_FRAME"),
    ("set buffer is applied by every commit", SURFACE, "    surface->next.state       = NEXT_BUFFER_NONE;\n", "",
     "frame-event", r"EVENT_FRAME"),
    # release
    ("replaced buffer not released", SURFACE, "    __drop_buffer(surface, &surface->next.buffer);\n"
     "    surface->next.buffer = content;", "    surface->next.buffer = content;", "set-twice", r"was released 0 times"),
    ("replaced commit not released", SURFACE,
     "    __drop_buffer(surface, &surface->committed.buffer);\n    if (surface->next.buffer) {",
     "    if (surface->next.buffer) {", "commit-twice", r"was released 0 times"),
    ("same buffer released in between", SURFACE, "    if (content) {\n        vioarr_buffer_begin_use(content);\n    }\n"
     "    __drop_buffer(surface, &surface->next.buffer);\n", "    __drop_buffer(surface, &surface->next.buffer);\n"
     "    if (content) {\n        vioarr_buffer_begin_use(content);\n    }\n", "same-buffer-again",
     r"was released 1 times, expected 0"),
    ("released at the commit", SURFACE, "    surface->visible          = surface->next.buffer != NULL;\n",
     "    surface->visible          = surface->next.buffer != NULL;\n    if (surface->next.buffer) {\n"
     "        vioarr_buffer_end_use(surface->next.buffer, surface->client);\n    }\n", "set-and-commit",
     r"was released 1 times, expected 0"),
    ("upload does not release", SURFACE, "    __drop_buffer(upload->surface, &upload->buffer);\n", "    (void)upload;\n",
     "set-and-commit", r"was released 0 times"),
    ("released before it is read", RENDERER, "    vioarr_uploads_collect(frame);\n",
     "    vioarr_uploads_collect(frame);\n    for (i = 0; i < frame->upload_count; i++) {\n"
     "        vioarr_buffer_t* buffer = frame->uploads[i].buffer;\n"
     "        vioarr_surface_finish_upload(&frame->uploads[i]);\n        frame->uploads[i].buffer = buffer;\n    }\n",
     "set-and-commit", r"Sanitizer"),
    ("one release for each use", BUFFER, "    if (buffer->uses == 0 && buffer->state == BUFFER_LIVE) {",
     "    if (buffer->state == BUFFER_LIVE) {", "two-surfaces", r"was released 1 times, expected 0"),
    ("release for a buffer that is gone", BUFFER, "    if (buffer->uses == 0 && buffer->state == BUFFER_LIVE) {",
     "    if (buffer->uses == 0) {", "memory-held-for-upload", r"EVENT_RELEASE\) == 0"),
    ("set buffer kept by a destroyed surface", SURFACE,
     "    __drop_buffer(surface, &surface->next.buffer);\n    __drop_buffer(surface, &surface->committed.buffer);\n",
     "    __drop_buffer(surface, &surface->committed.buffer);\n", "surface-destroyed", r"was released 0 times"),
    ("committed buffer kept by a destroyed surface", SURFACE,
     "    __drop_buffer(surface, &surface->next.buffer);\n    __drop_buffer(surface, &surface->committed.buffer);\n",
     "    __drop_buffer(surface, &surface->next.buffer);\n", "surface-destroyed", r"EVENT_RELEASE\) == 2"),
    ("no release for a surface that is gone", SURFACE, "    __drop_buffer(upload->surface, &upload->buffer);\n",
     "    if (upload->surface->state == SURFACE_LIVE) {\n        __drop_buffer(upload->surface, &upload->buffer);\n    }\n",
     "surface-destroyed-in-upload", r"was released 0 times"),
    ("destroyed surface stays in the list", SURFACE, "    vioarr_uploads_remove(surface);\n", "", "surface-destroyed",
     r"Sanitizer|runtime error|EVENT_RELEASE"),
    # when the memory is read
    ("buffer not in use during the upload", SURFACE, "        upload->buffer = surface->committed.buffer;\n",
     "        upload->buffer = surface->committed.buffer;\n        vioarr_buffer_end_use(upload->buffer, surface->client);\n",
     "memory-held-for-upload", r"Sanitizer|g_attachments == 1"),
    ("buffer held until the end of the frame", RENDERER, "    vioarr_uploads_finish(frame);\n    vioarr_state_unlock();\n\n"
     "    for (i = 0; i < frame->count; i++) {\n        vioarr_surface_draw(renderer->canvas, &frame->items[i]);\n    }\n",
     "    vioarr_state_unlock();\n\n"
     "    for (i = 0; i < frame->count; i++) {\n        vioarr_surface_draw(renderer->canvas, &frame->items[i]);\n    }\n"
     "    vioarr_state_lock();\n    vioarr_uploads_finish(frame);\n    vioarr_state_unlock();\n",
     "memory-held-for-upload", r"g_attachmentsAtDraw == 0"),
    ("surfaces inside others are not read", UPLOADS,
     "        if (vioarr_surface_collect_upload(element->value, frame)) {",
     "        if (vioarr_surface_parent(element->value, 0) != element->value) {\n            continue;\n        }\n"
     "        if (vioarr_surface_collect_upload(element->value, frame)) {", "not-on-screen", r"was released 0 times"),
    # damage
    ("whole buffer every time", SURFACE, "    if (surface->committed.damage == DAMAGE_WHOLE) {", "    if (1) {", "damage",
     r"was copied, expected"),
    ("damage not cut at the right", SURFACE, "    right  = right < width ? right : width;\n", "", "damage",
     r"an upload of|was copied, expected"),
    ("damage not cut at the bottom", SURFACE, "    bottom = bottom < height ? bottom : height;\n", "", "damage",
     r"an upload of|was copied, expected"),
    ("damage not cut at the left", SURFACE, "    __cut_before_zero(&x, &width);\n", "", "damage",
     r"an upload of|was copied, expected|there are"),
    ("damage not cut at the top", SURFACE, "    __cut_before_zero(&y, &height);\n", "", "damage",
     r"an upload of|was copied, expected|there are"),
    ("damage moved and not cut", SURFACE, "        *length = end > 0 ? (int)end : 0;\n", "        (void)end;\n", "damage",
     r"was copied, expected|there are"),
    ("damage outside is a new picture", SURFACE, "    if (!surface->visible || surface->next.damage == DAMAGE_WHOLE) {",
     "    if (!surface->visible || vioarr_region_is_zero(dirt)) {", "damage", r"there are 1 uploads"),
    ("damage outside copies the edge", SURFACE, "    if (left >= right || top >= bottom) {", "    if (0) {",
     "damage", r"an upload of|there are 1 uploads"),
    ("damage of a skipped commit is lost", SURFACE, "    __commit_damage(surface);\n",
     "    vioarr_region_zero(surface->committed.dirt);\n        __commit_damage(surface);\n", "damage-of-skipped-commit",
     r"the pixel"),
    ("damage stays for the next picture", SURFACE, "    vioarr_region_zero(surface->committed.dirt);\n    return 0;",
     "    return 0;", "damage-of-skipped-commit", r"g_lastUpload"),
    ("whole buffer is lost by a second commit", SURFACE, "        surface->committed.damage = DAMAGE_WHOLE;\n        return;\n    }\n",
     "        surface->committed.damage = DAMAGE_WHOLE;\n        return;\n    }\n"
     "    surface->committed.damage = DAMAGE_PART;\n", "whole-buffer", r"the pixel"),
    ("whole buffer for ever", SURFACE, "    surface->committed.damage = DAMAGE_PART;\n", "", "damage-of-skipped-commit",
     r"the pixel|g_lastUpload"),
    ("damage without a buffer is kept", SURFACE, "    surface->next.damage = DAMAGE_WHOLE;\n    if (surface->next.frame",
     "    if (surface->next.frame", "whole-buffer", r"the pixel"),
    ("picture after a hidden one is a part", SURFACE, "    if (!surface->visible || surface->next.damage",
     "    if (surface->next.damage", "whole-buffer", r"the pixel"),
    ("stride not used", SURFACE, "vioarr_buffer_stride(buffer))) {", "vioarr_buffer_width(buffer) * 4)) {", "damage",
     r"the pixel"),
    # the texture
    ("new texture for each buffer", SURFACE, "    if (!__is_alike(picture, buffer)) {", "    if (1) {", "damage",
     r"g_texturesMade|was copied, expected"),
    ("texture of another width", SURFACE, "        picture->width == vioarr_buffer_width(buffer) && ", "        ",
     "other-texture", r"g_texturesMade|an upload of"),
    ("texture of another height", SURFACE, " && picture->height == vioarr_buffer_height(buffer) &&", " &&",
     "other-texture", r"g_texturesMade|an upload of"),
    ("texture of another format", SURFACE, "        picture->format == vioarr_buffer_format(buffer) && ", "        ",
     "other-texture", r"g_texturesMade"),
    ("texture of another direction", SURFACE, " && picture->flags == vioarr_buffer_flags(buffer);", ";", "other-texture",
     r"g_texturesMade"),
    ("new texture gets a part only", SURFACE, "    picture->state   = PICTURE_BROKEN;\n",
     "    picture->state   = PICTURE_COMPLETE;\n", "other-texture", r"g_drawn->Pixels"),
    ("failed copy counts as done", SURFACE, "        picture->state = PICTURE_BROKEN;\n", "", "failed-upload",
     r"the pixel"),
    ("texture of a hidden window kept", SURFACE, "    if (upload->work == VIOARR_UPLOAD_REMOVE) {\n        __remove_texture"
     "(canvas, picture);\n", "    if (upload->work == VIOARR_UPLOAD_REMOVE) {\n", "hidden", r"g_textures == 0"),
    # the frame event
    ("frame event without a commit", SURFACE, "    surface->next.frame_event = FRAME_EVENT_REQUESTED;\n",
     "    surface->next.frame_event = FRAME_EVENT_REQUESTED;\n    surface->frame_events++;\n", "frame-event",
     r"EVENT_FRAME"),
    ("frame event for a frame that was not shown", SURFACE, "    if (result != VIOARR_SHOW_OK) {", "    if (0) {",
     "frame-event", r"EVENT_FRAME\) == 0"),
    ("frame event lost with a frame", SURFACE, "        surface->frame_events += item->frame_events;\n", "",
     "frame-event", r"EVENT_FRAME\) == 1"),
    ("frame event in every frame", SURFACE, "    surface->frame_events = 0;\n", "", "frame-event", r"EVENT_FRAME\) == 0"),
    ("frame event before the frame is shown", RENDERER, "    if (vioarr_canvas_end_frame(renderer->canvas)) {",
     "    vioarr_renderer_end_frame(renderer, VIOARR_SHOW_OK);\n    if (vioarr_canvas_end_frame(renderer->canvas)) {",
     "frame-event", r"EVENT_FRAME\) == 0"),
    ("frame event of a surface that is gone", SURFACE, "    if (surface->state != SURFACE_LIVE) {\n        return;\n    }\n",
     "", "surface-destroyed-in-upload", r"EVENT_FRAME\) == 0"),
    # sync
    ("sync answered at once", OBJECTS, "    if (vioarr_uploads_are_done()) {", "    if (1) {", "sync", r"g_eventCount == 0"),
    ("sync always waits", OBJECTS, "    if (vioarr_uploads_are_done()) {", "    if (0) {", "sync", r"there are 0 events"),
    ("running uploads do not count", UPLOADS, "    return g_state == UPLOADS_IDLE && ",
     "    return (g_state == UPLOADS_IDLE || 1) && ", "sync",
     r"EVENT_SYNC\) == 0"),
    ("waiting uploads do not count", UPLOADS, "    return g_state == UPLOADS_IDLE && list_count(&g_waiting) == 0;",
     "    return g_state == UPLOADS_IDLE;", "sync", r"g_eventCount == 0"),
    ("sync answered before the release", UPLOADS, "    int i;\n\n    for (i = 0; i < frame->upload_count; i++) {",
     "    int i;\n\n    vioarr_sessions_answer_syncs();\n    for (i = 0; i < frame->upload_count; i++) {", "sync",
     r"== EVENT_SYNC"),
    ("sync of the next frame answered", OBJECTS, "            if (sync->state == SYNC_TAKEN) {", "            if (1) {", "sync",
     r"EVENT_SYNC\) == 0"),
    ("nobody asks for the frame of a sync", OBJECTS, "    vioarr_engine_request_redraw();\n    return 0;", "    return 0;",
     "sync", r"g_redraws == redraws"),
    ("open sync requests kept", OBJECTS, "    list_clear(&session->syncs, __free_sync, NULL);\n", "", "sync-of-others",
     r"LeakSanitizer|unused"),
    ("sync answered without the uploads", UPLOADS, "            vioarr_engine_request_redraw();\n            return;\n",
     "            vioarr_engine_request_redraw();\n            break;\n", "no-memory", r"g_eventCount == 0"),
    ("no other frame without memory", UPLOADS, "            vioarr_engine_request_redraw();\n            return;\n",
     "            return;\n", "no-memory", r"g_redraws == redraws"),
    ("work lost without memory", UPLOADS, "            vioarr_engine_request_redraw();\n            return;\n",
     "            (void)list_remove(&g_waiting, element);\n            vioarr_engine_request_redraw();\n"
     "            return;\n", "no-memory", r"not drawn|the pixel"),
    ("list of a frame does not grow", FRAME, "    larger = *capacity ? *capacity * 2 : FIRST_CAPACITY;",
     "    larger = FIRST_CAPACITY;", "many-windows", r"Sanitizer"),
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
    program = directory / "commit_test"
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
