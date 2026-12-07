#!/usr/bin/env python3
"""Run the real UEFI CPU checks and trampoline from synthetic MMU-on firmware."""
import argparse
import os
import re
import signal
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser()
p.add_argument('--build', type=Path, required=True)
p.add_argument('--edk2-source', type=Path, required=True)
p.add_argument('--clang', default='clang')
p.add_argument('--ld', default='ld.lld')
p.add_argument('--qemu', default='qemu-system-aarch64')
p.add_argument('--gdb', default='gdb')
a = p.parse_args()
a.build = a.build.resolve()
a.build.mkdir(parents=True, exist_ok=True)
objects = []
for source in ['testing/arm64-boot/transition.S', 'testing/arm64-boot/transition.c',
               'boot/uefi/arm64/trampoline.S', 'boot/uefi/arm64/platform.c']:
    obj = a.build / (Path(source).name + '.o')
    subprocess.run([a.clang, '--target=aarch64-none-elf', '-g', '-O2', '-ffreestanding',
                    '-fno-stack-protector', '-fshort-wchar', '-mgeneral-regs-only',
                    '-mstrict-align', '-ffunction-sections', '-fdata-sections',
                    '-I' + str(ROOT / 'boot/include'), '-I' + str(ROOT / 'boot/uefi/include'),
                    '-I' + str(a.edk2_source / 'MdePkg/Include'),
                    '-I' + str(a.edk2_source / 'MdePkg/Include/AArch64'),
                    '-c', str(ROOT / source), '-o', str(obj)], check=True)
    objects.append(str(obj))
elf = a.build / 'transition.elf'
subprocess.run([a.ld, '-T', str(ROOT / 'testing/arm64-boot/transition.ld'),
                '--gc-sections', *objects, '-o', str(elf)], check=True)
# Resolve line breakpoints from instructions so documentation edits do not move
# the probe to a different cache operation. No test hooks enter production code.
trampoline = ROOT / 'boot/uefi/arm64/trampoline.S'
lines = trampoline.read_text().splitlines()
decode_line = next(i + 1 for i, line in enumerate(lines) if line.strip() == 'and x14, x13, #7')
operand_line = next(i + 1 for i, line in enumerate(lines) if line.strip() == 'dc cisw, x4')

# The kernel's SCTLR_EL1 baseline (kernel/arch/aarch64/common/abi.h). Every
# entry path must hand it over, whatever firmware left in SCTLR_EL1.
SCTLR_EL1_BASELINE = 0x30d00800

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

