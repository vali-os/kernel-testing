"""Build the GLES read-back test (testing/target/glesreadback) against a Mesa build directory.

testing/gleswindow_build.py and testing/glescompose_build.py build the GLES
window test and the GLES compose test with the functions of this file. class
Program below says what differs between them.

One command builds the program for the platform the Mesa build is for:

- A Vali build of Mesa (the configure command of docs/graphics-mesa-build.md,
  plus the step there that builds the named archives): one executable,
  glesreadback.run, with EGL, GLES 2 and the V3D driver linked in
  statically. It uses the service entry of the C runtime
  (-entry:__CrtServiceEntry), so processd can start it from the initial
  ramdisk as the service glesreadback.dll. testing/sdtransfer_image.py
  --program glesreadback --prebuilt <file> puts it into an image.
- A Linux build of Mesa (BUILDING.md, "Mesa on the host"): the program
  glesreadback linked against that build's libEGL.so and libGLESv2.so. The
  host test (testing/glesreadback_test.py) runs it.

The Mesa build directory is only read. The compiler and its target flags
come from Meson's own record of the build (meson-info), so the program is
compiled the way Mesa was.

Linking on Vali: Meson cannot link a Vali DLL, so Mesa builds EGL, GLESv2
and the gallium target as static libraries, and a static library does not
name the libraries it needs. The link gets every static library of the Mesa
build. The Vali linker (lld-link) only takes the objects that are needed
from a library, so the others add nothing. The link also needs zlib.dll.lib
and gracht.dll.lib from the SDK, and the C++ runtime, which clang++ adds.

Next to the program the script writes build.log (every command),
glesreadback.json (the Mesa build, the SDK, the archives and the SHA-256 of
the program) and, for Vali, glesreadback.map (the linker map).

Examples:

    python3 testing/glesreadback_build.py --mesa-build build/mesa-aarch64 \\
        --output build/glesreadback-vali
    python3 testing/glesreadback_build.py --mesa-build build/v3d-work/mesa-host \\
        --output build/glesreadback-host
"""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PROGRAM_DIR = ROOT / 'testing/target/glesreadback'
V3D_TEST_DIR = ROOT / 'testing/target/v3dtest'

# The sources every platform builds, and the entry file of each platform.
COMMON_SOURCES = (PROGRAM_DIR / 'glesreadback.c', PROGRAM_DIR / 'readback_check.c',
                  V3D_TEST_DIR / 'triangle_image.c', V3D_TEST_DIR / 'tiling.c')
ENTRY_SOURCES = {'vali': PROGRAM_DIR / 'main_vali.c', 'linux': PROGRAM_DIR / 'main_host.c'}


@dataclass(frozen=True)
class Program:
    """A test program that is linked with Mesa.
    name: The name of the program, of its files in the output directory and
          of its service.
    directory: Its sources. main_vali.c and main_host.c in it are the entry
               files of the two platforms.
    sources: The sources every platform builds.
    include_dirs: More directories with headers of the program.
    vali_sources: Sources that only the Vali program has.
    vali_clients: Client code of contracts that the Vali program calls itself.
                  The Mesa build generated it (src/vali in the Mesa build).
    outside_sources: Sources from another repository that every platform
                     builds, each with the flags it needs: (path, [flags])."""
    name: str
    directory: Path
    sources: tuple
    include_dirs: tuple = ()
    vali_sources: tuple = ()
    vali_clients: tuple = ()
    outside_sources: tuple = ()

    def entry(self, system):
        return self.directory / ('main_vali.c' if system == 'vali' else 'main_host.c')


GLES_READBACK = Program('glesreadback', PROGRAM_DIR, COMMON_SOURCES, (V3D_TEST_DIR,))

WARNINGS = ['-Wall', '-Wextra', '-Werror']

# Generated client code has unused helper functions and parameters.
GENERATED_WARNINGS = ['-Wno-unused-function', '-Wno-unused-parameter', '-Wno-sign-compare']

# Where a Vali build of Mesa puts the generated client code.
VALI_CLIENT_DIR = 'src/vali'

