"""Draw fixed scenes with the canvas of the Vioarr server and compare the pixels.

The canvas (core/engine/vioarr_canvas.c in the Vioarr checkout) is the part of the server that
calls GL. renderer_test.c makes a GL context without a window through the surfaceless platform
of EGL, draws and reads the pixels back. The runner builds it twice, for OpenGL 3.3 core and for
OpenGL ES 3.0, and runs the same cases in both.

The host needs Mesa's EGL, the Khronos GL headers and the libraries EGL, OpenGL and GLESv2. The
driver is the one that EGL picks. LIBGL_ALWAYS_SOFTWARE=1 selects Mesa's software driver.

--mutation-check also puts one fault at a time into a copy of the canvas and checks that the
expected case fails. The files in the Vioarr checkout are never written. The runner stops if
one of them changes while it runs.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import contract

ROOT = Path(__file__).resolve().parents[2]
TEST = Path(__file__).resolve().parent / "renderer_test.c"

CANVAS = "vioarr_canvas.c"
GL = "vioarr_gl.h"
SOURCES = (CANVAS, "vioarr_canvas.h", GL, "vioarr_utils.h")

# The name of a GL kind, the define that selects it in vioarr_gl.h and its library.
DESKTOP = ("OpenGL 3.3 core", "-DVIOARR_GL_KHRONOS", "-lOpenGL")
GLES = ("OpenGL ES 3.0", "-DVIOARR_GL_ES", "-lGLESv2")
KINDS = (DESKTOP, GLES)

# The calls that renderer_test.c puts itself in front of.
WRAPPED = ("glGenTextures", "glDeleteTextures", "glGenBuffers", "glDeleteBuffers",
           "glGenVertexArrays", "glDeleteVertexArrays", "glCreateShader", "glDeleteShader",
           "glCreateProgram", "glDeleteProgram", "glShaderSource", "glGetProgramiv",
           "glGetShaderInfoLog", "glGetProgramInfoLog", "glGetUniformLocation",
           "glGetIntegerv")

FLAGS = ["-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

FORMAT = "        case WM_PIXEL_FORMAT_%s: red = %s green = %s blue = %s alpha = %s break;\n"


def format_line(name, red, green, blue, alpha):
    """Returns the line of the canvas that sets the channel order of a format."""
    channels = [("GL_%s;" % channel).ljust(width) for channel, width in
                ((red, 9), (green, 9), (blue, 9), (alpha, 9))]
    return FORMAT % ((name,) + tuple(channels))


def swap(name, before, after):
    """Returns the mutation that gives a format another channel order."""
    return ("channel order of " + name, CANVAS, format_line(name, *before),
            format_line(name, *after), "formats-without-alpha" if name[0] == "X" else "formats")


# What is wrong, the file, its text, the changed text, and the case that must fail. The text
# must be in the file exactly once.
MUTATIONS = (
    # place and size
    ("y axis not turned around", CANVAS, "1.0 - place.y * 2.0", "place.y * 2.0 - 1.0", "texture-place"),
    ("width and height swapped", CANVAS, "a_corner * u_target.zw", "a_corner * u_target.wz", "texture-place"),
    ("place ignored", CANVAS, "(u_target.xy + a_corner", "(a_corner", "texture-place"),
    ("nearest filter", CANVAS, "GL_TEXTURE_MAG_FILTER, GL_LINEAR", "GL_TEXTURE_MAG_FILTER, GL_NEAREST",
     "texture-scaled"),
    ("texture repeats in x", CANVAS, "GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE", "GL_TEXTURE_WRAP_S, GL_REPEAT",
     "texture-scaled"),
    ("texture repeats in y", CANVAS, "GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE", "GL_TEXTURE_WRAP_T, GL_REPEAT",
     "texture-scaled"),
    ("minification filter not set", CANVAS,
     "    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);\n", "", "texture-place"),
    # formats
    swap("A8R8G8B8", ("BLUE", "GREEN", "RED", "ALPHA"), ("RED", "GREEN", "BLUE", "ALPHA")),
    swap("A8B8G8R8", ("RED", "GREEN", "BLUE", "ALPHA"), ("BLUE", "GREEN", "RED", "ALPHA")),
    swap("R8G8B8A8", ("ALPHA", "BLUE", "GREEN", "RED"), ("GREEN", "BLUE", "ALPHA", "RED")),
    swap("B8G8R8A8", ("GREEN", "BLUE", "ALPHA", "RED"), ("ALPHA", "BLUE", "GREEN", "RED")),
    swap("X8R8G8B8", ("BLUE", "GREEN", "RED", "ONE"), ("RED", "GREEN", "BLUE", "ONE")),
    swap("X8B8G8R8", ("RED", "GREEN", "BLUE", "ONE"), ("BLUE", "GREEN", "RED", "ONE")),
    ("alpha of X8R8G8B8 is read", CANVAS, format_line("X8R8G8B8", "BLUE", "GREEN", "RED", "ONE"),
     format_line("X8R8G8B8", "BLUE", "GREEN", "RED", "ALPHA"), "formats-without-alpha"),
    ("alpha of X8B8G8R8 is read", CANVAS, format_line("X8B8G8R8", "RED", "GREEN", "BLUE", "ONE"),
     format_line("X8B8G8R8", "RED", "GREEN", "BLUE", "ALPHA"), "formats-without-alpha"),
    ("unknown format accepted", CANVAS, "(int)format);\n            return -1;",
     "(int)format);\n            return 0;", "unknown-format"),
    ("texture kept after an unknown format", CANVAS,
     "    if (__set_channel_order(format)) {\n        vioarr_texture_destroy(canvas, texture);\n",
     "    if (__set_channel_order(format)) {\n", "unknown-format"),
    # textures and uploads
    ("no largest texture", CANVAS, "    if (canvas->largest_texture <= 0) {", "    if (canvas->largest_texture < 0) {",
     "no-largest-texture"),
    ("another size as the largest texture", CANVAS, "    return canvas->largest_texture;", "    return canvas->largest_texture - 1;",
     "texture-size-refused"),
    ("width of a texture not checked", CANVAS, "if (width <= 0 || height <= 0)", "if (height <= 0)",
     "texture-size-refused"),
    ("height of a texture not checked", CANVAS, "if (width <= 0 || height <= 0)", "if (width <= 0)",
     "texture-size-refused"),
    ("width of zero accepted", CANVAS, "if (width <= 0 || height <= 0)", "if (width < 0 || height <= 0)",
     "texture-size-refused"),
    ("height of zero accepted", CANVAS, "if (width <= 0 || height <= 0)", "if (width <= 0 || height < 0)",
     "texture-size-refused"),
    ("gl error of a new texture ignored", CANVAS, 'if (__check_gl_errors("creating a texture"))',
     'if (__check_gl_errors("creating a texture") > 0)', "texture-size-refused"),
    ("colour not multiplied by its alpha", CANVAS, "color.rgb * color.a, color.a", "color.rgb, color.a",
     "formats"),
    ("blending for colours that are not multiplied", CANVAS, "glBlendFunc(GL_ONE,", "glBlendFunc(GL_SRC_ALPHA,",
     "blending"),
    ("no blending", CANVAS, "    glEnable(GL_BLEND);\n", "", "blending"),
    ("alpha of the draw ignored", CANVAS, "color.a) * u_alpha", "color.a) * max(u_alpha, 1.0)", "draw-alpha"),
    ("alpha of the draw not on the colour", CANVAS, "color.a) * u_alpha",
     "color.a) * vec4(1.0, 1.0, 1.0, u_alpha)", "draw-alpha"),
    ("flip ignored", CANVAS, "texture->flags & VIOARR_TEXTURE_FLIP_Y", "0", "flip"),
    ("flip always", CANVAS, "texture->flags & VIOARR_TEXTURE_FLIP_Y", "1", "texture-place"),
    ("stride ignored", CANVAS, "GL_UNPACK_ROW_LENGTH, stride / BYTES_PER_PIXEL", "GL_UNPACK_ROW_LENGTH, 0",
     "partial-update"),
    ("width of the part used as stride", CANVAS, "GL_UNPACK_ROW_LENGTH, stride / BYTES_PER_PIXEL",
     "GL_UNPACK_ROW_LENGTH, rectangle->width", "partial-update"),
    ("old stride kept", CANVAS, "    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / BYTES_PER_PIXEL);\n",
     "    if (stride != texture->width * BYTES_PER_PIXEL) {\n"
     "        glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / BYTES_PER_PIXEL);\n    }\n", "stride-change"),
    ("rows before the part not skipped", CANVAS, "((size_t)rectangle->y * (size_t)stride)", "0",
     "partial-update"),
    ("pixels before the part not skipped", CANVAS, "((size_t)rectangle->x * BYTES_PER_PIXEL)", "0",
     "partial-update"),
    ("part written to the start of the texture", CANVAS, "0, rectangle->x, rectangle->y, rectangle->width",
     "0, 0, 0, rectangle->width", "partial-update"),
    ("negative x accepted", CANVAS, "rectangle->x < 0 || ", "", "update-refused"),
    ("negative y accepted", CANVAS, "rectangle->y < 0 || ", "", "update-refused"),
    ("empty rectangle accepted", CANVAS, "rectangle->width <= 0 || rectangle->height <= 0 ||",
     "rectangle->width < 0 || rectangle->height < 0 ||", "update-refused"),
    ("right edge not checked", CANVAS, "        rectangle->x > texture->width - rectangle->width ||\n", "",
     "update-refused"),
    ("bottom edge not checked", CANVAS,
     " ||\n        rectangle->y > texture->height - rectangle->height) {", ") {", "update-refused"),
    ("short stride accepted", CANVAS, " || stride / BYTES_PER_PIXEL < texture->width", "", "update-refused"),
    ("uneven stride accepted", CANVAS, "stride % BYTES_PER_PIXEL != 0 || ", "", "update-refused"),
    # shadow
    ("shadow inside the window", CANVAS, "    if (all(greaterThanEqual(v_point, u_window.xy))",
     "    if (u_window.x > 1000.0 && all(greaterThanEqual(v_point, u_window.xy))", "shadow"),
    ("last column of the window has a shadow", CANVAS, "(float)(window->x + window->width),",
     "(float)(window->x + window->width - 1),", "shadow"),
    ("shadow not lower than the window", CANVAS, "#define SHADOW_OFFSET_Y 2.0f", "#define SHADOW_OFFSET_Y 0.0f",
     "shadow"),
    ("shadow too soft", CANVAS, "#define SHADOW_BLUR     10.0f", "#define SHADOW_BLUR     14.0f", "shadow"),
    ("shadow too strong", CANVAS, "(128.0f / 255.0f)", "(160.0f / 255.0f)", "shadow"),
    ("shadow has a colour", CANVAS, "o_color = vec4(0.0, 0.0, 0.0, u_strength",
     "o_color = vec4(0.1, 0.0, 0.0, u_strength", "shadow"),
    ("shadow not centred", CANVAS, "abs(v_point - u_box.xy)", "abs(v_point - u_box.xy + vec2(2.0, 0.0))",
     "shadow"),
    ("radius ignored", CANVAS, "shadow_program.radius, cornerRadius", "shadow_program.radius, cornerRadius * 0.0f",
     "shadow-rounded"),
    ("corners of the shadow not round", CANVAS, "length(max(corner, 0.0))",
     "max(max(corner.x, corner.y), 0.0)", "shadow-rounded"),
    ("shadow drawn into the window's size", CANVAS, "__set_rectangle(canvas->shadow_program.target, area)",
     "__set_rectangle(canvas->shadow_program.target, window)", "shadow"),
    # life of the objects
    ("texture not deleted", CANVAS, "    glDeleteTextures(1, &texture->id);\n", "", "texture-destroy"),
    ("texture memory not freed", CANVAS, "    glDeleteTextures(1, &texture->id);\n    free(texture);\n",
     "    glDeleteTextures(1, &texture->id);\n", "texture-destroy"),
    ("wrong texture leaves the list", CANVAS, "    *itr = texture->link;\n",
     "    canvas->textures = texture->link;\n", "texture-destroy"),
    ("textures left when the canvas goes", CANVAS,
     "    while (canvas->textures) {\n        vioarr_texture_destroy(canvas, canvas->textures);\n    }\n", "",
     "canvas-destroy"),
    ("vertex buffer not deleted", CANVAS, "    glDeleteBuffers(1, &canvas->vertex_buffer);\n", "",
     "canvas-destroy"),
    ("vertex array not deleted", CANVAS, "    glDeleteVertexArrays(1, &canvas->vertex_array);\n", "",
     "canvas-destroy"),
    ("texture program not deleted", CANVAS, "    glDeleteProgram(canvas->texture_program.id);\n", "",
     "canvas-destroy"),
    ("shadow program not deleted", CANVAS, "    glDeleteProgram(canvas->shadow_program.id);\n", "",
     "canvas-destroy"),
    ("shaders kept after the link", CANVAS,
     "program uses them\n    glDeleteShader(vertexShader);\n    glDeleteShader(fragmentShader);\n",
     "program uses them\n", "canvas-destroy"),
    # frames
    ("screen not cleared", CANVAS, "    glClear(GL_COLOR_BUFFER_BIT);\n", "", "frame-clear"),
    ("empty screen not opaque", CANVAS, "glClearColor(0.0f, 0.0f, 0.0f, 1.0f)",
     "glClearColor(0.0f, 0.0f, 0.0f, 0.0f)", "frame-clear"),
    ("viewport not set", CANVAS, "    glViewport(0, 0, framebufferWidth, framebufferHeight);\n",
     "    glViewport(0, 0, 128, 96);\n    (void)framebufferWidth;\n    (void)framebufferHeight;\n",
     "size-change"),
    ("viewport from the screen units", CANVAS, "glViewport(0, 0, framebufferWidth, framebufferHeight);",
     "glViewport(0, 0, screenWidth, screenHeight);\n    (void)framebufferWidth;\n    (void)framebufferHeight;",
     "size-change"),
    ("error of a frame not reported", CANVAS, 'return __check_gl_errors("drawing a frame")',
     '(void)__check_gl_errors("drawing a frame");\n    return 0', "frame-error"),
    # shader faults
    ("compile result ignored", CANVAS,
     "glGetShaderiv(shader, GL_COMPILE_STATUS, &status);\n    if (status != GL_TRUE) {",
     "glGetShaderiv(shader, GL_COMPILE_STATUS, &status);\n    if (status < 0) {", "shader-compile"),
    ("message of the compiler missing", CANVAS,
     "    glGetShaderInfoLog(shader, sizeof(message), NULL, &message[0]);\n", "    (void)shader;\n",
     "shader-compile"),
    ("vertex shader left after a failure", CANVAS,
     "    if (!fragmentShader) {\n        glDeleteShader(vertexShader);\n", "    if (!fragmentShader) {\n",
     "shader-compile"),
    ("link result ignored", CANVAS,
     "glGetProgramiv(program, GL_LINK_STATUS, &status);\n    if (status != GL_TRUE) {",
     "glGetProgramiv(program, GL_LINK_STATUS, &status);\n    if (status < 0) {", "shader-link"),
    ("message of the linker missing", CANVAS,
     "    glGetProgramInfoLog(program, sizeof(message), NULL, &message[0]);\n", "    (void)program;\n",
     "shader-link"),
    ("missing uniform accepted", CANVAS, "    if (*locationOut < 0) {", "    if (*locationOut < -1) {",
     "shader-uniform"),
    ("canvas kept after a failure", CANVAS,
     "failed to create the gl objects\"));\n        vioarr_canvas_destroy(canvas);\n",
     "failed to create the gl objects\"));\n", "shader-uniform"),
    ("earlier error counted", CANVAS, '    (void)__check_gl_errors("the setup of the screen");\n', "",
     "earlier-error"),
)

# Faults that only one of the two GL kinds can notice.
KIND_MUTATIONS = (
    (GLES, ("no precision for GLES", GL, "precision highp float;\\n", "", "canvas-create")),
    (GLES, ("desktop version line for GLES", GL, "#version 300 es\\n", "#version 330 core\\n", "canvas-create")),
    (DESKTOP, ("GLES version line for the core profile", GL, '"#version 330 core\\n"', '"#version 110\\n"',
               "canvas-create")),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s%s" % (Path(command[0]).name, result.stdout, result.stderr))


def build(kind, engine, canvas, generated, output):
    """Builds the test for one GL kind. The headers next to the canvas file are used first."""
    _, define, library = kind
    compiler = os.environ.get("CC", "clang")
    flags = [compiler] + FLAGS + [define, "-I", canvas.parent, "-I", engine, "-isystem", generated,
                                  "-isystem", generated / "host",
                                  "-I", ROOT / "librt/libgracht/include"]
    canvas_object = output / "canvas.o"
    binary = output / "renderer_test"
    run(flags + ["-Dcalloc=canvas_calloc", "-Dfree=canvas_free", "-c", canvas, "-o", canvas_object])
    run(flags + [TEST, canvas_object, "-o", binary, "-lEGL", library, "-lm"] +
        ["-Wl,--wrap=" + name for name in WRAPPED])
    return binary


def execute(binary):
    """Runs the test. The leaks of the driver are not checked, the test counts those of the canvas."""
    environment = dict(os.environ, MESA_SHADER_CACHE_DISABLE="true")
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(binary)], capture_output=True, text=True, env=environment, timeout=120)


class Checkout:
    """The canvas files of the Vioarr checkout, as they were when the runner started."""

    def __init__(self, engine):
        self.engine = engine
        self.content = {name: (engine / name).read_bytes() for name in SOURCES}

    def require_unchanged(self):
        for name, content in self.content.items():
            if (self.engine / name).read_bytes() != content:
                sys.exit("%s changed while the test ran. Start it again." % (self.engine / name))


def check_mutation(checkout, mutation, kinds, generated, directory):
    """Puts one fault into a copy of the canvas. Every given GL kind must reject it."""
    name, changed_file, before, after, expected = mutation
    checkout.require_unchanged()
    copy = directory / "mutant"
    copy.mkdir(exist_ok=True)
    for source, content in checkout.content.items():
        text = content.decode()
        if source == changed_file:
            if text.count(before) != 1:
                sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), source))
            text = text.replace(before, after)
        (copy / source).write_text(text)
    for kind in kinds:
        result = execute(build(kind, copy, copy / CANVAS, generated, directory))
        if result.returncode == 0 or "FAIL %s:" % expected not in result.stdout:
            sys.exit("Mutation was not detected: %s (%s), expected a failure of %s\n%s%s" %
                     (name, kind[0], expected, result.stdout, result.stderr))
    print("Rejected mutation: %s (%s)" % (name, expected), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    engine = args.vioarr.resolve() / "core/engine"
    if not (engine / CANVAS).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (engine / CANVAS))
    checkout = Checkout(engine)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-renderer-") as name:
        directory = Path(name)
        generated = directory / "generated"
        generated.mkdir()
        contract.generate(args.vioarr.resolve(), generated)
        shutil.copytree(args.vioarr.resolve() / "core/host", generated / "host")

        for kind in KINDS:
            result = execute(build(kind, engine, engine / CANVAS, generated, directory))
            print("%s: %s" % (kind[0], result.stdout.strip()), flush=True)
            if result.returncode != 0:
                sys.exit("%s failed with status %d\n%s" % (kind[0], result.returncode, result.stderr))
        checkout.require_unchanged()

        if args.mutation_check:
            for mutation in MUTATIONS:
                check_mutation(checkout, mutation, KINDS, generated, directory)
            for kind, mutation in KIND_MUTATIONS:
                check_mutation(checkout, mutation, (kind,), generated, directory)
            checkout.require_unchanged()
            print("%d mutations rejected" % (len(MUTATIONS) + len(KIND_MUTATIONS)))


if __name__ == "__main__":
    main()
