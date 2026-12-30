"""Test the setup of the PS/2 controller, its ports and the keyboard on a POSIX host.

testing/ps2_port_test.c runs the real main.c, port.c and keyboard.c of modules/input/ps2
against a model of the controller. With --mutation-check, each change of the driver must
make the test fail with a check line. The mutated copies are written to a temporary
directory. The working tree is never changed.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'modules/input/ps2'
SOURCES = {'main.c': 'PS2_MAIN_SOURCE', 'port.c': 'PS2_PORT_SOURCE', 'devices/keyboard.c': 'PS2_KEYBOARD_SOURCE'}

# (file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    ('main.c', '    if (response == PS2_FAILED_COMMAND) {', '    if (0) {', 'a silent controller goes on'),
    ('main.c', '    if (response == PS2_FAILED_COMMAND) {', '    if (1) {', 'a wrong self test answer ends the setup'),
    ('main.c', '        ERROR("PS2: the controller does not take its configuration 0x%x, giving up", temp);\n'
     '        return OS_EUNKNOWN;\n', '', 'a controller that does not take its configuration goes on'),
    ('main.c', '        ERROR("PS2: the controller does not take its configuration 0x%x, giving up", temp);\n', '',
     'a configuration that is not taken is silent'),
    ('main.c', '        WARNING("PS2: reading the configuration (0x%x) got 0x%x", PS2_GET_CONFIGURATION, temp);\n', '',
     'a configuration that cannot be read is silent'),
    ('main.c', '        ERROR("PS2: controller command 0x%x is sent although the last byte was not taken", Command);\n', '',
     'a command to a busy controller is silent'),
    ('main.c', '            if (oserr != OS_ENOENT) {', '            if (1) {', 'an empty port is a warning'),
    ('port.c', '    if (portIndex != 0) {\n        DEBUG(', '    if (0) {\n        DEBUG(',
     'an empty second port is a warning'),
    ('port.c', '    if (portIndex != 0) {\n        DEBUG(', '    if (1) {\n        DEBUG(',
     'a failing step of the first port is no warning'),
    ('port.c', '        __LogPortStep(portIndex, "disable scanning", PS2_DISABLE_SCANNING, response);\n',
     '        __LogPortStep(portIndex, "disable scanning", PS2_DISABLE_SCANNING, response);\n        return 0xFFFFFFFF;\n',
     'a keyboard that keeps scanning is given up'),
    ('port.c', '            port->Index == 0 ? PS2_INTERFACETEST_PORT1 : PS2_INTERFACETEST_PORT2, response);\n',
     '            port->Index == 0 ? PS2_INTERFACETEST_PORT1 : PS2_INTERFACETEST_PORT2, response);\n'
     '        return OS_EUNKNOWN;\n', 'a failed interface test ends the setup'),
    ('port.c', '        __LogPortStep(port->Index, "reset", PS2_RESET_PORT, response);\n        if (port->Index != 0) {',
     '        __LogPortStep(port->Index, "reset", PS2_RESET_PORT, response);\n        if (1) {',
     'a keyboard that does not answer the reset is given up'),
    ('port.c', '        if (port->Index != 0) {\n            DEBUG("PS2: the controller has no second port',
     '        if (0) {\n            DEBUG("PS2: the controller has no second port',
     'a controller with one port logs an error'),
    ('port.c', '        ERROR("PS2: port %i: reserving the interrupt failed: %u%s", port->Index, status,\n'
     '            status == OS_EBUSY ? " (the line is taken)" : "");\n', '', 'a refused interrupt is silent'),
    ('port.c', '    ERROR("PS2: port %i: %s failed for the interrupt: %u", port->Index, step, status);\n', '',
     'a failing interrupt step is silent'),
    ('port.c', '    step = "enabling";\n', '', 'the wrong interrupt step is named'),
    ('port.c', '    tempValue &= ~(PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ);\n', '',
     'the interrupts that the self test turned on stay on'),
    ('port.c', '    tempValue &= ~(PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ);\n',
     '    tempValue |= (1 << port->Index);\n', 'a port raises its line while the driver polls'),
    ('port.c', '    step = "turning it on at the controller";\n    status = PS2EnablePortInterrupt(port->Index);\n', '',
     'the interrupt of a port is never turned on'),
    ('port.c', '    step = "enabling";\n',
     '    (void)PS2EnablePortInterrupt(port->Index);\n    step = "enabling";\n',
     'the controller raises the line before the driver has it'),
    ('port.c', '    step = "turning it on at the controller";\n', '', 'the wrong step is named for the controller'),
    ('main.c', '    return PS2WriteConfiguration(Ps2Controller->Configuration | interrupt);\n',
     '    return PS2WriteConfiguration(interrupt);\n', 'the second port turns the interrupt of the first one off'),
    ('main.c', '    return PS2WriteConfiguration(Ps2Controller->Configuration | interrupt);\n',
     '    PS2SendCommand(PS2_GET_CONFIGURATION);\n    return PS2WriteConfiguration(PS2ReadData(0) | interrupt);\n',
     'the configuration is read while a handler takes the bytes'),
    ('main.c', 'portIndex == 0 ? PS2_CONFIG_PORT1_IRQ : PS2_CONFIG_PORT2_IRQ;',
     'portIndex != 0 ? PS2_CONFIG_PORT1_IRQ : PS2_CONFIG_PORT2_IRQ;', 'the interrupt of the other port is turned on'),
    ('main.c', '    Ps2Controller->Configuration = configuration;\n', '', 'the configuration is not remembered'),
    ('port.c', '    if (cleanupStatus != OS_EOK) {', '    if (0) {', 'a failed release of the interrupt is silent'),
    ('port.c', '    WARNING("PS2: port %i: command 0x%x got 0x%x after %i retries",\n'
     '        port->Index, command->Command, command->Buffer[0], command->RetryCount);\n', '    (void)command;\n',
     'a refused keyboard command is silent'),
    ('port.c', '        WARNING("PS2: port %i: command 0x%x was not sent, the controller takes no byte (%u)",\n'
     '            port->Index, commandValue, osStatus);\n', '', 'a keyboard command that is not sent is silent'),
    ('devices/keyboard.c', '        WARNING("PS2KeyboardInitialize: failed to enable scanning");\n',
     '        return OS_EUNKNOWN;\n', 'a keyboard that does not take the last command is a failure'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-ps2-port-') as directory:
        # main.c includes the driver and input servers, and libddk's converters
        # include the client headers of every system and contract protocol.
        contracts = sorted((ROOT / 'protocols').glob('*.gr')) + sorted((ROOT / 'protocols/contracts').glob('*.gr'))
        for contract in contracts:
            sides = ['--client'] + (['--server'] if contract.name in ('driver.gr', 'input.gr') else [])
            subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'), '--service', str(contract),
                            '--out', directory, '--lang-c', *sides], check=True, stdout=subprocess.DEVNULL)
        command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING', '-DMOLLENOS',
                   '-D__time64_t=int64_t', '-fms-extensions', '-Wno-macro-redefined', '-ffunction-sections',
                   '-fdata-sections', '-Wl,--gc-sections', '-fsanitize=address,undefined',
                   '-fno-sanitize-recover=all', '-g', '-I' + directory]
        command += ['-I' + str(ROOT / path) for path in
                    ('librt/libc/include', 'librt/libos/include', 'librt/libds/include', 'librt/libddk/system/include',
                     'librt/libgracht/include', 'librt/libusb/include', 'modules/input/ps2',
                     'modules/input/ps2/devices')]
        binary = str(Path(directory) / 'test')
        command += [str(ROOT / 'testing/ps2_port_test.c'), '-o', binary]
        subprocess.run(command, check=True)
        subprocess.run([binary], check=True, timeout=60)
        if not args.mutation_check:
            return
        for name, before, after, reason in MUTATIONS:
            source = (DRIVER / name).read_text()
            if source.count(before) != 1:
                raise RuntimeError(f'The text of the mutation is not in {name} once: {reason}')
            mutant = Path(directory) / 'mutant.c'
            mutant.write_text(source.replace(before, after))
            subprocess.run(command + [f'-D{SOURCES[name]}="{mutant}"'], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=60)
            if result.returncode == 0:
                raise RuntimeError('Undetected mutation: ' + reason)
            if not any(line.startswith('line ') for line in result.stdout.splitlines()):
                raise RuntimeError('Mutation failed no check: ' + reason + '\n' + result.stderr)
            print('Rejected mutation: ' + reason)


if __name__ == '__main__':
    main()
