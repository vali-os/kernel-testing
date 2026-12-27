"""Host test of the GLES compose test program (testing/target/glescompose).

It has two parts:

1. testing/glescompose_logic_test.c checks the scenes and the numbers
   (scene.c and measure.c) without GL.
2. The whole program runs on the EGL and OpenGL ES libraries of the host, for
   example Mesa's software renderer, with the canvas of the Vioarr checkout.
   testing/gleswindow_real_gl.c gives it a pbuffer in place of the window, and
   testing/glescompose_host.c stands in for the shared memory and the jobs of
   Vali. That file also compares the last picture of each scene with one it
   puts together itself. One run must pass. Each further run has one fault, and
   must end with the summary line that names it.

The clock of the program is a model as well. Its time only moves by the costs in
MODEL below, so the times in the log are known in advance and are compared
exactly. No check reads the clock of the host, so a busy host gives the same
result. The time limits of the runner only end a run that hangs. They stop the
whole test and never count as a found fault.

The host runs say nothing about the speed of a board, and the program is built
with fewer frames for them.

--mutation-check puts one fault at a time into a copy of the program and checks
that the test fails. The tree and the Vioarr checkout are only read. The runner
stops when a file of the canvas changes while it runs.

--pictures names a directory that gets the last picture of each scene as a PPM
image.

Example:

    python3 testing/glescompose_test.py --mutation-check
"""
import argparse
import ctypes.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import glescompose_build

TESTING = Path(__file__).resolve().parent
ROOT = TESTING.parent
PROGRAM_DIR = glescompose_build.PROGRAM_DIR
SCENES = ('idle', 'desktop', 'terminal', 'part', 'full', 'moving', 'many')

# The frames of the host build. 21 frames and 3 uploads are enough that the scene
# "part" goes past its last line.
SCENE_FRAMES = 21
UPLOAD_SAMPLES = 3

FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fms-extensions',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-idirafter', str(ROOT / 'librt/libos/include'), '-idirafter', str(ROOT / 'librt/libc/include')]

# The calls that gleswindow_real_gl.c and glescompose_host.c put themselves in front of.
WRAPPED = ('eglGetDisplay', 'eglQueryString', 'eglChooseConfig', 'eglCreateWindowSurface', 'eglSwapBuffers',
           'eglGetProcAddress', 'eglInitialize', 'eglQuerySurface', 'glFinish', 'vioarr_canvas_create',
           'vioarr_canvas_end_frame', 'vioarr_texture_create', 'vioarr_texture_destroy', 'vioarr_texture_update')

SCENE_LINE = re.compile(r'notice: glescompose: \w+: \d+ frames, ')

# The costs of the model, in microseconds. All are whole milliseconds. The second
# job sleeps for one, so its sleeps end together with each swap and its longest gap
# is just the time that the unit is held between two swaps.
MODEL = {
    'DRAW': 1000,         # the drawing of a frame
    'SWAP': 16000,        # the wait in a swap
    'SLOW': 10000,        # what one swap of the measured frames takes longer
    'UNMEASURED': 50000,  # what the swaps of the frames that are not measured take longer
    'FINISH': 3000,       # a glFinish
    'HOLD': 200000,       # how long the unit is held in the run with the fault "hold"
}

# The height of the upload of a scene. The cost of an upload depends on it.
UPLOAD_HEIGHTS = {'terminal': 400, 'part': 20, 'full': 1080}

# A frame is late after one and a half refreshes at 60 Hz.
LATE_AFTER_US = 25000

# The longest time that a compiler or a test may take. It is far above what they need.
HANG_SECONDS = 1200


