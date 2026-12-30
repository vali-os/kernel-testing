"""Run the whole Vioarr server on this workstation and compare every pixel of its picture.

The server (core in the Vioarr checkout) is built with the engine, the screen and the shared memory of
Vali, once with the test entry testing/target/vioarr/main_vali.c, which shows a scene, and once with the
real entry core/vioarr_vali.c. A third program ends the engine while a surface waits for the draw job.
The driver is the host's own EGL and OpenGL ES. server_picture_test.c
stands in for the window, usched, shared memory, gracht, the handle service of the kernel and the
display session.

A run writes the picture at each place of the scene. scene_picture.py knows how it must look. The test
also checks the order of the end, that no GL object and no memory is left, and that only the
real entry registers the protocols. One client opens a session there.

The host needs Mesa's EGL, the Khronos GL headers and the libraries EGL and GLESv2. The driver is the
one that EGL picks. LIBGL_ALWAYS_SOFTWARE=1 selects Mesa's software driver.

--mutation-check also puts one fault at a time into a copy of a file and checks that the expected case
fails, and that scene_picture.py refuses a source it can not read. The files of both repositories are
never written. The runner stops if one of them changes while it runs.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import contract
import scene_picture

ROOT = Path(__file__).resolve().parents[2]
TEST = Path(__file__).resolve().parent / "server_picture_test.c"
HOST = Path(__file__).resolve().parent / "engine_host.h"
SENDER = Path(__file__).resolve().parent / "vali_sender.h"

# A run takes a second or two. This only ends one that hangs.
HANG_SECONDS = 60

ENTRY = "testing/target/vioarr/main_vali.c"
REAL_ENTRY = "core/vioarr_vali.c"
SERVER = "core/vioarr_server.c"
ENGINE = "core/engine/core/vioarr_engine_vali.c"
SCREEN = "core/engine/screen/vioarr_screen_egl.c"
CANVAS = "core/engine/vioarr_canvas.c"
RENDERER = "core/engine/vioarr_renderer.c"
SURFACE = "core/engine/vioarr_surface.c"
MEMORY = "core/engine/memory/vioarr_ram_vali.c"
HANDLES = "core/vioarr_session_handles.c"

LIBRARY = (SERVER, ENGINE, SCREEN, CANVAS, RENDERER, SURFACE, MEMORY, "core/vioarr_core.c",
           "core/vioarr_keyboard.c", "core/vioarr_memory.c", "core/vioarr_pointer.c", "core/vioarr_screen.c",
           "core/vioarr_surface.c", "core/engine/vioarr_buffer.c", "core/engine/vioarr_input.c",
           "core/engine/vioarr_manager.c", "core/engine/vioarr_objects.c", "core/engine/vioarr_region.c",
           "core/engine/vioarr_frame.c", "core/engine/vioarr_uploads.c", "core/engine/vioarr_state.c", "core/vioarr_request.c",
           "core/vioarr_session_vali.c", HANDLES, "core/engine/memory/vioarr_memory_quota.c",
           "libs/common/src/list.c")

# The programs: the entry, and the define that gives the test its cases. The entry of the last one is in
# the test file.
PROGRAMS = {"scene": (ENTRY, ["-DTEST_ENTRY"]), "server": (REAL_ENTRY, []), "queue": (None, ["-DTEST_QUEUE"])}

FLAGS = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
         "-Wno-unused-parameter", "-Wno-sign-compare", "-fms-extensions", "-pthread", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all", "-DVIOARR_SCREEN_EGL", "-DVIOARR_GL_ES"]

WRAPPED = ("eglGetDisplay", "eglInitialize", "eglGetError", "eglChooseConfig", "eglCreateWindowSurface",
           "eglSwapBuffers", "eglTerminate", "vioarr_screen_destroy", "vioarr_buffer_create",
           "vioarr_buffer_begin_use", "vioarr_buffer_end_use", "vioarr_buffer_destroy", "glGenTextures", "glGenBuffers",
           "glGenVertexArrays", "glDeleteTextures", "glDeleteBuffers", "glDeleteVertexArrays", "glCreateShader",
           "glCreateProgram", "glDeleteShader", "glDeleteProgram")

STEPS = r"the steps of the end must be"
PIXEL = r"the pixel \d+, \d+ is"

# What is wrong, the file, its text, the changed text, the case that must fail and what it must say.
# The text must be in the file once.
MUTATIONS = (
    # the end after a stop
    ("engine stopped before the scene is freed", ENTRY, "        __DestroyScene(&scene);\n    }\n",
     "        (void)vioarr_server_stop();\n        __DestroyScene(&scene);\n    }\n", "scene", STEPS),
    ("surfaces kept", ENTRY, "    vioarr_surface_destroy(scene->Window);\n    vioarr_surface_destroy("
     "scene->Background);\n", "", "scene", STEPS + "|the draw job still has 2 textures"),
    ("no wait for the draw job", ENTRY, "    if (vioarr_engine_sync() != 0) {\n        // Surfaces",
     "    if (0) {\n        // Surfaces", "scene", STEPS + "|the draw job still has 2 textures"),
    ("pool kept", ENTRY, "        vioarr_memory_destroy_pool(scene->Pool);\n", "", "scene", STEPS),
    ("memory kept", ENTRY, "        status = SHMRelease(&scene->Memory);\n", "        status = OS_EOK;\n", "scene",
     STEPS),
    ("buffer kept", ENTRY, "    vioarr_buffer_destroy(scene->WindowBuffer);\n", "", "scene",
     STEPS),
    ("server not stopped", ENTRY, "    result = vioarr_server_stop();\n", "    result = VIOARR_ENGINE_STOPPED;\n",
     "scene", STEPS),
    ("last line before the end", ENTRY, "    result = vioarr_server_stop();\n",
     "    DEBUG(\"%s: PASS\", __PREFIX);\n    result = vioarr_server_stop();\n", "scene", STEPS),
    ("process does not end", ENTRY, "__Describe(result));\n    exit(EXIT_SUCCESS);\n",
     "__Describe(result));\n    exit(EXIT_FAILURE);\n", "scene", r"the exit code is 1, expected 0"),
    ("place written at the trace level", ENTRY, "    DEBUG(\"%s: place", "    NOTICE(\"%s: place", "scene",
     r"level != OSSYSLOGLEVEL_TRACE"),
    ("screen freed after the session", SCREEN, "    vioarr_renderer_destroy(screen->renderer);\n\n",
     "    vioarr_display_close(screen->session);\n    screen->session = NULL;\n"
     "    vioarr_renderer_destroy(screen->renderer);\n\n", "scene", STEPS),
    ("textures of a freed surface kept", SURFACE,
     "    if (canvas && surface->picture.texture) {\n        vioarr_texture_destroy(canvas, surface->picture.texture);\n"
     "    }\n", "",
     "scene", r"the draw job still has 2 textures"),
    ("canvas keeps its textures", CANVAS, "    while (canvas->textures) {", "    while (0) {", "lost-at-place-1",
     r"GL objects are left"),
    # the end after a lost screen
    ("surface handed to the freed renderer", ENGINE, "    g_engine.screen = NULL;\n", "", "lost-at-place-1",
     r"AddressSanitizer|heap-use-after-free"),
    ("waiting surfaces kept at the stop", RENDERER,
     "    __free_queued_surfaces(renderer);\n    vioarr_canvas_destroy(renderer->canvas);\n",
     "    vioarr_canvas_destroy(renderer->canvas);\n", "queued-at-the-stop", STEPS + "|LeakSanitizer"),
    ("waiting surfaces kept after a lost screen", RENDERER,
     "    __free_queued_surfaces(renderer);\n    vioarr_canvas_destroy(renderer->canvas);\n",
     "    vioarr_canvas_destroy(renderer->canvas);\n", "queued-at-the-loss", STEPS + "|LeakSanitizer"),
    ("surface not freed without the engine", SURFACE,
     "    if (vioarr_engine_queue_cleanup(surface)) {\n        vioarr_surface_free(NULL, surface);\n",
     "    if (vioarr_engine_queue_cleanup(surface)) {\n", "lost-at-place-1", STEPS + "|LeakSanitizer"),
    ("texture freed after the canvas", SURFACE, "    if (canvas && surface->picture.texture) {",
     "    if (surface->picture.texture) {", "lost-at-place-1",
     r"AddressSanitizer|runtime error|without a context"),
    ("scene kept after a lost screen", ENTRY, "        __DestroyScene(&scene);\n    }\n",
     "        if (shown == 0) {\n            __DestroyScene(&scene);\n        }\n    }\n", "lost-at-place-1", STEPS),
    ("lost screen not noticed", ENTRY, "    if (vioarr_engine_sync() != 0) {\n        ERROR",
     "    (void)vioarr_engine_sync();\n    if (0) {\n        ERROR", "lost-at-place-1",
     r"place 2: the pixel"),
    ("lost screen is a success", ENTRY, "    if (shown != 0 || result != VIOARR_ENGINE_STOPPED) {",
     "    if ((void)shown, 0) {",
     "lost-at-place-2", r"the exit code is 0, expected 1"),
    ("failed scene ignored", ENTRY, "    if (shown != 0 || result", "    if ((void)shown, result", "sleep-fails",
     r"the exit code is 0, expected 1"),
    # the start
    ("small screen accepted", ENTRY, "    if (width < __LEAST_WIDTH || height < __LEAST_HEIGHT) {",
     "    if (height < __LEAST_HEIGHT) {", "small-screen", r"exit code|must have once"),
    ("low screen accepted", ENTRY, "    if (width < __LEAST_WIDTH || height < __LEAST_HEIGHT) {",
     "    if (width < __LEAST_WIDTH) {", "low-screen", r"exit code|must have once"),
    ("failed start ignored", ENTRY, "    if (vioarr_server_start(argument) == 0) {",
     "    (void)vioarr_server_start(argument);\n    if (1) {", "start-fails", r"after the failed start"),
    ("failed engine is a started server", SERVER,
     "        vioarr_utils_error(VISTR(\"[vioarr_server_start] the engine did not start\"));\n        return -1;\n",
     "        vioarr_utils_error(VISTR(\"[vioarr_server_start] the engine did not start\"));\n", "start-fails",
     r"after the failed start"),
    ("protocol registered without the real entry", SERVER, "    g_state  = SERVER_STARTED;\n",
     "    g_state  = SERVER_STARTED;\n    extern gracht_protocol_t wm_core_server_protocol;\n"
     "    gracht_server_register_protocol(server, &wm_core_server_protocol);\n", "scene",
     r"the protocol \d+ was registered"),
    ("no gracht server", SERVER, "    g_server = server;\n", "    (void)server;\n", "scene", r"g_runtimeServer"),
    ("engine not stopped", SERVER, "        g_result = vioarr_engine_stop();\n", "", "scene", STEPS),
    # the real entry
    ("real entry does not wait", REAL_ENTRY, "        (void)vioarr_server_wait();\n", "", "black",
     r"must have once"),
    ("real entry ends with success", REAL_ENTRY, "        vioarr_engine_frame_count(), __describe(result));\n"
     "    exit(EXIT_FAILURE);", "        vioarr_engine_frame_count(), __describe(result));\n    exit(EXIT_SUCCESS);",
     "black", r"the exit code is 0, expected 1"),
    ("another handle of the server", REAL_ENTRY, "    g_serverHandle = startupOptions->ServerHandle;\n", "", "black",
     r"SERVER_HANDLE"),
    ("clients come before the screen", REAL_ENTRY, "    if (!vioarr_server_start(argument)) {",
     "    (void)vioarr_sessions_start(argument, g_serverHandle);\n    if (!vioarr_server_start(argument)) {", "black",
     r"before the screen works"),
    ("clients stay at the end", REAL_ENTRY, "        vioarr_sessions_stop();\n", "", "black",
     r"clients can still come after the end"),
    ("real entry keeps the server", REAL_ENTRY, "    result = vioarr_server_stop();\n",
     "    result = VIOARR_ENGINE_SCREEN_LOST;\n", "black", r"nobody joined the draw job"),
    ("real entry waits after a failed start", REAL_ENTRY, "    if (!vioarr_server_start(argument)) {",
     "    (void)vioarr_server_start(argument);\n    if (0) {", "black", r"must have once"),
    ("another colour without clients", CANVAS, "    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);",
     "    glClearColor(0.0f, 0.0f, 0.1f, 1.0f);", "black", r"the picture is not black"),
    # the picture
    ("window does not move", ENTRY, "    vioarr_surface_set_position(scene->Window, x + __MOVE_X, y + __MOVE_Y);\n",
     "    vioarr_surface_set_position(scene->Window, x, y);\n", "scene", PIXEL),
    ("move asks for no frame", SURFACE, "    vioarr_region_set_position(__get_correct_region(surface), x, y);\n"
     "    vioarr_engine_request_redraw();\n}\n\n/**\n * Gives the region this place",
     "    (void)x;\n    (void)y;\n}\n\n/**\n * Gives the region this place", "scene", PIXEL),
    ("background above the window", ENTRY, "    vioarr_manager_change_level(scene->Background, 0);\n",
     "    vioarr_manager_change_level(scene->Background, 2);\n", "scene", PIXEL),
    ("no shadow", ENTRY, "    vioarr_surface_set_drop_shadow(scene->Window, __SHADOW_X, __SHADOW_Y, __SHADOW_WIDTH, "
     "__SHADOW_HEIGHT);\n", "", "scene", PIXEL),
    ("red and blue exchanged", ENTRY, "WM_PIXEL_FORMAT_A8R8G8B8", "WM_PIXEL_FORMAT_A8B8G8R8", "scene", PIXEL),
    ("red and blue of the background exchanged", ENTRY, "WM_PIXEL_FORMAT_X8R8G8B8", "WM_PIXEL_FORMAT_X8B8G8R8",
     "scene", PIXEL),
    ("window read from the start of the pool", ENTRY, "scene->Pool, (int)background,", "scene->Pool, 0,", "scene",
     PIXEL),
    ("shadow at another height", CANVAS, "halfHeight + SHADOW_OFFSET_Y,", "halfHeight + 0.0f * SHADOW_OFFSET_Y,",
     "scene", PIXEL),
    ("shadow too strong", CANVAS, "shadow_program.strength, SHADOW_STRENGTH);",
     "shadow_program.strength, SHADOW_STRENGTH * 1.1f);", "scene", PIXEL),
)

# A change of a source that scene_picture.py must refuse, and what it must say.
FORMS = (
    ("colour from another definition", ENTRY, "#define __WINDOW_COLOR      0xE0E0E0U",
     "#define __WINDOW_COLOR      __TOP_LEFT", r"__WINDOW_COLOR as '__TOP_LEFT', which this model can not read"),
    ("number that is calculated", ENTRY, "#define __MOVE_X        160", "#define __MOVE_X        (80 * 2)",
     r"__MOVE_X as '\(80 \* 2\)'"),
    ("definition removed", ENTRY, "#define __WINDOW_SQUARE     32\n", "", r"defines __WINDOW_SQUARE 0 times"),
    ("definition made twice", ENTRY, "#define __WINDOW_SQUARE     32\n",
     "#define __WINDOW_SQUARE     32\n#define __WINDOW_SQUARE     32\n", r"defines __WINDOW_SQUARE 2 times"),
    ("another place", ENTRY, "x + __MOVE_X, y + __MOVE_Y);\n    vioarr_state_unlock", "x - __MOVE_X, y);\n    vioarr_state_unlock",
     r"has another form than this model knows"),
    ("strength without a fraction", CANVAS, "#define SHADOW_STRENGTH (128.0f / 255.0f)",
     "#define SHADOW_STRENGTH 0.5f", r"SHADOW_STRENGTH as '0.5f'"),
    ("another blur", CANVAS, "clamp(0.5 - edge / u_blur, 0.0, 1.0)", "clamp(1.0 - edge / u_blur, 0.0, 1.0)",
     r"has another form than this model knows"),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=HANG_SECONDS,
                            **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s%s" % (Path(command[0]).name, result.stdout, result.stderr))


class Sources:
    """The files that are built, as they were when the runner started, by their name in the copy."""

    def __init__(self, vioarr):
        names = list(LIBRARY) + [REAL_ENTRY] + [str(path.relative_to(vioarr)) for path in
                                                sorted((vioarr / "core").rglob("*.h"))]
        self.paths = {name: vioarr / name for name in names}
        self.paths[ENTRY] = ROOT / ENTRY
        self.content = {name: path.read_text() for name, path in self.paths.items()}

    def require_unchanged(self):
        for name, path in self.paths.items():
            if path.read_text() != self.content[name]:
                sys.exit("%s changed while the test ran. Start it again." % path)

    def change(self, name, file, before, after):
        """Returns the text of a file with one fault."""
        count = self.content[file].count(before)
        if count != 1:
            sys.exit("Mutation '%s': its text is %d times in %s" % (name, count, file))
        return self.content[file].replace(before, after)


class Build:
    """Builds the programs in one directory. A mutation compiles only the file that it changes."""

    def __init__(self, sources, vioarr, directory):
        self.sources = sources
        self.directory = directory
        self.copy = directory / "source"
        self.generated = directory / "generated"
        self.generated.mkdir()
        contract.generate(vioarr, self.generated)
        contract.generate_vali_types(self.generated)
        for name, text in sources.content.items():
            path = self.copy / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        self.write_shims(directory / "shims")
        core = self.copy / "core"
        self.flags = [os.environ.get("CC", "clang")] + FLAGS + [
            "-include", HOST, "-include", SENDER, "-I", directory / "shims", "-I", core, "-I", core / "engine", "-I", TEST.parent, "-isystem", self.generated,
            "-I", vioarr / "libs/common/include/vioarr", "-I", vioarr / "libs/common/include",
            "-I", ROOT / "librt/libgracht/include", "-idirafter", ROOT / "librt/libddk/system/include",
            "-idirafter", ROOT / "librt/libos/include", "-idirafter", ROOT / "librt/libc/include"]
        self.objects = {}
        self.programs = {}  # the program of each case
        for name in LIBRARY + (ENTRY, REAL_ENTRY):
            self.objects[name] = self.compile(self.copy / name, directory / (name.replace("/", "-") + ".o"), name)
        for path in sorted(self.generated.glob("wm_*_server.c")):
            self.objects[path.name] = self.compile(path, directory / (path.name + ".o"))
        for program, (_, defines) in PROGRAMS.items():
            self.objects[program] = self.compile(TEST, directory / (program + "-test.o"), None, defines)

    @staticmethod
    def write_shims(directory):
        """The entries include these headers of Vali, whose other parts have no meaning on a host."""
        (directory / "ddk").mkdir(parents=True)
        (directory / "ddk/ddkdefs.h").write_text("#pragma once\n#include <os/osdefs.h>\n")

    def compile(self, source, output, name=None, defines=()):
        extra = list(defines)
        if name is not None:
            extra.append("-Dfprintf=server_log")
        if name == HANDLES:
            extra.append("-Dclose=server_close")
        if name in (ENTRY, REAL_ENTRY):
            extra += ["-Dexit=server_exit", "-include", "stdlib.h"]
        run(self.flags + extra + ["-c", source, "-o", output])
        return output

    def link(self, program, output, changed=None):
        """Links a program. changed is a (file, object) that takes the place of a file."""
        entry = PROGRAMS[program][0]
        objects = {name: path for name, path in self.objects.items()
                   if name not in PROGRAMS and name not in (ENTRY, REAL_ENTRY) or name in (entry, program)}
        if changed:
            objects[changed[0]] = changed[1]
        run(self.flags + list(objects.values()) + ["-o", output, "-lEGL", "-lGLESv2", "-lm"] +
            ["-Wl,--wrap=" + name for name in WRAPPED])
        return output


def read_picture(path):
    """Returns the width, the height and the pixels of a PPM image."""
    content = path.read_bytes()
    header = re.match(rb"P6\n(\d+) (\d+)\n255\n", content)
    if not header:
        sys.exit("%s is no PPM image" % path)
    return int(header.group(1)), int(header.group(2)), content[header.end():]


def list_cases(program):
    result = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=HANG_SECONDS)
    return [line.split()[0] for line in result.stdout.splitlines()]


def execute(program, case, scene, directory):
    """Runs a case and compares its pictures. Returns what went wrong, or None. One that hangs stops
    the runner."""
    directory.mkdir()
    environment = dict(os.environ, DEBUGINFOD_URLS="", ASAN_OPTIONS="detect_leaks=1:halt_on_error=1")
    try:
        result = subprocess.run([str(program), case], capture_output=True, text=True, env=environment, cwd=directory,
                                timeout=HANG_SECONDS)
    except subprocess.TimeoutExpired:
        sys.exit("The case %s hangs in %s" % (case, program))
    if result.returncode != 0:
        return result.stdout + result.stderr

    pictures = sorted(directory.glob("place-*.ppm"))
    if case.startswith("scene") and len(pictures) != 2 or case == "black" and len(pictures) != 1:
        return "there are %d pictures" % len(pictures)
    for number, path in enumerate(pictures, 1):
        width, height, pixels = read_picture(path)
        if case == "black":
            difference = "the picture is not black" if any(pixels) else None
        else:
            difference = scene.find_difference(pixels, width, height, number)
        if difference:
            return "place %d: %s" % (number, difference)
    return None


def check_mutation(build, scene, index, mutation):
    """Puts one fault into a copy. The expected case must fail with the expected text."""
    name, file, before, after, case, expected = mutation
    directory = build.directory / ("mutation-%d" % index)
    source = directory / "source" / Path(file).name
    source.parent.mkdir(parents=True)
    source.write_text(build.sources.change(name, file, before, after))

    # a file finds its neighbours next to it
    neighbours = (build.copy / file).parent
    source_object = directory / "changed.o"
    flags = build.flags
    build.flags = flags + ["-iquote", neighbours]
    build.compile(source, source_object, file)
    build.flags = flags
    program = build.link(build.programs[case], directory / "program", (file, source_object))
    problem = execute(program, case, scene, directory / "run")
    if problem is None or not re.search(expected, problem):
        sys.exit("Mutation was not detected: %s, expected %s in the case %s\n%s" % (name, expected, case, problem))
    print("Rejected mutation: %s (%s)" % (name, case), flush=True)


def check_form(sources, directory, form):
    """Changes the form of a source. The model of the picture must refuse to read it."""
    name, file, before, after, expected = form
    paths = {}
    for source in (ENTRY, CANVAS):
        paths[source] = directory / Path(source).name
        paths[source].write_text(sources.change(name, file, before, after) if source == file
                                 else sources.content[source])
    try:
        scene_picture.Scene(paths[ENTRY], paths[CANVAS])
    except SystemExit as error:
        if re.search(expected, str(error)):
            print("Rejected mutation: %s (scene_picture.py)" % name, flush=True)
            return
        sys.exit("Mutation '%s' gave another message: %s" % (name, error))
    sys.exit("Mutation was not detected: %s, scene_picture.py read the file" % name)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / SERVER).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / SERVER))
    sources = Sources(vioarr)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-picture-") as name:
        root = Path(name)
        build = Build(sources, vioarr, root)
        scene = scene_picture.Scene(build.copy / ENTRY, build.copy / CANVAS)
        count = 0
        for kind in PROGRAMS:
            program = build.link(kind, root / kind)
            cases = list_cases(program)
            build.programs.update((case, kind) for case in cases)
            for case in cases:
                problem = execute(program, case, scene, root / ("run-" + case))
                if problem:
                    sys.exit("The case %s failed:\n%s" % (case, problem))
            count += len(cases)
        print("%d cases passed" % count, flush=True)

        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(build, scene, index, mutation)
            for form in FORMS:
                check_form(sources, root, form)
            print("%d mutations rejected" % (len(MUTATIONS) + len(FORMS)))
        sources.require_unchanged()


if __name__ == "__main__":
    main()
