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
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'librt/libddk/hid'
SOURCES = ('hid.c', 'report_parser.c', 'report_handler.c')
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
parser.add_argument('--cmocka-dir', type=Path,
                    help='cmocka installation (include/ and lib/libcmocka.a) for hid_parser_test.c')
args = parser.parse_args()

for path in sorted(CORE.rglob('*.[ch]')):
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
             ('librt/libc/include', 'librt/libos/include', 'librt/libds/include', 'librt/libddk/system/include', 'librt/libddk/hid/include')]
    for source in SOURCES:
        subprocess.run(base + ['-c', str(CORE / source), '-o', str(Path(directory) / (source + '.o'))],
                       check=True)
    print('HID core: the sources build without USB headers')

    flags = base + ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-D__TRACE']

    def build_and_run(sources):
        """Builds hid_core_test.c with the core sources, the given ones (file
        name to text) in place of the real ones, and runs it. Each call works
        in a directory of its own. A build that fails and a test that does
        not end stop the runner."""
        copy = Path(tempfile.mkdtemp(prefix='core-', dir=directory))
        binary = str(copy / 'hid_core_test')
        shutil.copytree(CORE, copy, dirs_exist_ok=True)
        for name, content in sources.items():
            (copy / name).write_text(content)
        subprocess.run(flags + ['-I' + str(copy / 'include'), '-I' + str(copy), str(ROOT / 'testing/hid_core_test.c')] +
                       [str(copy / source) for source in SOURCES] + ['-o', binary], check=True)
        return subprocess.run([binary], capture_output=True, text=True, timeout=300)

    result = build_and_run({})
    print(result.stdout, end='')
    if result.returncode != 0:
        print(result.stderr)
        raise RuntimeError('hid_core_test failed')

    if args.cmocka_dir is not None:
        parser_binary = str(Path(directory) / 'hid_parser_test')
        subprocess.run(base + ['-fsanitize=address,undefined', '-g', '-I' + str(CORE / 'include'), '-I' + str(CORE),
                               '-I' + str(args.cmocka_dir / 'include'),
                               str(ROOT / 'testing/hid_parser_test.c')] +
                       [str(CORE / source) for source in SOURCES] +
                       [str(args.cmocka_dir / 'lib/libcmocka.a'), '-o', parser_binary], check=True)
        subprocess.run([parser_binary], check=True, timeout=30)

    if args.mutation_check:
        sources = {name: (CORE / name).read_text() for name in SOURCES + ('report.h',)}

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
            # The old constant, which is the usage of a slider.
            'wheel with the usage of a slider': change(
                'report.h', '#define HID_REPORT_USAGE_WHEEL              0x38',
                '#define HID_REPORT_USAGE_WHEEL              0x36'),
            'wheel not handled': change(
                'report_handler.c', '        case HID_REPORT_USAGE_Z_AXIS:\n        case HID_REPORT_USAGE_WHEEL: {',
                '        case HID_REPORT_USAGE_Z_AXIS: {'),
            'Z axis not handled': change(
                'report_handler.c', '        case HID_REPORT_USAGE_Z_AXIS:\n', ''),
            'sign of the wheel lost': change(
                'report_handler.c', '                relativeValue = __SignExtend(value, numberOfValueBits);\n',
                '                relativeValue = usage == HID_REPORT_USAGE_WHEEL ? (int64_t)value :\n'
                '                    __SignExtend(value, numberOfValueBits);\n'),
            'wheel turned around': change(
                'report_handler.c', '                relativeValue = __SignExtend(value, numberOfValueBits);\n',
                '                relativeValue = __SignExtend(value, numberOfValueBits);\n'
                '                if (usage == HID_REPORT_USAGE_WHEEL) relativeValue = -relativeValue;\n'),
            # The wheel of 8 bits gets the 16 bits of X and Y.
            'wheel with the bit count of another field': change(
                'report_handler.c', '                relativeValue = __SignExtend(value, numberOfValueBits);\n',
                '                relativeValue = __SignExtend(value,\n'
                '                    usage == HID_REPORT_USAGE_WHEEL ? 16 : numberOfValueBits);\n'),
            'wheel sign extended one bit short': change(
                'report_handler.c', '                relativeValue = __SignExtend(value, numberOfValueBits);\n',
                '                relativeValue = __SignExtend(value,\n'
                '                    usage == HID_REPORT_USAGE_WHEEL ? numberOfValueBits - 1 : numberOfValueBits);\n'),
            'wheel written to Y': change(
                'report_handler.c', '                else if (usage == HID_REPORT_USAGE_Y_AXIS) {',
                '                else if (usage == HID_REPORT_USAGE_Y_AXIS || usage == HID_REPORT_USAGE_WHEEL) {'),
            'wheel written to X': change(
                'report_handler.c', '                if (usage == HID_REPORT_USAGE_X_AXIS) {',
                '                if (usage == HID_REPORT_USAGE_X_AXIS || usage == HID_REPORT_USAGE_WHEEL) {'),
            'same wheel value sent once': change(
                'report_handler.c', '            if (relativeValue != 0) {',
                '            if (relativeValue != 0 && (usage != HID_REPORT_USAGE_WHEEL || value != oldValue)) {'),
            'wheel without movement not sent': change(
                'report_handler.c', ' || context.EventData.PointerEvent.rel_y ||\n'
                '         context.EventData.PointerEvent.rel_z)) {',
                ' || context.EventData.PointerEvent.rel_y)) {'),
            'Z counts before the wheel': change(
                'report_handler.c',
                '                    context->EventData.PointerEvent.rel_z = (int16_t)(relativeValue & 0xFFFF);\n',
                '                    if (context->EventData.PointerEvent.rel_z == 0)\n'
                '                        context->EventData.PointerEvent.rel_z = (int16_t)(relativeValue & 0xFFFF);\n'),
            'wheel at rest replaces Z': change(
                'report_handler.c', '            if (relativeValue != 0) {',
                '            if (relativeValue != 0 || usage == HID_REPORT_USAGE_WHEEL) {'),
            'wheel line repeats': change(
                'report_handler.c', '        if (state->FirstWheelValue == 0 && ', '        if ('),
            'wheel line again after a move': change(
                'report_handler.c', '        if (state->FirstWheelValue == 0 && ',
                '        if (context.EventData.PointerEvent.rel_z == 0) {\n'
                '            state->FirstWheelValue = 0;\n'
                '        }\n'
                '        if (state->FirstWheelValue == 0 && '),
            'wheel line with the value of Y': change(
                'report_handler.c', '            state->FirstWheelValue = context.EventData.PointerEvent.rel_z;\n',
                '            state->FirstWheelValue = context.EventData.PointerEvent.rel_y != 0 ?\n'
                '                context.EventData.PointerEvent.rel_y : context.EventData.PointerEvent.rel_z;\n'),
            'wheel line without the wheel': change(
                'report_handler.c', 'state->FirstWheelValue == 0 && context.EventData.PointerEvent.rel_z != 0',
                'state->FirstWheelValue == 0'),
            'first wheel value kept after the end': change(
                'hid.c', '    state->FirstWheelValue  = 0;\n', ''),
        }
        for name, changed in mutations.items():
            result = build_and_run(changed)
            if result.returncode == 0:
                raise RuntimeError('Undetected mutation: ' + name)
            # A crash or a sanitizer report says nothing about the rule.
            if not result.stdout.startswith(('line ', 'event ')):
                raise RuntimeError('Mutation failed no check: ' + name + '\n' + result.stderr)
            print('Rejected mutation: ' + name)
