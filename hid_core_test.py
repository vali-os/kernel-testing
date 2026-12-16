"""Test the HID core library (modules/input/hid-common) alone on a POSIX host.

1. No file of the core names USB or the input contract, and each source
   builds without any USB include path. A directory with USB headers that
   stop the build comes first on the include path, so an include of one
   fails even where the normal include paths would find it.
2. testing/hid_core_test.c runs the core with ASan and UBSan, as a transport
   other than USB uses it.
3. With --cmocka-dir, testing/hid_parser_test.c runs against the core.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'modules/input/hid-common'
SOURCES = ('hid.c', 'report_parser.c', 'report_handler.c')
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
parser.add_argument('--cmocka-dir', type=Path,
                    help='cmocka installation (include/ and lib/libcmocka.a) for hid_parser_test.c')
args = parser.parse_args()

for path in sorted(CORE.glob('*.[ch]')):
    text = path.read_text()
    for pattern in (r'(?i)usb', r'ctt_', r'\bgracht'):
        if re.search(pattern, text):
            raise RuntimeError(f'{path.name} names {pattern}, the HID core must not know its transport')

with tempfile.TemporaryDirectory(prefix='vali-hid-common-') as directory:
    # Headers that stop the build when anything includes them.
    poison = Path(directory) / 'poison'
    for header in ('usb/usb.h', 'usb/definitions.h', 'usb/convert.h', 'ddk/devices/usb.h'):
        (poison / header).parent.mkdir(parents=True, exist_ok=True)
        (poison / header).write_text('#error "a USB header in the HID core"\n')
    base = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING', '-DMOLLENOS',
            '-D__time64_t=int64_t', '-fms-extensions', '-Wno-macro-redefined',
            '-Werror=implicit-function-declaration', '-I' + str(poison)]
    base += ['-I' + str(ROOT / path) for path in
             ('librt/libc/include', 'librt/libos/include', 'librt/libds/include', 'librt/libddk/include')]
    for source in SOURCES:
        subprocess.run(base + ['-c', str(CORE / source), '-o', str(Path(directory) / (source + '.o'))],
                       check=True)
    print('HID core: the sources build without USB headers')

    flags = base + ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-D__TRACE']
    binary = str(Path(directory) / 'hid_core_test')

    def build_and_run(sources):
        """Builds hid_core_test.c with the core sources, the given ones (file
        name to text) in place of the real ones, and runs it. Returns the
        result, or None on a timeout."""
        copy = Path(directory) / 'core'
        copy.mkdir(exist_ok=True)
        for path in CORE.iterdir():
            (copy / path.name).write_text(sources.get(path.name, path.read_text()))
        subprocess.run(flags + ['-I' + str(copy), str(ROOT / 'testing/hid_core_test.c')] +
                       [str(copy / source) for source in SOURCES] + ['-o', binary], check=True)
        try:
            return subprocess.run([binary], capture_output=True, text=True, timeout=30)
        except subprocess.TimeoutExpired:
            return None

    result = build_and_run({})
    print(result.stdout, end='')
    if result.returncode != 0:
        print(result.stderr)
        raise RuntimeError('hid_core_test failed')

    if args.cmocka_dir is not None:
        parser_binary = str(Path(directory) / 'hid_parser_test')
        subprocess.run(base + ['-fsanitize=address,undefined', '-g', '-I' + str(CORE),
                               '-I' + str(args.cmocka_dir / 'include'),
                               str(ROOT / 'testing/hid_parser_test.c')] +
                       [str(CORE / source) for source in SOURCES] +
                       [str(args.cmocka_dir / 'lib/libcmocka.a'), '-o', parser_binary], check=True)
        subprocess.run([parser_binary], check=True, timeout=30)

    if args.mutation_check:
        sources = {name: (CORE / name).read_text() for name in SOURCES}

        def change(name, before, after):
            assert sources[name].count(before) == 1, before
            return {name: sources[name].replace(before, after)}

        mutations = {
            # A short report is not padded, so stale bytes of the report
            # before it are read.
            'short report not padded': change(
                'report_handler.c', '    memset(state->Report + length, 0, state->ReportLength - length);\n', ''),
            # The report is not kept, so every report is compared with zeros.
            'previous report not kept': change(
                'report_handler.c', '    state->PreviousReport = state->Report;\n    state->Report = previous;\n', ''),
            # The first-report line comes with every report.
            'first-report line repeats': change(
                'report_handler.c', '        state->InputState = HID_INPUT_STARTED;\n', ''),
            # Events go nowhere.
            'button events dropped': change(
                'report_handler.c',
                '                        state->Events.Button(state->Events.Context, keycode, modifiers);', ''),
            # The pointer collection is described as other.
            'pointer not named': change(
                'hid.c', '                return __COLLECTION_POINTER;', '                return __COLLECTION_OTHER;'),
            # The input reports are missing from the description.
            'reports not described': change(
                'hid.c', '    if (used < size) {\n        snprintf(', '    if (0) {\n        snprintf('),
            # Reports are not counted.
            'reports not counted': change(
                'report_parser.c', '            state->InputReportCount++;', ''),
            # A descriptor without input reports keeps no description of a
            # report, but the handler takes one.
            'report without inputs handled': change(
                'report_handler.c', '    if (state->Collection == NULL || state->ReportLength == 0) {',
                '    if (state->Collection == NULL) {'),
        }
        for name, changed in mutations.items():
            result = build_and_run(changed)
            if result is not None and result.returncode == 0:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: ' + name)
