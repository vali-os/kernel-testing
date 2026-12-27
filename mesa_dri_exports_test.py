"""Check what the Vali build of Mesa's gallium_dri.dll exports.

EGL.dll can call only what gallium_dri.dll exports. The list comes from
src/gallium/targets/dri/dri.sym.in: Mesa's build fills in the names that
depend on the configuration (src/gallium/meson.build), and
gen_gallium_def.py writes every name that the frontend defines into
gallium.def for the linker.

The test reads the export table of the DLL and compares it with
testing/mesa_dri_exports.txt. A name that is missing and a name that is new
both fail, so a change of the list is always made on purpose. After such a
change, edit the text file by hand.

The list belongs to the options in docs/graphics-mesa-build.md.

--mutation-check also makes gallium.def again with gen_gallium_def.py from
copies of dri.sym that each hold one fault, and expects the comparison to
fail. The DLL is not linked again for this. The Mesa build directory is only
read.

Example:

    python3 testing/mesa_dri_exports_test.py --mutation-check
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = Path(__file__).resolve().parent / 'mesa_dri_exports.txt'
TARGET_DIR = 'src/gallium/targets/dri'

# Each mutation is one fault of the export list: (name, text in dri.sym,
# replacement).
MUTATIONS = (
    ('image from a grant token not exported', 'dri2_from_grant_token;', ''),
    ('render point not exported', 'dri2_query_render_point;', ''),
    ('image query not exported', 'dri2_query_image;', ''),
    ('every dri2 function exported', 'dri2_query_image;', 'dri2_*;'),
)


def run(command):
    """Run a tool and return its output. A failure ends the test."""
    result = subprocess.run([str(word) for word in command], capture_output=True, text=True, timeout=300)
    if result.returncode != 0:
        raise SystemExit(f'{Path(command[0]).name} failed with {result.returncode}: {result.stderr.strip()}')
    return result.stdout


def expected_exports():
    """The names of the text file, one on each line."""
    names = EXPECTED.read_text().split()
    if len(names) != len(set(names)):
        raise SystemExit(f'{EXPECTED.name} names an export twice')
    return set(names)


def dll_exports(compiler_dir, dll):
    """The names in the export table of a DLL."""
    output = run([compiler_dir / 'llvm-readobj', '--coff-exports', dll])
    names = re.findall(r'^\s*Name: (\S+)$', output, re.MULTILINE)
    if not names:
        raise SystemExit(f'{dll} exports nothing')
    return set(names)


def generated_exports(compiler_dir, build, sym, work):
    """The names gen_gallium_def.py puts into gallium.def for a dri.sym.
    The arguments are those of src/gallium/targets/dri/meson.build."""
    output = work / 'gallium.def'
    machines = json.loads((build / 'meson-info/intro-machines.json').read_text())
    run([sys.executable, ROOT / 'librt/mesa' / TARGET_DIR / 'gen_gallium_def.py', '--sym', sym,
         '--output', output, '--nm', compiler_dir / 'llvm-nm', '--cpu-family', machines['host']['cpu_family'],
         '--extra', '_mesa_glapi_get_dispatch', '--extra', '_mesa_glapi_get_context',
         '--exclude', '_mesa_glapi_tls_*',
         build / 'src/gallium/frontends/dri/libdri.a', build / 'src/mesa/glapi/shared-glapi/libglapi.a'])
    lines = output.read_text().split()
    if lines[0] != 'EXPORTS':
        raise SystemExit('gallium.def does not start with EXPORTS')
    return set(lines[1:])


def differences(expected, found):
    """One line for each name that is missing or new."""
    return ([f'missing: {name}' for name in sorted(expected - found)] +
            [f'new: {name}' for name in sorted(found - expected)])


def check_mutations(compiler_dir, build, expected, directory):
    """Compare the list made from dri.sym, then from each broken copy.
    Returns the number of problems."""
    text = (build / TARGET_DIR / 'dri.sym').read_text()
    problems = 0
    with tempfile.TemporaryDirectory(prefix='mesa-dri-exports-', dir=directory) as name:
        work = Path(name)
        copy = work / 'dri.sym'
        copy.write_text(text)
        for line in differences(expected, generated_exports(compiler_dir, build, copy, work)):
            print(f'gallium.def from the unchanged dri.sym: {line}')
            problems += 1
        for fault, old, new in MUTATIONS:
            if text.count(old) != 1:
                raise SystemExit(f'mutation "{fault}": the text to replace is not in dri.sym exactly once')
            copy.write_text(text.replace(old, new))
            if differences(expected, generated_exports(compiler_dir, build, copy, work)):
                print(f'mutation "{fault}": caught')
            else:
                print(f'mutation "{fault}": MISSED')
                problems += 1
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', type=Path, default=ROOT / 'build/mesa-aarch64-dll',
                        help='Vali build directory of Mesa')
    parser.add_argument('--mutation-check', action='store_true', help='Also check broken export lists')
    parser.add_argument('--work', type=Path, help='Directory for the temporary files')
    args = parser.parse_args()

    compiler_dir = Path(os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')).parent
    build = args.mesa_build.resolve()
    dll = build / TARGET_DIR / 'gallium_dri.dll'
    if not dll.exists():
        raise SystemExit(f'{dll} does not exist. Build Mesa as docs/graphics-mesa-build.md says.')

    expected = expected_exports()
    problems = differences(expected, dll_exports(compiler_dir, dll))
    for line in problems:
        print(f'gallium_dri.dll: {line}')
    count = len(problems)
    if args.mutation_check:
        count += check_mutations(compiler_dir, build, expected, args.work)
    if count:
        raise SystemExit(f'mesa_dri_exports_test: FAIL, {count} problems')
    print(f'mesa_dri_exports_test: PASS, {len(expected)} exports')


if __name__ == '__main__':
    main()
