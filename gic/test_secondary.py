#!/usr/bin/env python3
"""Execute the production ARM64 secondary entry from EL2 and VHE seed states."""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--build', type=Path, required=True)
p.add_argument('--clang', default='/usr/local/valicc/bin/clang')
p.add_argument('--ld', default='/usr/local/valicc/bin/ld.lld')
p.add_argument('--qemu', default='qemu-system-aarch64')
p.add_argument('--gdb', default='gdb')
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
objects = []
secondary_source = Path(arm64_modules.source('smp', 'secondary.S', absolute=True))
for source in [ROOT / 'testing/gic/secondary.S', secondary_source]:
    output = a.build / (source.relative_to(ROOT).as_posix().replace('/', '_') + '.o')
    subprocess.run([a.clang, '--target=aarch64-none-elf', '-g', *arm64_modules.include_flags('cpu'),
                    '-c', str(source), '-o', str(output)], check=True)
    objects.append(output)
elf = a.build / 'secondary.elf'
subprocess.run([a.ld, '-T', str(ROOT / 'testing/arm64-boot/transition.ld'), *map(str, objects), '-o', str(elf)], check=True)
# The kernel's SCTLR_EL1 baseline (kernel/arch/aarch64/common/abi.h) with the
# MMU and both caches on, as the secondary entry leaves it.
SCTLR_EL1_RUNNING = 0x30d00800 | 0x1005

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

for name, hcr in [('el2', 0), ('vhe-host', (1 << 34) | (1 << 27)), ('vhe-guest', 1 << 34), ('el1-hostile', 0)]:
    script = a.build / (name + '.gdb')
    log = a.build / (name + '.log')
    gdb_socket = (a.build / (name + '.gdb.socket')).resolve()
    # The runner starts QEMU itself, and gdb connects to its gdb stub over a
    # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
    # session of its own, out of the runner's reach. gdb then also waits
    # forever for that QEMU to exit when a check fails, as QEMU does not exit
    # when gdb closes the pipe.
    qemu_command = [
        a.qemu, '-M', 'virt-9.2,virtualization=on,gic-version=3', '-cpu', 'max',
        '-m', '1024', '-kernel', str(elf.resolve()), '-display', 'none', '-serial', 'null', '-monitor', 'none',
        '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
    ]
    script.write_text('\n'.join([
        f'target remote {gdb_socket}', 'set python print-stack full',
        f'set $x20 = {hcr}', f'set $x22 = {int(name == "el1-hostile")}',
        'break ProbeDone', 'break Failed', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&ProbeDone"))',
        'python assert int(gdb.parse_and_eval("$cpsr")) & 0x3cf == 0x3c5',
        f'python assert int(gdb.parse_and_eval("$SCTLR_EL1")) == {SCTLR_EL1_RUNNING}',
        f'python assert int(gdb.parse_and_eval("$HCR_EL2")) == {(hcr & (1 << 34)) | (1 << 31)}',
        f'python assert int(gdb.parse_and_eval("$CNTHCTL_EL2")) == {0xc00 if hcr else 3}',
        'python assert int(gdb.parse_and_eval("$x0")) == 0',
        'python assert int(gdb.parse_and_eval("$x9")) != 0',
        'python assert int(gdb.parse_and_eval("$sp")) == int(gdb.parse_and_eval("&StackTop"))',
        'python print("SECONDARY GIC TRANSITION PASS")',
        # QEMU may close the connection before it answers "monitor quit". That
        # is the expected end of the run, so the error is not a failed check.
        'python',
        'try:',
        '    gdb.execute("monitor quit")',
        'except gdb.error:',
        '    pass',
        'end',
    ]) + '\n')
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
                                   stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                gdb.wait(timeout=20)
            except subprocess.TimeoutExpired:
                raise RuntimeError(f'{name}: gdb did not finish within 20 seconds, inspect {log}') from None
            # A passing script ends with "monitor quit", so QEMU exits by itself.
            # A failed check leaves QEMU running, and the finally block ends it.
            if gdb.returncode == 0:
                qemu.wait(timeout=10)
        finally:
            stop(gdb, qemu)
            gdb_socket.unlink(missing_ok=True)
    failure = failed_check(script, log.read_text())
    if failure:
        raise RuntimeError(f'{name}: gdb check failed at {failure}, inspect {log}')
    if 'SECONDARY GIC TRANSITION PASS' not in log.read_text():
        raise RuntimeError(f'{name}: inspect {log}')
    print(f'{name}: secondary GIC transition PASS ({log})', flush=True)
