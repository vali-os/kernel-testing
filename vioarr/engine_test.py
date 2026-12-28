"""Run the draw job of the Vioarr server on a Linux host.

The engine (core/engine/core/vioarr_engine_vali.c in the Vioarr checkout) is built with the real
renderer, window list, state lock and regions. engine_test.c stands in for the screen, the canvas, the
surfaces and the jobs of Vali. Each case is a run of its own, first with AddressSanitizer and
UndefinedBehaviorSanitizer, then with ThreadSanitizer. The time of the engine only moves in the
stand-in, so a busy host gives the same result.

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
HERE = Path(__file__).resolve().parent
TEST = HERE / "engine_test.c"
HOST = HERE / "engine_host.h"

ENGINE = "core/engine/core/vioarr_engine_vali.c"
RENDERER = "core/engine/vioarr_renderer.c"
MANAGER = "core/engine/vioarr_manager.c"
REGION = "core/engine/vioarr_region.c"
STATE = "core/engine/vioarr_state.c"
LIST = "libs/common/src/list.c"
BUILT = (ENGINE, RENDERER, MANAGER, REGION, STATE, "core/engine/vioarr_frame.c", LIST)

# What each file needs besides the common flags. The names are explained in engine_test.c.
FILE_FLAGS = {
    ENGINE: ["-include", str(HOST), "-Dfprintf=engine_log"],
    RENDERER: ["-Dmtx_lock=tracked_lock", "-Dmtx_unlock=tracked_unlock"],
    MANAGER: ["-Dfprintf=engine_log"],
    STATE: ["-Dmtx_lock=tracked_lock", "-Dmtx_unlock=tracked_unlock"],
}
FLAGS = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-fms-extensions",
         "-DVIOARR_SCREEN_EGL", "-pthread"]

SANITIZERS = {
    "address": ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
    "thread": ["-fsanitize=thread"],
}

# Far above what a case or a compiler needs. It only ends a run that hangs.
HANG_SECONDS = 300

SHOWN_TOO_OFTEN = r"frame \d+ was shown, only \d+ were expected"

# What is wrong, the file, its text, the changed text, the case that must fail, and a pattern for
# its line. The text must be in the file exactly once.
MUTATIONS = (
    # requests
    ("request taken after the frame", ENGINE,
     "    running = g_engine.state == ENGINE_RUNNING;\n    g_engine.redraw_requested = 0;\n",
     "    running = g_engine.state == ENGINE_RUNNING;\n", "start-and-stop", SHOWN_TOO_OFTEN),
    ("request of the draw is lost", ENGINE, "    result = vioarr_screen_show(g_engine.screen);\n",
     "    usched_mtx_lock(&g_engine.state_lock);\n    g_engine.redraw_requested = 0;\n"
     "    usched_mtx_unlock(&g_engine.state_lock);\n    result = vioarr_screen_show(g_engine.screen);\n",
     "request-during-draw", r"g_shows == 2"),
    ("request of the show is lost", ENGINE, "        g_engine.frame_count++;\n",
     "        g_engine.frame_count++;\n        g_engine.redraw_requested = 0;\n", "request-during-show",
     r"g_shows == 2"),
    ("every request gives a frame", ENGINE, "    g_engine.redraw_requested = 0;\n",
     "    g_engine.redraw_requested = g_engine.frame_count + 1 < g_engine.request_count;\n",
     "request-during-show", SHOWN_TOO_OFTEN),
    ("draws without a request", ENGINE, "ENGINE_RUNNING && !g_engine.redraw_requested)", "ENGINE_RUNNING && 0)",
     "requests", SHOWN_TOO_OFTEN),
    ("no first frame", ENGINE, "    __request_redraw();\n\n    __set_state(ENGINE_STARTING);",
     "    g_engine.request_count++;\n\n    __set_state(ENGINE_STARTING);", "start-and-stop", r"g_draws == 1"),
    ("requests not counted", ENGINE, "    g_engine.request_count++;\n    usched_cnd", "    usched_cnd", "requests",
     r"ended after 4 frames for 4 requests"),
    ("a failed frame counts as shown", ENGINE, "    if (result == VIOARR_SHOW_OK) {",
     "    if (result >= VIOARR_SHOW_OK) {",
     "failed-shows", r"ended after 2 frames for 2 requests"),
    # locks
    ("cleanup lock held during the show", RENDERER,
     "    list_construct(&renderer->cleanup_list);\n    mtx_unlock(&renderer->cleanup_lock);\n",
     "    list_construct(&renderer->cleanup_list);\n", "start-and-stop", r"a lock is held during a show|was called with 2 locks"),
    ("state of the server locked during the show", RENDERER,
     "    vioarr_uploads_finish(frame);\n    vioarr_state_unlock();\n", "    vioarr_uploads_finish(frame);\n",
     "start-and-stop", r"a lock is held during a show"),
    ("state of the server locked while it draws", RENDERER,
     "    vioarr_manager_collect(frame, drawRegion);\n    vioarr_state_unlock();\n",
     "    vioarr_manager_collect(frame, drawRegion);\n", "surface",
     r"vioarr_surface_upload was called with 1 locks|a lock is taken twice"),
    ("surfaces read without the lock", RENDERER,
     "    vioarr_state_lock();\n    vioarr_uploads_collect(frame);\n    vioarr_manager_collect(frame, drawRegion);\n"
     "    vioarr_state_unlock();\n",
     "    vioarr_uploads_collect(frame);\n    vioarr_manager_collect(frame, drawRegion);\n", "surface",
     r"vioarr_uploads_collect was called with 0 locks"),
    ("frame kept for the next one", RENDERER, "    vioarr_frame_clear(frame);\n", "", "surface",
     r"frame->count == 0"),
    ("frame not ended for the surfaces", RENDERER, "        vioarr_surface_end_frame(&frame->items[i], result);\n",
     "        (void)result;\n", "surface", r"g_surfaceEnds\[VIOARR_SHOW_OK\] == 1"),
    ("surfaces drawn before the uploads are released", RENDERER,
     "    vioarr_uploads_finish(frame);\n", "", "surface", r"was called at step 2|g_frameStep == FRAME_RELEASED"),
    ("frame not ended by the engine", ENGINE,
     "    vioarr_renderer_end_frame(vioarr_screen_renderer(g_engine.screen), result);\n", "", "surface",
     r"frame->count == 0|frame->upload_count == 0"),
    ("frame that failed ends as shown", ENGINE,
     "    vioarr_renderer_end_frame(vioarr_screen_renderer(g_engine.screen), result);\n",
     "    vioarr_renderer_end_frame(vioarr_screen_renderer(g_engine.screen), VIOARR_SHOW_OK);\n",
     "surface-in-failed-show", r"result == g_lastShow"),
    ("frame ended before the show", ENGINE,
     "    result = vioarr_screen_show(g_engine.screen);\n"
     "    vioarr_renderer_end_frame(vioarr_screen_renderer(g_engine.screen), result);\n",
     "    vioarr_renderer_end_frame(vioarr_screen_renderer(g_engine.screen), VIOARR_SHOW_OK);\n"
     "    result = vioarr_screen_show(g_engine.screen);\n", "surface", r"g_frameStep == FRAME_ENDED"),
    ("list of the frame kept", RENDERER, "    vioarr_frame_free(&renderer->frame);\n", "", "surface",
     r"LeakSanitizer"),
    ("state lock held during the show", ENGINE, "    result = vioarr_screen_show(g_engine.screen);\n",
     "    usched_mtx_lock(&g_engine.state_lock);\n    result = vioarr_screen_show(g_engine.screen);\n"
     "    usched_mtx_unlock(&g_engine.state_lock);\n", "start-and-stop", r"a lock is held during a show"),
    ("state lock held while the screen is freed", ENGINE,
     "    g_engine.screen = NULL;\n    usched_mtx_unlock(&g_engine.state_lock);\n\n"
     "    vioarr_screen_destroy(screen);\n",
     "    g_engine.screen = NULL;\n    vioarr_screen_destroy(screen);\n    usched_mtx_unlock(&g_engine.state_lock);\n",
     "start-and-stop", r"!g_holdsEngineLock"),
    # failed shows
    ("every failure is logged", ENGINE, "if (failures == 1) {", "if (failures >= 1) {", "failed-shows",
     r"trying again.* == 1"),
    ("no failure is logged", ENGINE, "if (failures == 1) {", "if (failures == 0) {", "failed-shows",
     r"trying again.* == 1"),
    ("no second try", ENGINE, "while ((result = __draw_frame()) == VIOARR_SHOW_FAILED) {",
     "while ((result = __draw_frame()) == VIOARR_SHOW_FAILED && failures > 1000) {", "failed-shows", r"g_shows == 4"),
    ("lost one failure too early", ENGINE, "#define SHOW_FAILURE_LIMIT 10", "#define SHOW_FAILURE_LIMIT 9",
     "failed-shows", r"the draw job ended"),
    ("lost one failure too late", ENGINE, "#define SHOW_FAILURE_LIMIT 10", "#define SHOW_FAILURE_LIMIT 11",
     "too-many-failures", SHOWN_TOO_OFTEN),
    ("a good show does not start the count again", ENGINE, "    int                     failures = 0;\n",
     "    static int              failures;\n", "failed-shows", r"the draw job ended"),
    ("no pause after a failure", ENGINE, "        __pause_for_refresh();\n", "", "failed-shows", r"g_pauses == 3"),
    ("pause of two refreshes", ENGINE, "MICROSECONDS_IN_1000_SECONDS / vioarr",
     "2U * MICROSECONDS_IN_1000_SECONDS / vioarr",
     "failed-shows", r"microseconds == REFRESH_US"),
    ("a request ends the pause", ENGINE, "ENGINE_RUNNING && __wait_for_change(&until) == 0) { }",
     "ENGINE_RUNNING && __wait_for_change(&until) > 0) { }", "request-during-pause", r"g_timedWaits == 2"),
    ("pause without a limit", ENGINE, "__wait_for_change(&until) == 0",
     "__wait_for_change(&(struct timespec) { 1, 0 }) == 0",
     "failed-shows", r"until->tv_sec == g_deadline.tv_sec"),
    ("a clock that fails is waited for", ENGINE, "        return;\n    }\n\n    // a request",
     "    }\n\n    // a request", "no-clock", r"until->tv_sec == g_deadline.tv_sec|g_timedWaits == 0"),
    ("a stop does not end the pause", ENGINE,
     "while (g_engine.state == ENGINE_RUNNING && __wait_for_change(&until) == 0) { }",
     "while (__wait_for_change(&until) == 0) { }", "stop-during-pause", r"g_timedWaits == 1"),
    ("draws after a stop in the pause", ENGINE,
     "        if (!__is_running()) {\n            return VIOARR_SHOW_FAILED;\n        }\n",
     "", "stop-during-pause", SHOWN_TOO_OFTEN),
    ("a lost screen is tried again", ENGINE, "== VIOARR_SHOW_FAILED) {\n        failures++;",
     "!= VIOARR_SHOW_OK) {\n        failures++;", "lost-screen", SHOWN_TOO_OFTEN),
    ("a lost screen is ignored", ENGINE, "if (__draw_until_shown() == VIOARR_SHOW_LOST) {",
     "if (__draw_until_shown() > VIOARR_SHOW_LOST) {", "lost-screen", r"the draw job waits, it must have ended"),
    ("a lost screen counts as a stop", ENGINE, "            return VIOARR_ENGINE_SCREEN_LOST;\n",
     "            return VIOARR_ENGINE_STOPPED;\n", "lost-screen", r"vioarr_engine_stop\(\) == result"),
    ("too many failures count as a stop", ENGINE, "            return VIOARR_SHOW_LOST;\n",
     "            return VIOARR_SHOW_FAILED;\n", "too-many-failures", r"the draw job waits, it must have ended"),
    # start
    ("a failed start is hidden", ENGINE, "    return running ? 0 : -1;", "    return running ? 0 : 0;", "no-screen",
     r"vioarr_engine_initialize\(\) == -1"),
    ("a failed start is no result", ENGINE, "result = VIOARR_ENGINE_START_FAILED;\n\n    (void)argument",
     "result = VIOARR_ENGINE_STOPPED;\n\n    (void)argument", "no-screen", r"vioarr_engine_stop\(\) == result"),
    ("small stack", ENGINE, "(8U * 1024U * 1024U)", "(1U * 1024U * 1024U)", "start-and-stop",
     r"vioarr_engine_initialize\(\) == 0"),
    ("stack not set", ENGINE, "    parameters.stack_size = DRAW_JOB_STACK_BYTES;\n", "", "start-and-stop",
     r"vioarr_engine_initialize\(\) == 0"),
    ("started twice", ENGINE, "if (g_engine.state != ENGINE_IDLE) {", "if (g_engine.state == ENGINE_ENDED) {",
     "second-start", r"g_jobsQueued == 1"),
    ("a stop during the start is lost", ENGINE, "    if (g_engine.state == ENGINE_STARTING) {\n        __set_state",
     "    if (g_engine.state != ENGINE_RUNNING) {\n        __set_state", "stop-during-start", r"line \d+:|was shown"),
    ("another output", ENGINE, "#define FIRST_OUTPUT 0", "#define FIRST_OUTPUT 1", "start-and-stop", r"\*output == 0"),
    ("largest picture not kept", ENGINE,
     "    g_engine.largest_picture = vioarr_renderer_largest_picture(vioarr_screen_renderer(screen));\n", "",
     "start-and-stop", r"vioarr_engine_largest_picture"),
    ("size not kept", ENGINE, "    g_engine.width  = vioarr_region_width(region);\n", "", "start-and-stop",
     r"vioarr_engine_x_maximum"),
    # stop
    ("frame drawn after a stop", ENGINE,
     "    running = g_engine.state == ENGINE_RUNNING;\n    g_engine.redraw_requested",
     "    running = g_engine.state == ENGINE_RUNNING || g_engine.redraw_requested;\n    g_engine.redraw_requested",
     "stop-with-request", SHOWN_TOO_OFTEN),
    ("job not joined", ENGINE, "if (drawJob != UUID_INVALID && usched_job_join(drawJob, NULL)) {",
     "if (drawJob == JOB_NONE && usched_job_join(drawJob, NULL)) {".replace("JOB_NONE", "1"), "start-and-stop",
     r"line \d+: (g_jobsJoined == 1|__HasDrawJobEnded\(\))"),
    ("job joined twice", ENGINE, "    g_engine.draw_job = UUID_INVALID;\n    usched_mtx_unlock",
     "    usched_mtx_unlock",
     "second-stop", r"g_jobsJoined == 1"),
    ("join of a job that never was", ENGINE, "if (drawJob != UUID_INVALID && ", "if (", "no-job", r"job == JOB_ID"),
    ("a stop before the start is kept", ENGINE,
     "    if (g_engine.state == ENGINE_IDLE) {\n        usched_mtx_unlock(&g_engine.state_lock);\n"
     "        return VIOARR_ENGINE_STOPPED;\n",
     "    if (g_engine.state == ENGINE_IDLE) {\n        __set_state(ENGINE_ENDED);\n"
     "        usched_mtx_unlock(&g_engine.state_lock);\n"
     "        return VIOARR_ENGINE_STOPPED;\n", "stop-before-start", r"vioarr_engine_initialize\(\) == 0"),
    # what other jobs ask for
    ("surface handed to a renderer that is freed", ENGINE, "    g_engine.screen = NULL;\n", "", "surface-after-the-end",
     r"vioarr_engine_queue_cleanup\(&g_surface\) == -1"),
    ("surface handed over before the start", ENGINE, "    if (g_engine.screen) {\n", "    if (1) {\n",
     "surface-after-the-end", r"Sanitizer|runtime error|FAIL"),
    ("surface handed over without a frame", ENGINE,
     "vioarr_screen_renderer(g_engine.screen), surface);\n        __request_redraw();\n",
     "vioarr_screen_renderer(g_engine.screen), surface);\n        g_engine.request_count++;\n"
     "        usched_cnd_notify_all(&g_engine.state_changed);\n", "surface", r"g_surface.Freed"),
    ("sync does not ask for a frame", ENGINE, "    __request_redraw();\n    request = g_engine.request_count;\n",
     "    request = g_engine.request_count;\n", "sync-of-lost-screen", r"vioarr_engine_sync\(\) == -1"),
    ("sync answered by a frame from before", ENGINE, "        g_engine.served_count = g_engine.taken_count;\n",
     "        g_engine.served_count = g_engine.request_count;\n", "sync-during-show", r"g_syncResult == -1"),
    ("sync looks at the frame that is drawn", ENGINE,
     "    while (g_engine.state == ENGINE_RUNNING && (int)(g_engine.served_count - request) < 0) {\n",
     "    while (g_engine.state == ENGINE_RUNNING && (int)(g_engine.taken_count - request) < 0) {\n",
     "request-during-sync", r"!g_syncEnded|g_syncResult == 0"),
    ("sync of a lost screen succeeds", ENGINE, "    return served ? 0 : -1;", "    return served ? 0 : 0;",
     "sync-of-lost-screen", r"vioarr_engine_sync\(\) == -1"),
    ("wait returns while the engine runs", ENGINE,
     "    while (g_engine.state != ENGINE_ENDED && g_engine.state != ENGINE_IDLE) {\n",
     "    while (g_engine.state == ENGINE_STARTING) {\n", "wait", r"g_stopResult == VIOARR_ENGINE_SCREEN_LOST"),
    ("wrong number of frames", ENGINE, "    count = g_engine.frame_count;\n", "    count = g_engine.request_count;\n",
     "sync-of-lost-screen", r"vioarr_engine_frame_count\(\) == 1"),
    # the window list
    ("element that is not the one of the surface", MANAGER, "    element = vioarr_surface_window_element(surface);\n",
     "    element = __builtin_malloc(sizeof(element_t));\n", "surface", r"!surface->Freed"),
    ("surface stays in the list", MANAGER,
     "        list_remove(&g_manager.surfaces[level], vioarr_surface_window_element(surface));\n", "", "surface",
     r"!surface->Freed"),
    ("surface looked for at its own level", MANAGER, "    level = __find_level(surface);\n",
     "    level = vioarr_surface_level(surface);\n    if (!list_find(&g_manager.surfaces[level], surface)) {\n"
     "        level = -1;\n    }\n", "surface-of-another-level", r"g_surfaceDraws == 1"),
    ("lowest levels not looked at", MANAGER, "    for (level = 0; level < SURFACE_LEVELS; level++) {\n        if",
     "    for (level = 2; level < SURFACE_LEVELS; level++) {\n        if", "surface", r"!surface->Freed"),
    ("surface registered twice", MANAGER, "    if (__find_level(surface) >= 0) {", "    if (0) {", "surface-twice",
     r"is in the list already.* == 1"),
    ("shown window not at the top", MANAGER, "                list_append(&g_manager.surfaces[level], element);\n"
     "            }\n            else {", "                list_append(&g_manager.surfaces[0], element);\n"
     "            }\n            else {", "surface-shown-and-hidden", r"g_drawOrder\[0\] == &g_surfaceBehind"),
    ("focus stays at a hidden window", MANAGER, "    else if (vioarr_surface_parent(g_manager.focused, 1) == surface) {",
     "    else if (0) {", "surface-shown-and-hidden", r"g_focused == &g_surface"),
    ("focus stays at a window that left", MANAGER, "    if (g_manager.focused == surface) {", "    if (0) {",
     "surface-shown-and-hidden", r"g_focused == &g_surfaceBehind"),
    ("level that does not exist", MANAGER, "    if (level < 0 || level >= SURFACE_LEVELS) {", "    if (level < 0) {",
     "surface-shown-and-hidden", r"there is no level 4|Sanitizer"),
    ("window stays at its level", MANAGER, "        list_append(&g_manager.surfaces[level], element);\n    }\n    vioarr",
     "        list_append(&g_manager.surfaces[oldLevel], element);\n    }\n    vioarr", "surface-shown-and-hidden",
     r"g_drawOrder\[6\] == &g_surface"),
    # who frees what
    ("screen kept", ENGINE, "    vioarr_screen_destroy(screen);\n", "    (void)screen;\n", "start-and-stop",
     r"!g_canvasAlive && !g_screenAlive"),
    ("screen freed by the caller", ENGINE, "    // only one caller can join the job\n",
     "    vioarr_screen_destroy(NULL);\n", "start-and-stop", r"vioarr_screen_destroy was not called by the draw job"),
    ("queued surfaces kept at the end", RENDERER,
     "    __free_queued_surfaces(renderer);\n    vioarr_canvas_destroy(renderer->canvas);\n",
     "    vioarr_canvas_destroy(renderer->canvas);\n", "surface-at-the-end", r"g_surface.Freed|LeakSanitizer"),
    ("canvas freed before the surfaces", RENDERER,
     "    // the surfaces have textures of the canvas, so they are freed before it\n",
     "    vioarr_canvas_destroy(renderer->canvas);\n", "surface-at-the-end", r"canvas == &g_canvas && g_canvasAlive"),
    ("canvas kept", RENDERER, "    vioarr_canvas_destroy(renderer->canvas);\n    vioarr_frame_free", "    vioarr_frame_free",
     "start-and-stop", r"!g_canvasAlive"),
    ("renderer kept", RENDERER, "    mtx_destroy(&renderer->cleanup_lock);\n    free(renderer);\n",
     "    mtx_destroy(&renderer->cleanup_lock);\n", "start-and-stop", r"LeakSanitizer"),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=HANG_SECONDS,
                            **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s%s" % (Path(command[0]).name, result.stdout, result.stderr))


class Checkout:
    """The files of the Vioarr checkout that are built and their headers, as they were when the runner
    started."""

    def __init__(self, vioarr):
        self.root = vioarr
        headers = sorted((vioarr / "core/engine").glob("*.h"))
        self.content = {name: (vioarr / name).read_bytes() for name in BUILT}
        self.content.update({str(path.relative_to(vioarr)): path.read_bytes() for path in headers})

    def require_unchanged(self):
        for name, content in self.content.items():
            if (self.root / name).read_bytes() != content:
                sys.exit("%s changed while the test ran. Start it again." % (self.root / name))


def build(checkout, generated, directory, sanitizer, changed=None):
    """Builds the test in a directory of its own. changed is a (file, text) that takes the place
    of a file of the checkout. Returns the program."""
    checkout.require_unchanged()
    copy = directory / "vioarr"
    for name, content in checkout.content.items():
        path = copy / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(changed[1].encode() if changed and changed[0] == name else content)
    flags = [os.environ.get("CC", "clang")] + FLAGS + SANITIZERS[sanitizer] + [
        "-I", copy / "core/engine", "-isystem", generated, "-I", checkout.root / "libs/common/include/vioarr",
        "-I", checkout.root / "libs/common/include", "-I", ROOT / "librt/libgracht/include",
        "-idirafter", ROOT / "librt/libos/include", "-idirafter", ROOT / "librt/libc/include"]
    objects = []
    for source in [copy / name for name in BUILT] + [TEST]:
        name = "" if source == TEST else str(source.relative_to(copy))
        objects.append(directory / (source.stem + ".o"))
        run(flags + FILE_FLAGS.get(name, []) + ["-c", source, "-o", objects[-1]])
    program = directory / "engine_test"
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
    text = checkout.content[file].decode()
    if text.count(before) != 1:
        sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), file))
    program = build(checkout, generated, directory, "address", (file, text.replace(before, after)))
    result = execute(program, case)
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
    if not (vioarr / ENGINE).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / ENGINE))
    checkout = Checkout(vioarr)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-engine-") as name:
        root = Path(name)
        generated = root / "generated"
        generated.mkdir()
        contract.generate(vioarr, generated)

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
