"""Build the Vioarr window manager for Vali against a Mesa build directory.

The server lives in the sibling repository vioarr and is built with its own CMake. This script
gives CMake its settings. The SDK, the compiler and the architecture come from the Mesa build,
so the program and Mesa always have the same ones. The program is a system service.

--entry picks the source file with the entry point:

- test (default): testing/target/vioarr/main_vali.c. It shows a scene for 20 seconds and ends.
- server: the entry of the real server, core/vioarr_vali.c in the Vioarr checkout.

The result is vioarr.run in the output directory. testing/sdtransfer_image.py --program vioarr
--prebuilt <file> puts it into an image, and testing/vioarr_software_boot.py boots it on QEMU.
Next to it are vioarr.json (the SDK, the DLL directories, the entry and the SHA-256 of the program
and of every source) and build.log. CMake works in the directory cmake there, which each build
makes again. Nothing is written into the Vioarr checkout. The script stops when a source changed
during the build.

Example:

    python3 testing/vioarr_build.py --mesa-build build/mesa-aarch64-llvmpipe-s3
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

import glesreadback_build
import gleswindow_build

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_VIOARR = ROOT.parent / 'vioarr'

SERVER, TEST = 'server', 'test'
SERVER_SOURCE = 'core/vioarr_vali.c'
TEST_SOURCE = ROOT / 'testing/target/vioarr/main_vali.c'

# What the server is built from, relative to the checkout: single files, and directories with
# everything in them.
SOURCE_FILES = ('CMakeLists.txt', 'chef/Vali.cmake', SERVER_SOURCE)
SOURCE_DIRECTORIES = ('core', 'libs/common', 'protocols')


class Sources:
    """The files of a build with their hashes, as they were when it started."""

    def __init__(self, vioarr, entry):
        self.root = vioarr.resolve()
        missing = [name for name in SOURCE_FILES if not (self.root / name).is_file()]
        if missing:
            raise SystemExit(f'{self.root} has no {", ".join(missing)}. Name the Vioarr checkout with --vioarr.')
        self.entry = TEST_SOURCE if entry == TEST else self.root / SERVER_SOURCE
        self.hashes = self.read_hashes()

    def read_hashes(self):
        """The SHA-256 of every file. Those of the checkout have their path in it as the name."""
        files = {name: self.root / name for name in SOURCE_FILES}
        for directory in SOURCE_DIRECTORIES:
            files.update((str(path.relative_to(self.root)), path)
                         for path in (self.root / directory).rglob('*') if path.is_file())
        if self.entry == TEST_SOURCE:
            files[str(TEST_SOURCE.relative_to(ROOT))] = TEST_SOURCE
        return {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in sorted(files.items())}

    def require_unchanged(self):
        """Stops when a file is not the one that the build started with."""
        now = self.read_hashes()
        changed = sorted(name for name in now.keys() | self.hashes.keys() if now.get(name) != self.hashes.get(name))
        if changed:
            raise SystemExit(f'{", ".join(changed)} changed during the build. Start it again.')


def read_arch(mesa):
    """The architecture in the target of Mesa's compiler, as Vali's CMake files name it."""
    for word in mesa.c_compiler:
        if word.startswith('--target='):
            return word[len('--target='):].split('-')[0]
    raise SystemExit(f'the C compiler of {mesa.path} has no --target, see cmake/meson/vali-aarch64.ini')


def make_program(mesa, sources, cmake_dir, log):
    """Runs CMake and make. Returns the program in the CMake directory."""
    sdk = mesa.sysroot()
    sysroot = f'--sysroot={sdk}'
    environment = {**os.environ, 'CROSS': str(Path(mesa.c_compiler[0]).parents[1]), 'VALI_ARCH': read_arch(mesa),
                   'VALI_SDK_PATH': str(sdk), 'GRACHT_ROOT': str(sdk)}
    # CMake checks the compiler with a small console program, which it links without gracht.dll. The
    # console entry of the SDK needs that library. The server is a service and names it, so a check
    # that builds a static library is enough.
    for command in (
            ['cmake', '-S', sources.root, '-B', cmake_dir, '-G', 'Unix Makefiles',
             f'-DCMAKE_TOOLCHAIN_FILE={sources.root / "chef/Vali.cmake"}', '-DCMAKE_BUILD_TYPE=Release',
             '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
             f'-DCMAKE_C_FLAGS={sysroot}', f'-DCMAKE_CXX_FLAGS={sysroot}', '-DVIOARR_BUILD_CLIENTS=OFF',
             '-DVIOARR_SCREEN=EGL', f'-DVIOARR_MESA_BUILD={mesa.path}', f'-DVIOARR_MESA_SOURCE={mesa.source}',
             f'-DVIOARR_SERVER_ENTRY={sources.entry}'],
            ['cmake', '--build', cmake_dir, '--target', 'vioarr', '-j8']):
        words = [str(word) for word in command]
        log.write(' '.join(words) + '\n')
        log.flush()
        result = subprocess.run(words, stdout=log, stderr=subprocess.STDOUT, env=environment, timeout=1200)
        if result.returncode != 0:
            raise SystemExit(f'cmake failed with {result.returncode}, see {log.name}')
    return cmake_dir / 'bin/vioarr.run'


def build(mesa_build, output=None, vioarr=DEFAULT_VIOARR, entry=TEST):
    """Builds the server. Returns the description that is also written to vioarr.json."""
    mesa = glesreadback_build.MesaBuild(mesa_build)
    if mesa.system != 'vali':
        raise SystemExit(f'{mesa_build} is no Vali build of Mesa. testing/vioarr has the tests for the host.')
    gleswindow_build.check_platform(mesa_build)
    if not mesa.has_vali_dlls():
        raise SystemExit(f'{mesa_build} has no EGL.dll and GLESv2.dll, see docs/graphics-mesa-build.md')
    sources = Sources(vioarr, entry)
    output = (output or ROOT / f'build/vioarr-{read_arch(mesa)}').resolve()
    output.mkdir(parents=True, exist_ok=True)
    cmake_dir = output / 'cmake'
    if cmake_dir.exists():
        shutil.rmtree(cmake_dir)

    program = output / 'vioarr.run'
    with (output / 'build.log').open('w') as log:
        shutil.copyfile(make_program(mesa, sources, cmake_dir, log), program)
    sources.require_unchanged()
    description = {
        'program': str(program),
        'platform': mesa.system,
        'entry': entry,
        'mesa_build': str(mesa.path),
        # The DLLs that the program imports and that a system ramdisk does not hold.
        'runtime_dirs': [str(path) for path in mesa.vali_dll_dirs() + [mesa.sysroot() / 'bin']],
        'sdk': str(mesa.sysroot()),
        'vioarr': str(sources.root),
        'program_bytes': program.stat().st_size,
        'program_sha256': glesreadback_build.sha256(program),
        'sources_sha256': sources.hashes,
    }
    (output / 'vioarr.json').write_text(json.dumps(description, indent=2) + '\n')
    return description


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, required=True, help='Mesa build directory for Vali')
    parser.add_argument('--output', type=Path, help='Directory for the program (default: build/vioarr-<arch>)')
    parser.add_argument('--vioarr', type=Path, default=DEFAULT_VIOARR,
                        help='The Vioarr checkout. Default: the directory next to this repository')
    parser.add_argument('--entry', choices=(SERVER, TEST), default=TEST, help='The entry point (default: test)')
    args = parser.parse_args()
    description = build(args.mesa_build, args.output, args.vioarr, args.entry)
    print(json.dumps({key: value for key, value in description.items() if key != 'sources_sha256'}, indent=2))


if __name__ == '__main__':
    main()
