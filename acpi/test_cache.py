#!/usr/bin/env python3
"""Inspect actual ARM64 cache-flush instructions under privileged QEMU execution.

TCG does not model dirty cache lines. This verifies geometry decoding, completion,
register preservation and control-state preservation, not physical writeback.
"""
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
p.add_argument('--output-dir', required=True, type=Path)
p.add_argument('--clang', default='clang')
p.add_argument('--ld', default='ld.lld')
p.add_argument('--gdb', default='gdb')
p.add_argument('--qemu', default='qemu-system-aarch64')
a = p.parse_args()
a.output_dir = a.output_dir.resolve()
a.output_dir.mkdir(parents=True, exist_ok=True)
objects = []
source = Path(arm64_modules.source('cpu', 'cache.S', absolute=True))
for path in [ROOT / 'testing/acpi/cache_probe.S', source]:
    obj = a.output_dir / (path.stem + '.o')
    subprocess.run([a.clang, '--target=aarch64-none-elf', '-g', '-c', str(path), '-o', str(obj)], check=True)
    objects.append(str(obj))
elf = a.output_dir / 'cache.elf'
subprocess.run([a.ld, '-Ttext=0x40080000', '-e', 'CacheProbeStart', *objects, '-o', str(elf)], check=True)
lines = source.read_text().splitlines()
decode = next(i+1 for i, line in enumerate(lines) if line.strip() == 'and x14, x13, #7')
operand = next(i+1 for i, line in enumerate(lines) if line.strip() == 'dc cisw, x4')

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

for name, cpu, direct in [('legacy', 'cortex-a57', False), ('ccidx', 'cortex-a710', False),
                           ('direct-mapped', 'cortex-a57', True)]:
    script = a.output_dir / (name + '.gdb')
    gdb_socket = a.output_dir / (name + '.gdb.socket')
    # The runner starts QEMU itself, and gdb connects to its gdb stub over a
    # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
    # session of its own, out of the runner's reach. gdb then also waits
    # forever for that QEMU to exit when a check fails, as QEMU does not exit
    # when gdb closes the pipe.
    qemu_command = [
        a.qemu, '-M', 'virt,gic-version=3', '-cpu', cpu, '-m', '128', '-smp', '1',
        '-kernel', str(elf), '-display', 'none', '-serial', 'null', '-monitor', 'none',
        '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
    ]
    commands = [
        f'target remote {gdb_socket}', 'set python print-stack full',
        'break CacheProbeReady', 'break CacheProbeFailed', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&CacheProbeReady"))',
        'set $old_selector = $CSSELR',
        'set $old_mask = $cpsr & 0x3c0', 'set $old_control = $SCTLR_EL1',
        f'tbreak {source}:{decode}', 'continue',
        *(['set $x13 = (3 << 13) | 2'] if direct else []),
        'set $geometry = $x13', 'set $level = $x12',
        f'tbreak {source}:{operand}', 'continue',
        'python c = int(gdb.parse_and_eval("$geometry"))',
        f'python ways = (c >> 3) & {0x1fffff if cpu == "cortex-a710" else 1023}',
        f'python sets = (c >> {32 if cpu == "cortex-a710" else 13}) & {0xffffff if cpu == "cortex-a710" else 32767}',
        'python expected = (ways << (32 - ways.bit_length())) | (sets << ((c & 7) + 4)) | int(gdb.parse_and_eval("$level"))',
        'python assert int(gdb.parse_and_eval("$x4")) == expected',
        'break CacheProbeDone', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&CacheProbeDone"))',
        'python assert int(gdb.parse_and_eval("$CSSELR")) == int(gdb.parse_and_eval("$old_selector"))',
        'python assert int(gdb.parse_and_eval("$cpsr")) & 0x3c0 == int(gdb.parse_and_eval("$old_mask"))',
        'python assert int(gdb.parse_and_eval("$SCTLR_EL1")) == int(gdb.parse_and_eval("$old_control"))',
        'python assert [int(gdb.parse_and_eval("$x%d" % n)) for n in [18, 19, 20]] == [0x1818, 0x1919, 0x2020]',
        'python print("CACHE FLUSH PASS")',
        # QEMU may close the connection before it answers "monitor quit". That
        # is the expected end of the run, so the error is not a failed check.
        'python',
        'try:',
        '    gdb.execute("monitor quit")',
        'except gdb.error:',
        '    pass',
        'end',
    ]
    script.write_text('\n'.join(commands) + '\n')
    log = a.output_dir / (name + '.log')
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
    result = log.read_text()
    failure = failed_check(script, result)
    if failure:
        raise RuntimeError(f'{name}: gdb check failed at {failure}, inspect {log}')
    if 'CACHE FLUSH PASS' not in result or 'AssertionError' in result:
        raise RuntimeError(f'{name}: inspect {log}')
    print(f'{name}: CACHE FLUSH PASS', flush=True)