# Static libraries of a Mesa build that are not part of Mesa itself: the
# test frameworks.
SKIPPED_ARCHIVES = ('gtest', 'standalone')

# The import libraries and DLL directories of a Vali DLL build of Mesa.
VALI_IMPORT_LIBRARIES = ('src/egl/EGL.dll.lib', 'src/mesa/glapi/es2api/GLESv2.dll.lib')
VALI_DLL_DIRS = ('src/egl', 'src/mesa/glapi/es2api', 'src/gallium/targets/dri')

# The archives a static Vali link cannot do without.
REQUIRED_ARCHIVES = ('src/egl/libEGL.a', 'src/mesa/glapi/es2api/libGLESv2.a',
                     'src/gallium/targets/dri/libgallium-26.2.6.a', 'src/util/libmesa_util.a')

# SDK import libraries the Mesa libraries call into, besides the C and C++
# runtime that the compiler driver adds.
SDK_LIBRARIES = ('zlib.dll.lib', 'gracht.dll.lib')


def sha256(path):
    with Path(path).open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


class MesaBuild:
    """What a Mesa build directory says about itself in meson-info."""

    def __init__(self, path):
        self.path = path.resolve()
        info = self.path / 'meson-info'
        if not (info / 'meson-info.json').exists():
            raise SystemExit(f'{self.path} is not a Meson build directory (no meson-info/meson-info.json)')
        self.source = Path(json.loads((info / 'meson-info.json').read_text())['directories']['source'])
        self.system = json.loads((info / 'intro-machines.json').read_text())['host']['system']
        compilers = json.loads((info / 'intro-compilers.json').read_text())['host']
        self.c_compiler = compilers['c']['exelist']
        self.cpp_compiler = compilers['cpp']['exelist']
        if self.system not in ENTRY_SOURCES:
            raise SystemExit(f'{self.path} is a Mesa build for {self.system}, only vali and linux are supported')

    def sysroot(self):
        """The SDK the Vali compiler was given with --sysroot."""
        for word in self.c_compiler:
            if word.startswith('--sysroot='):
                return Path(word[len('--sysroot='):])
        raise SystemExit(f'the C compiler of {self.path} has no --sysroot, see cmake/meson/vali-aarch64.ini')

    def has_vali_dlls(self):
        """True when the Mesa build produced Vali DLL import libraries."""
        return all((self.path / name).exists() for name in VALI_IMPORT_LIBRARIES)

    def vali_dll_dirs(self):
        """Build subdirectories holding the Vali Mesa DLLs."""
        return [self.path / subdir for subdir in VALI_DLL_DIRS]

    def archives(self):
        """Every static library of the build except the test frameworks."""
        missing = [name for name in REQUIRED_ARCHIVES if not (self.path / name).exists()]
        if missing:
            raise SystemExit(f'{self.path} has no {", ".join(missing)}. Build the named archives as '
                             'docs/graphics-mesa-build.md ("Build") says.')
        found = sorted(self.path.rglob('*.a'))
        return [path for path in found if not any(word in path.name for word in SKIPPED_ARCHIVES)]


def run(command, log):
    log.write(' '.join(str(word) for word in command) + '\n')
    log.flush()
    result = subprocess.run([str(word) for word in command], stdout=log, stderr=subprocess.STDOUT, timeout=600)
    if result.returncode != 0:
        raise SystemExit(f'{Path(command[0]).name} failed with {result.returncode}, see {log.name}')


def compile_flags(mesa, program=GLES_READBACK):
    """Flags for the program's sources. Each platform gets the OS headers it
    needs: the SDK through --sysroot on Vali, the source tree's libos and
    libc headers on Linux, after the host's own (only os/osdefs.h and the
    SAL macros are used from them)."""
    flags = ['-std=c11', '-O2', '-g'] + WARNINGS + [
        '-I' + str(mesa.source / 'include'), '-I' + str(program.directory)] + [
        '-I' + str(path) for path in program.include_dirs]
    if mesa.system == 'linux':
        flags += ['-D_POSIX_C_SOURCE=200809L', '-idirafter', str(ROOT / 'librt/libos/include'),
                  '-idirafter', str(ROOT / 'librt/libc/include')]
    elif program.vali_clients:
        # The tree has internal/_utils.h (GetGrachtClient), which the SDK does
        # not install.
        flags += ['-isystem', str(mesa.path / VALI_CLIENT_DIR), '-idirafter', str(ROOT / 'librt/libc/include')]
    return flags


