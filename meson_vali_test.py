"""Verify the Vali Meson fork builds, links, and installs Vali DLLs cleanly.

Builds a small two-DLL plus executable fixture with the standalone Meson
zipapp (or an explicit --meson path) against the AArch64 Vali cross file and
SDK, then checks:
- Unsupported GNU linker flags fail link checks via -Wl,-WX without leaking
  -WX into real link commands.
- DLLs link without a user dllmain (exercising the weak default in libcrt).
- Shared libraries are named <name>.dll with import library <name>.dll.lib,
  and export only symbols listed in vs_module_defs.
- Thin static archives link via per-file -Wl,-wholearchive:.
- Downstream DLLs and executables link against <name>.dll.lib and import
  functions from <name>.dll.
- cc.find_library() finds Vali SDK import libraries (.dll.lib).
- meson install puts DLLs in bin/, import libraries in lib/, and pkg-config
  files in lib/pkgconfig/ with -l<name>.dll.

Example:

    python3 testing/meson_vali_test.py \\
        --meson build/meson-vali.pyz \\
        --sdk build/valisdk/aarch64
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CROSS_FILE = ROOT / 'cmake/meson/vali-aarch64.ini'


def readobj(valicc: Path, option: str, path: Path) -> str:
    result = subprocess.run(
        [str(valicc / 'bin/llvm-readobj'), option, str(path)],
        check=True,
        capture_output=True,
        text=True,
    )
    return result.stdout


def coff_exports(valicc: Path, dll: Path) -> set[str]:
    return {
        line.strip()[len('Name: '):]
        for line in readobj(valicc, '--coff-exports', dll).splitlines()
        if line.strip().startswith('Name: ')
    }


def coff_imports(valicc: Path, pe: Path) -> dict[str, list[str]]:
    imports: dict[str, list[str]] = {}
    current = None
    for line in readobj(valicc, '--coff-imports', pe).splitlines():
        text = line.strip()
        if text.startswith('Name: '):
            current = imports.setdefault(text[len('Name: '):], [])
        elif text.startswith('Symbol: ') and current is not None:
            current.append(text[len('Symbol: '):].split(' ')[0])
        elif text == '}':
            current = None
    return imports


def write_fixture(src: Path) -> None:
    (src / 'helper.c').write_text(
        'int helper_value(void) { return 41; }\n'
        'int helper_hidden(void) { return 99; }\n',
        encoding='utf-8',
    )
    (src / 'core.c').write_text(
        'extern int helper_value(void);\n'
        'int core_entry(void) { return helper_value() + 1; }\n',
        encoding='utf-8',
    )
    (src / 'core.def').write_text(
        'EXPORTS\n\tcore_entry\n\thelper_value\n',
        encoding='utf-8',
    )
    (src / 'front.c').write_text(
        'extern int core_entry(void);\n'
        'int front_call(void) { return core_entry(); }\n',
        encoding='utf-8',
    )
    (src / 'front.def').write_text(
        'EXPORTS\n\tfront_call\n',
        encoding='utf-8',
    )
    (src / 'app.c').write_text(
        'extern int front_call(void);\n'
        'int main(void) { return front_call() == 42 ? 0 : 1; }\n',
        encoding='utf-8',
    )
    (src / 'meson.build').write_text(
        """project('vali_dll_fixture', 'c', default_options : ['default_library=static'])

cc = meson.get_compiler('c')
assert(host_machine.system() == 'vali', 'expected vali host_machine')
assert(cc.get_linker_id() == 'ld.lld.vali', 'expected ld.lld.vali linker')

# GNU linker flags must fail link checks via -Wl,-WX.
assert(not cc.has_link_argument('-Wl,-Bsymbolic'), '-Bsymbolic should fail link check')
assert(not cc.has_link_argument('-Wl,--gc-sections'), '--gc-sections should fail link check')
assert(not cc.links('int main(void) { return 0; }', args : '-Wl,--build-id=sha1'),
       '--build-id should fail link check')

# Vali COFF supports dllexport/dllimport and .dll.lib discovery.
assert(cc.has_function_attribute('dllexport'), 'dllexport attribute should be supported')
dep_zlib_lib = cc.find_library('zlib', required : true)

libhelper = static_library('helper', 'helper.c', gnu_symbol_visibility : 'hidden')

libcore = shared_library(
  'vali_core',
  'core.c',
  link_whole : libhelper,
  vs_module_defs : 'core.def',
  gnu_symbol_visibility : 'hidden',
  name_prefix : '',
  install : true,
)

