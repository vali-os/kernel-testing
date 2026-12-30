"""Host test of the input board test program (testing/target/inputtest).

testing/inputtest_test.c runs the program unchanged against a model of deviced
and of the input drivers, with a clock that only moves when the program waits.
The code that the generator makes from protocols/device.gr and
protocols/contracts/input.gr gives the types of the calls.

--mutation-check puts one fault at a time into a copy of the program and checks
that the test fails. The tree is only read.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import sdtransfer_image

TESTING = Path(__file__).resolve().parent
ROOT = TESTING.parent
PROGRAM = sdtransfer_image.PROGRAMS['inputtest']
CONTRACTS = ('protocols/device.gr', 'protocols/contracts/input.gr')

FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fms-extensions', '-DTESTING',
         '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-Wno-unused-function', '-Wno-unused-parameter',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all']

# The options of the second build. inputtest_test.c knows the time.
SCREEN_ARGUMENTS = '120 screen'

# The longest time that a compiler or the test may take. It only ends a run that hangs.
HANG_SECONDS = 1200

# Each fault: its name, the file, its text (found exactly once), and the new text.
MUTATIONS = (
    ('a key code has another name', 'key_names.c', '[code] = #code', '[code] = "VK_0"'),
    ('a number past the last key code is read', 'key_names.c', 'keyCode >= VK_KEYCOUNT || ', ''),
    ('the number 0 has a name', 'key_names.c', ' || g_names[keyCode] == NULL', ''),
    ('a release keeps the modifier', 'modifiers.c', 'held & ~bit', 'held'),
    ('a press forgets the other modifiers', 'modifiers.c', 'held | bit', 'bit'),
    ('the right shift key is the left one', 'modifiers.c', 'return VK_MODIFIER_RSHIFT;', 'return VK_MODIFIER_LSHIFT;'),
    ('the right alt key is no modifier', 'modifiers.c',
     '        case VK_RALT:     return VK_MODIFIER_RALT;\n', ''),
    ('only the left control key counts', 'modifiers.c', '(VK_MODIFIER_LCTRL | VK_MODIFIER_RCTRL)', 'VK_MODIFIER_LCTRL'),
    ('no plus between control and alt', 'modifiers.c', 'control && alt ? "+" : ""', '""'),
    ('a device is listed twice', 'devices.c',
     '    if (device == NULL) {\n        if (devices->Count', '    {\n        if (devices->Count'),
    ('a second announcement counts as new', 'devices.c', 'return InputArrivalKnown;', 'return InputArrivalNew;'),
    ('another driver of a device is ignored', 'devices.c', ' && device->DriverId == driverId) {', ') {'),
    ('a device that is back is ignored', 'devices.c', 'device->State == InputDevicePresent && device->DriverId',
     'device->DriverId'),
    ('the full list is written past', 'devices.c', 'if (devices->Count == INPUT_DEVICES_MAX) {',
     'if (devices->Count > INPUT_DEVICES_MAX) {'),
    ('a removed device stays', 'devices.c', '    device->State = InputDeviceLeft;\n', ''),
    ('a removed keyboard keeps shift', 'devices.c', '    device->Held = 0;\n', ''),
    ('a removed device is found', 'devices.c', 'device != NULL && device->State == InputDevicePresent ? device : NULL',
     'device'),
    ('only the last device holds modifiers', 'devices.c', 'held |= devices', 'held = devices'),
    ('a removed device is asked', 'devices.c', 'device->State != InputDevicePresent || device->Types',
     'device->Types'),
    ('a device with a type is asked again', 'devices.c', 'device->Types != 0 || ', ''),
    ('a device is asked for ever', 'devices.c', 'device->Asks == INPUT_DEVICES_ASKS ||\n            ', ''),
    ('no pause between two questions', 'devices.c', 'nowMs + INPUT_DEVICES_ASK_MS', 'nowMs'),
    ('a driver is subscribed to for each device', 'devices.c',
     '.Subscribe = !__IsSubscribed(devices, device->DriverId)', '.Subscribe = true'),
    ('no driver is subscribed to', 'devices.c', '.Subscribe = !__IsSubscribed(devices, device->DriverId)',
     '.Subscribe = false'),
    ('a driver is noted twice', 'devices.c', ' && !__IsSubscribed(devices, driverId)', ''),
    ('the driver list is written past', 'devices.c', 'devices->DriverCount < INPUT_DEVICES_MAX && ', ''),
    ('a mouse button counts as a key', 'summary.c',
     '    if (!InputIsMouseButton(keyCode)) {\n        summary->Keys++;\n    } else if (pressed) {',
     '    summary->Keys++;\n    if (InputIsMouseButton(keyCode) && pressed) {'),
    ('a released button counts as pressed', 'summary.c', '} else if (pressed) {', '} else {'),
    ('the last mouse button is a key', 'summary.c', 'keyCode < VK_LBUTTON + __BUTTON_COUNT',
     'keyCode < VK_LBUTTON + __BUTTON_COUNT - 1'),
    ('the last vertical move is kept', 'summary.c', 'if (summary->FirstVertical == 0) {', 'if (relativeY != 0) {'),
    ('a move without a vertical part is the first', 'summary.c',
     '    if (summary->FirstVertical == 0) {\n', '    if (summary->Pointers == 1U) {\n'),
    ('the wheel is not noted', 'summary.c', '        summary->WheelMoved = true;\n', '        relativeZ = 0;\n'),
    ('every move is the wheel', 'summary.c', 'if (relativeZ != 0) {', 'if (relativeZ != 1) {'),
    ('a missing device is a missing key', 'summary.c', 'return InputVerdictNoDevice;', 'return InputVerdictNoKey;'),
    ('a pass without a key', 'summary.c', '&& summary->Keys == 0) {', '&& false) {'),
    ('a pass without a pointer', 'summary.c', '&& summary->Pointers == 0) {', '&& false) {'),
    ('a missing keyboard is asked for', 'summary.c', '(kinds & INPUT_KIND_KEYBOARD) != 0 && ', ''),
    ('a missing mouse is asked for', 'summary.c', '(kinds & INPUT_KIND_MOUSE) != 0 && ', ''),
    ('a pass without a keyboard and a mouse', 'summary.c',
     '    if (kinds == 0) {\n        return InputVerdictNoKind;\n    }\n', ''),
    ('a pass with a mouse only does not say so', 'summary.c',
     'case INPUT_KIND_MOUSE:    return "PASS (mouse only, no keyboard was found)"',
     'case INPUT_KIND_MOUSE:    return "PASS (keyboard and mouse)"'),
    ('a pass with a keyboard only does not say so', 'summary.c',
     'case INPUT_KIND_KEYBOARD: return "PASS (keyboard only, no mouse was found)"',
     'case INPUT_KIND_KEYBOARD: return "PASS (keyboard and mouse)"'),
    ('a key is asked of a person with a mouse only', 'summary.c',
     'return "move the mouse up, press its left button and turn the wheel";', 'return "press a";'),
    ('only the last device has types', 'devices.c', 'types |= devices', 'types = devices'),
    ('a keyboard is no kind', 'inputtest.c', 'kinds |= INPUT_KIND_KEYBOARD', 'kinds |= 0U'),
    ('a mouse is no kind', 'inputtest.c', 'kinds |= INPUT_KIND_MOUSE', 'kinds |= 0U'),
    ('the person is told before the types are known', 'inputtest.c', '#define __INSTRUCT_MS 2000U',
     '#define __INSTRUCT_MS 0U'),
    ('the person is told only once', 'inputtest.c', 'if (kinds != told && now', 'if (told == __NOTHING_TOLD && now'),
    ('the person is told again and again', 'inputtest.c', '            told = kinds;\n', ''),
    ('devices of other protocols are taken', 'inputtest.c', 'if (protocolId != SERVICE_CTT_INPUT_ID) {',
     'if (false) {'),
    ('a removal is ignored', 'inputtest.c', '    .device_update = __OnDeviceUpdate\n', '    .device_update = NULL\n'),
    ('no type counts as a type', 'inputtest.c', 'device != NULL && type != CTT_INPUT_TYPE_INVALID', 'device != NULL'),
    ('only one type is kept', 'inputtest.c', 'device->Types |= 1U << type', 'device->Types = 1U << type'),
    ('press and release exchanged', 'inputtest.c', '(modifiers & VK_MODIFIER_RELEASED) == 0',
     '(modifiers & VK_MODIFIER_RELEASED) != 0'),
    ('only the own modifiers of a device are logged', 'inputtest.c', 'held = InputDevicesHeld(&g_test.Devices);',
     'held = device != NULL ? device->Held : 0;'),
    ('the modifiers of the event are the state', 'inputtest.c', 'held = InputDevicesHeld(&g_test.Devices);',
     'held = modifiers & 0x3F;'),
    ('events count after the end', 'inputtest.c', '    g_test.State = __TestEnded;\n', ''),
    ('the devices are asked for before the subscription', 'inputtest.c',
     '    if (sys_device_subscribe(GetGrachtClient(), &msg.base) != 0) {',
     '    if (sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, SERVICE_CTT_INPUT_ID) != 0 ||\n'
     '        sys_device_subscribe(GetGrachtClient(), &msg.base) != 0) {'),
    ('the program does not listen', 'inputtest.c', '    g_test.State = __TestListening;\n', ''),
    ('a failed subscription is noted', 'inputtest.c',
     '                  question->DriverId, errno);\n            return;\n',
     '                  question->DriverId, errno);\n'),
    ('the subscription is not noted', 'inputtest.c',
     '        InputDevicesSubscribed(&g_test.Devices, question->DriverId);\n', ''),
    ('the test ends early', 'options.h', '#define INPUT_OPTIONS_SECONDS     60U', '#define INPUT_OPTIONS_SECONDS     59U'),
    ('the time of the options is ignored', 'inputtest.c', 'start + g_test.Options.Seconds * 1000U', 'start + 60U * 1000U'),
    ('the lines for a screen are trace lines', 'inputtest.c', 'OSSYSLOGLEVEL_DEBUG : OSSYSLOGLEVEL_TRACE',
     'OSSYSLOGLEVEL_TRACE : OSSYSLOGLEVEL_TRACE'),
    ('the lines for a serial port are debug lines', 'inputtest.c', 'OSSYSLOGLEVEL_DEBUG : OSSYSLOGLEVEL_TRACE',
     'OSSYSLOGLEVEL_DEBUG : OSSYSLOGLEVEL_DEBUG'),
    ('every move has a line on a screen', 'inputtest.c', '} else if (g_test.Options.Output == InputOutputSerial) {', '} else {'),
    ('the moves are not summed up', 'inputtest.c', 'device->Moves.X += relX;', 'device->Moves.X = relX;'),
    ('the moves are logged again', 'inputtest.c',
     '        g_test.Devices.Devices[i].Moves = (struct InputMoves) { 0 };\n', ''),
    ('a device that did not move has a line', 'inputtest.c', 'if (moves.Events != 0) {', 'if (true) {'),
    ('the last moves are lost', 'inputtest.c', '(now >= nextMoves || now >= end)', '(now >= nextMoves && now < end)'),
    ('the moves have a line each second', 'inputtest.c', '#define __MOVES_MS 2000U', '#define __MOVES_MS 5U'),
    ('no time is taken', 'options.c', 'seconds == 0 || ', ''),
    ('any time is taken', 'options.c', ' || seconds > INPUT_OPTIONS_SECONDS_MAX', ''),
    ('a sign is taken', 'options.c', "    if (line[0] < '0' || line[0] > '9') {\n        return false;\n    }\n", ''),
    ('an unknown word is taken', 'options.c', "    } else if (end[0] != '\\0') {\n        return false;\n    }", '    }'),
    ('the test ends late', 'inputtest.c', 'end - now < INPUT_DEVICES_ASK_MS ? end - now : INPUT_DEVICES_ASK_MS',
     'INPUT_DEVICES_ASK_MS + 7U'),
    ('the subscriptions are kept', 'inputtest.c', 'i < g_test.Devices.DriverCount; i++', 'i < 0U; i++'),
    ('a missing deviced is ignored', 'inputtest.c',
     '        ERROR("inputtest: deviced did not come: %u", status);\n        return status;\n',
     '        ERROR("inputtest: deviced did not come: %u", status);\n'),
    ('a removed device is not marked', 'inputtest.c', '? ", gone" : ""', '? "" : ""'),
    ('the sign of the first move is turned around', 'inputtest.c', 'FirstVertical < 0 ? "negative" : "positive"',
     'FirstVertical > 0 ? "negative" : "positive"'),
)


def generate(directory):
    directory.mkdir()
    for contract in CONTRACTS:
        subprocess.run([sys.executable, '-B', str(ROOT / 'librt/libgracht/generator/parser.py'), '--service',
                        str(ROOT / contract), '--out', str(directory), '--lang-c', '--client'], check=True,
                       cwd=directory, timeout=HANG_SECONDS)


def build_and_run(program, protocols, work):
    """Builds and runs the test with the program in a directory: without options, and with those for
    a screen. Returns the first result that failed, or the last one."""
    result = build_and_run_once(program, protocols, work, [])
    if result.returncode == 0:
        print(result.stdout, end='')
        result = build_and_run_once(program, protocols, work, [f'-D{PROGRAM.arguments_define}="{SCREEN_ARGUMENTS}"'])
    return result


def build_and_run_once(program, protocols, work, options):
    binary = work / 'inputtest-host'
    command = [os.environ.get('CC', 'clang')] + FLAGS + options + ['-isystem', str(protocols), '-I' + str(program)]
    command += ['-I' + str(ROOT / path) for path in (
        'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include')]
    # Only internal/_utils.h comes from here. Every other header of libc is the host's.
    command += ['-idirafter', str(ROOT / 'librt/libc/include')]
    command += [str(program / source) for source in PROGRAM.sources]
    command += [str(TESTING / 'inputtest_test.c'), '-o', str(binary)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=HANG_SECONDS)
    if result.returncode != 0:
        raise SystemExit('building the test failed:\n' + result.stderr)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=HANG_SECONDS)
    # Every failure of the test names itself. Anything else, for example the memory limit of
    # the runner, says nothing about the program and never counts as a found fault.
    if result.returncode != 0 and 'FAIL' not in result.stdout:
        raise SystemExit(f'the test ended with {result.returncode} and named no failure:\n{result.stderr}')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='inputtest-test-') as directory:
        work = Path(directory)
        generate(work / 'protocols')
        result = build_and_run(PROGRAM.directory, work / 'protocols', work)
        print(result.stdout, end='')
        if result.returncode != 0:
            raise SystemExit('the input board test failed on the host\n' + result.stderr)
        if not args.mutation_check:
            return
        copy = work / 'program'
        for name, file, before, after in MUTATIONS:
            shutil.rmtree(copy, ignore_errors=True)
            shutil.copytree(PROGRAM.directory, copy)
            text = (copy / file).read_text()
            if text.count(before) != 1:
                raise SystemExit(f'mutation "{name}": its text is {text.count(before)} times in {file}')
            (copy / file).write_text(text.replace(before, after))
            if build_and_run(copy, work / 'protocols', work).returncode == 0:
                raise SystemExit(f'Mutation was not detected: {name}')
            print(f'Rejected mutation: {name}', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
