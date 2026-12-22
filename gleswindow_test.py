"""Host test of the GLES window test program (testing/target/gleswindow) on the host's own OpenGL ES.

testing/egl-window/egl_window_test.py runs the program on the real EGL
platform of Vali, but with a stand-in for GLES 2. This test is the other half:
the program's shaders, its triangle and its glReadPixels calls run on the EGL
and GLES libraries of the host, for example Mesa's software renderer. A window
of a Vali display does not exist there, so testing/gleswindow_real_gl.c gives
the program a pbuffer and counts the pictures.

The run must end with "gles-window: PASS". That shows that the pixels the
program checks on the board are the ones OpenGL draws, with the red square at
the top left and the triangle pointing up. It says nothing about a V3D or the
display.

The test is skipped when the host has no libEGL or libGLESv2.

Example:

    python3 testing/gleswindow_test.py --picture /tmp/gleswindow.ppm
"""
import argparse
import ctypes.util
import os
from pathlib import Path
import subprocess
import tempfile

import gleswindow_build

ROOT = Path(__file__).resolve().parents[1]
WRAPPED = ('eglGetDisplay', 'eglQueryString', 'eglChooseConfig', 'eglCreateWindowSurface', 'eglSwapBuffers',
           'eglGetProcAddress')


def build(work):
    program = work / 'gleswindow-real-gl'
    source = gleswindow_build.GLES_WINDOW
    command = ['cc', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-D_POSIX_C_SOURCE=200809L',
               '-I' + str(ROOT / 'librt/mesa/include'), '-I' + str(source.directory),
               '-idirafter', str(ROOT / 'librt/libos/include'), '-idirafter', str(ROOT / 'librt/libc/include')]
    command += [str(path) for path in source.sources + (source.entry('linux'),)]
    command += [str(Path(__file__).resolve().parent / 'gleswindow_real_gl.c'), '-o', str(program)]
    command += [f'-Wl,--wrap={name}' for name in WRAPPED] + ['-lEGL', '-lGLESv2']
    result = subprocess.run(command, capture_output=True, text=True, timeout=300)
    if result.returncode != 0:
        raise SystemExit('building the program for the host failed:\n' + result.stderr)
    return program


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--picture', type=Path, help='Write one frame to this file, as a PPM image')
    parser.add_argument('--work', type=Path, help='Directory for the temporary build directory')
    args = parser.parse_args()

    if ctypes.util.find_library('EGL') is None or ctypes.util.find_library('GLESv2') is None:
        print('gleswindow on the host: skipped, the host has no libEGL or no libGLESv2')
        return
    environment = {name: value for name, value in os.environ.items() if name != 'EGL_PLATFORM'}
    environment['MESA_SHADER_CACHE_DISABLE'] = 'true'
    environment['LIBGL_ALWAYS_SOFTWARE'] = 'true'
    if args.picture is not None:
        environment['GLESWINDOW_PICTURE'] = str(args.picture)
    with tempfile.TemporaryDirectory(prefix='gleswindow-test-', dir=args.work) as directory:
        result = subprocess.run([str(build(Path(directory)))], env=environment, capture_output=True, text=True,
                                timeout=600)
    lines = result.stdout.splitlines()
    if result.returncode != 0 or not lines or lines[-1] != 'notice: gles-window: PASS':
        raise SystemExit('the program did not pass on the host:\n' + result.stdout[-4000:] + result.stderr[-4000:])
    print(next(line for line in lines if ': renderer: ok' in line))
    print('gleswindow on the host: ok')


if __name__ == '__main__':
    main()
