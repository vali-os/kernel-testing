#!/usr/bin/env python3
"""Build the loader's boot framebuffer code with a fake firmware mailbox and run it.

With --mutation-check, every listed change to boot/rpi/loader/video.c must
make the test fail."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]

# Each mutation is: name, the exact text in video.c, its replacement.
MUTATIONS = [
    ("alias bits kept",
     "framebuffer->Base = g_videoMessage[bufferAnswer] & __FIRMWARE_ADDRESS_MASK;",
     "framebuffer->Base = g_videoMessage[bufferAnswer];"),
    ("Pi 4 alias not sent",
     "        mailbox->Alias = __FIRMWARE_ALIAS_PI4;",
     "        mailbox->Alias = 0;"),
    ("32-bit depth not checked",
     "    } else if (framebuffer->Depth == __FRAMEBUFFER_DEPTH_32 &&",
     "    } else if (framebuffer->Depth != __FRAMEBUFFER_DEPTH_16 &&"),
    ("no 16-bit request after a refusal",
     "        if (__AllocateFramebuffer(&mailbox, width, height, __FRAMEBUFFER_DEPTH_16, &framebuffer) != OS_EOK ||",
     "        if (__AllocateFramebuffer(&mailbox, width, height, __FRAMEBUFFER_DEPTH_32, &framebuffer) != OS_EOK ||"),
    ("16-bit pixels described as 32-bit",
     "    if (framebuffer->Depth == __FRAMEBUFFER_DEPTH_16) {\n        video->RedPosition = 11;",
     "    if (0) {\n        video->RedPosition = 11;"),
    ("16-bit pitch checked as 2 bytes too few",
     "        bytesPerPixel = 2;",
     "        bytesPerPixel = 1;"),
    ("buffer size not checked",
     "    if (framebuffer->Size < (uint64_t)framebuffer->Pitch * framebuffer->Height ||",
     "    if (0 ||"),
    ("reservation not page aligned",
     "    reservedBase = framebuffer.Base & ~RPI_PAGE_MASK;",
     "    reservedBase = framebuffer.Base;"),
    ("reserved without NO_MAP",
     "        VBOOT_MEMORY_NO_MAP\n    );",
     "        0\n    );"),
    ("stale answer accepted",
     "        if (answer == request) {",
     "        if (answer == request || answer != 0) {"),
    ("buffer code not checked",
     "    if (g_videoMessage[1] != __PROPERTY_CODE_SUCCESS) {",
     "    if (0) {"),
    ("display size not capped",
     "    if (width > __FRAMEBUFFER_MAX_WIDTH) {",
     "    if (0) {"),
    ("loader image overlap allowed",
     "    if (__RangesOverlap(base, length, 0, imageEnd) ||",
     "    if (__RangesOverlap(base, length, 0, imageEnd & 0) ||"),
    ("RGB order ignored",
     "    if (framebuffer->PixelOrder == __PIXEL_ORDER_BGR) {",
     "    if (1) {"),
]


def build(loader, output):
    command = ['clang', '-std=c11', '-fms-extensions', '-Wall', '-Wextra', '-Werror',
               '-g', '-fsanitize=address,undefined', '-no-pie', '-DRPI_LOADER_HOST_TEST',
               '-Wl,--defsym,__rpi_loader_start=0x80000']
    for include in ['boot/include', 'librt/libos/include', 'librt/libc/include']:
        command.extend(['-I', str(ROOT / include)])
    command.extend(['-I', str(loader)])
    command.extend([str(ROOT / 'testing/rpi-loader/video_test.c'), str(loader / 'video.c')])
    subprocess.run(command + ['-o', str(output)], check=True)


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True,
                          env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


def main():
    with tempfile.TemporaryDirectory(prefix='vali-rpi-video-') as temp:
        temp = pathlib.Path(temp)
        build(ROOT / 'boot/rpi/loader', temp / 'test')
        result = run(temp / 'test')
        sys.stdout.write(result.stdout)
        if result.returncode != 0:
            sys.stderr.write(result.stderr)
            return 1

        if '--mutation-check' not in sys.argv[1:]:
            return 0

        for name, before, after in MUTATIONS:
            mutant = temp / 'mutant'
            shutil.rmtree(mutant, ignore_errors=True)
            shutil.copytree(ROOT / 'boot/rpi/loader', mutant)
            source = (mutant / 'video.c').read_text()
            if source.count(before) != 1:
                print(f'Mutation text not found exactly once: {name}', file=sys.stderr)
                return 1
            (mutant / 'video.c').write_text(source.replace(before, after))
            build(mutant, temp / 'mutant-test')
            result = run(temp / 'mutant-test')
            # Only a failed check counts. A sanitizer report is not evidence
            # that a check saw the change.
            if result.returncode == 0:
                print(f'Mutation survived: {name}', file=sys.stderr)
                return 1
            if 'Sanitizer' in result.stderr or 'runtime error:' in result.stderr or \
                    not any(line.startswith('line ') for line in result.stdout.splitlines()):
                print(f'Mutation crashed instead of failing a check: {name}', file=sys.stderr)
                sys.stderr.write(result.stdout + result.stderr)
                return 1
            print(f'RPi loader framebuffer mutation rejected: {name}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
