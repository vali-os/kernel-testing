"""Test the PS/2 mouse fast handler and event handler on a POSIX host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-ps2-mouse-') as directory:
    subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                    '--service', str(ROOT / 'protocols/contracts/input.gr'),
                    '--out', directory, '--lang-c', '--server'], check=True)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-fms-extensions',
             '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections',
             '-Wl,--gc-sections', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-g', '-I' + directory]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libgracht/include',
               'modules/input/ps2/devices')]
    binary = str(Path(directory) / 'test')
    command = flags + [str(ROOT / 'testing/ps2_mouse_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, timeout=30)
    if args.mutation_check:
        source = (ROOT / 'modules/input/ps2/devices/mouse.c').read_text()
        signal = '((index + 1) % breakAtBytes) == 0'
        drain = '(port->ResponseWriteIndex - index) >= bytesRequired'
        moveY = '(int16_t)(((buffer[0] << 3) & 0x100) - buffer[2])'
        oldMoveY = '(int16_t)(buffer[2] - ((buffer[0] << 3) & 0x100))'
        moveX = '(int16_t)(buffer[1] - ((buffer[0] << 4) & 0x100))'
        wheel8 = '(int16_t)-(int8_t)buffer[3]'
        wheel4 = '(int16_t)-wheel'
        extend = 'if (wheel & PS2_MOUSE_WHEEL_SIGN) {'
        mask = 'int wheel = buffer[3] & PS2_MOUSE_WHEEL_MASK;'
        event = 'if (rel_x || rel_y || rel_z) {'
        mutations = {
            # The code before the signs were matched to those of a USB mouse.
            'signs of the PS/2 packet': source.replace(moveY, oldMoveY).replace(
                wheel8, '(int16_t)(int8_t)buffer[3]').replace(wheel4, '(int16_t)(buffer[3] & 0xF)'),
            'y not turned around': source.replace(moveY, oldMoveY),
            'sign bit of y ignored': source.replace(moveY, '(int16_t)-buffer[2]'),
            'sign bit of x used for y': source.replace(moveY, moveY.replace('<< 3', '<< 4')),
            'y taken as a signed byte': source.replace(moveY, '(int16_t)-(int8_t)buffer[2]'),
            'x turned around': source.replace(moveX, '(int16_t)-' + moveX),
            'wheel of 8 bits not turned around': source.replace(wheel8, '(int16_t)(int8_t)buffer[3]'),
            'wheel of 8 bits without a sign': source.replace(wheel8, '(int16_t)-buffer[3]'),
            'wheel value -128 overflows': source.replace(wheel8, '(int8_t)-(int8_t)buffer[3]'),
            'wheel of 4 bits not turned around': source.replace(wheel4, '(int16_t)wheel'),
            'wheel of 4 bits not sign extended': source.replace(extend, 'if (0) {'),
            'wheel of 4 bits with the extra buttons': source.replace(mask, 'int wheel = buffer[3];'),
            'wheel without a move not sent': source.replace(event, 'if (rel_x || rel_y) {'),
            # The old code signalled on the first byte of each packet.
            'signal on the first byte': source.replace(signal, '!(index % breakAtBytes)'),
            # The old check wrapped below 0 with less than a packet stored.
            'drain check wraps': source.replace(
                drain, 'index <= (port->ResponseWriteIndex - bytesRequired)'),
        }
        assert source.count(signal) == 1
        assert source.count(drain) == 1
        for text in (moveY, moveX, wheel8, wheel4, extend, mask, event):
            assert source.count(text) == 1, text
        for name, body in mutations.items():
            # Each mutant has a directory of its own. One that does not build or
            # does not end stops the runner.
            mutant = Path(tempfile.mkdtemp(prefix='mutant-', dir=directory)) / 'mouse.c'
            mutant.write_text(body)
            binary = str(mutant.parent / 'test')
            subprocess.run(command[:-1] + [binary, f'-DPS2_MOUSE_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=300)
            if result.returncode == 0:
                raise RuntimeError('Undetected mutation: ' + name)
            # A crash or a sanitizer report says nothing about the rule.
            if not any(line.startswith('line ') for line in result.stdout.splitlines()):
                raise RuntimeError('Mutation failed no check: ' + name + '\n' + result.stderr)
            print('Rejected mutation: ' + name)