def upload_us(height):
    """The cost of an upload. MODEL_UPLOAD_US of the host build is the same."""
    return 1000 * (1 + height // 100)


def summary(step, reason):
    return re.compile(rf'error: glescompose: FAIL at {step}: {reason}$')


# The fault of a run, the scene it happens in, and the last line. None is a pass.
FAULTS = (
    ('late-driver', None, None),
    ('sleep', None, None),
    ('hold', 'moving', None),
    ('busy-swap', 'idle', None),
    ('no-driver', None, summary('display', r'eglInitialize failed, EGL error 0x[0-9a-f]{4}')),
    ('small-window', None, summary('window', r'the window is only 640x480, the scenes need 720x480')),
    ('canvas', None, summary('canvas', r'a program did not compile or link, .*')),
    ('memory', None, summary('surfaces', r'960000 bytes of shared memory for surface 5: \d+')),
    ('texture', None, summary('surfaces', r'the canvas made no texture for surface 3 of 600x400')),
    ('first-upload', None, summary('surfaces', r'the first upload of surface 1 failed')),
    ('job', None, summary('second job', r'the job could not be queued: \d+')),
    ('gl-error', 'idle', summary('idle', r'the canvas reported a GL error in frame 0')),
    ('gl-error', 'many', summary('many', r'the canvas reported a GL error in frame 0')),
    ('swap', 'desktop', summary('desktop', r'eglSwapBuffers failed, EGL error 0x3001')),
    ('upload', 'part', summary('part', r'the canvas reported an error for the first upload')),
    ('clock', 'full', summary('full', r'the measurement of the second job did not start: \d+')),
    ('release', None, summary('release', r'the shared memory of surface 0 was not released: \d+')),
)


def mutation(name, file, before, after):
    """A fault in the program: the file, its text (found exactly once), and the new text."""
    return name, file, before, after


# Faults that the logic test must find.
LOGIC_MUTATIONS = (
    mutation('a scene is missing its uploads', 'scene.c',
             'GlesComposeLayoutDesktop, GlesComposeUploadLine, ', 'GlesComposeLayoutDesktop, GlesComposeUploadNone, '),
    mutation('the desktop has no cursor', 'scene.c', 'return GLES_COMPOSE_DESKTOP_WINDOWS + 1U;',
             'return GLES_COMPOSE_DESKTOP_WINDOWS;'),
    mutation('desktop windows without a shadow', 'scene.c', '.HasShadow = true', '.HasShadow = false'),
    mutation('desktop windows do not overlap on a large screen', 'scene.c', '#define __DESKTOP_MAX_STEP_X 300',
             '#define __DESKTOP_MAX_STEP_X 3000'),
    mutation('no room for the desktop margin', 'scene.c',
             'screenWidth - GLES_COMPOSE_WINDOW_WIDTH - __DESKTOP_MARGIN', 'screenWidth - GLES_COMPOSE_WINDOW_WIDTH'),
    mutation('the window on top does not move', 'scene.c', 'top->X = __Bounce(frame * __WINDOW_STEP_X',
             'top->X = __Bounce(0 * __WINDOW_STEP_X'),
    mutation('the cursor does not move', 'scene.c', '#define __CURSOR_STEP_X 7U\n#define __CURSOR_STEP_Y 5U',
             '#define __CURSOR_STEP_X 0U\n#define __CURSOR_STEP_Y 0U'),
    mutation('a moving surface leaves the screen', 'scene.c', 'place <= range ? place : 2 * range - place', 'place'),
    mutation('windows move in a scene that stands still', 'scene.c',
             'if (scene->Motion == GlesComposeMotionWindowAndCursor)', 'if (scene->Motion >= GlesComposeMotionNone)'),
    mutation('the grid does not overlap by half', 'scene.c', 'stepX = GLES_COMPOSE_WINDOW_WIDTH / 2',
             'stepX = GLES_COMPOSE_WINDOW_WIDTH / 3'),
    mutation('the grid is not centred', 'scene.c', 'top = (screenHeight - stepY * (int)(__GRID_ROWS + 1U)) / 2',
             'top = 0 * screenHeight'),
    mutation('the background is smaller than the screen', 'scene.c', '        shape.Height = screenHeight;\n',
             '        shape.Height = screenHeight - 1;\n'),
    mutation('no window is translucent', 'scene.c', 'surface == GLES_COMPOSE_TRANSLUCENT || surface == GLES_COMPOSE_C',
             'surface == GLES_COMPOSE_C'),
    mutation('the translucent window has opaque pixels', 'scene.c',
             'surface == GLES_COMPOSE_TRANSLUCENT ? __TRANSLUCENT : __OPAQUE', '__OPAQUE'),
    mutation('the two pictures are the same', 'scene.c', 'return picture == 0 ? pixel :',
             'return picture <= 1U ? pixel :'),
    mutation('the first upload brings no new pixels', 'scene.c',
             '                .Picture = (frame + 1U) % 2U,\n                .Width = GLES_COMPOSE_WINDOW_WIDTH',
             '                .Picture = frame % 2U,\n                .Width = GLES_COMPOSE_WINDOW_WIDTH'),
    mutation('every line comes from one picture', 'scene.c', '(frame / lines + 1U) % 2U', '1U'),
    mutation('the line does not move', 'scene.c', '(int)(frame % lines) * GLES_COMPOSE_LINE_HEIGHT', '0'),
    mutation('the line leaves the window', 'scene.c', '(int)(frame % lines) *', '(int)(frame % (lines + 1U)) *'),
    mutation('the full scene uploads a window', 'scene.c',
             '                .Surface = GLES_COMPOSE_BACKGROUND,\n                .Picture',
             '                .Surface = GLES_COMPOSE_TOP,\n                .Picture'),
    mutation('the longest time is the last one', 'measure.c', 'if (time > times->Longest)', 'if (time != 0)'),
    mutation('the average is not rounded', 'measure.c', '(times->Total + times->Count / 2U)', '(times->Total)'),
    mutation('an average without times', 'measure.c', '    if (times->Count == 0) {\n        return 0;\n    }\n', ''),
    mutation('late after one refresh', 'measure.c', '__REFRESH_SCALE * 3U / (2U *', '__REFRESH_SCALE * 2U / (2U *'),
    mutation('a frame at the limit is late', 'measure.c', 'if (time > frames->LateAfter)',
             'if (time >= frames->LateAfter)'),
    mutation('frames are measured from the start', 'measure.c', '    frames->LastSwap = now;\n', ''),
    mutation('the time after the last wake-up is lost', 'measure.c',
             '    GlesComposeGapWake(gap, now);\n    gap->State',
             '    (void)now;\n    gap->State'),
    mutation('the gap of the scene before is kept', 'measure.c', '    gap->Longest = 0;\n', ''),
    mutation('the gap counts from the last scene', 'measure.c', '    gap->State = GlesComposeGapMeasuring;\n'
             '    gap->LastWake = now;\n', '    gap->State = GlesComposeGapMeasuring;\n    (void)now;\n'),
    mutation('a wake-up counts while nothing is measured', 'measure.c',
             '    if (gap->State != GlesComposeGapMeasuring) {\n        return;\n    }\n    if (time', '    if (time'),
    mutation('a job that ended is measured again', 'measure.c',
             '    if (gap->State == GlesComposeGapBroken) {\n        return;\n    }\n', ''),
    mutation('a gap is given twice', 'measure.c', '    gap->State = GlesComposeGapIdle;\n', ''),
)

# Faults that the runs of the whole program must find.
PROGRAM_MUTATIONS = (
    mutation('glFinish while frames are timed', 'glescompose.c',
             '        GlesComposeFramesAdd(&numbers->Frames, now);\n',
             '        GlesComposeFramesAdd(&numbers->Frames, now);\n        glFinish();\n'),
    mutation('the GPU is not idle before an upload', 'glescompose.c', '        glFinish();\n        if (!__Now(result, '
             'scene->Name, &started)', '        if (!__Now(result, scene->Name, &started)'),
    mutation('no glFinish after an upload', 'glescompose.c', '        glFinish();\n        if (!__Now(result, '
             'scene->Name, &finished)', '        if (!__Now(result, scene->Name, &finished)'),
    mutation('no upload in the timed frames', 'glescompose.c',
             'if (!__Upload(test, result, scene, __WARM_UP_FRAMES + i) ||\n            ', 'if ('),
    mutation('an upload repeats the pixels that are shown', 'glescompose.c',
             '!__Upload(test, result, scene, frame) ||\n            !__Now(result, scene->Name, &returned)',
             '!__Upload(test, result, scene, 0) ||\n            !__Now(result, scene->Name, &returned)'),
    mutation('the scene starts with the wrong picture', 'glescompose.c',
             '        .Surface = upload.Surface,\n        .Width', '        .Surface = upload.Surface,\n'
             '        .Picture = 1U,\n        .Width'),
    mutation('a GL error does not fail the scene', 'glescompose.c',
             'if (vioarr_canvas_end_frame(test->Canvas) != 0) {', 'if (vioarr_canvas_end_frame(test->Canvas) > 0) {'),
    mutation('a failed upload does not fail the scene', 'glescompose.c',
             'if (GlesComposeSurfaceUpload(surface, &upload) != 0) {',
             'if (GlesComposeSurfaceUpload(surface, &upload) > 0) {'),
    mutation('no shadow', 'glescompose.c',
             '            vioarr_canvas_draw_shadow(test->Canvas, &target, &shadow, __SHADOW_RADIUS);\n',
             '            if (shadow.width == 0) {\n                vioarr_canvas_draw_shadow(test->Canvas, &target, '
             '&shadow, 0.0f);\n            }\n'),
    mutation('the shadow lies far from the window', 'glescompose.c',
             'vioarr_canvas_draw_shadow(test->Canvas, &target, &shadow, __SHADOW_RADIUS);',
             'target.x -= 60;\n            shadow.x -= 60;\n            vioarr_canvas_draw_shadow(test->Canvas, '
             '&target, &shadow, 0.0f);\n            target.x += 60;'),
    mutation('windows drawn in the wrong order', 'glescompose.c', 'for (i = 0; i < count; i++) {',
             'for (i = count; i-- > 0;) {'),
    mutation('the wait for the frame before counts as upload', 'glescompose.c',
             '        glFinish();\n        if (!__Now(result, scene->Name, &started) ||',
             '        if (!__Now(result, scene->Name, &started)) {\n            return false;\n        }\n'
             '        glFinish();\n        if ('),
    mutation('the upload time holds the glFinish', 'glescompose.c', '&numbers->Upload, returned - started',
             '&numbers->Upload, finished - started'),
    mutation('the finished time leaves out the upload', 'glescompose.c', '&numbers->Finished, finished - started',
             '&numbers->Finished, finished - returned'),
    mutation('the frames before the measurement count', 'glescompose.c', 'test->RefreshMillihertz, now);',
             'test->RefreshMillihertz, now - 1000U);'),
    mutation('the rate without a display service is not 60 Hz', 'glescompose.c',
             '#define __DEFAULT_REFRESH_MILLIHERTZ 60000U', '#define __DEFAULT_REFRESH_MILLIHERTZ 30000U'),
    mutation('the second job sleeps too long', 'wake_job.c', '#define __SLEEP_US 1000U', '#define __SLEEP_US 9000U'),
    mutation('the second job is not ended', 'wake_job.c', 'if (usched_job_cancel(g_job) != 0) {', 'if (false) {'),
    mutation('every surface shows one texture', 'glescompose.c', 'test->Surfaces[items[i].Surface].Texture',
             'test->Surfaces[GLES_COMPOSE_WINDOW].Texture'),
    mutation('a scene is left out', 'glescompose.c', 'for (i = 0; i < GLES_COMPOSE_SCENES; i++)',
             'for (i = 0; i < GLES_COMPOSE_SCENES - 1U; i++)'),
    mutation('the test goes on after a failed scene', 'glescompose.c',
             '&g_glesComposeScenes[i])) {\n            return;', '&g_glesComposeScenes[i])) {\n            continue;'),
    mutation('the last failure is kept', 'glescompose.c',
             '    if (result->Verdict == GlesComposeFailed) {\n        return;\n    }\n', ''),
    mutation('nothing is released', 'glescompose.c',
             '        GlesComposeSurfacesDestroy(test->Canvas, test->Surfaces, result);\n', ''),
    mutation('the second job is not measured', 'glescompose.c', 'numbers->WakeStatus = GlesComposeWakeLongest(&numbers'
             '->WakeLongest);', 'numbers->WakeStatus = OS_EOK;'),
    mutation('the uploads are not in the line', 'glescompose.c', 'if (numbers->Upload.Count != 0) {',
             'if (numbers->Upload.Count == 1000U) {'),
    mutation('the second job does not note its wake-ups', 'wake_job.c',
             '            GlesComposeGapWake(&g_gap, now);\n', ''),
    mutation('the end of the second job is not noted', 'wake_job.c', '    GlesComposeGapBreak(&g_gap);\n', ''),
    mutation('the alpha of the translucent window is lost', 'surfaces.c',
             'surface->Shape.HasAlpha ? WM_PIXEL_FORMAT_A8R8G8B8 :', 'surface->Shape.HasAlpha ? '
             'WM_PIXEL_FORMAT_X8R8G8B8 :'),
    mutation('red and blue exchanged', 'surfaces.c', ': WM_PIXEL_FORMAT_X8R8G8B8;', ': WM_PIXEL_FORMAT_X8B8G8R8;'),
    mutation('memory for one picture only', 'surfaces.c', '(&surface->Shape) * surface->Shape.Pictures',
             '(&surface->Shape)'),
    mutation('a failed first upload is ignored', 'surfaces.c', 'if (GlesComposeSurfaceUpload(surface, &whole) != 0) {',
             'if (GlesComposeSurfaceUpload(surface, &whole) > 0) {'),
    mutation('the shared memory is kept', 'surfaces.c', 'status = SHMRelease(&surfaces[i].Memory);',
             'status = OS_EOK;'),
    mutation('a failed release is ignored', 'surfaces.c',
             'status = SHMRelease(&surfaces[i].Memory);\n        if (status != OS_EOK) {',
             'status = SHMRelease(&surfaces[i].Memory);\n        if (false) {'),
    mutation('a failed swap is ignored', 'window.c', 'if (!eglSwapBuffers(window->Display, window->Surface)) {',
             'if (eglSwapBuffers(window->Display, window->Surface) == 7U) {'),
    mutation('the driver gets one try', 'window.c', '#define __START_TRIES 5U', '#define __START_TRIES 1U'),
    mutation('a small window is accepted', 'window.c', 'if (width < GLES_COMPOSE_MIN_WIDTH ||',
             'if (width < 0 ||'),
)


class Failure(Exception):
    """What a test run did wrong."""


def run_test(command, **options):
    """Runs a test program. A program that hangs, or that something other than its own checks
    ended, for example the memory limit of the runner, says nothing about the code under
    test. It stops the runner, so it never counts as a found fault."""
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=HANG_SECONDS, **options)
    except subprocess.TimeoutExpired as error:
        raise SystemExit(f'{Path(command[0]).name} did not end within {HANG_SECONDS} seconds') from error
    if result.returncode < 0:
        raise SystemExit(f'signal {-result.returncode} ended {Path(command[0]).name}:\n{result.stdout[-2000:]}'
                         f'{result.stderr[-2000:]}')
    return result


