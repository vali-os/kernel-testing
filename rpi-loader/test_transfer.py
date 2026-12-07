#!/usr/bin/env python3
"""Boot real packaged PE probes through the Pi wrapper and inspect the EL1 handoff."""
import os
import pathlib
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

from test_platform import fixture

ROOT = pathlib.Path(__file__).resolve().parents[2]
LOADER = ROOT / 'boot/rpi/loader'


def tool(name):
    result = shutil.which(name)
    bundled = pathlib.Path('/usr/local/valicc/bin') / name
    if result:
        return result
    if bundled.exists():
        return str(bundled)
    raise unittest.SkipTest(f'{name} is required for the handoff probe')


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


def interrupt_on_sigterm(number, frame):
    """Turns SIGTERM into KeyboardInterrupt, as from Ctrl-C. Python skips
    finally blocks when SIGTERM ends the runner, and those blocks end QEMU and
    gdb. SystemExit would not do: unittest records it as an error of the test
    and starts the next one. Later SIGTERMs are ignored, so they can't cut the
    cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    raise KeyboardInterrupt


def failed_check(script, output):
    """The script line of the check that stopped gdb, or None.

    gdb stops the script at the first failed command, logs the script line
    and the error, and exits. For a "python" ... "end" block gdb logs the line
    of "end". The Python traceback (print-stack full) then holds the failed
    line, counted from the first line of the block.
    """
    failure = re.search(r'^\S+:(\d+): Error in sourced command file:\n(.*)$', output, re.M)
    if not failure:
        return None
    lines = script.read_text().splitlines()
    number = int(failure[1])
    inside = re.search(r'File "<string>", line (\d+), in <module>', output)
    if lines[number - 1] == 'end' and inside:
        start = max(index for index in range(number - 1) if lines[index] == 'python')
        number = start + 1 + int(inside[1])
    return f'{script}:{number} ({lines[number - 1].strip()}): {failure[2]}'


def boot_under_gdb(gdb, elf, script, commands, qemu_command, timeout, env=None):
    """Start QEMU stopped at its first instruction, run the gdb commands on
    it with the symbols of elf, then quit QEMU. Returns gdb's standard output
    and standard error.

    The runner starts QEMU itself (qemu_command, without a -gdb option), and
    gdb connects to its gdb stub over a Unix socket next to script. gdb's
    "target remote | qemu ..." would start QEMU in a session of its own, out
    of the runner's reach. gdb then also waits forever for that QEMU to exit
    when a check fails, as QEMU does not exit when gdb closes the pipe.

    A failed check ends gdb at once and raises AssertionError with the
    failed script line. QEMU's own output goes to a .qemu.log file next to
    script, and is part of the error when QEMU fails to start. Every exit
    path ends and reaps both processes.
    """
    gdb_socket = script.with_suffix('.socket')
    qemu_log = script.with_suffix('.qemu.log')
    script.write_text('\n'.join([
        f'target remote {gdb_socket}', 'set python print-stack full', *commands,
        # QEMU may close the connection before it answers "monitor quit".
        # That is the expected end of the run, so the error is not a failed
        # check.
        'python',
        'try:',
        '    gdb.execute("monitor quit")',
        'except gdb.error:',
        '    pass',
        'end',
    ]) + '\n')
    gdb_socket.unlink(missing_ok=True)
    with qemu_log.open('w') as output:
        qemu = subprocess.Popen([*qemu_command, '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off'],
                                stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                start_new_session=True)
    debugger = None
    try:
        # QEMU creates the socket while it starts, before any CPU runs.
        deadline = time.monotonic() + 10
        while not gdb_socket.exists():
            if qemu.poll() is not None:
                raise RuntimeError(f'QEMU exited with code {qemu.returncode} before it created '
                                   f'{gdb_socket}: {qemu_log.read_text(errors="replace")}')
            if time.monotonic() > deadline:
                raise RuntimeError(f'QEMU did not create {gdb_socket} within 10 seconds')
            time.sleep(0.1)
        debugger = subprocess.Popen([gdb, '-q', '-batch', str(elf), '-x', str(script)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                    start_new_session=True, env=env)
        try:
            stdout, stderr = debugger.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f'gdb did not finish {script} within {timeout} seconds') from None
        # A passing script ends with "monitor quit", so QEMU exits by itself.
        # A failed check leaves QEMU running, and the finally block ends it.
        if debugger.returncode == 0:
            qemu.wait(timeout=10)
    finally:
        stop(debugger, qemu)
        gdb_socket.unlink(missing_ok=True)
    failure = failed_check(script, stderr)
    if failure:
        raise AssertionError(f'gdb check failed at {failure}\n{stdout}{stderr}')
    return stdout, stderr


def build_probe_kernel(directory):
    """Build the handoff probe PE (transfer_entry.S and transfer_fixture.c)
    in directory and return its path. The probe checks the entry state and
    then stops with BRK #0x42, which the loader's vectors catch."""
    clang = tool('clang')
    objects = []
    for source in ['transfer_entry.S', 'transfer_fixture.c']:
        obj = directory / (source + '.obj')
        subprocess.run([clang, '--target=aarch64-pc-windows-msvc', '-ffreestanding',
                        '-fno-stack-protector', '-mgeneral-regs-only', '-mstrict-align', '-O2',
                        '-I', str(ROOT / 'boot/include'), '-c',
                        str(ROOT / 'testing/rpi-loader' / source), '-o', str(obj)], check=True)
        objects.append(str(obj))
    pe = directory / 'fixture.exe'
    subprocess.run([tool('lld-link'), '/entry:kentry', '/subsystem:native', '/nodefaultlib',
                    '/base:0x48000000', '/opt:noref', *objects, '/out:' + str(pe)], check=True)
    return pe


