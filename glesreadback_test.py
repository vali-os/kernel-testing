"""Host test of the GLES read-back test program (testing/target/glesreadback).

The program's own sources are compiled for Linux and run in two ways:

1. Against a stand-in for EGL and GLES 2 (testing/glesreadback_fake_gl.c),
   which needs no Mesa build. It checks the flow of the program:
   - a pass, with the pixels the stand-in draws from the program's own
     vertices and colours, and the picture of the V3D board test's README;
   - a failure of every step, one run each: the failure line, the summary
     line naming the step, that no step after it ran, and that the release
     undid exactly what was created (eglTerminate only after eglInitialize,
     the GL objects and eglDestroyContext only with a context);
   - the check on made up pixels: zeros, pixels glReadPixels did not write,
     red and blue swapped, the triangle moved, the rows upside down, and
     wrong pixels near the edges, which the check leaves out.
2. With --mesa-build, against a native Mesa build with the V3D driver and
   Mesa's drm-shim (BUILDING.md, "Mesa on the host"). The program is built
   with testing/glesreadback_build.py and runs on Mesa's V3D driver:
   - on the noop V3D device of the drm-shim (no GPU): every step up to the
     read-back passes, glReadPixels writes every pixel and they are all
     0x00000000 (the noop device drops the job and its buffers stay zero),
     so the program ends with FAIL at compare and a picture of '?'.
   - without the drm-shim and with the V3D driver forced: the V3D driver
     cannot open the device, and the program ends with FAIL at initialize.

Every run also checks that each line is at most 255 bytes, the most the
Vali system log keeps, and that the summary is the last line.

Example:

    python3 testing/glesreadback_test.py --mesa-build build/v3d-work/mesa-host
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import glesreadback_build

ROOT = Path(__file__).resolve().parents[1]
FAKE = Path(__file__).resolve().parent / 'glesreadback_fake_gl.c'

PREFIX = 'gles-readback'
LINE_BYTES = 255
CHECKED_PIXELS = 230

# The picture of a pass, as the V3D board test's README shows it.
PICTURE = ['................'] * 5 + ['.......##.......'] * 2 + ['......####......'] * 2 + \
          ['.....######.....'] * 2 + ['....########....'] + ['................'] * 4

# The steps in order, as the program names them.
STEPS = ('display', 'initialize', 'bind-api', 'choose-config', 'create-context', 'make-current', 'renderer',
         'create-target', 'create-vertices', 'build-program', 'draw', 'finish', 'read-back', 'compare')

# A failing call of the stand-in, and the step that must fail.
FAILURES = (
    ('eglGetPlatformDisplay', 'display'),
    ('eglInitialize', 'initialize'),
    ('eglBindAPI', 'bind-api'),
    ('eglChooseConfig', 'choose-config'),
    ('eglChooseConfig-none', 'choose-config'),
    ('eglCreateContext', 'create-context'),
    ('eglMakeCurrent', 'make-current'),
    ('glGetString', 'renderer'),
    ('glTexImage2D', 'create-target'),
    ('glCheckFramebufferStatus', 'create-target'),
    ('glBufferData', 'create-vertices'),
    ('glCreateShader', 'build-program'),
    ('glCompileShader-status', 'build-program'),
    ('glCreateProgram', 'build-program'),
    ('glLinkProgram-status', 'build-program'),
    ('glGetUniformLocation', 'draw'),
    ('glDrawArrays', 'draw'),
    ('glFinish', 'finish'),
    ('glReadPixels', 'read-back'),
    ('glDeleteTextures', 'release'),
    ('eglMakeCurrent-none', 'release'),
    ('eglDestroyContext', 'release'),
    ('eglTerminate', 'release'),
)

STEP_LINE = re.compile(rf'^{PREFIX}: ([a-z-]+): ')
SUMMARY = re.compile(rf'^{PREFIX}: (PASS|FAIL at ([a-z-]+): (.*))$')


class Run:
    """One run of the program: its lines without the level, the calls the
    stand-in saw, and the exit code."""

    def __init__(self, result):
        self.code = result.returncode
        self.levels = []
        self.lines = []
        for raw in result.stdout.splitlines():
            level, _, line = raw.partition(': ')
            self.levels.append(level)
            self.lines.append(line)
        self.calls = [line[len('fake: '):] for line in result.stderr.splitlines() if line.startswith('fake: ')]
        self.stderr = result.stderr

    def steps_ok(self):
        """The steps that logged an ok line, in order."""
        found = []
        for line in self.lines:
            match = STEP_LINE.match(line)
            if match and line[match.end():].startswith('ok') and match[1] not in found:
                found.append(match[1])
        return found

    def picture(self):
        return [line[len(f'{PREFIX}: picture: '):] for line in self.lines if line.startswith(f'{PREFIX}: picture: ')]


def check(condition, name, message, run=None):
    if not condition:
        details = '\n'.join(run.lines) if run is not None else ''
        raise SystemExit(f'{name}: {message}\n{details}')


def check_common(run, name):
    """What every run must show: short lines, and the summary last."""
    check(run.lines, name, 'no lines', run)
    for line in run.lines:
        check(len(line.encode()) <= LINE_BYTES, name, f'line longer than {LINE_BYTES} bytes: {line}', run)
        check(line.startswith(f'{PREFIX}: '), name, f'line without the prefix: {line}', run)
    check(run.lines[0] == f'{PREFIX}: started, surfaceless EGL and GLES 2, a 64x64 RGBA8 target', name,
          'the first line is not the start line', run)
    summaries = [line for line in run.lines if SUMMARY.match(line)]
    check(len(summaries) == 1 and summaries[0] == run.lines[-1], name, 'the summary is not the only last line', run)
    check(run.lines[-2] == f'{PREFIX}: release: done', name, 'the release did not run before the summary', run)
    match = SUMMARY.match(run.lines[-1])
    check((run.code == 0) == (match[1] == 'PASS'), name, f'exit code {run.code} does not fit the summary', run)
    return match


def run_program(program, environment):
    return Run(subprocess.run([str(program)], env=environment, capture_output=True, text=True, timeout=120))


#############################################################################
# The stand-in.

def build_fake(work):
    """The program's sources with the Linux entry and the stand-in."""
    program = work / 'glesreadback-fake'
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-I' + str(ROOT / 'librt/mesa/include'),
             '-I' + str(glesreadback_build.PROGRAM_DIR), '-I' + str(glesreadback_build.V3D_TEST_DIR),
             '-D_POSIX_C_SOURCE=200809L', '-idirafter', str(ROOT / 'librt/libos/include'),
             '-idirafter', str(ROOT / 'librt/libc/include')]
    sources = list(glesreadback_build.COMMON_SOURCES) + [glesreadback_build.ENTRY_SOURCES['linux'], FAKE]
    result = subprocess.run(['cc'] + flags + [str(source) for source in sources] + ['-lm', '-o', str(program)],
                            capture_output=True, text=True, timeout=300)
    if result.returncode != 0:
        raise SystemExit('building the program with the stand-in failed:\n' + result.stderr)
    return program


