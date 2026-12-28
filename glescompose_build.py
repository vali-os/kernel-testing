"""Build the GLES compose test (testing/target/glescompose) against a Vali build of Mesa.

It works as testing/gleswindow_build.py, and also builds the canvas of the
Vioarr server into the program: core/engine/vioarr_canvas.c of the Vioarr
checkout, unchanged, with VIOARR_GL_ES. The canvas needs the pixel formats of
Vioarr's protocol, so the script generates that header into the output
directory. --vioarr names the checkout, by default the directory next to this
repository. The script only reads it, and stops when a file of the canvas
changes during the build.

The result is glescompose.run, which testing/sdtransfer_image.py --program
glescompose --prebuilt <file> puts into an image. glescompose.json in the
output directory also has the SHA-256 of every file of the canvas.

Example:

    python3 testing/glescompose_build.py --mesa-build build/mesa-aarch64-dll \\
        --output build/glescompose-vali
"""
import argparse
import hashlib
import json
from pathlib import Path
import sys

import glesreadback_build
import gleswindow_build
from vioarr import contract

ROOT = Path(__file__).resolve().parents[1]
PROGRAM_DIR = ROOT / 'testing/target/glescompose'
DEFAULT_VIOARR = ROOT.parent / 'vioarr'

SOURCES = tuple(PROGRAM_DIR / name for name in (
    'glescompose.c', 'window.c', 'surfaces.c', 'scene.c', 'measure.c', 'wake_job.c'))

# The canvas and what it includes from its checkout, relative to it.
CANVAS_SOURCE = 'core/engine/vioarr_canvas.c'
CANVAS_FILES = (CANVAS_SOURCE, 'core/engine/vioarr_canvas.h', 'core/engine/vioarr_gl.h',
                'core/engine/vioarr_utils.h', contract.CONTRACT, contract.TYPES)

# vioarr_utils.h has functions that the canvas does not use.
CANVAS_FLAGS = ('-DVIOARR_GL_ES', '-Wno-unused-function')


class Canvas:
    """The canvas files of a Vioarr checkout, as they were when the build started."""

    def __init__(self, vioarr):
        self.root = vioarr.resolve()
        missing = [name for name in CANVAS_FILES if not (self.root / name).is_file()]
        if missing:
            raise SystemExit(f'{self.root} has no {", ".join(missing)}. Name the Vioarr checkout with --vioarr.')
        self.hashes = self.read_hashes()

    def read_hashes(self):
        return {name: hashlib.sha256((self.root / name).read_bytes()).hexdigest() for name in CANVAS_FILES}

    def require_unchanged(self):
        """Stops when a file is not the one that the build started with."""
        for name, value in self.read_hashes().items():
            if value != self.hashes[name]:
                raise SystemExit(f'{self.root / name} changed during the build. Start it again.')

    def source(self):
        return self.root / CANVAS_SOURCE

    def include_dir(self):
        return self.source().parent

    def generate_protocol(self, directory):
        """Generates the header with the pixel formats (wm_memory_pool_service.h)."""
        directory.mkdir(parents=True, exist_ok=True)
        contract.generate(self.root, directory)

        # The code for the types of Vali compares numbers of different signs, and the program is built with
        # all warnings as errors. So the compiler treats the header as one of the system.
        header = directory / 'wm_memory_pool_service.h'
        header.write_text('#pragma GCC system_header\n' + header.read_text())


def program(canvas, protocol_dir):
    """The description of the program for glesreadback_build. The mode of the
    window comes from the code of the GLES window test."""
    return glesreadback_build.Program(
        'glescompose', PROGRAM_DIR, SOURCES,
        include_dirs=(canvas.include_dir(), protocol_dir, gleswindow_build.PROGRAM_DIR,
                      gleswindow_build.DISPLAY_CLIENT_DIR),
        vali_sources=gleswindow_build.GLES_WINDOW.vali_sources,
        vali_clients=gleswindow_build.GLES_WINDOW.vali_clients,
        outside_sources=((canvas.source(), list(CANVAS_FLAGS)),))


def build(mesa_build, output, vioarr=DEFAULT_VIOARR):
    if glesreadback_build.MesaBuild(mesa_build).system != 'vali':
        raise SystemExit(f'{mesa_build} is no Vali build of Mesa. testing/glescompose_test.py builds the program for '
                         'the host.')
    gleswindow_build.check_platform(mesa_build)
    canvas = Canvas(vioarr)
    output = output.resolve()
    canvas.generate_protocol(output / 'protocol')
    description = glesreadback_build.build(mesa_build, output, program(canvas, output / 'protocol'))
    canvas.require_unchanged()
    description['vioarr'] = str(canvas.root)
    description['canvas_sha256'] = canvas.hashes
    (output / 'glescompose.json').write_text(json.dumps(description, indent=2) + '\n')
    return description


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, required=True, help='Mesa build directory for Vali')
    parser.add_argument('--output', type=Path, required=True, help='Directory for the program and its logs')
    parser.add_argument('--vioarr', type=Path, default=DEFAULT_VIOARR,
                        help='The Vioarr checkout. Default: the directory next to this repository')
    args = parser.parse_args()
    description = build(args.mesa_build, args.output, args.vioarr)
    print(json.dumps({key: value for key, value in description.items() if key != 'archives'}, indent=2))


if __name__ == '__main__':
    main()
