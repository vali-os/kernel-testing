"""Build the window client test (testing/target/vioarrclient) for Vali.

The test has two programs from the same sources: vioarrclient shows the scenes and ends without cleaning
up, and vioarrclient2 has a window on the screen all that time. Both are system services. The window
contract comes from the Vioarr checkout next to this repository, which is only read.

The programs use the SDK, the compiler and the architecture of a Mesa build, as the server does
(testing/vioarr_build.py), so all of them are made with the same ones. They do not use Mesa.

The result is vioarrclient.run and vioarrclient2.run in the output directory. Next to them are
vioarrclient.json (the SDK, and the SHA-256 of the programs and of every source) and build.log. The
script stops when a source changed during the build.

Example:

    python3 testing/vioarr_client_build.py --mesa-build build/mesa-aarch64-llvmpipe-s3
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import sys

import glesreadback_build
import vioarr_build
from vioarr import contract

ROOT = Path(__file__).resolve().parents[1]
PROGRAM_DIR = ROOT / 'testing/target/vioarrclient'
SOURCES = ('main_vali.c', 'client.c', 'connection.c', 'window.c', 'scenes.c', 'steady.c')

# The programs, and the define that main_vali.c reads.
PROGRAMS = {'vioarrclient': (), 'vioarrclient2': ('-DVIOARR_CLIENT_SECOND',)}

FLAGS = ['-std=c11', '-O2', '-g'] + glesreadback_build.WARNINGS


def read_hashes(vioarr):
    """The SHA-256 of everything that the programs are made from."""
    files = [path for path in sorted(PROGRAM_DIR.iterdir()) if path.is_file()]
    files += [vioarr / contract.CONTRACT, vioarr / contract.TYPES]
    return {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in files}


def generate(sdk, vioarr, output, log):
    """Generates the client code of the window contract, and the types that os/convert/grants.h needs. The
    SDK has the generator and the contracts of Vali."""
    directory = output / 'contract'
    directory.mkdir(parents=True)
    shutil.copyfile(vioarr / contract.CONTRACT, directory / 'vioarr.gr')
    shutil.copyfile(vioarr / contract.TYPES, directory / 'types.gr')
    protocols = sdk / 'share/vali/protocols'
    shutil.copyfile(protocols / 'types.gr', directory / 'sys_types.gr')
    for path in (directory / 'vioarr.gr', protocols / 'process.gr'):
        glesreadback_build.run([sys.executable, '-B', sdk / 'share/gracht/parser.py', '--service', path, '--out',
                                output, '--lang-c', '--client'], log)
    return sorted(output.glob('wm_*_client.c'))


def link(mesa, sdk, output, name, defines, generated_objects, include, log):
    """Builds one program. Each of the two has its own main_vali.o."""
    objects = list(generated_objects)
    for source in SOURCES:
        objects.append(output / f'{name}-{Path(source).stem}.o')
        glesreadback_build.run(mesa.c_compiler + FLAGS + include + list(defines) +
                               ['-c', PROGRAM_DIR / source, '-o', objects[-1]], log)
    program = output / f'{name}.run'
    # The service entry replaces the console entry that the compiler names first.
    glesreadback_build.run(mesa.c_compiler + ['-o', program] + objects +
                           [sdk / 'lib/gracht.dll.lib', '-Wl,-entry:__CrtServiceEntry'], log)
    return program


def build(mesa_build, output=None, vioarr=vioarr_build.DEFAULT_VIOARR):
    """Builds both programs. Returns the description that is also written to vioarrclient.json."""
    mesa = glesreadback_build.MesaBuild(mesa_build)
    if mesa.system != 'vali':
        raise SystemExit(f'{mesa_build} is no Vali build of Mesa. testing/vioarr_client_test.py is for the host.')
    vioarr = vioarr.resolve()
    if not (vioarr / contract.CONTRACT).is_file():
        raise SystemExit(f'{vioarr} has no {contract.CONTRACT}. Name the Vioarr checkout with --vioarr.')
    hashes = read_hashes(vioarr)
    sdk = mesa.sysroot()
    output = (output or ROOT / f'build/vioarrclient-{vioarr_build.read_arch(mesa)}').resolve()
    generated = output / 'protocol'
    if generated.exists():
        shutil.rmtree(generated)
    generated.mkdir(parents=True)

    programs = {}
    with (output / 'build.log').open('w') as log:
        include = ['-I' + str(PROGRAM_DIR), '-isystem', str(generated)]
        objects = []
        for source in generate(sdk, vioarr, generated, log):
            objects.append(generated / f'{source.stem}.o')
            glesreadback_build.run(mesa.c_compiler + FLAGS + glesreadback_build.GENERATED_WARNINGS + include +
                                   ['-c', source, '-o', objects[-1]], log)
        for name, defines in PROGRAMS.items():
            programs[name] = link(mesa, sdk, output, name, defines, objects, include, log)
    if read_hashes(vioarr) != hashes:
        raise SystemExit('A source changed during the build. Start it again.')

    description = {
        'programs': {name: str(path) for name, path in programs.items()},
        'programs_sha256': {name: glesreadback_build.sha256(path) for name, path in programs.items()},
        # The DLLs that the programs import and that a system ramdisk does not hold.
        'runtime_dirs': [str(sdk / 'bin')],
        'sdk': str(sdk),
        'vioarr': str(vioarr),
        'sources_sha256': hashes,
    }
    (output / 'vioarrclient.json').write_text(json.dumps(description, indent=2) + '\n')
    return description


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, required=True, help='Mesa build directory for Vali')
    parser.add_argument('--output', type=Path, help='Directory for the programs (default: build/vioarrclient-<arch>)')
    parser.add_argument('--vioarr', type=Path, default=vioarr_build.DEFAULT_VIOARR,
                        help='The Vioarr checkout. Default: the directory next to this repository')
    args = parser.parse_args()
    description = build(args.mesa_build, args.output, args.vioarr)
    print(json.dumps({key: value for key, value in description.items() if key != 'sources_sha256'}, indent=2))


if __name__ == '__main__':
    main()
