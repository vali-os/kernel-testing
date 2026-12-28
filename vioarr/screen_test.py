"""Run the EGL screen of the Vioarr server on a Linux host.

The screen and its display session (vioarr_screen_egl.c and vioarr_display_vali.c under
core/engine/screen in the Vioarr checkout) run on Mesa's EGL with the platform vali, the real display
client and the real display service. The driver, the display and
the clock are those of testing/egl-window, whose README says what is a stand-in there.
screen/screen_test.c stands in for the renderer, the object table, the
runtime of a service and the device manager. The build uses
AddressSanitizer and UndefinedBehaviorSanitizer, with the options of
testing/egl-window/egl_window_test.py. Each case is a run of its own.

--mutation-check also builds copies of the two files with one fault each and checks that the
expected case fails, with the text of the check that must find it. A copy that does not build or a
case that hangs stops the runner and never counts as a found fault.

The tree and the Vioarr checkout are only read. The runner stops if a file of the checkout changes
while it runs. Run it in a memory limited scope, as the build runs several compilers.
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
HARNESS = Path(__file__).resolve().parent / "screen"
GENERATOR = ROOT / "librt/libgracht/generator/parser.py"

SCREEN = "vioarr_screen_egl.c"
DISPLAY = "vioarr_display_vali.c"
DIRECTORY = "core/engine/screen"

SANITIZERS = ("-fsanitize=address,undefined -fno-sanitize=function "
              "-fno-sanitize-recover=all -fno-omit-frame-pointer")

# Far above what a case or the build needs. It only ends a run that hangs.
HANG_SECONDS = 1800

ORDER = r"the calls were"

# What is wrong, the text, the changed text, the case that must fail, and a pattern for its
# output. The text must be in the file exactly once.
MUTATIONS = (
    # the start
    ("output not turned into a window", "(uintptr_t)output + 1)", "(uintptr_t)output)", "life",
     r"the screen was not created"),
    ("always the first output", "(uintptr_t)output + 1)", "(uintptr_t)output * 0 + 1)", "other-output",
     r"vioarr_screen_create\(&output\) == NULL"),
    ("context of OpenGL ES 2", "EGL_CONTEXT_CLIENT_VERSION, 3,", "EGL_CONTEXT_CLIENT_VERSION, 2,", "life",
     r"version == 3"),
    ("configuration of OpenGL ES 2", "EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,",
     "EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT,",
     "life", r"the screen was not created"),
    ("no second try", "#define INITIALIZE_TRIES 8", "#define INITIALIZE_TRIES 1", "late-driver",
     r"the screen was not created"),
    ("one try too many", "#define INITIALIZE_TRIES 8", "#define INITIALIZE_TRIES 9", "no-driver", ORDER),
    ("every error is tried again", "        if (error != EGL_NOT_INITIALIZED) {", "        if (error == EGL_SUCCESS) {",
     "start-fails", r"vioarr_screen_create\(&output\) == NULL"),
    ("failed display ignored", "    if (screen->display == EGL_NO_DISPLAY) {", "    if (0) {", "start-fails", ORDER),
    ("failed api ignored", "    if (!eglBindAPI(EGL_OPENGL_ES_API)) {\n        __log_egl_error(\"eglBindAPI\");\n"
     "        return -1;\n",
     "    if (!eglBindAPI(EGL_OPENGL_ES_API)) {\n        __log_egl_error(\"eglBindAPI\");\n", "start-fails",
     r"vioarr_screen_create\(&output\) == NULL"),
    ("failed choice of a configuration ignored", "        __log_egl_error(\"eglChooseConfig\");\n        return -1;\n",
     "        __log_egl_error(\"eglChooseConfig\");\n        count = 1;\n", "start-fails", r"EGL_OPENGL_ES3_BIT"),
    ("missing configuration ignored", "    if (count == 0) {\n        vioarr_utils_error",
     "    if (count < 0) {\n        vioarr_utils_error", "parts-fail",
     r"EGL_OPENGL_ES3_BIT"),
    ("failed context ignored", "    if (screen->context == EGL_NO_CONTEXT) {", "    if (0) {", "start-fails",
     r"draw == read"),
    ("failed window ignored", "    if (screen->window == EGL_NO_SURFACE) {", "    if (0) {", "start-fails", ORDER),
    ("window without a size accepted", "    if (width <= 0 || height <= 0) {", "    if (width < 0 || height < 0) {",
     "parts-fail", r"vioarr_screen_create\(&output\) == NULL"),
    ("failed size not logged", "        __log_egl_error(\"eglQuerySurface\");\n", "", "start-fails",
     r"the log of the step width is wrong"),
    ("width and height exchanged", "vioarr_region_add(screen->dimensions, 0, 0, width, height);",
     "vioarr_region_add(screen->dimensions, 0, 0, height, width);", "life", r"100 x 20"),
    ("context not made current", "    if (vioarr_screen_make_current(screen)) {\n        return -1;\n    }\n", "",
     "life", r"eglGetCurrentContext\(\) != EGL_NO_CONTEXT"),
    ("failed current context ignored", "        __log_egl_error(\"eglMakeCurrent\");\n        return -1;\n",
     "        __log_egl_error(\"eglMakeCurrent\");\n", "start-fails", r"eglGetCurrentContext\(\) != EGL_NO_CONTEXT"),
    ("missing renderer ignored", "    if (!screen->renderer) {", "    if (0) {", "parts-fail",
     r"vioarr_screen_renderer\(object\) != NULL"),
    ("screen not registered", "    if (!screen->id) {", "    if (0) {", "parts-fail",
     r"vioarr_screen_create\(&output\) == NULL"),
    ("registered without the lock", "    vioarr_state_lock();\n    screen->id = ", "    screen->id = ", "life",
     r"g_stateLocked"),
    ("taken from the list without the lock", "        vioarr_state_lock();\n        vioarr_objects_remove",
     "        vioarr_objects_remove", "life", r"g_stateLocked"),
    ("registered before the renderer", "    if (__open_display(screen) || ",
     "    vioarr_state_lock();\n"
     "    screen->id = vioarr_objects_create_server_object(screen, WM_OBJECT_TYPE_SCREEN);\n"
     "    vioarr_state_unlock();\n    if (__open_display(screen) || ",
     "life", r"vioarr_screen_renderer\(object\) != NULL"),
    ("nothing released after a failure", "__create_renderer(screen)) {\n        vioarr_screen_destroy(screen);\n",
     "__create_renderer(screen)) {\n", "start-fails", ORDER),
    ("nothing released without a registration",
     "failed to register the screen\"));\n        vioarr_screen_destroy(screen);\n",
     "failed to register the screen\"));\n", "parts-fail", ORDER),
    # the shows
    ("lost window tried again", "    if (screen->window_state == WINDOW_LOST) {", "    if (0) {", "lost-window",
     r"g_swaps == swaps"),
    ("lost window not noticed", "    if (error == EGL_BAD_NATIVE_WINDOW) {", "    if (error == EGL_BAD_CONTEXT) {",
     "lost-window", r"vioarr_screen_show\(screen\) == VIOARR_SHOW_LOST"),
    ("every failure loses the window", "    if (error == EGL_BAD_NATIVE_WINDOW) {", "    if (error != EGL_SUCCESS) {",
     "failed-show", r"vioarr_screen_show\(screen\) == VIOARR_SHOW_FAILED"),
    ("lost window counts as working", "        screen->window_state = WINDOW_LOST;\n", "", "lost-window",
     r"!vioarr_screen_valid\(screen\)"),
    ("failed show counts as shown", "    return VIOARR_SHOW_FAILED;", "    return VIOARR_SHOW_OK;", "failed-show",
     r"== VIOARR_SHOW_FAILED"),
    ("same reason logged again", "    if (error != screen->swap_error) {", "    if (error != EGL_SUCCESS) {",
     "failure-log",
     r"0x300d\"\) == 1"),
    ("reason after a good frame not logged", "        screen->swap_error = EGL_SUCCESS;\n        return",
     "        return", "failure-log", r"0x3003\"\) == 2"),
    ("another reason not logged", "        screen->swap_error = error;\n",
     "        screen->swap_error = EGL_BAD_ALLOC;\n",
     "failure-log", r"0x300d\"\) == 1"),
    # the rate and the modes
    ("no rate without a session", "#define DEFAULT_REFRESH_RATE 60000U", "#define DEFAULT_REFRESH_RATE 0U",
     "search-fails", r"== 60000U"),
    ("rate of the display ignored", "    screen->refresh_rate = mode->refresh_rate;\n", "", "life", r"MODE_RATE|59940"),
    ("rate of 0 taken", "    if (!mode || mode->refresh_rate == 0) {", "    if (!mode) {", "rate-of-zero",
     r"the rate is 0"),
    ("missing mode not checked", "    if (!mode || mode->refresh_rate == 0) {", "    if (mode->refresh_rate == 0) {",
     "no-mode-of-the-size", r"runtime error|Sanitizer"),
    ("rate sent in millihertz", "(int)(refreshRate / 1000U)", "(int)(refreshRate / 1U)", "life", r"mode 0 of 1"),
    ("rate of 0 sent", "            rate        = screen->refresh_rate;\n", "", "rate-of-zero", r"mode 0 of 2"),
    ("current mode not marked", "            attributes |= WM_MODE_ATTRIBUTES_CURRENT;\n", "", "modes", r"mode 1 of 2"),
    ("preferred mode not marked", "            attributes |= WM_MODE_ATTRIBUTES_PREFERRED;\n", "", "modes",
     r"mode 1 of 2"),
    ("no mode sent without a list", "    if (!current) {\n", "    if (0) {\n", "search-fails", r"g_modeEvents == 1"),
    ("missing name of the renderer printed", 'drawnBy ? (const char*)drawnBy : "an unknown renderer"',
     "(const char*)drawnBy", "unknown-renderer", r"an unknown renderer|runtime error|Sanitizer"),
    ("first mode of the size taken", "        if (mode->preferred) {\n            return",
     "        if (0) {\n            return", "modes",
     r"the rate is 60000, expected 30000"),
    ("preferred mode of another size taken", "        if (mode->width != width || mode->height != height) {",
     "        if ((void)width, (void)height, 0) {", "no-mode-of-the-size", r"the rate is 75000"),
    ("width not compared", "mode->width != width || ", "(void)width, ", "modes-of-one-side", r"the rate is 75000"),
    ("height not compared", "mode->width != width || mode->height != height", "(void)height, mode->width != width",
     "modes-of-one-side", r"the rate is 50000"),
    ("last mode of the size taken", "        if (!first) {\n", "        if (1) {\n", "modes", r"the rate is 30000"),
    # the display session
    ("session of the screen kept", "    vioarr_display_close(screen->session);\n", "", "life", ORDER),
    ("session closed before the output is given back", "    vioarr_renderer_destroy(screen->renderer);\n\n",
     "    vioarr_display_close(screen->session);\n    screen->session = NULL;\n"
     "    vioarr_renderer_destroy(screen->renderer);\n\n", "life", ORDER),
    ("session uses the connection of Mesa", "extern gracht_client_t* GetGrachtClient(void);",
     "extern gracht_client_t* screen_mesa_client(void);\n#define GetGrachtClient screen_mesa_client", "life",
     r"g_runtime.Client|the connection of Mesa"),
    ("session asks for control", "#define DISPLAY_READ_ONLY 0U", "#define DISPLAY_READ_ONLY 1U", "life", r"flags == 0"),
    ("protocol cut to 8 bits", "protocolId == SERVICE_CTT_DISPLAY_ID) {",
     "(uint8_t)protocolId == (uint8_t)SERVICE_CTT_DISPLAY_ID) {", "life", r"DISPLAY_TEST_DEVICE_ID|DISPLAY_DRIVER"),
    ("later driver taken", "    if (g_search.state == SEARCH_WAITING && protocolId", "    if (protocolId", "life",
     r"DISPLAY_TEST_DEVICE_ID|DISPLAY_DRIVER"),
    ("message to another driver", "    struct vali_link_message message = VALI_MSG_INIT_HANDLE(display->driver);\n"
     "    struct sys_grant_token ", "    struct vali_link_message message = VALI_MSG_INIT_HANDLE(display->device);\n"
     "    struct sys_grant_token ", "life", r"DISPLAY_DRIVER"),
    ("missing device manager ignored", "status %u\"), oserr);\n        return -1;\n", "status %u\"), oserr);\n",
     "search-fails", r"there must be one warning|60000U"),
    ("failed subscription to the device manager ignored",
     "subscribing to the device manager failed, code %i\"), errno);\n        return -1;\n",
     "subscribing to the device manager failed, code %i\"), errno);\n", "search-fails", r"there must be one warning"),
    ("failed question ignored", "asking for the display driver failed, code %i\"), errno);\n        return -1;\n",
     "asking for the display driver failed, code %i\"), errno);\n", "search-fails", r"there must be one warning"),
    ("missing driver ignored", "no display driver was found\"));\n        return -1;\n",
     "no display driver was found\"));\n", "search-fails", r"DISPLAY_TEST_DEVICE_ID|DISPLAY_DRIVER|there must be"),
    ("device events kept", "    sys_device_client_unregister(GetGrachtClient());\n", "", "life",
     r"g_deviceEvents == NULL"),
    ("subscription to the device manager kept",
     "    if (sys_device_unsubscribe(GetGrachtClient(), &unsubscribe.base)) {", "    (void)unsubscribe;\n    if (0) {",
     "life", r"DEVICE_MANAGER_UNKNOWN_CLIENT"),
    ("event handler waits", "    usched_mtx_lock(&g_search.lock);\n    if (g_search.state",
     "    usched_mtx_lock(&g_search.lock);\n    (void)usched_cnd_timedwait(&g_search.changed, &g_search.lock, "
     "&(struct timespec) { 0 });\n    if (g_search.state", "life", r"an event handler waits"),
    ("output handler waits", "    vioarr_utils_notice(VISTR(\"[vioarr_display] output %u",
     "    struct vali_link_message wait = { 0 };\n    (void)gracht_client_await_timeout(client, &wait.base, "
     "GRACHT_AWAIT_ASYNC, 1U);\n    vioarr_utils_notice(VISTR(\"[vioarr_display] output %u", "output-changed",
     r"an event handler waits"),
    ("failed subscription to the display ignored",
     "subscribing to the display failed, code %i\"), errno);\n        ctt_display_client_unregister("
     "GetGrachtClient());\n        return -1;\n",
     "subscribing to the display failed, code %i\"), errno);\n", "search-fails",
     r"screen_refresh_rate\(screen\) == 60000U"),
    ("no subscription", "    if (ctt_display_subscribe(GetGrachtClient(), &message.base)) {",
     "    (void)message;\n    if (0) {", "output-changed", r"output 0 changed"),
    ("events of the display kept", "        vioarr_utils_error(VISTR(\"[vioarr_display] unsubscribing from the display "
     "failed, code %i\"), errno);\n    }\n    ctt_display_client_unregister(GetGrachtClient());\n",
     "        vioarr_utils_error(VISTR(\"[vioarr_display] unsubscribing from the display failed, code %i\"), errno);\n"
     "    }\n", "output-changed", r"changed, its state"),
    ("failed send ignored", "    if (sent) {\n", "    if (sent && 0) {\n", "session-calls-fail",
     r"GRACHT_MESSAGE_COMPLETED"),
    ("wait without a limit", "GRACHT_AWAIT_ASYNC, ANSWER_LIMIT_MS", "GRACHT_AWAIT_ASYNC, 0", "life", r"timeoutMs != 0"),
    ("wait reads the connection", "&message->base, GRACHT_AWAIT_ASYNC,", "&message->base, 0,", "life",
     r"flags == GRACHT_AWAIT_ASYNC"),
    ("failed wait ignored",
     "    if (gracht_client_await_timeout(GetGrachtClient(), &message->base, GRACHT_AWAIT_ASYNC, "
     "ANSWER_LIMIT_MS) ||\n        gracht_client_get_status(GetGrachtClient(), &message->base) != "
     "GRACHT_MESSAGE_COMPLETED) {",
     "    (void)gracht_client_await_timeout(GetGrachtClient(), &message->base, GRACHT_AWAIT_ASYNC, ANSWER_LIMIT_MS);\n"
     "    if (0) {", "session-calls-fail", r"there must be one warning"),
    ("call without an answer taken as answered",
     " ||\n        gracht_client_get_status(GetGrachtClient(), &message->base) != GRACHT_MESSAGE_COMPLETED) {", ") {",
     "session-calls-fail", r"there must be one warning"),
    ("call without an answer kept", "        if (gracht_client_abandon(GetGrachtClient(), &message->base) && "
     "errno != ENOENT) {", "        if (0) {", "late-answer", r"line \d+: gracht_client_"),
    ("unreadable answer used", "    if (read) {\n", "    if (read && 0) {\n", "session-calls-fail",
     r"there must be one warning"),
    ("refused call used", "    if (status != OS_EOK) {\n        vioarr_utils_warning(VISTR(\"[vioarr_display] %s was "
     "refused", "    if (0) {\n        vioarr_utils_warning(VISTR(\"[vioarr_display] %s was refused", "session-refused",
     r"there must be one warning"),
    ("session without its handle kept", "    if (__import_handle(display, &token)) {\n        __send_close(display);\n",
     "    if (__import_handle(display, &token)) {\n", "session-refused",
     r"open-session close-session register|was not closed"),
    ("output without modes accepted", "    if (count == 0) {\n        vioarr_utils_warning",
     "    if (0) {\n        vioarr_utils_warning", "session-refused",
     r"there must be one warning"),
    ("failed mode ignored", "        if (__read_mode(display, i, &display->modes[i])) {\n            return -1;\n",
     "        if (__read_mode(display, i, &display->modes[i])) {\n", "session-calls-fail",
     r"there must be one warning|tells no refresh rate"),
    ("mode past the list read", "    for (i = 0; i < count; i++) {\n", "    for (i = 0; i <= count; i++) {\n", "life",
     ORDER),
    ("nothing closed when the modes can not be read",
     "__read_modes(display)) {\n        vioarr_display_close(display);\n",
     "__read_modes(display)) {\n", "session-calls-fail", r"was not closed|LeakSanitizer|exactly|Assertion"),
    ("no close sent", "        __send_close(display);\n        status = OSHandleRelease",
     "        status = OSHandleRelease", "life", ORDER),
    ("handle of the session kept", "        status = OSHandleRelease(&display->handle);\n",
     "        status = OS_EOK;\n",
     "close-fails", r"was not closed|Assertion"),
    ("list of modes kept", "    free(display->modes);\n", "", "life", r"LeakSanitizer"),
    ("no check for a missing session", "    oserr_t status;\n\n    if (!display) {\n        return;\n    }\n",
     "    oserr_t status;\n", "search-fails", r"runtime error|Sanitizer"),
    # the end
    ("object kept", "        vioarr_objects_remove_server_object(screen->id);\n", "", "life", ORDER),
    ("object removed that never was", "    if (screen->id) {\n", "    if (screen) {\n", "start-fails",
     r"id == SCREEN_ID"),
    ("renderer kept", "    vioarr_renderer_destroy(screen->renderer);\n", "", "life", ORDER),
    ("renderer after the context", "    vioarr_renderer_destroy(screen->renderer);\n\n"
     "    if (screen->display_state == DISPLAY_OPEN) {\n",
     "    if (screen->display_state == DISPLAY_OPEN) {\n        (void)eglMakeCurrent(screen->display, EGL_NO_SURFACE, "
     "EGL_NO_SURFACE, EGL_NO_CONTEXT);\n        vioarr_renderer_destroy(screen->renderer);\n", "life",
     r"the renderer is destroyed without a context"),
    ("context kept current",
     "        if (!eglMakeCurrent(screen->display, EGL_NO_SURFACE, EGL_NO_SURFACE, "
     "EGL_NO_CONTEXT)) {",
     "        if (0) {", "life", r"eglGetCurrentContext\(\) == EGL_NO_CONTEXT"),
    ("window kept", "        if (screen->window != EGL_NO_SURFACE && "
     "!eglDestroySurface(screen->display, screen->window)) {",
     "        if (0) {", "life", ORDER),
    ("context kept", "        if (screen->context != EGL_NO_CONTEXT && "
     "!eglDestroyContext(screen->display, screen->context)) {",
     "        if (0) {", "life", ORDER),
    ("missing window destroyed", "screen->window != EGL_NO_SURFACE && ", "", "start-fails",
     r"__real_eglDestroySurface"),
    ("missing context destroyed", "screen->context != EGL_NO_CONTEXT && ", "", "start-fails",
     r"__real_eglDestroyContext"),
    ("display kept", "        if (!eglTerminate(screen->display)) {", "        if (0) {", "life",
     r"g_machine.Client == NULL|the calls were"),
    ("closed display terminated", "    if (screen->display_state == DISPLAY_OPEN) {", "    if (screen) {",
     "start-fails", r"__real_eglMakeCurrent"),
    ("failure at the end hides the rest", "            __log_egl_error(\"eglDestroySurface\");\n",
     "            __log_egl_error(\"eglDestroySurface\");\n            return;\n", "end-fails", ORDER),
    ("failed end not logged", "            __log_egl_error(\"eglTerminate\");\n", "            (void)eglGetError();\n",
     "end-fails", r"the log of the step terminate is wrong"),
    ("size kept", "    free(screen->dimensions);\n", "", "life", r"LeakSanitizer"),
    ("no check for a missing screen", "void vioarr_screen_destroy(vioarr_screen_t* screen)\n{\n    if (!screen) {\n"
     "        return;\n    }\n",
     "void vioarr_screen_destroy(vioarr_screen_t* screen)\n{\n", "second-life", r"runtime error|Sanitizer"),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=HANG_SECONDS, **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s" % (Path(command[0]).name, result.stdout[-8000:]))


class Checkout:
    """The engine of the Vioarr checkout, as it was when the runner started."""

    def __init__(self, vioarr):
        self.root = vioarr
        paths = [vioarr / DIRECTORY / SCREEN, vioarr / DIRECTORY / DISPLAY, vioarr / "core/engine/vioarr_region.c"]
        paths += sorted((vioarr / "core/engine").glob("*.h")) + sorted((vioarr / DIRECTORY).glob("*.h"))
        self.content = {path: path.read_bytes() for path in paths}
        self.files = {name: self.content[vioarr / DIRECTORY / name].decode() for name in (SCREEN, DISPLAY)}

    def require_unchanged(self):
        for path, content in self.content.items():
            if path.read_bytes() != content:
                sys.exit("%s changed while the test ran. Start it again." % path)


def make_copies(checkout, directory, mutations):
    """Writes the two files into a directory for the test and one for each mutation. Returns them."""
    copies = [directory / "unchanged"]
    contents = [checkout.files]
    for index, (name, before, after, _, _) in enumerate(mutations):
        # the text is in one of the two files, and only once
        found = [file for file, text in checkout.files.items() if before in text]
        if len(found) != 1 or checkout.files[found[0]].count(before) != 1:
            sys.exit("Mutation '%s': its text must be once in one file, it is in %s" % (name, found or "none"))
        copies.append(directory / ("mutation-%d" % index))
        contents.append({**checkout.files, found[0]: checkout.files[found[0]].replace(before, after)})
    for copy, files in zip(copies, contents):
        copy.mkdir(parents=True)
        for file, text in files.items():
            (copy / file).write_text(text)
    return copies


def execute(program, case):
    """Runs a case. One that hangs stops the runner."""
    environment = dict(os.environ, DEBUGINFOD_URLS="", ASAN_OPTIONS="detect_leaks=1:halt_on_error=1")
    try:
        return subprocess.run([str(program)] + ([case] if case else []), stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, env=environment, timeout=HANG_SECONDS)
    except subprocess.TimeoutExpired:
        sys.exit("The case %s hangs in %s" % (case, program))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / DIRECTORY / SCREEN).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / DIRECTORY / SCREEN))
    checkout = Checkout(vioarr)
    mutations = MUTATIONS if args.mutation_check else ()

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-screen-") as name:
        root = Path(name)
        generated = root / "generated"
        generated.mkdir()
        contract.generate(vioarr, generated)
        run([sys.executable, "-B", GENERATOR, "--service", ROOT / "protocols/device.gr", "--out", generated,
             "--lang-c", "--client"], cwd=root)

        copies = make_copies(checkout, root / "copies", mutations)
        build = root / "build"
        run(["cmake", "-S", HARNESS, "-B", build, "-DCMAKE_BUILD_TYPE=Debug",
             "-DCMAKE_C_COMPILER=" + os.environ.get("CC", "clang"), "-DCMAKE_C_FLAGS=" + SANITIZERS,
             "-DVIOARR_ROOT=" + str(vioarr), "-DPROTOCOL_DIR=" + str(generated),
             "-DSCREEN_DIRS=" + ";".join(str(copy) for copy in copies)])
        run(["cmake", "--build", build, "-j4"])
        checkout.require_unchanged()

        cases = execute(build / "unchanged", None).stdout.split()
        if not cases:
            sys.exit("The test has no cases")
        for case in cases:
            result = execute(build / "unchanged", case)
            if result.returncode != 0:
                sys.exit("The case %s failed:\n%s" % (case, result.stdout))
        print("%d cases passed" % len(cases), flush=True)

        for index, (name, _, _, case, expected) in enumerate(mutations):
            result = execute(build / ("mutation-%d" % index), case)
            if result.returncode == 0 or not re.search(expected, result.stdout):
                sys.exit("Mutation was not detected: %s, expected %s in the case %s\n%s" %
                         (name, expected, case, result.stdout))
            print("Rejected mutation: %s (%s)" % (name, case), flush=True)
        if mutations:
            print("%d mutations rejected" % len(mutations))


if __name__ == "__main__":
    main()