def fake_environment(fail=None, pixels=None):
    environment = {'PATH': os.environ.get('PATH', '/usr/bin:/bin')}
    if fail is not None:
        environment['GLES_FAKE_FAIL'] = fail
    if pixels is not None:
        environment['GLES_FAKE_PIXELS'] = pixels
    return environment


def test_pass(program):
    run = run_program(program, fake_environment())
    match = check_common(run, 'pass')
    check(match[1] == 'PASS', 'pass', 'the program did not pass', run)
    check(run.steps_ok() == list(STEPS), 'pass', f'steps {run.steps_ok()} are not all steps', run)
    check(run.picture() == PICTURE, 'pass', 'the picture is not the one of the README', run)
    counts = [line for line in run.lines if line.startswith(f'{PREFIX}: compare: ok, ')]
    numbers = [int(value) for value in re.findall(r'(\d+) (?:pixels inside|outside)', counts[0])]
    check(sum(numbers) == CHECKED_PIXELS, 'pass', f'the check counted {numbers}, not {CHECKED_PIXELS} pixels', run)
    check(run.calls[-1] == 'eglTerminate', 'pass', 'eglTerminate is not the last call', run)
    check(all(level == 'notice' for level in run.levels), 'pass', 'a pass logged a warning or an error', run)
    print('pass: ok')


def test_failure(program, call, step):
    name = f'fail {call}'
    run = run_program(program, fake_environment(fail=call))
    match = check_common(run, name)
    check(match[1] != 'PASS' and match[2] == step, name, f'the summary does not name {step}', run)
    check(f'{PREFIX}: {step}: {match[3]}' in run.lines, name, 'the failure line does not match the summary', run)
    check(run.levels[-1] == 'error', name, 'the summary is not an error line', run)

    # No step after the failed one ran. A failed release comes after all of them.
    if step != 'release':
        later = STEPS[STEPS.index(step) + 1:]
        check(not set(run.steps_ok()) & set(later), name, f'steps after {step} ran', run)

    # The release undid what was created and nothing else.
    initialized = STEPS.index(step) > STEPS.index('initialize') if step in STEPS else True
    has_context = STEPS.index(step) > STEPS.index('create-context') if step in STEPS else True
    check(('eglTerminate' in run.calls) == initialized, name, 'eglTerminate does not follow eglInitialize', run)
    check(('eglDestroyContext' in run.calls) == has_context, name, 'eglDestroyContext does not follow the context',
          run)
    # The first GL object is the texture of create-target.
    has_objects = STEPS.index(step) >= STEPS.index('create-target') if step in STEPS else True
    deleted = [call for call in run.calls if call.startswith('glDelete')]
    check(bool(deleted) == has_objects, name, 'GL objects were deleted that were not created, or not at all', run)
    if call.endswith('-status'):
        logs = [line for line in run.lines if ' log: ' in line]
        check(len(logs) == 3, name, 'the three lines of the compiler log were not logged', run)
    print(f'{name}: ok, FAIL at {step}')