def program_sources(mesa, program):
    """The sources of a program with the flags that each one needs besides
    those of compile_flags."""
    sources = [(path, []) for path in program.sources + (program.entry(mesa.system),)]
    sources += list(program.outside_sources)
    if mesa.system == 'vali':
        sources += [(path, []) for path in program.vali_sources]
        sources += [(mesa.path / VALI_CLIENT_DIR / name, GENERATED_WARNINGS) for name in program.vali_clients]
    return sources


def build(mesa_build, output, source=GLES_READBACK):
    """Compile and link a program. Returns the description that is also
    written to <output>/<name>.json."""
    mesa = MesaBuild(mesa_build)
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    objects = []
    with (output / 'build.log').open('w') as log:
        for path, flags in program_sources(mesa, source):
            target = output / (path.stem + '.o')
            run(mesa.c_compiler + compile_flags(mesa, source) + flags + ['-c', path, '-o', target], log)
            objects.append(target)

        link_mode = 'dll'
        runtime_dirs = []
        if mesa.system == 'vali':
            program = output / f'{source.name}.run'
            if mesa.has_vali_dlls():
                archives = []
                # __CrtServiceEntry in librt.lib calls into gracht.dll.
                libraries = [mesa.path / name for name in VALI_IMPORT_LIBRARIES] + [
                    mesa.sysroot() / 'lib/gracht.dll.lib'
                ]
                runtime_dirs = mesa.vali_dll_dirs() + [mesa.sysroot() / 'bin']
                # The service entry replaces the console entry the driver passes
                # first. lld-link takes the last -entry.
                run(mesa.c_compiler + ['-o', program] + objects + libraries
                    + ['-Wl,-entry:__CrtServiceEntry', '-Wl,-lldmap:' + str(output / f'{source.name}.map')], log)
            else:
                link_mode = 'static'
                archives = mesa.archives()
                libraries = [mesa.sysroot() / 'lib' / name for name in SDK_LIBRARIES]
                runtime_dirs = [mesa.sysroot() / 'bin']
                run(mesa.cpp_compiler + ['-o', program] + objects + archives + libraries
                    + ['-Wl,-entry:__CrtServiceEntry', '-Wl,-lldmap:' + str(output / f'{source.name}.map')], log)
        else:
            program = output / source.name
            archives = []
            libraries = [mesa.path / 'src/egl', mesa.path / 'src/mesa/glapi/es2api']
            run(mesa.c_compiler + ['-o', program] + objects
                + [f'-L{path}' for path in libraries] + [f'-Wl,-rpath,{path}' for path in libraries]
                + ['-lEGL', '-lGLESv2'], log)

    description = {
        'program': str(program),
        'platform': mesa.system,
        'link_mode': link_mode,
        'mesa_build': str(mesa.path),
        'mesa_source': str(mesa.source),
        # The SDK the Vali program was linked against. Its bin directory has
        # the DLLs the program imports that a system ramdisk does not hold.
        'sdk': str(mesa.sysroot()) if mesa.system == 'vali' else None,
        'runtime_dirs': [str(path) for path in runtime_dirs],
        'archives': [str(path.relative_to(mesa.path)) for path in archives],
        'program_bytes': program.stat().st_size,
        'program_sha256': sha256(program),
    }
    (output / f'{source.name}.json').write_text(json.dumps(description, indent=2) + '\n')
    return description


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, required=True, help='Mesa build directory, for Vali or Linux')
    parser.add_argument('--output', type=Path, required=True, help='Directory for the program and its logs')
    args = parser.parse_args()
    description = build(args.mesa_build, args.output)
    print(json.dumps({key: value for key, value in description.items() if key != 'archives'}, indent=2))


if __name__ == '__main__':
    main()