def build_loader(build, pe, options=()):
    """Build the Pi 4 loader in build with extra CMake options, pack pe behind
    it and return the path of the packed kernel8.img."""
    clang = tool('clang')
    subprocess.run(['cmake', '-S', str(LOADER), '-B', str(build),
                    '-DCMAKE_C_COMPILER=' + clang, '-DCMAKE_ASM_COMPILER=' + clang,
                    '-DRPI_LD=' + tool('ld.lld'), '-DVALI_PLATFORM_VARIANT=4',
                    '-DCMAKE_BUILD_TYPE=Debug', *options], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['cmake', '--build', str(build), '-j4'], check=True, stdout=subprocess.DEVNULL)
    flat = build / 'rpi-loader.bin'
    subprocess.run([tool('llvm-objcopy'), '-O', 'binary',
                    str(build / 'rpi-loader.elf'), str(flat)], check=True)
    image = build / 'kernel8.img'
    subprocess.run(['python3', str(ROOT / 'tools/rpi/pack.py'),
                    '--loader', str(flat), '--kernel', str(pe),
                    '--output', str(image)], check=True)
    return image


class TransferTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.clang = tool('clang')
        cls.gdb = tool('gdb')
        cls.qemu = tool('qemu-system-aarch64')
        cls.temp = tempfile.TemporaryDirectory(prefix='vali-rpi-transfer-')
        cls.directory = pathlib.Path(cls.temp.name)
        cls.build = cls.directory / 'build'
        cls.dtb = cls.directory / 'fixture.dtb'
        cls.dtb.write_bytes(fixture(initrd=None))
        cls.seed = cls.directory / 'seed.bin'
        seed_obj = cls.directory / 'seed.o'
        subprocess.run([cls.clang, '--target=aarch64-none-elf', '-c',
                        str(ROOT / 'testing/rpi-loader/transfer_seed.S'),
                        '-o', str(seed_obj)], check=True)
        subprocess.run([tool('llvm-objcopy'), '-O', 'binary', '--only-section=.text',
                        str(seed_obj), str(cls.seed)], check=True)
        cls.pe = build_probe_kernel(cls.directory)
        build_loader(cls.build, cls.pe)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_probe(self, mode):
        qemu_command = [self.qemu, '-M', 'raspi4b', '-m', '2G', '-smp', '4',
                        '-kernel', f'{self.build}/kernel8.img', '-dtb', str(self.dtb),
                        '-display', 'none', '-serial', 'null', '-monitor', 'none']
        commands = ['break _rpi_initialize', 'continue']
        # Execute a firmware shim so both initial EL and inherited registers
        # are real CPU state, rather than debugger pseudo-register assignments.
        # RpiLoaderStop has a stack frame, and x0 changes after its prologue,
        # so its breakpoint goes on the first instruction (break *).
        commands += [f'restore {self.seed} binary 0x70000',
                     'set $x16 = &_rpi_initialize', f'set $x17 = {int(mode == "el1")}',
                     'set $pc = 0x70000', 'delete 1',
                     'break __JumpToKernel', 'break *RpiLoaderStop', 'break _rpi_stop', 'continue',
                     f'python assert (int(gdb.parse_and_eval("$cpsr")) & 0xf) == {5 if mode == "el1" else 9}',
                     'python assert int(gdb.parse_and_eval("$TPIDR_EL1")) == 0x1111',
                     f'python assert int(gdb.parse_and_eval("$SCTLR_EL{1 if mode == "el1" else 2}")) & 0x1000']
        if mode == 'invalid':
            # Check the C gate by re-entering it with an invalid published marker.
            commands += ['set g_context.BootInformation.Magic = 0',
                         'set $x0 = &g_context', 'set $pc = __PrepareJumpToKernel', 'continue',
                         'python assert int(gdb.parse_and_eval("$x0")) == 3',
                         'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&RpiLoaderStop"))']
        elif mode == 'return':
            # Inject RET into the loaded entry to verify LR is a safe stop
            # address. The production transfer still performs cache maintenance.
            commands += ['set *(unsigned int*)$x1 = 0xd65f03c0', 'set $saved_boot = $x0',
                         'set $saved_entry = $x1', 'break *$saved_entry', 'continue',
                         'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("$saved_entry"))',
                         'continue', 'python assert int(gdb.parse_and_eval("$x0")) == int(gdb.parse_and_eval("$saved_boot"))',
                         'python assert (int(gdb.parse_and_eval("$cpsr")) & 0xf) == 5',
                         'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&_rpi_stop"))']
        else:
            # QEMU's raspi4b firmware model answers the framebuffer request
            # (RpiVideoPrepare). The contract only passes the framebuffer on
            # when it is reserved NO_MAP, so a set address proves both.
            commands += ['python video = gdb.parse_and_eval("g_context.BootInformation.Video")',
                         'python assert int(video["FrameBuffer"]) != 0',
                         'python assert int(video["FrameBuffer"]) + int(video["Pitch"]) * '
                         'int(video["Height"]) <= 0x40000000',
                         'python assert int(video["BitsPerPixel"]) == 32 and int(video["Height"]) > 0',
                         'python assert int(video["Pitch"]) >= int(video["Width"]) * 4 > 0']
            commands += ['continue', 'python assert int(gdb.parse_and_eval("$x0")) == 0x600d',
                         'python assert int(gdb.parse_and_eval("$ESR_EL1")) == 0xf2000042',
                         'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("&_rpi_stop"))']
            if mode == 'el2':
                commands += ['python assert int(gdb.parse_and_eval("$HCR_EL2")) == 0x80000000',
                             'python assert int(gdb.parse_and_eval("$CNTHCTL_EL2")) == 3',
                             'python assert int(gdb.parse_and_eval("$CNTVOFF_EL2")) == 0',
                             'python assert int(gdb.parse_and_eval("$VPIDR_EL2")) == '
                             'int(gdb.parse_and_eval("*(unsigned long*)0x70200"))',
                             'python assert int(gdb.parse_and_eval("$VMPIDR_EL2")) == '
                             'int(gdb.parse_and_eval("*(unsigned long*)0x70208"))',
                             'python assert int(gdb.parse_and_eval("$MDCR_EL2")) == '
                             '(int(gdb.parse_and_eval("$PMCR_EL0")) >> 11) & 0x1f',
                             'python assert int(gdb.parse_and_eval("$MDCR_EL2")) != 0']
        commands += ['python print("HANDOFF PASS")']
        stdout, stderr = boot_under_gdb(self.gdb, self.build / 'rpi-loader.elf', self.directory / 'probe.gdb',
                                        commands, qemu_command, 30, env={**os.environ, 'LC_ALL': 'C'})
        self.assertIn('HANDOFF PASS', stdout, stdout + stderr)
        self.assertNotIn('AssertionError', stderr)

    def test_el2_handoff(self):
        self.run_probe('el2')

    def test_el1_handoff(self):
        self.run_probe('el1')

    def test_unexpected_kernel_return(self):
        self.run_probe('return')

    def test_invalid_contract_stops_before_transition(self):
        self.run_probe('invalid')


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt_on_sigterm)
    unittest.main()