# Made up pixels: the GLES_FAKE_PIXELS mode, whether the program passes, and
# a text the summary or the read-back line must hold.
PIXEL_CASES = (
    ('edges', True, None),
    ('zero', False, f'{CHECKED_PIXELS} of {CHECKED_PIXELS} pixels differ, the first at (2,2) holds 0x00000000, '
                    'expected 0x00ffff00'),
    ('untouched', False, '4096 pixels still hold the fill 0xa5a5a5a5'),
    ('swapped', False, '(red and blue swapped)'),
    ('shifted', False, 'pixels differ'),
    ('flipped', False, 'pixels differ'),
)


def test_pixels(program, mode, passes, text):
    name = f'pixels {mode}'
    run = run_program(program, fake_environment(pixels=mode))
    match = check_common(run, name)
    check((match[1] == 'PASS') == passes, name, f'expected {"a pass" if passes else "a failure"}', run)
    if not passes:
        check(match[2] == 'compare', name, 'the failure is not at compare', run)
    check(len(run.picture()) == 16, name, 'the picture does not have 16 lines', run)
    if text is not None:
        check(any(text in line for line in run.lines), name, f'no line holds "{text}"', run)
    print(f'{name}: ok, {run.lines[-1]}')


#############################################################################
# Mesa on the host.

def mesa_environment(mesa, shim):
    environment = {
        'PATH': os.environ.get('PATH', '/usr/bin:/bin'),
        'LD_LIBRARY_PATH': ':'.join(str(mesa / part) for part in (
            'src/egl', 'src/mesa/glapi/es2api', 'src/gallium/targets/dri')),
        'MESA_LOADER_DRIVER_OVERRIDE': 'v3d',
        # No shader cache, so a run does not depend on an earlier one and
        # writes nothing into the home directory.
        'MESA_SHADER_CACHE_DISABLE': 'true',
    }
    if shim:
        environment['LD_PRELOAD'] = str(mesa / 'src/broadcom/drm-shim/libv3d_noop_drm_shim.so')
    return environment


def test_mesa(mesa, work):
    description = glesreadback_build.build(mesa, work / 'mesa-program')
    if description['platform'] != 'linux':
        raise SystemExit(f'{mesa} is not a Mesa build for Linux')
    program = Path(description['program'])

    run = run_program(program, mesa_environment(mesa, shim=True))
    match = check_common(run, 'mesa drm-shim')
    check(run.steps_ok() == list(STEPS[:-1]), 'mesa drm-shim', 'not every step up to read-back passed', run)
    check(match[1] != 'PASS' and match[2] == 'compare', 'mesa drm-shim', 'the program did not fail at compare', run)
    check(any(line.endswith(', 0 pixels still hold the fill 0xa5a5a5a5') for line in run.lines), 'mesa drm-shim',
          'glReadPixels did not write every pixel', run)
    check(run.picture() == ['?' * 16] * 16, 'mesa drm-shim', 'the noop device did not leave every pixel at 0', run)
    renderer = [line for line in run.lines if line.startswith(f'{PREFIX}: renderer: ok, V3D ')]
    check(renderer, 'mesa drm-shim', 'the renderer is not Mesa\'s V3D driver', run)
    print(f'mesa drm-shim: ok, {renderer[0]}')
    print(f'mesa drm-shim: {run.lines[-1]}')

    run = run_program(program, mesa_environment(mesa, shim=False))
    match = check_common(run, 'mesa without device')
    check(match[1] != 'PASS' and match[2] == 'initialize', 'mesa without device',
          'the program did not fail at initialize', run)
    print(f'mesa without device: ok, {run.lines[-1]}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, help='Native Mesa build with the V3D driver and the drm-shim')
    parser.add_argument('--work', type=Path, help='Directory for the temporary build directory')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='glesreadback-test-', dir=args.work) as directory:
        work = Path(directory)
        program = build_fake(work)
        test_pass(program)
        for call, step in FAILURES:
            test_failure(program, call, step)
        for mode, passes, text in PIXEL_CASES:
            test_pixels(program, mode, passes, text)
        if args.mesa_build is not None:
            test_mesa(args.mesa_build.resolve(), work)
        else:
            print('mesa: skipped, no --mesa-build')
    print('glesreadback_test: PASS')


if __name__ == '__main__':
    sys.exit(main())
