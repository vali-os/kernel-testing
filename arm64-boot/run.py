#!/usr/bin/env python3
"""Standalone ARM64 bootloader gate; uses a fixture, not the unfinished OS kernel."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser()
p.add_argument('--build', type=Path, required=True)
p.add_argument('--firmware', type=Path, required=True)
p.add_argument('--clang', default='clang')
p.add_argument('--lld-link', default='lld-link')
p.add_argument('--edk2-source', type=Path, help='Writable EDK2 source tree; otherwise fetched by CMake')
p.add_argument('--qemu', default='qemu-system-aarch64')
p.add_argument('--ld', default='ld.lld', help='ELF linker for the CPU transition probe')
p.add_argument('--gdb', default='gdb')
a = p.parse_args()
a.build = a.build.resolve()
a.firmware = a.firmware.resolve()
a.build.mkdir(parents=True, exist_ok=True)
env = os.environ.copy()
# Clang's PE driver finds lld-link via PATH.
tooldir = a.build / 'tools'
tooldir.mkdir(exist_ok=True)
linker = shutil.which(a.lld_link)
if not linker:
    raise SystemExit('lld-link not found; supply --lld-link /path/to/lld-link')
def tool_link(name, source):
    if not source:
        raise SystemExit(f'{name} not found')
    target = tooldir / name
    if target.is_symlink():
        target.unlink()
    target.symlink_to(Path(source).resolve())
    return target

link = tool_link('lld-link', linker)
compiler = tool_link('clang', shutil.which(a.clang))
for name in ['llvm-lib', 'llvm-objcopy']:
    tool_link(name, shutil.which(name))
env['PATH'] = str(tooldir) + os.pathsep + env['PATH']

def run(*args):
    subprocess.run([str(x) for x in args], cwd=ROOT, env=env, check=True)

def stop(*processes):
    """Ends processes that this runner started, and reaps them. None is ignored.

    Each process was started with start_new_session, so it leads its own
    process group. The kill goes to that group only. A process is not reaped
    before the kill, so its ID can't have been reused by another process.
    SIGINT and SIGTERM are held back until every process is reaped, so a
    second Ctrl-C can't cut the cleanup short.
    """
    held = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
    try:
        for process in processes:
            if process is None:
                continue
            if process.poll() is None:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            process.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, held)

def run_test_runner(*args):
    """Runs a test runner that starts QEMU and gdb itself, and waits for it.

    The child runner starts in a session of its own, and starts QEMU and gdb in
    sessions of their own. A kill of the child alone would skip its cleanup and
    leave them running. So when this runner gets SIGINT (Ctrl-C) or SIGTERM, or
    fails, while the child runs, the child gets SIGTERM, which runs its own
    cleanup. It gets 10 seconds for that before its process group is killed.

    While the child runs, SIGINT and SIGTERM are only noted. They are raised
    again, to the usual handlers, once the child is reaped. A signal raised as
    an exception at once could land between any two lines of the cleanup and
    cut it short.
    """
    received = []
    def note_signal(number, frame):
        received.append(number)
    previous = {number: signal.signal(number, note_signal) for number in [signal.SIGINT, signal.SIGTERM]}
    try:
        process = subprocess.Popen([str(x) for x in args], cwd=ROOT, env=env, start_new_session=True)
        try:
            while not received:
                try:
                    process.wait(timeout=0.1)
                    break
                except subprocess.TimeoutExpired:
                    pass
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    print(f'{args[1]} did not end within 10 seconds of SIGTERM, killing its process group',
                          file=sys.stderr, flush=True)
                    # The child is not reaped yet, so its ID can't have been reused.
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    process.wait()
    finally:
        for number, handler in previous.items():
            signal.signal(number, handler)
    if received:
        signal.raise_signal(received[0])
    # If the usual handler ignores the signal, the exit code of the stopped
    # child still fails this step.
    if process.returncode != 0:
        raise subprocess.CalledProcessError(process.returncode, process.args)

def exit_on_sigterm(number, frame):
    """Turns SIGTERM into a normal exit. Python skips finally blocks when SIGTERM
    ends the runner, and those blocks end QEMU. Later SIGTERMs are ignored,
    so they can't cut that cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + number)

signal.signal(signal.SIGTERM, exit_on_sigterm)

run('python3', 'testing/arm64-boot/test_layout.py')
configure = ['cmake', '-S', 'boot/uefi', '-B', a.build / 'uefi',
             '-DVALI_ARCH=aarch64', '-DCMAKE_C_COMPILER=' + str(compiler)]
if a.edk2_source:
    configure.append('-DFETCHCONTENT_SOURCE_DIR_EDK2=' + str(a.edk2_source.resolve()))
run(*configure)
edk2 = a.edk2_source.resolve() if a.edk2_source else a.build / 'uefi/_deps/edk2-src'
includes = ['-Iboot/include', '-Iboot/uefi/include',
            '-I' + str(edk2 / 'MdePkg/Include'), '-I' + str(edk2 / 'MdePkg/Include/X64')]
