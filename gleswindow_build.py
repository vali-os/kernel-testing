"""Build the GLES window test (testing/target/gleswindow) against a Mesa build directory.

It works as testing/glesreadback_build.py, whose functions it uses. A Vali
build of Mesa with the EGL platform vali (docs/graphics-mesa-build.md) gives
gleswindow.run, which testing/sdtransfer_image.py --program gleswindow
--prebuilt <file> puts into an image. A Linux build of Mesa gives the program
gleswindow. Mesa on Linux has no window of a Vali display, so there it is only
of use with the stand-ins of the host tests (testing/gleswindow_test.py).

Example:

    python3 testing/gleswindow_build.py --mesa-build build/mesa-aarch64-dll \\
        --output build/gleswindow-vali
"""
import argparse
import json
from pathlib import Path

import glesreadback_build

ROOT = Path(__file__).resolve().parents[1]
PROGRAM_DIR = ROOT / 'testing/target/gleswindow'
DISPLAY_CLIENT_DIR = ROOT / 'testing/target/displayclient'

# The Vali program also asks the display service for the mode of its window,
# with the client code of the display board test.
GLES_WINDOW = glesreadback_build.Program(
    'gleswindow', PROGRAM_DIR, (PROGRAM_DIR / 'gleswindow.c', PROGRAM_DIR / 'window_scene.c'),
    include_dirs=(DISPLAY_CLIENT_DIR,),
    vali_sources=(PROGRAM_DIR / 'display_mode.c', DISPLAY_CLIENT_DIR / 'device_search.c',
                  DISPLAY_CLIENT_DIR / 'display_session.c'),
    vali_clients=('ctt_display_service_client.c', 'sys_device_service_client.c'))


def check_platform(mesa_build):
    """Stops when a Vali build of Mesa has no EGL platform vali: the program
    would link, and then fail on the board."""
    options = json.loads((mesa_build / 'meson-info/intro-buildoptions.json').read_text())
    platforms = next(option['value'] for option in options if option['name'] == 'platforms')
    if 'vali' not in platforms:
        raise SystemExit(f'{mesa_build} was configured without -Dplatforms=vali, see docs/graphics-mesa-build.md')


def build(mesa_build, output):
    if glesreadback_build.MesaBuild(mesa_build).system == 'vali':
        check_platform(mesa_build)
    return glesreadback_build.build(mesa_build, output, GLES_WINDOW)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, required=True, help='Mesa build directory, for Vali or Linux')
    parser.add_argument('--output', type=Path, required=True, help='Directory for the program and its logs')
    args = parser.parse_args()
    description = build(args.mesa_build, args.output)
    print(json.dumps({key: value for key, value in description.items() if key != 'archives'}, indent=2))


if __name__ == '__main__':
    main()