libfront = shared_library(
  'vali_front',
  'front.c',
  link_with : libcore,
  dependencies : dep_zlib_lib,
  vs_module_defs : 'front.def',
  gnu_symbol_visibility : 'hidden',
  name_prefix : '',
  install : true,
)

pkg = import('pkgconfig')
pkg.generate(
  name : 'vali-front',
  filebase : 'vali-front',
  description : 'Vali DLL fixture',
  version : '1.0.0',
  libraries : libfront,
)

executable('vali_app', 'app.c', link_with : libfront, install : true)
""",
        encoding='utf-8',
    )


def run_checked(cmd: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if result.returncode != 0:
        raise SystemExit(
            f'command failed ({result.returncode}): {" ".join(cmd)}\n'
            f'--- stdout ---\n{result.stdout}\n--- stderr ---\n{result.stderr}'
        )
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--meson', type=Path, default=ROOT / 'build/meson-vali.pyz',
                        help='Path to the Vali Meson executable or zipapp')
    parser.add_argument('--valicc', type=Path, default=Path('/usr/local/valicc'),
                        help='Vali cross-compiler root')
    parser.add_argument('--sdk', type=Path, default=ROOT / 'build/valisdk/aarch64',
                        help='Installed AArch64 Vali SDK')
    args = parser.parse_args()

    meson_bin = args.meson.resolve()
    valicc = args.valicc.resolve()
    sdk = args.sdk.resolve()

    if not meson_bin.is_file():
        raise SystemExit(f'Meson executable not found: {meson_bin}')
    if not (sdk / 'lib/zlib.dll.lib').is_file():
        raise SystemExit(f'SDK missing lib/zlib.dll.lib: {sdk}')

    with tempfile.TemporaryDirectory(prefix='vali-meson-test-') as tmp:
        root = Path(tmp)
        src = root / 'src'
        build = root / 'build'
        stage = root / 'stage'
        paths_ini = root / 'paths.ini'
        src.mkdir()
        write_fixture(src)
        paths_ini.write_text(
            f"[constants]\nvalicc = '{valicc}'\nsdk = '{sdk}'\n",
            encoding='utf-8',
        )

        run_checked([
            sys.executable, str(meson_bin), 'setup', str(build), str(src),
            '--cross-file', str(paths_ini),
            '--cross-file', str(CROSS_FILE),
        ])

        ninja_text = (build / 'build.ninja').read_text(encoding='utf-8')
        assert '-Wl,-WX' not in ninja_text, 'link-check flag -Wl,-WX leaked into build.ninja'
        assert '-Wl,-wholearchive:libhelper.a' in ninja_text, 'expected per-file -wholearchive: in build.ninja'
        assert '-Wl,-def:' in ninja_text, 'expected -Wl,-def: in build.ninja'
        assert '-Wl,-implib:' in ninja_text, 'expected -Wl,-implib: in build.ninja'

        run_checked(['ninja', '-C', str(build)])
        run_checked([sys.executable, str(meson_bin), 'install', '-C', str(build), '--destdir', str(stage)])

        core_dll = stage / 'usr/local/bin/vali_core.dll'
        front_dll = stage / 'usr/local/bin/vali_front.dll'
        core_lib = stage / 'usr/local/lib/vali_core.dll.lib'
        front_lib = stage / 'usr/local/lib/vali_front.dll.lib'
        app_bin = stage / 'usr/local/bin/vali_app'
        pc_file = stage / 'usr/local/lib/pkgconfig/vali-front.pc'

        for expected in (core_dll, front_dll, core_lib, front_lib, app_bin, pc_file):
            assert expected.is_file(), f'missing installed file: {expected}'

        core_exp = coff_exports(valicc, core_dll)
        assert core_exp == {'core_entry', 'helper_value'}, f'unexpected core exports: {core_exp}'

        front_exp = coff_exports(valicc, front_dll)
        assert front_exp == {'front_call'}, f'unexpected front exports: {front_exp}'

        front_imp = coff_imports(valicc, front_dll)
        assert front_imp.get('vali_core.dll') == ['core_entry'], f'unexpected front imports: {front_imp}'

        app_imp = coff_imports(valicc, app_bin)
        assert app_imp.get('vali_front.dll') == ['front_call'], f'unexpected app imports: {app_imp}'

        pc_text = pc_file.read_text(encoding='utf-8')
        assert '-lvali_front.dll' in pc_text, f'unexpected pkg-config Libs:\n{pc_text}'

    print('meson_vali_test.py: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