run(a.clang, '-std=c11', '-fshort-wchar', '-Wall', '-Wextra', '-Werror', *includes,
    'testing/arm64-boot/services_test.c', 'boot/uefi/arm64/library.c', '-o', a.build / 'services-test')
run(a.build / 'services-test')
run(a.clang, '-std=c11', '-D__aarch64__', '-DNO_MSABI_VA_FUNCS', '-fshort-wchar', '-Wall', '-Wextra', '-Werror',
    '-Wno-address-of-packed-member', '-fsanitize=address,undefined', *includes,
    'testing/arm64-boot/console_video_test.c', 'boot/uefi/console.c', 'boot/uefi/video.c',
    '-o', a.build / 'console-video-test')
# Pool balance is asserted by the mock; LSan requires ptrace unavailable in sandboxes.
subprocess.run([str(a.build / 'console-video-test')], check=True,
               env={**env, 'ASAN_OPTIONS': 'detect_leaks=0'})
run(a.clang, '--version')
run(link, '--version')
run('git', '-C', edk2, 'rev-parse', 'HEAD')
run('cmake', '--build', a.build / 'uefi', '-j4')
run_test_runner('python3', 'testing/arm64-boot/test_transition.py', '--build', a.build / 'transition',
    '--edk2-source', edk2, '--clang', a.clang, '--ld', a.ld, '--qemu', a.qemu, '--gdb', a.gdb)
run('cmake', '-S', 'tools/lzss', '-B', a.build / 'lzss')
run('cmake', '--build', a.build / 'lzss', '-j4')
run(a.clang, '--target=aarch64-pc-windows-msvc', '-ffreestanding', '-fno-stack-protector',
    '-mgeneral-regs-only', '-mstrict-align', '-O2', '-Iboot/include', '-c',
    'testing/arm64-boot/entry.c', '-o', a.build / 'entry.obj')
run(a.clang, '--target=aarch64-pc-windows-msvc', '-c', 'testing/arm64-boot/entry.S',
    '-o', a.build / 'entry-asm.obj')
run(link, '/entry:kentry', '/subsystem:native', '/nodefaultlib', '/base:0x48000000',
    '/out:' + str(a.build / 'kernel.mos'), a.build / 'entry.obj', a.build / 'entry-asm.obj')
# Use EDK2's real parser and relocator in native placement/malformed-image tests.
run(a.clang, '-std=c11', '-fshort-wchar', '-DMDEPKG_NDEBUG', '-DNO_MSABI_VA_FUNCS',
    '-fsanitize=undefined', *includes,
    'testing/arm64-boot/image_memory_test.c', 'boot/uefi/arm64/image.c',
    'boot/uefi/arm64/firmware.c', edk2 / 'MdePkg/Library/BasePeCoffLib/BasePeCoff.c',
    edk2 / 'MdePkg/Library/BasePeCoffLib/PeCoffLoaderEx.c', '-o', a.build / 'image-memory-test')
