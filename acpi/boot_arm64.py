#!/usr/bin/env python3
"""Boot the real ARM64 UEFI loader and kernel through ACPI discovery, timer delivery and SMP startup.

Checks UART output, RAM/Device page attributes, a timer IRQ and the requested
number of online CPUs. Userspace may start while those events are observed; it is not validated.

The build picks where AML runs (cmake/AcpiInterpreter.cmake). When the kernel
runs it, the kernel's PCI root scan is checked here. When deviced runs it, the
kernel image must hold no namespace load or PCI root scan, and the PCI roots
are checked in deviced's log in a full system boot (testing/virtio_boot.py),
as this runner's test ramdisk does not start deviced.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import time

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--build', type=Path, required=True)
p.add_argument('--loader', type=Path, required=True)
p.add_argument('--phoenix', type=Path, required=True)
p.add_argument('--firmware', type=Path, required=True)
p.add_argument('--lzss', type=Path, required=True)
p.add_argument('--mkvafs', type=Path, required=True)
p.add_argument('--output-dir', type=Path, required=True)
p.add_argument('--qemu', default='qemu-system-aarch64')
p.add_argument('--gdb', default='gdb')
p.add_argument('--gic-version', type=int, choices=[2, 3, 4], default=2)
p.add_argument('--cpus', type=int, default=4)
p.add_argument('--gic-selftest', action='store_true', help='Require the opt-in native GIC test before userspace')
p.add_argument('--device-region', action='store_true',
               help='Add memory hotplug slots and check that AML maps their registers as Device memory')
a = p.parse_args()
directory = a.output_dir.resolve()
esp = directory / 'esp'
files = esp / 'EFI/VALI'
files.mkdir(parents=True, exist_ok=True)
(esp / 'EFI/BOOT').mkdir(parents=True, exist_ok=True)
shutil.copy2(a.loader, esp / 'EFI/BOOT/BOOTAA64.EFI')
shutil.copy2(a.phoenix, files / 'phoenix.mos')
ramdisk = directory / 'ramdisk'
(ramdisk / 'services').mkdir(parents=True, exist_ok=True)
(ramdisk / 'README').write_text('ACPI kernel checkpoint fixture.\n')
subprocess.run([str(a.mkvafs.resolve()), '--arch', 'arm64', '--out',
                str(files / 'initrd.mos'), str(ramdisk)], check=True)
subprocess.run([str(a.lzss.resolve()), 'c', str(a.build / 'bin/kernel.mos'), str(files / 'kernel.mos')], check=True)
data = (a.build / 'bin/kernel.mos').read_bytes()
optional = struct.unpack_from('<I', data, 60)[0] + 24
base = struct.unpack_from('<Q', data, optional + 24)[0]
mapping = (a.build / 'bin/kernel.map').read_text()
def symbol(name):
    return base + int(re.search(r'^([0-9a-fA-F]+).*?\s' + re.escape(name) + r'$', mapping, re.M)[1], 16)

def has_symbol(name):
    return re.search(r'^[0-9a-fA-F]+.*?\s' + re.escape(name) + r'$', mapping, re.M) is not None

# The kernel's PCI root list only exists when the kernel runs AML. In a build
# where deviced runs it, the calls that load the namespace and scan the roots
# must not be linked into the kernel at all.
KERNEL_AML = has_symbol('g_pciRoots')
if not KERNEL_AML:
    linked = [name for name in ('AcpiInitialize', 'AcpiDevicesScan', 'AcpiLoadTables', 'AcpiPciQuery',
                                'AcpiPciScan', 'AcpiOsInstallSystemMemoryHandler', 'ArchAcpiResolvePciLink')
              if has_symbol(name)]
    if linked:
        raise SystemExit('deviced runs AML in this build, but the kernel links ' + ', '.join(linked))
    if a.device_region:
        raise SystemExit('--device-region checks the kernel\'s AML mappings and needs a build where the kernel '
                         'runs AML (VALI_ACPI_INTERPRETER=kernel)')
    print('ARM64 ACPI: deviced runs AML in this build, the kernel links no namespace load or PCI root scan',
          flush=True)

# QEMU refuses -acpitable on AArch64, so the --device-region mode can't hand
# the guest a test SSDT. It gives the virt machine memory hotplug slots
# instead. QEMU then puts \_SB.MHPD in the DSDT, with a SystemMemory operation
# region over the hotplug registers (VIRT_PCDIMM_ACPI in hw/arm/virt.c, 24
# bytes). The _STA method of each slot device writes the slot number there
# and reads the slot status, and the kernel runs _STA for every device while
# it looks for PCI roots. The registers hold no RAM, so ACPICA must get a
# Device mapping for them.
REGION = 0x9070000
REGION_END = REGION + 24
header = (Path(__file__).resolve().parents[2] / 'kernel/include/memoryspace.h').read_text()
def mapping_flag(name):
    return int(re.search(r'^#define ' + name + r'\s+(0x[0-9a-fA-F]+)U', header, re.M)[1], 16)
DEVICE_FLAGS = mapping_flag('MAPPING_DEVICE') | mapping_flag('MAPPING_NOCACHE')
hook, mapper, handler = (symbol('ArchFirmwareClassifyMemory'), symbol('AcpiOsMapMemory'),
                         symbol('AcpiExSystemMemorySpaceHandler'))
# Breakpoints on the hook, the OSL mapper and ACPICA's SystemMemory handler,
# each only for the hotplug registers. On entry a temporary breakpoint is set
# at the return address, for the same stack pointer, and the result is saved
# there. For AcpiOsMapMemory the kernel page of the new mapping is read at once.
region_setup = [] if not a.device_region else [
    f'region_entries = {{{hook}: "hook", {mapper}: "map", {handler}: "access"}}',
    f'for address, condition in [({hook}, "$x0 == {REGION}"), ({mapper}, "$x0 >= {REGION} && $x0 < {REGION_END}"),',
    f'                           ({handler}, "$x1 >= {REGION} && $x1 < {REGION_END}")]:',
    '    gdb.Breakpoint("*%d" % address).condition = condition',
    'region_calls = {}',
    'region_results = []',
]
region_loop = [] if not a.device_region else [
    '    sp = int(gdb.parse_and_eval("$sp"))',
    '    if pc in region_entries:',
    '        x = [int(gdb.parse_and_eval("$x%d" % i)) & 0xffffffffffffffff for i in range(4)]',
    '        back = int(gdb.parse_and_eval("$x30"))',
    '        gdb.Breakpoint("*%d" % back, temporary=True).condition = "$sp == %d" % sp',
    '        region_calls[(back, sp)] = (region_entries[pc], x)',
    '        continue',
    '    if (pc, sp) in region_calls:',
    '        kind, x = region_calls.pop((pc, sp))',
    '        result = int(gdb.parse_and_eval("$x0")) & 0xffffffffffffffff',
    '        if kind == "hook":',
    # The hook fills struct FirmwareMemoryClassification: Class at offset 0,
    # MappingFlags at offset 4.
    '            flags = int(gdb.parse_and_eval("*(unsigned int*)%d" % (x[2] + 4)))',
    '            region_results.append((kind, x[0], result & 0xffffffff, flags))',
    '        elif kind == "map":',
    '            region_results.append((kind, x[0], result, descriptor(kernel, result & ~0xfff) if result else 0))',
    '        else:',
    '            region_results.append((kind, x[1], result & 0xffffffff, x[0]))',
    '        continue',
]
region_checks = [] if not a.device_region else [
    'python',
    'for result in region_results:',
    '    print("device region: %s 0x%x 0x%x 0x%x" % result)',
    'kinds = [result[0] for result in region_results]',
    'assert "hook" in kinds and "map" in kinds and "access" in kinds, "AML never used the hotplug registers"',
    'for kind, address, result, extra in region_results:',
    '    if kind == "hook":',
    f'        assert result == 0 and extra == {DEVICE_FLAGS}, "hotplug registers must map as Device memory"',
    '    elif kind == "map":',
    '        assert result != 0, "AcpiOsMapMemory failed for the hotplug registers"',
    '        assert extra & 1 and (extra >> 2) & 7 == 1, "hotplug registers must be Device-nGnRnE"',
    '        assert extra & (1 << 53) and extra & (1 << 54), "hotplug registers must be execute-never"',
    '    else:',
    '        assert result == 0, "AML access to the hotplug registers failed"',
    'print("ARM64 ACPI DEVICE REGION PASS")',
    'end',
]

# The kernel's PCI root scan, when the kernel runs AML.
pci_root_checks = [] if not KERNEL_AML else [
    'python',
    f'assert int(gdb.parse_and_eval("*(unsigned int*){symbol("g_pciRootStatus")}")) == 0, "PCI root scan rejected firmware"',
    f'assert int(gdb.parse_and_eval("*(unsigned int*){symbol("g_pciRootCount")}")) == 1, "QEMU namespace root missing"',
    f'root = read64({symbol("g_pciRoots")})',
    'assert root != 0 and read64(root) >> 32 > 0, "root _CRS windows missing"',
    f'assert read64({symbol("g_pciMcfg")}) != 0, "AML ECAM table unavailable"',
    f'assert int(gdb.parse_and_eval("*(unsigned int*){symbol("g_pciMcfgInvalid")}")) == 0',
    'print("ARM64 ACPI PCI ROOTS PASS")',
    'end',
]

# The kernel drives a GICv4 through its GICv3 interface, and logs interface v3
# for it. The GICv3 driver's own log line names the hardware revision.
# QEMU only emulates a GICv4 with virtualization=on, so firmware enters at EL2
# and the EL1 entry case cannot run with it.
interface = 3 if a.gic_version == 4 else a.gic_version

# QEMU does not stall its ITS on a command it cannot run, as hardware does.
# It writes a line to the guest error log (-d guest_errors) and goes on. So a
# line from its ITS or GICv3 model is the only sign that QEMU refused one of
# the kernel's commands or register writes. The lines come from
# qemu_log_mask(LOG_GUEST_ERROR, ...) in hw/intc/arm_gicv3*.c and have two
# forms, read from the format strings of QEMU 11.1.4:
#   "<function>: <message>", where function is a function of those files,
#     for example "process_mapti: invalid interrupt ID 0x1",
#     "process_cmdq: 0xa cmd processing failed, stalling",
#     "gicd_writel: invalid guest write at offset ..." or
#     "its_writel: invalid write offset ...".
#   "ITS <command>: ..." and "ITS <access> ...", for example
#     "ITS MAPD: invalid size 33" or "ITS write at bad offset 0x..".
# Other devices log to the same file. Their lines are printed, not failed.
GIC_ERROR = re.compile(r'^(ITS[ :]|(its_\w+|gicv3_\w+|gic[dr]_\w+|process_\w+|do_process_its_cmd'
                       r'|extract_table_params|vmovp_callback): )')
for line, expected in [('process_mapti: invalid interrupt ID 0x1', True),
                       ('process_cmdq: 0xa cmd processing failed, stalling', True),
                       ('do_process_its_cmd: invalid command attributes: invalid ITE', True),
                       ('gicd_writel: invalid guest write at offset 0000000000001000 size 4', True),
                       ('gicr_writell: invalid guest write at offset 0000000000010000 size 8', True),
                       ('its_writel: invalid write offset 256', True),
                       ('ITS MAPD: invalid size 33', True), ('ITS write at bad offset 0x10', True),
                       ('pl011_write: Bad offset 0x48', False), ('virtio_pci: unknown register', False)]:
    assert bool(GIC_ERROR.match(line)) == expected, line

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

signal.signal(signal.SIGTERM, exit_on_sigterm)

cases = [('el1', 'cortex-a57', 'off'), ('el2', 'max', 'on')]
if a.gic_version == 4:
    cases = cases[1:]
for name, cpu, virtualization in cases:
    serial = directory / (name + '.serial.log')
    debugger = directory / (name + '.debugger.log')
    script = directory / (name + '.gdb')
    errors = directory / (name + '.qemu-errors.log')
    gdb_socket = directory / (name + '.gdb.socket')
    # The runner starts QEMU itself, and gdb connects to its gdb stub over a
    # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
    # session of its own, out of the runner's reach. gdb then also waits
    # forever for that QEMU to exit when a check fails, as QEMU does not exit
    # when gdb closes the pipe.
    qemu_command = [
        a.qemu, '-M', f'virt,gic-version={a.gic_version},virtualization={virtualization}',
        '-cpu', cpu, '-m', '1024,slots=2,maxmem=2G' if a.device_region else '1024', '-smp', str(a.cpus),
        '-bios', str(a.firmware.resolve()),
        '-drive', f'if=none,id=esp,format=raw,file=fat:{esp},readonly=on', '-device', 'virtio-blk-pci,drive=esp',
        '-display', 'none', '-serial', f'file:{serial}', '-monitor', 'none', '-no-reboot',
        '-d', 'guest_errors', '-D', str(errors), '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
    ]
    script.write_text('\n'.join([
        f'target remote {gdb_socket}', 'set python print-stack full',
        f'break *{symbol("kentry")}', 'continue',
        f'python assert int(gdb.parse_and_eval("$pc")) == {symbol("kentry")}',
        'delete breakpoints', f'break *{symbol("ArchFirmwareClassifyMemory")}',
        f'break *{symbol("DebugPanic")}', 'continue',
        f'python assert int(gdb.parse_and_eval("$pc")) == {symbol("ArchFirmwareClassifyMemory")}',
        'set $rsdp = $x0', 'set $classification = $x2', 'set $mapping_return = $x30',
        'delete breakpoints', 'break *$mapping_return', 'continue',
        'python assert int(gdb.parse_and_eval("$w0")) == 0',
        'python assert int(gdb.parse_and_eval("*(unsigned int*)($classification + 4)")) == 0, "RSDP must use cached Normal RAM"',
        # FirmwareMemoryClassFirmwareRam (1): deviced's FirmwareMemoryMap
        # accepts the RSDP, as QEMU's firmware puts it in ACPI reclaim memory.
        'python assert int(gdb.parse_and_eval("*(unsigned int*)$classification")) == 1, "RSDP must be firmware RAM"',
        'delete breakpoints', f'break *{symbol("ArchAcpiInitialize")}',
        f'break *{symbol("DebugPanic")}', 'continue',
        f'python assert int(gdb.parse_and_eval("$pc")) == {symbol("ArchAcpiInitialize")}',
        'set $platform_return = $x30', 'delete breakpoints',
        'break *$platform_return', f'break *{symbol("DebugPanic")}', 'continue',
        'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("$platform_return"))',
        'python assert int(gdb.parse_and_eval("$w0")) == 0, "platform discovery failed"',
        'python',
        'def read64(address):',
        '    return int.from_bytes(gdb.selected_inferior().read_memory(address, 8).tobytes(), "little")',
        'def descriptor(root, address):',
        '    for shift in [39, 30, 21, 12]:',
        '        entry = read64(root + ((address >> shift) & 511) * 8)',
        '        if not entry & 1: return 0',
        '        if shift == 12 or entry & 3 == 1: return entry',
        '        root = entry & 0x0000fffffffff000',
        '    raise AssertionError("invalid table walk")',
        f'identity = read64({symbol("g_identityTable")})',
        f'kernel = read64({symbol("g_kernelTable")})',
        f'uart = read64({symbol("g_uart")})',
        # Arm64GicDescription occupies 64 bytes before the UART resource.
        f'assert read64({symbol("g_arm64Platform")} + 64) == 0x9000000',
        # QEMU virt supplies one ITS on GICv3 and none on GICv2. Check the
        # copied MADT description after ACPICA has released the source table.
        f'assert read64({symbol("g_arm64Platform")} + 48) & 0xffffffff == {int(interface == 3)}',
        *([] if interface == 2 else [
        f'its = read64({symbol("g_arm64Platform")} + 56)',
        'assert its != 0 and read64(its) & 0xffffffff == 0',
        'assert read64(its + 8) == 0x8080000 and read64(its + 16) == 0x20000',
        ]),
        'assert uart != 0',
        'assert descriptor(identity, 0x9000000) == 0, "UART must have no Normal-memory alias"',
        'rsdp_entry = descriptor(identity, int(gdb.parse_and_eval("$rsdp")))',
        'assert rsdp_entry & 1 and (rsdp_entry >> 2) & 7 == 0, "RSDP identity RAM must remain mapped and cached"',
        'entry = descriptor(kernel, uart)',
        'assert (entry >> 2) & 7 == 1, "UART must be Device-nGnRnE"',
        'assert entry & (1 << 53) and entry & (1 << 54), "UART must be execute-never"',
        'end',
        'delete breakpoints',
        'python',
        # IRQ delivery may begin after SpawnBootstrapper. Observe both events
        # in either order instead of assuming the scheduler's first IRQ timing.
        f'pending = {{address: gdb.Breakpoint("*%d" % address) for address in [{symbol("__TimerInterrupt")}, {symbol("SpawnBootstrapper")}]}}',
        f'panic = gdb.Breakpoint("*{symbol("DebugPanic")}")',
        *region_setup,
        'while pending:',
        '    gdb.execute("continue")',
        '    pc = int(gdb.parse_and_eval("$pc"))',
        *region_loop,
        '    assert pc in pending, "panic before timer/SMP checkpoints completed"',
        '    pending.pop(pc).delete()',
        'end',
        *pci_root_checks,
        *region_checks,
        'python print("ARM64 ACPI PLATFORM PASS")',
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
    with debugger.open('w') as output:
        qemu = subprocess.Popen(qemu_command, stdin=subprocess.DEVNULL, stdout=output,
                                stderr=subprocess.STDOUT, start_new_session=True)
        gdb = None
        try:
            # QEMU creates the socket while it starts, before any CPU runs.
            deadline = time.monotonic() + 10
            while not gdb_socket.exists():
                if qemu.poll() is not None:
                    raise RuntimeError(f'{name}: QEMU exited with code {qemu.returncode} before it '
                                       f'created {gdb_socket}, inspect {debugger}')
                if time.monotonic() > deadline:
                    raise RuntimeError(f'{name}: QEMU did not create {gdb_socket} within 10 seconds')
                time.sleep(0.1)
            gdb = subprocess.Popen([a.gdb, '-q', '-batch', '-x', str(script)],
                                   stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                gdb.wait(timeout=55)
            except subprocess.TimeoutExpired:
                raise RuntimeError(f'{name}: gdb did not finish within 55 seconds, '
                                   f'inspect {debugger} and {serial}') from None
            # A passing script ends with "monitor quit", so QEMU exits by itself.
            # A failed check leaves QEMU running, and the finally block ends it.
            if gdb.returncode == 0:
                qemu.wait(timeout=10)
        finally:
            stop(gdb, qemu)
            gdb_socket.unlink(missing_ok=True)
    result = debugger.read_text()
    # gdb stops the script at the first failed command, logs the script line
    # and the error, and exits. Name that command in the error.
    failure = re.search(r'^\S+:(\d+): Error in sourced command file:\n(.*)$', result, re.M)
    if failure:
        lines = script.read_text().splitlines()
        number = int(failure[1])
        # For a "python" ... "end" block gdb logs the line of "end". The Python
        # traceback (print-stack full) holds the failed line, counted from the
        # first line of the block.
        inside = re.search(r'File "<string>", line (\d+), in <module>', result)
        if lines[number - 1] == 'end' and inside:
            start = max(index for index in range(number - 1) if lines[index] == 'python')
            number = start + 1 + int(inside[1])
        raise RuntimeError(f'{name}: gdb check failed at {script}:{number} ({lines[number - 1].strip()}): '
                           f'{failure[2]}, inspect {debugger} and {serial}')
    if 'ARM64 ACPI PLATFORM PASS' not in result or 'AssertionError' in result:
        raise RuntimeError(f'{name}: inspect {debugger} and {serial}')
    text = serial.read_text(errors='replace')
    if ('SPCR PL011 console at' not in text or f'ARM64 ACPI platform: {a.cpus} CPUs, GIC interface v{interface}' not in text
            or any(f'CpuCoreStart {i} is online' not in text for i in range(1, a.cpus))):
        raise RuntimeError(f'{name}: console checkpoint missing in {serial}')
    # QEMU virt has one ITS with gic-version=3, which must end ready. A GICv2
    # has none, so no ITS line may appear at all.
    if a.gic_version == 3 and 'GICv3 ITS on: id=0 base=8080000 ' not in text:
        raise RuntimeError(f'{name}: the ITS is not ready in {serial}')
    if a.gic_version == 2 and 'GICv3 ITS' in text:
        raise RuntimeError(f'{name}: an ITS line appears with a GICv2 in {serial}')
    complaints = []
    for line in (errors.read_text(errors='replace').splitlines() if errors.exists() else []):
        if GIC_ERROR.match(line):
            complaints.append(line)
        else:
            print(f'{name}: QEMU guest error from another device: {line}', flush=True)
    if complaints:
        raise RuntimeError(f'{name}: QEMU\'s ITS or GICv3 model refused the kernel: '
                           + '; '.join(complaints[:5]) + f' (see {errors})')
    # ACPICA logs "Could not map memory" when the OSL refuses a region, the
    # hook logs a refusal warning with the page, and a failed method is
    # logged with its path, which holds MHPD for the hotplug methods.
    if a.device_region:
        if 'ARM64 ACPI DEVICE REGION PASS' not in result:
            raise RuntimeError(f'{name}: the device region checks did not finish, inspect {debugger}')
        for line in ['Could not map memory', f'refused 0x{REGION:x}', 'MHPD']:
            if line in text:
                raise RuntimeError(f'{name}: "{line}" in {serial}')
    if a.gic_selftest and 'GIC SELFTEST PASS' not in text:
        raise RuntimeError(f'{name}: native GIC self-test did not finish: {serial}')
    print(f'{name}: real kernel ACPI/timer/{a.cpus}-CPU/GICv{a.gic_version} checkpoint PASS ({debugger})', flush=True)