def exit_on_sigterm(number, frame):
    """Turns SIGTERM into a normal exit. Python skips finally blocks when SIGTERM
    ends the runner, and those blocks end QEMU and gdb. Later SIGTERMs are ignored,
    so they can't cut that cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + number)

def failed_check(script, result):
    """The script line of the check that stopped gdb, or None.

    gdb stops the script at the first failed command, logs the script line
    and the error, and exits. For a "python" ... "end" block gdb logs the line
    of "end". The Python traceback (print-stack full) then holds the failed
    line, counted from the first line of the block.
    """
    failure = re.search(r'^\S+:(\d+): Error in sourced command file:\n(.*)$', result, re.M)
    if not failure:
        return None
    lines = script.read_text().splitlines()
    number = int(failure[1])
    inside = re.search(r'File "<string>", line (\d+), in <module>', result)
    if lines[number - 1] == 'end' and inside:
        start = max(index for index in range(number - 1) if lines[index] == 'python')
        number = start + 1 + int(inside[1])
    return f'{script}:{number} ({lines[number - 1].strip()}): {failure[2]}'

signal.signal(signal.SIGTERM, exit_on_sigterm)

# gdb ends every passing script with "monitor quit". QEMU may close the
# connection before it answers. That is the expected end of the run, so the
# error is not a failed check.
QUIT = ['python', 'try:', '    gdb.execute("monitor quit")', 'except gdb.error:', '    pass', 'end']

for name, cpu, hcr in [('legacy', 'cortex-a57', 0),
                       ('ccidx', 'cortex-a710', 0),
                       ('vhe-host', 'cortex-a710', (1 << 34) | (1 << 27)),
                       ('vhe-guest', 'cortex-a710', 1 << 34),
                       ('zero-frequency', 'cortex-a710', (1 << 34) | (1 << 27)),
                       ('el1-hostile', 'cortex-a710', 0)]:
    el1 = name == 'el1-hostile'

    # The runner starts QEMU itself, and gdb connects to its gdb stub over a
    # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
    # session of its own, out of the runner's reach. gdb then also waits
    # forever for that QEMU to exit when a check fails, as QEMU does not exit
    # when gdb closes the pipe.
    gdb_socket = a.build / (name + '.gdb.socket')
    qemu_command = [
        a.qemu, '-M', 'virt-9.2,virtualization=on,gic-version=3',
        '-cpu', cpu, '-m', '1024', '-smp', '1', '-kernel', str(elf),
        '-display', 'none', '-serial', 'null', '-monitor', 'none',
        '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
    ]
    # The command executes a seed routine, rather than assigning system
    # registers through GDB. At SeedReady, translation and caches are active.
    commands = [
        f'target remote {gdb_socket}', 'set python print-stack full',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&SeedStart"))',
        f'set $x20 = {hcr}', f'set $x21 = {int(name == "zero-frequency")}', f'set $x22 = {int(el1)}',
        'break SeedReady', 'break SeedFailed', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&SeedReady"))',
        f'python assert int(gdb.parse_and_eval("$HCR_EL2")) == {hcr | (1 << 31)}',
        'python assert int(gdb.parse_and_eval("$SCTLR_EL2")) & 0x1005 == 0x1005',
        f'python assert (int(gdb.parse_and_eval("$ID_AA64MMFR2_EL1")) >> 20) & 15 == {int(cpu == "cortex-a710")}',
        # EL1 entry: firmware has its MMU on at EL1 and hostile controls set
        # (WXN, A, SA0, UCI, SPAN clear) just before the trampoline runs.
        *(['break SeedEl1Hostile', 'continue',
           'python assert int(gdb.parse_and_eval("$cpsr")) & 0xc == 4',
           'python s = int(gdb.parse_and_eval("$SCTLR_EL1"))',
           'python assert s & 1 and s & (1 << 19) and s & 2 and s & (1 << 4) and s & (1 << 26) and not s & (1 << 23)']
          if el1 else []),
        f'tbreak {trampoline}:{decode_line}', 'continue',
        'set $cache_id = $x13', 'set $cache_level = $x12',
        f'tbreak {trampoline}:{operand_line}', 'continue',
        # Check the actual first set/way operand against the architected layout.
        # TCG treats cache maintenance as a no-op, so boot success alone cannot
        # catch decoding CCIDX geometry with legacy field positions.
        'python c = int(gdb.parse_and_eval("$cache_id"))',
        f'python ways = ((c >> 3) & {(1 << 21) - 1 if cpu == "cortex-a710" else 1023})',
        f'python sets = ((c >> {32 if cpu == "cortex-a710" else 13}) & {(1 << 24) - 1 if cpu == "cortex-a710" else 32767})',
        'python expected = (ways << (32 - ways.bit_length())) | (sets << ((c & 7) + 4)) | int(gdb.parse_and_eval("$cache_level"))',
        'python assert int(gdb.parse_and_eval("$x4")) == expected',
        'break KernelEntry', 'break Arm64Vectors', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&KernelEntry"))',
        'python assert int(gdb.parse_and_eval("$cpsr")) & 0x3cf == 0x3c5',
        f'python assert int(gdb.parse_and_eval("$SCTLR_EL1")) == {SCTLR_EL1_BASELINE}',
        # The EL1 path leaves EL2 and VBAR_EL1 to the hypervisor and the kernel.
        *([] if el1 else [
            'python assert int(gdb.parse_and_eval("$SCTLR_EL2")) & 0x1005 == 0',
            'python assert int(gdb.parse_and_eval("$VBAR_EL1")) == int(gdb.parse_and_eval("&Arm64Vectors"))']),
        'python assert int(gdb.parse_and_eval("$CPACR_EL1")) == 0',
        'python assert int(gdb.parse_and_eval("$sp")) == int(gdb.parse_and_eval("&StackTop"))',
        'python assert int(gdb.parse_and_eval("$x0")) == 0x12345678',
        'python assert all(int(gdb.parse_and_eval("$x%d" % n)) == 0 for n in [1, 2, 3, 18, 29])',
        'python assert int(gdb.parse_and_eval("$x30")) == int(gdb.parse_and_eval("&Arm64Vectors"))',
        f'python assert int(gdb.parse_and_eval("$HCR_EL2")) == {(hcr & (1 << 34)) | (1 << 31)}',
        f'python assert int(gdb.parse_and_eval("$CNTHCTL_EL2")) == {0xc00 if hcr else 3}',
        'python assert int(gdb.parse_and_eval("$CNTVOFF_EL2")) == 0',
        'python assert int(gdb.parse_and_eval("$CNTHP_CTL_EL2")) & 3 == 0',
        *(['python assert int(gdb.parse_and_eval("$CNTHV_CTL_EL2")) & 3 == 0'] if hcr else []),
        'break ProbeDone', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&ProbeDone"))',
        'python assert all(int(gdb.parse_and_eval("$x%d" % n)) != 0 for n in [9, 10, 11])',
        'python assert all(int(gdb.parse_and_eval("$x%d" % n)) & 3 == 0 for n in [12, 13])',
        'python assert int(gdb.parse_and_eval("$x14")) == 0',
        'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&Arm64Vectors"))',
        'python print("TRANSITION PASS")', *QUIT,
    ]
    if name == 'zero-frequency':
        # SeedFailed receives CheckFirmwareState's failure code, proving that
        # the capability gate rejected the state before Arm64Enter executed.
        commands = commands[:commands.index(f'tbreak {trampoline}:{decode_line}')] + [
            'break Arm64Enter', 'continue',
            'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&SeedFailed"))',
            'python assert int(gdb.parse_and_eval("$x0")) == 1',
            'python print("TRANSITION PASS")', *QUIT,
        ]
    script = a.build / (name + '.gdb')
    script.write_text('\n'.join(commands) + '\n')
    log = a.build / (name + '.log')
    gdb_socket.unlink(missing_ok=True)
    with log.open('w') as output:
        qemu = subprocess.Popen(qemu_command, stdin=subprocess.DEVNULL, stdout=output,
                                stderr=subprocess.STDOUT, start_new_session=True)
        gdb = None
        try:
            # QEMU creates the socket while it starts, before any CPU runs.
            deadline = time.monotonic() + 10
            while not gdb_socket.exists():
                if qemu.poll() is not None:
                    raise RuntimeError(f'{name}: QEMU exited with code {qemu.returncode} before it '
                                       f'created {gdb_socket}, inspect {log}')
                if time.monotonic() > deadline:
                    raise RuntimeError(f'{name}: QEMU did not create {gdb_socket} within 10 seconds')
                time.sleep(0.1)
            gdb = subprocess.Popen([a.gdb, '-q', '-batch', str(elf), '-x', str(script)],
                                   stdout=output, stderr=subprocess.STDOUT,
                                   start_new_session=True, env={**os.environ, 'LC_ALL': 'C'})
            try:
                gdb.wait(timeout=30)
            except subprocess.TimeoutExpired:
                raise RuntimeError(f'{name}: gdb did not finish within 30 seconds, inspect {log}') from None
            # A passing script ends with "monitor quit", so QEMU exits by itself.
            # A failed check leaves QEMU running, and the finally block ends it.
            if gdb.returncode == 0:
                qemu.wait(timeout=10)
        finally:
            stop(gdb, qemu)
            gdb_socket.unlink(missing_ok=True)
    output = log.read_text()
    failure = failed_check(script, output)
    if failure:
        raise RuntimeError(f'{name}: gdb check failed at {failure}, inspect {log}')
    if 'TRANSITION PASS' not in output or 'AssertionError' in output:
        raise RuntimeError(f'{name}: transition failed; inspect {log}')
    print(f'{name}: TRANSITION PASS ({log})', flush=True)

# The loader's MADT walker decides which GIC interface the trampoline prepares,
# the diagnostics screen decodes the memory map and the MADT, and the library
# picks where memory the kernel reads is allocated. Run them as freestanding
# programs under qemu-aarch64.
for program in ['gic_discovery_test', 'diagnostics_test', 'library_test']:
    binary = a.build / program
    subprocess.run([a.clang, '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-nostdlib', '-static',
                    '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fshort-wchar',
                    '-mgeneral-regs-only', '-ffunction-sections', '-fdata-sections',
                    '-Wl,--gc-sections', '-Wl,-e,_start', '-O2', '-Wall', '-Werror',
                    '-I' + str(ROOT / 'boot/include'), '-I' + str(ROOT / 'boot/uefi/include'),
                    '-I' + str(a.edk2_source / 'MdePkg/Include'),
                    '-I' + str(a.edk2_source / 'MdePkg/Include/AArch64'),
                    str(ROOT / 'testing/arm64-boot' / (program + '.c')), '-o', str(binary)], check=True)
    subprocess.run([a.qemu.replace('qemu-system-aarch64', 'qemu-aarch64'), str(binary)], check=True, timeout=30)