run(a.build / 'image-memory-test', a.build / 'kernel.mos')
esp = a.build / 'esp'
(esp / 'EFI/BOOT').mkdir(parents=True, exist_ok=True)
(esp / 'EFI/VALI').mkdir(parents=True, exist_ok=True)
shutil.copy2(a.build / 'uefi/BOOTAA64.EFI', esp / 'EFI/BOOT/BOOTAA64.EFI')
shutil.copy2(a.build / 'kernel.mos', esp / 'EFI/VALI/phoenix.mos')
(esp / 'EFI/VALI/initrd.mos').write_bytes(b'ARM64 fixture initrd')
run(a.build / 'lzss/lzss', 'c', a.build / 'kernel.mos', esp / 'EFI/VALI/kernel.mos')
print('Firmware SHA256:', hashlib.sha256(a.firmware.read_bytes()).hexdigest(), flush=True)
run(a.qemu, '--version')
cases = [
    ('preferred-el1', 'off', 'cortex-a57', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
    ('preferred-el2', 'on', 'cortex-a57', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
    ('relocated-el1', 'off', 'cortex-a57', '0x100000', '1024', 'ARM64 HANDOFF PASS'),
    ('relocated-el2', 'on', 'cortex-a57', '0x100000', '1024', 'ARM64 HANDOFF PASS'),
    ('high-el1', 'off', 'cortex-a57', '0x100000000', '8192', 'ARM64 HIGH HANDOFF PASS'),
    ('high-el2', 'on', 'cortex-a57', '0x100000000', '8192', 'ARM64 HIGH HANDOFF PASS'),
    ('a53-el1', 'off', 'cortex-a53', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
    ('a53-el2', 'on', 'cortex-a53', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
    ('max-el1', 'off', 'max', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
    ('max-el2', 'on', 'max', '0x48000000', '1024', 'ARM64 HANDOFF PASS'),
]
for name, virtualization, cpu, base, ram, marker in cases:
    # An unavailable preferred address forces the actual firmware allocator's
    # fallback path; high cases place the same fixture above 4 GiB.
    run(link, '/entry:kentry', '/subsystem:native', '/nodefaultlib', '/base:' + base,
        '/out:' + str(a.build / 'kernel.mos'), a.build / 'entry.obj', a.build / 'entry-asm.obj')
    run(a.build / 'lzss/lzss', 'c', a.build / 'kernel.mos', esp / 'EFI/VALI/kernel.mos')
    log = a.build / f'qemu-{name}.log'
    with log.open('wb') as output:
        process = subprocess.Popen([a.qemu, '-machine',
            f'virt-9.2,gic-version=3,virtualization={virtualization},secure=off',
            '-cpu', cpu, '-m', ram, '-smp', '1', '-bios', str(a.firmware),
            '-drive', f'format=raw,file=fat:{esp},readonly=on', '-nographic', '-no-reboot'],
            stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, env=env,
            start_new_session=True)
        try:
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline and process.poll() is None:
                text = log.read_text(errors='replace')
                if 'ARM64 HANDOFF FAIL' in text:
                    raise RuntimeError(f'Handoff assertion failed; inspect {log}')
                if marker in text:
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError(f'Boot gate failed; inspect {log}')
            print(f'{name}: PASS ({log})', flush=True)
        finally:
            stop(process)

# The loader built with the diagnostics screen (VALI_UEFI_DIAGNOSTICS=ON) must
# show its pages, skip the Asus Zenbook checks that read devices (QEMU's IORT
# is not the laptop's), reach the end page and still boot the fixture. It is
# built in a directory of its own from the same EDK2 source. A space goes to
# the serial console every half second to turn the pages. A space never starts
# a device read, as those wait for Enter.
run('cmake', '-S', 'boot/uefi', '-B', a.build / 'uefi-diagnostics', '-DVALI_ARCH=aarch64',
    '-DCMAKE_C_COMPILER=' + str(compiler), '-DFETCHCONTENT_SOURCE_DIR_EDK2=' + str(edk2),
    '-DVALI_UEFI_DIAGNOSTICS=ON')
run('cmake', '--build', a.build / 'uefi-diagnostics', '-j4')
diagnostics_esp = a.build / 'esp-diagnostics'
shutil.rmtree(diagnostics_esp, ignore_errors=True)
shutil.copytree(esp, diagnostics_esp)
shutil.copy2(a.build / 'uefi-diagnostics/BOOTAA64.EFI', diagnostics_esp / 'EFI/BOOT/BOOTAA64.EFI')
run(link, '/entry:kentry', '/subsystem:native', '/nodefaultlib', '/base:0x48000000',
    '/out:' + str(a.build / 'kernel.mos'), a.build / 'entry.obj', a.build / 'entry-asm.obj')
run(a.build / 'lzss/lzss', 'c', a.build / 'kernel.mos', diagnostics_esp / 'EFI/VALI/kernel.mos')
# The texts that must appear, in this order.
# QEMU's EDK2 maps the GIC distributor and redistributors but not the ITS, so
# the page names the ITS and skips its registers. Their decoding is checked by
# diagnostics_test.py.
diagnostics_markers = ['page 1: firmware', 'ITS: 1 entries, first 0x8080000',
                       'GICR_PIDR2 = ', 'GITS skipped: firmware does not map it at its own address',
                       'check 1 of 7, memory map', 'checks 2 to 7 skipped',
                       'Nothing was read.', 'End of diagnostics.', 'ARM64 HANDOFF PASS']
log = a.build / 'qemu-diagnostics.log'
with log.open('wb') as output:
    process = subprocess.Popen([a.qemu, '-machine', 'virt-9.2,gic-version=3,virtualization=off,secure=off',
        '-cpu', 'cortex-a57', '-m', '1024', '-smp', '1', '-bios', str(a.firmware),
        '-drive', f'format=raw,file=fat:{diagnostics_esp},readonly=on', '-nographic', '-no-reboot'],
        stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT, env=env,
        start_new_session=True)
    try:
        deadline = time.monotonic() + 300
        while time.monotonic() < deadline and process.poll() is None:
            text = log.read_text(errors='replace')
            if 'ARM64 HANDOFF FAIL' in text:
                raise RuntimeError(f'Handoff assertion failed; inspect {log}')
            if diagnostics_markers[-1] in text:
                break
            try:
                process.stdin.write(b' ')
                process.stdin.flush()
            except BrokenPipeError:
                break
            time.sleep(0.5)
        else:
            raise RuntimeError(f'Diagnostics boot did not reach the kernel; inspect {log}')
        text = log.read_text(errors='replace')
        position = 0
        for marker in diagnostics_markers:
            position = text.find(marker, position)
            if position < 0:
                raise RuntimeError(f'Diagnostics boot: "{marker}" missing or out of order; inspect {log}')
        if 'check 2 of 7' in text or 'Press Enter' in text:
            raise RuntimeError(f'Diagnostics boot ran a Zenbook device check on QEMU; inspect {log}')
        print(f'diagnostics: PASS ({log})', flush=True)
    finally:
        stop(process)