class Host:
    """Builds the tests from the program in a directory and runs them."""

    def __init__(self, canvas, protocol, work):
        self.canvas = canvas
        self.protocol = protocol
        self.work = work

    def compile(self, command, output):
        result = subprocess.run([os.environ.get('CC', 'clang')] + command + ['-o', str(output)], capture_output=True,
                                text=True, timeout=HANG_SECONDS)
        if result.returncode != 0:
            raise SystemExit(f'building {output.name} failed:\n{result.stderr}')

    def run_logic(self, program):
        """Runs the logic test. Raises Failure when it does not pass."""
        binary = self.work / 'glescompose-logic'
        self.compile(FLAGS + ['-I' + str(program), str(TESTING / 'glescompose_logic_test.c'),
                              str(program / 'scene.c'), str(program / 'measure.c')], binary)
        result = run_test([str(binary)])
        if result.returncode != 0:
            raise Failure(result.stdout + result.stderr)
        return result.stdout.strip()

    def build_program(self, program):
        """Builds the whole program for the host."""
        binary = self.work / 'glescompose-host'
        canvas = self.work / 'canvas.o'
        flags = FLAGS + [f'-DGLES_COMPOSE_SCENE_FRAMES={SCENE_FRAMES}U',
                         f'-DGLES_COMPOSE_UPLOAD_SAMPLES={UPLOAD_SAMPLES}U', '-D_GNU_SOURCE',
                         '-DMODEL_UPLOAD_US(height)=(1000U*(1U+(uint64_t)(height)/100U))',
                         *(f'-DMODEL_{name}_US={value}U' for name, value in MODEL.items()),
                         '-I' + str(ROOT / 'librt/mesa/include'), '-I' + str(program),
                         '-I' + str(self.canvas.include_dir()), '-I' + str(self.protocol),
                         '-I' + str(ROOT / 'librt/libgracht/include')]
        if not canvas.exists():
            self.compile(flags + list(glescompose_build.CANVAS_FLAGS) + ['-c', str(self.canvas.source())], canvas)
        sources = [str(program / path.name) for path in glescompose_build.SOURCES] + [str(program / 'main_host.c')]
        self.compile(flags + sources + [str(TESTING / 'glescompose_host.c'), str(TESTING / 'gleswindow_real_gl.c'),
                                        str(canvas)] + [f'-Wl,--wrap={name}' for name in WRAPPED] +
                     ['-lEGL', '-lGLESv2', '-pthread'], binary)
        return binary

    def run_program(self, binary, fault=None, scene=None, pictures=None):
        """Runs the program with a fault. Returns its status and its lines."""
        environment = {name: value for name, value in os.environ.items() if name != 'EGL_PLATFORM'}
        environment.update({'MESA_SHADER_CACHE_DISABLE': 'true', 'LIBGL_ALWAYS_SOFTWARE': 'true'})
        # The driver of the host keeps memory until the end. The stand-ins count that of the program.
        environment['ASAN_OPTIONS'] = 'detect_leaks=0'
        for name, value in (('GLESCOMPOSE_FAULT', fault), ('GLESCOMPOSE_FAULT_SCENE', scene),
                            ('GLESCOMPOSE_PICTURES', pictures)):
            if value is not None:
                environment[name] = str(value)
        result = run_test([str(binary)], env=environment)
        lines = result.stdout.splitlines()
        problems = [line for line in lines if line.startswith('host: ')]
        if problems or result.returncode not in (0, 1):
            raise Failure(f'the run with the fault {fault} ended with {result.returncode}:\n' +
                          '\n'.join(problems) + result.stderr[-3000:])
        return result.returncode, lines

    def check_run(self, binary, fault, scene, expected, pictures=None):
        """Checks one run: its last line, and for a pass the line of every scene."""
        status, lines = self.run_program(binary, fault, scene, pictures)
        if expected is not None:
            if status != 1 or not expected.match(lines[-1]):
                raise Failure(f'the run with the fault {fault} {scene or ""} ended with "{lines[-1]}"')
            return lines
        if status != 0 or lines[-1] != 'notice: glescompose: PASS':
            raise Failure(f'the run with the fault {fault} did not pass:\n' + '\n'.join(lines[-5:]))
        check_scene_lines(lines, fault, scene)
        return lines


def expected_scene_line(name, fault, fault_scene):
    """The line of a scene, from the costs of the model."""
    upload = upload_us(UPLOAD_HEIGHTS[name]) if name in UPLOAD_HEIGHTS else 0
    held = MODEL['DRAW'] + upload
    frames = [held + MODEL['SWAP']] * SCENE_FRAMES
    frames[3] += MODEL['SLOW']
    gap = held
    if fault == 'hold' and name == fault_scene:
        frames[0] += MODEL['HOLD']
        gap += MODEL['HOLD']
    if fault == 'busy-swap' and name == fault_scene:
        # The second job never runs, so the gap is the whole measurement.
        gap = sum(frames)
    average = (sum(frames) + SCENE_FRAMES // 2) // SCENE_FRAMES
    late = sum(time > LATE_AFTER_US for time in frames)
    gap_text = 'not known (N)' if fault == 'sleep' else f'{gap} us'
    line = (f'notice: glescompose: {name}: {SCENE_FRAMES} frames, average {average} us, longest {max(frames)} us, '
            f'{late} late, job gap {gap_text}')
    if upload:
        finished = upload + MODEL['FINISH']
        line += f', upload average {upload} us, longest {upload} us, finished {finished} us, longest {finished} us'
    return line


def check_scene_lines(lines, fault, fault_scene):
    """Compares the lines of the scenes in a run that passed, number by number."""
    drawn = [re.sub(r'not known \(\d+\)', 'not known (N)', line) for line in lines if SCENE_LINE.match(line)]
    expected = [expected_scene_line(name, fault, fault_scene) for name in SCENES]
    if drawn != expected:
        raise Failure('the lines of the scenes are wrong:\n' + '\n'.join(drawn) + '\nexpected:\n' +
                      '\n'.join(expected))


def run_all(host, program, pictures=None, log=lambda text: None):
    """Runs the program without a fault and with each one."""
    binary = host.build_program(program)
    for line in host.check_run(binary, None, None, None, pictures):
        log(line)
    for fault, scene, expected in FAULTS:
        lines = host.check_run(binary, fault, scene, expected)
        log(f'fault {fault}{" in " + scene if scene else ""}: ok, {lines[-1]}')


def check_mutations(host, mutations, run):
    """Every mutation must make run fail."""
    copy = host.work / 'program'
    for name, file, before, after in mutations:
        host.canvas.require_unchanged()
        shutil.rmtree(copy, ignore_errors=True)
        shutil.copytree(PROGRAM_DIR, copy)
        text = (copy / file).read_text()
        if text.count(before) != 1:
            raise SystemExit(f'mutation "{name}": its text is {text.count(before)} times in {file}')
        (copy / file).write_text(text.replace(before, after))
        try:
            run(copy)
        except Failure:
            print(f'Rejected mutation: {name}', flush=True)
            continue
        raise SystemExit(f'Mutation was not detected: {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--vioarr', type=Path, default=glescompose_build.DEFAULT_VIOARR,
                        help='The Vioarr checkout. Default: the directory next to this repository')
    parser.add_argument('--pictures', type=Path, help='Directory for the last picture of each scene, as PPM images')
    parser.add_argument('--work', type=Path, help='Directory for the temporary build directory')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    has_gl = ctypes.util.find_library('EGL') is not None and ctypes.util.find_library('GLESv2') is not None
    canvas = glescompose_build.Canvas(args.vioarr)
    if args.pictures is not None:
        args.pictures.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='glescompose-test-', dir=args.work) as directory:
        host = Host(canvas, Path(directory) / 'protocol', Path(directory))
        canvas.generate_protocol(host.protocol)
        try:
            print(host.run_logic(PROGRAM_DIR))
            if has_gl:
                run_all(host, PROGRAM_DIR, args.pictures, lambda text: print(text, flush=True))
        except Failure as failure:
            raise SystemExit(f'glescompose on the host failed: {failure}') from failure
        if args.mutation_check:
            check_mutations(host, LOGIC_MUTATIONS, host.run_logic)
            if has_gl:
                check_mutations(host, PROGRAM_MUTATIONS, lambda copy: run_all(host, copy))
    canvas.require_unchanged()
    if not has_gl:
        print('glescompose on the host: the program was not run, the host has no libEGL or no libGLESv2')
        return
    if args.mutation_check:
        print(f'{len(LOGIC_MUTATIONS) + len(PROGRAM_MUTATIONS)} mutations rejected')
    print('glescompose on the host: ok')


if __name__ == '__main__':
    main()
