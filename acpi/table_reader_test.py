#!/usr/bin/env python3
"""Run the kernel's ACPI table reader on the host against table sets this
runner builds (docs/acpi-device-bus-design.md, D2 and stage A1).

table_reader_test.c runs kernel/firmware/acpi/tables.c and
kernel/firmware/acpi/sleep.c against fake physical memory and a fake memory
classifier. The x86 build links the real BIOS area search of
kernel/arch/x86/firmware/acpi/acpi.c. The i386 build runs as a 32-bit program,
where the physical address type is 32 bits wide.

The cases follow what ACPICA's table manager accepts, so a machine that boots
with ACPICA keeps booting: a bad checksum is a warning, an RSDT-only system
works, zero entries are skipped, a byte-identical table is kept once, several
tables of one signature are counted by instance, a short FADT is copied with
zeros, and a table the classifier refuses is skipped. They also check where
the reader differs: an entry above the physical address range and a table
shorter than its header are skipped.

--tables DIR reads a directory of tables (an acpidump or a capture of
testing/virtio_boot.py) the way the reader would on that machine, and prints
the table list and every warning. The tables are placed at the addresses
their XSDT gives when the directory has one. Use it for local checks only.
Firmware tables of a real machine never go into the repository.

Set CC to the host compiler. --mutation-check builds changed copies of the
sources and fails if a case does not catch each change.
"""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import x86_modules

READER = 'kernel/firmware/acpi/tables.c'
SLEEP = 'kernel/firmware/acpi/sleep.c'
X86_SEARCH = x86_modules.source('firmware-acpi', 'acpi.c')
TEST = 'testing/acpi/table_reader_test.c'

FLAGS = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions', '-fasm-blocks',
         '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
         '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
         '-D__OSCONFIG_ACPI_SUPPORT', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
         '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-but-set-variable',
         '-Wno-unused-but-set-global', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-g']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include', 'librt/libacpi/source/include']:
    FLAGS += ['-I' + str(ROOT / directory)]
FLAGS += x86_modules.include_flags('cpu', 'interrupt-lock', 'apic', 'interrupts')
for directory in ['librt/libds/include', 'librt/libddk/system/include', 'boot/include']:
    FLAGS += ['-isystem', str(ROOT / directory)]

# Each build: extra flags and the sources after the test.
BUILDS = {
    'x86': (['-DTEST_X86_SEARCH'], [READER, SLEEP, X86_SEARCH]),
    'generic': ([], [READER, SLEEP]),
    'i386': (['-m32'], [READER, SLEEP]),
}

# Mapping flags of memoryspace.h, as the fake classifier hands them out.
MAPPING_NOCACHE = 0x2
MAPPING_DEVICE = 0x800

# Error codes of os/osdefs.h, as the program prints them.
OS_EOK = 0
OS_ERRORS = {}


def os_errors():
    """Reads the values of enum oserr in os/osdefs.h, counted from OS_EOK."""
    text = (ROOT / 'librt/libos/include/os/osdefs.h').read_text()
    body = text[text.index('typedef enum oserr {'):text.index('} oserr_t;')]
    value = -1
    for name, explicit in re.findall(r'^\s*(OS_E\w+)\s*(?:=\s*(\d+))?\s*,', body, re.M):
        value = int(explicit) if explicit else value + 1
        OS_ERRORS[name] = value
    assert OS_ERRORS['OS_EOK'] == 0 and 'OS_ENOENT' in OS_ERRORS, 'cannot read the error codes'


def checksum(data):
    return (-sum(data)) & 0xFF


def table(signature, body=b'', revision=1, bad_checksum=False, length=None):
    """A table with a standard header. The checksum is right unless
    bad_checksum is set. length overrides the length field."""
    real = 36 + len(body)
    header = struct.pack('<4sIBB6s8sI4sI', signature.encode(), real if length is None else length, revision, 0,
                         b'VALI  ', b'TESTTBL ', 1, b'VALI', 1)
    data = bytearray(header + body)
    data[9] = checksum(data)
    if bad_checksum:
        data[9] = (data[9] + 0x11) & 0xFF
    return bytes(data)


def rsdp(revision, rsdt=0, xsdt=0, bad_checksum=False, bad_extended=False):
    data = bytearray(struct.pack('<8sB6sBII', b'RSD PTR ', 0, b'VALI  ', revision, rsdt, 36))
    data[8] = checksum(data[:20])
    data += struct.pack('<QB3s', xsdt, 0, b'\0\0\0')
    data[32] = checksum(data[:36])
    if bad_checksum:
        data[8] ^= 0x40
        data[32] = checksum(data[:32] + data[33:36])
    if bad_extended:
        data[32] ^= 0x40
    return bytes(data)


def root_table(signature, entries, size, bad_checksum=False, length=None, extra=b''):
    body = b''.join(struct.pack('<Q' if size == 8 else '<I', entry) for entry in entries) + extra
    return table(signature, body, revision=1, bad_checksum=bad_checksum, length=length)


def gas(space, address, width, offset=0, access=0):
    return struct.pack('<BBBBQ', space, width, offset, access, address)


def fadt(length=276, revision=6, minor=3, flags=0, dsdt=0, xdsdt=0, facs=0, xfacs=0, boot_flags=0,
         arm_flags=0, century=0, profile=0, pstate=0, cst=0, sci=9, blocks32=None, blocks64=None,
         reset=None, reset_value=0, bad_checksum=False):
    """An FADT of the given length. blocks32 maps a register block name to
    (port, length), and blocks64 maps it to a generic address structure."""
    data = bytearray(max(length, 276))
    struct.pack_into('<II', data, 36, facs, dsdt)
    struct.pack_into('<BBH', data, 44, 0, profile, sci)
    data[55] = pstate
    data[95] = cst
    data[108] = century
    struct.pack_into('<H', data, 109, boot_flags)
    struct.pack_into('<I', data, 112, flags)
    offsets32 = {'pm1a-event': (56, 88), 'pm1b-event': (60, 88), 'pm1a-control': (64, 89),
                 'pm1b-control': (68, 89), 'pm2-control': (72, 90), 'pm-timer': (76, 91),
                 'gpe0': (80, 92), 'gpe1': (84, 93)}
    offsets64 = {'pm1a-event': 148, 'pm1b-event': 160, 'pm1a-control': 172, 'pm1b-control': 184,
                 'pm2-control': 196, 'pm-timer': 208, 'gpe0': 220, 'gpe1': 232, 'sleep-control': 244,
                 'sleep-status': 256}
    for name, (port, size) in (blocks32 or {}).items():
        address, length_offset = offsets32[name]
        struct.pack_into('<I', data, address, port)
        data[length_offset] = size
    for name, value in (blocks64 or {}).items():
        data[offsets64[name]:offsets64[name] + 12] = value
    if reset is not None:
        data[116:128] = reset
        data[128] = reset_value
    struct.pack_into('<H', data, 129, arm_flags)
    data[131] = minor
    struct.pack_into('<QQ', data, 132, xfacs, xdsdt)
    return table('FACP', bytes(data[36:length]), revision=revision, bad_checksum=bad_checksum)


def facs():
    data = bytearray(64)
    data[0:4] = b'FACS'
    struct.pack_into('<I', data, 4, 64)
    return bytes(data)


class Scenario:
    """Fake physical memory, the boot information and the steps to run."""

    def __init__(self):
        self.lines = []
        self.blob = bytearray()

    def bank(self, physical, size):
        self.lines.append(f'bank {physical:x} {size:x}')

    def put(self, physical, data):
        self.lines.append(f'load {physical:x} {len(self.blob):x} {len(data):x}')
        self.blob += data

    def step(self, line):
        self.lines.append(line)


class Result:
    def __init__(self, text):
        self.text = text
        self.lines = text.splitlines()

    def value(self, keyword):
        for line in self.lines:
            if line.startswith(keyword + ' '):
                return line[len(keyword) + 1:]
        raise AssertionError(f'no "{keyword}" line in:\n{self.text}')

    def all(self, keyword):
        return [line[len(keyword) + 1:] for line in self.lines if line.startswith(keyword + ' ')]

    def warnings(self):
        return self.all('log warning') + self.all('log error')

    def tables(self):
        """Signature, physical address, length of each table the reader kept,
        from its debug lines."""
        found = []
        for line in self.all('log debug'):
            match = re.match(r'ACPI: (\S{4}) 0x([0-9a-f]+) (\d+) bytes, revision (\d+)$', line)
            if match:
                found.append((match[1], int(match[2], 16), int(match[3])))
        return found

    def find(self, signature, instance):
        for line in self.all('find'):
            parts = line.split()
            if parts[0] == signature and int(parts[1]) == instance:
                if int(parts[2]) != OS_EOK:
                    return int(parts[2]), None
                return OS_EOK, int(parts[3], 16)
        raise AssertionError(f'no find line for {signature} {instance}')

    def fadt(self):
        fields = self.value('fadt').split()
        values = {fields[i]: int(fields[i + 1], 0) for i in range(0, len(fields), 2)}
        values['gas'] = {}
        for line in self.all('gas'):
            parts = line.split()
            values['gas'][parts[0]] = tuple(int(part, 0) for part in parts[1:])
        return values


def run(binary, scenario, directory):
    scenario_file = Path(directory) / 'scenario.txt'
    blob_file = Path(directory) / 'blob.bin'
    scenario_file.write_text('\n'.join(scenario.lines) + '\n')
    blob_file.write_bytes(bytes(scenario.blob))
    result = subprocess.run([str(binary), str(scenario_file), str(blob_file)], capture_output=True, text=True,
                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}, timeout=60)
    if result.returncode != 0:
        raise AssertionError(f'table reader exited with {result.returncode}:\n{result.stdout}\n{result.stderr}')
    assert result.stdout.rstrip().endswith('done'), result.stdout
    return Result(result.stdout)


# The memory the cases use: low memory for the BIOS areas (1 MiB and one more
# page, as RAM follows the BIOS area on a PC) and a bank of tables from 16 MiB.
LOW = 0
LOW_SIZE = 0x101000
BANK = 0x1000000
BANK_SIZE = 0x100000


def base_scenario(uefi=True):
    scenario = Scenario()
    scenario.bank(LOW, LOW_SIZE)
    scenario.bank(BANK, BANK_SIZE)
    if not uefi:
        scenario.step('no-uefi')
    return scenario


def standard_tables(scenario, xsdt_entries=None, bad=None, revision=2):
    """RSDP (UEFI ACPI 2.0) -> XSDT -> FACP, APIC, two SSDTs and MCFG. The
    FADT names a DSDT and a FACS. Returns the table addresses."""
    at = {'RSDP': BANK + 0x40, 'XSDT': BANK + 0x1000, 'FACP': BANK + 0x2000, 'APIC': BANK + 0x3000,
          'SSDT0': BANK + 0x4000, 'SSDT1': BANK + 0x5000, 'MCFG': BANK + 0x6000, 'DSDT': BANK + 0x7000,
          'FACS': BANK + 0x8000}
    bad = bad or set()
    scenario.put(at['FACP'], fadt(dsdt=at['DSDT'], xdsdt=at['DSDT'], facs=at['FACS'], xfacs=at['FACS'],
                                  boot_flags=0x2, century=0x32, flags=1 << 10,
                                  reset=gas(1, 0xCF9, 8), reset_value=6, bad_checksum='FACP' in bad,
                                  blocks32={'pm1a-event': (0x600, 4), 'pm1a-control': (0x604, 2),
                                            'pm-timer': (0x608, 4), 'gpe0': (0x620, 16)}))
    scenario.put(at['APIC'], table('APIC', b'\0' * 8, revision=5, bad_checksum='APIC' in bad))
    scenario.put(at['SSDT0'], table('SSDT', b'\x10\x05\x5c\x00', revision=2))
    scenario.put(at['SSDT1'], table('SSDT', b'\x10\x05\x5c\x01', revision=2))
    scenario.put(at['MCFG'], table('MCFG', b'\0' * 8 + struct.pack('<QHBBI', 0xB0000000, 0, 0, 0xFF, 0)))
    scenario.put(at['DSDT'], table('DSDT', b'\x10\x05\x5c\x02', revision=2))
    scenario.put(at['FACS'], facs())
    entries = xsdt_entries if xsdt_entries is not None else \
        [at['FACP'], at['APIC'], at['SSDT0'], at['SSDT1'], at['MCFG']]
    scenario.put(at['XSDT'], root_table('XSDT', entries, 8, bad_checksum='XSDT' in bad))
    scenario.put(at['RSDP'], rsdp(revision, xsdt=at['XSDT'], bad_checksum='RSDP' in bad))
    return at


def check(condition, message, result):
    if not condition:
        raise AssertionError(message + '\n' + result.text)


def case_standard(binary, directory, build):
    """The XSDT path: every table kept once and mapped for good, instances
    counted from 0, DSDT and FACS added after the FADT, no warning."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    for signature, instance in [('FACP', 0), ('APIC', 0), ('SSDT', 0), ('SSDT', 1), ('SSDT', 2), ('MCFG', 0),
                                ('DSDT', 0), ('FACS', 0), ('XSDT', 0), ('HPET', 0)]:
        scenario.step(f'find {signature} {instance:x}')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_EOK, 'the standard tables are refused', result)
    check(result.value('rsdp') == f'{OS_EOK} 0x{at["RSDP"]:x}', 'wrong RSDP', result)
    names = [entry[0] for entry in result.tables()]
    check(names == ['FACP', 'DSDT', 'FACS', 'APIC', 'SSDT', 'SSDT', 'MCFG'], f'table order {names}', result)
    check(result.find('SSDT', 0) == (OS_EOK, at['SSDT0']) and result.find('SSDT', 1) == (OS_EOK, at['SSDT1']),
          'SSDT instances', result)
    check(result.find('SSDT', 2)[0] == OS_ERRORS['OS_ENOENT'], 'a third SSDT', result)
    check(result.find('DSDT', 0) == (OS_EOK, at['DSDT']) and result.find('FACS', 0) == (OS_EOK, at['FACS']),
          'DSDT and FACS from the FADT', result)
    check(result.find('XSDT', 0)[0] == OS_ERRORS['OS_ENOENT'], 'the XSDT is not a listed table', result)
    check(result.find('HPET', 0)[0] == OS_ERRORS['OS_ENOENT'], 'a missing table is found', result)
    check(not result.warnings(), 'warnings on good tables', result)
    maps = result.value('maps').split()
    check(int(maps[4]) == 7, 'every kept table stays mapped, nothing else', result)
    check(int(maps[6]) == 0, 'the search ran although UEFI named the RSDP', result)


def case_uefi_choice(binary, directory, build):
    """The ACPI 2.0 entry wins over the ACPI 1.0 one. An entry without an RSDP
    signature is passed over with a warning. Without a usable entry the
    architecture searches."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    other = BANK + 0x9000
    scenario.put(other, rsdp(0, rsdt=0))
    scenario.step(f'uefi acpi1 {other:x}')
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(result.value('rsdp') == f'{OS_EOK} 0x{at["RSDP"]:x}', 'ACPI 2.0 entry not preferred', result)

    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.put(BANK + 0x9000, b'NOT RSDP')
    scenario.step(f'uefi acpi2 {BANK + 0x9000:x}')
    scenario.step(f'uefi acpi1 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(result.value('rsdp') == f'{OS_EOK} 0x{at["RSDP"]:x}', 'ACPI 1.0 entry not used', result)
    check(any('holds no RSDP signature' in line for line in result.warnings()), 'no warning for a bad entry',
          result)

    if build == 'x86':
        return
    scenario = base_scenario(uefi=False)
    at = standard_tables(scenario)
    scenario.step(f'search {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(result.value('rsdp') == f'{OS_EOK} 0x{at["RSDP"]:x}', 'the search answer is not used', result)
    check(int(result.value('maps').split()[6]) == 1, 'the search did not run once', result)

    scenario = base_scenario(uefi=False)
    scenario.step('init')
    scenario.step('find FACP 0')
    scenario.step('fadt')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_ERRORS['OS_ENOENT'], 'no RSDP must leave ACPI off', result)
    check(int(result.value('rsdp').split()[0]) == OS_ERRORS['OS_ENOENT'], 'an RSDP without tables', result)
    check(result.find('FACP', 0)[0] == OS_ERRORS['OS_ENOENT'], 'a table without tables', result)
    check(int(result.value('fadt-status')) == OS_ERRORS['OS_ENOENT'], 'an FADT without tables', result)


def case_rsdt(binary, directory, build):
    """An ACPI 1.0 RSDP, and a revision 2 RSDP without an XSDT address, both
    use the RSDT with 32-bit entries. The ACPI 1.0 RSDP has the address of a
    valid XSDT where the 2.0 layout keeps it, which must be ignored."""
    for revision in (0, 2):
        scenario = base_scenario()
        at = standard_tables(scenario)
        rsdt = BANK + 0xA000
        scenario.put(rsdt, root_table('RSDT', [at['FACP'], at['APIC'], 0, at['MCFG']], 4))
        scenario.put(at['RSDP'], rsdp(revision, rsdt=rsdt, xsdt=at['XSDT'] if revision == 0 else 0))
        scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
        scenario.step('init')
        scenario.step('find MCFG 0')
        scenario.step('find SSDT 0')
        result = run(binary, scenario, directory)
        check(int(result.value('init')) == OS_EOK, 'RSDT refused', result)
        check([entry[0] for entry in result.tables()] == ['FACP', 'DSDT', 'FACS', 'APIC', 'MCFG'],
              'RSDT tables', result)
        check(result.find('SSDT', 0)[0] == OS_ERRORS['OS_ENOENT'], 'the XSDT was read', result)
        check(not result.warnings(), 'warnings on an RSDT system', result)


def case_checksums(binary, directory, build):
    """A bad checksum in a table, in the XSDT, the FADT or the RSDP is a
    warning that names the table and both values. Every table is kept."""
    scenario = base_scenario()
    at = standard_tables(scenario, bad={'APIC', 'XSDT', 'RSDP', 'FACP'})
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    scenario.step('find APIC 0')
    scenario.step('fadt')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_EOK, 'bad checksums refused the tables', result)
    check(result.find('APIC', 0) == (OS_EOK, at['APIC']), 'a table with a bad checksum is gone', result)
    check(int(result.value('fadt-status')) == OS_EOK, 'the FADT copy is gone', result)
    warnings = result.warnings()
    apic = table('APIC', b'\0' * 8, revision=5)
    stored = (apic[9] + 0x11) & 0xFF
    check(any(f'table APIC at 0x{at["APIC"]:x} has checksum 0x{stored:02x}, it should be 0x{apic[9]:02x}' in line
              for line in warnings), 'the APIC warning does not give both values', result)
    check(any(line.startswith('ACPI: the XSDT') and 'has checksum' in line for line in warnings),
          'no XSDT warning', result)
    check(any('table FACP' in line and 'has checksum' in line for line in warnings), 'no FADT warning', result)
    check(any('the RSDP' in line and 'bad checksum' in line for line in warnings), 'no RSDP warning', result)
    check(len(warnings) == 4, 'one warning per bad table', result)


def case_entries(binary, directory, build):
    """Zero entries are skipped quietly. An entry into memory that isn't
    there, a table shorter than its header and a table with length 0 are
    skipped with a warning. A trailing piece shorter than one entry is
    ignored."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    short = BANK + 0xB000
    empty = BANK + 0xC000
    scenario.put(short, table('BOOT', b'', length=20))
    scenario.put(empty, table('ZERO', b'', length=0))
    entries = [0, at['FACP'], 0, 0x7FFF0000, short, empty, at['APIC']]
    scenario.put(at['XSDT'], root_table('XSDT', entries, 8, extra=b'\x11\x22\x33\x44'))
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_EOK, 'odd entries refused the tables', result)
    check([entry[0] for entry in result.tables()] == ['FACP', 'DSDT', 'FACS', 'APIC'], 'kept tables', result)
    warnings = result.warnings()
    check(any('0x7fff0000' in line and "can't be mapped" in line for line in warnings),
          'an entry into missing memory', result)
    check(any('table BOOT' in line and 'shorter than a table header' in line for line in warnings),
          'a short table', result)
    check(any('table ZERO' in line and 'shorter than a table header' in line for line in warnings),
          'a table of length 0', result)
    check(len(warnings) == 3, 'zero entries must not warn', result)
    check('3 skipped' in result.all('log debug')[-1], 'the summary counts the skipped tables', result)


def case_truncated_root(binary, directory, build):
    """A root table without room for one entry is refused, as ACPICA refuses
    it. ACPI is then not used. A root table in missing memory is refused."""
    for length in (36, 36 + 7, 0):
        scenario = base_scenario()
        at = standard_tables(scenario)
        scenario.put(at['XSDT'], root_table('XSDT', [], 8, length=length))
        scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
        scenario.step('init')
        scenario.step('find FACP 0')
        result = run(binary, scenario, directory)
        check(int(result.value('init')) == OS_ERRORS['OS_EINVALPARAMS'], f'XSDT of length {length}', result)
        check(result.find('FACP', 0)[0] == OS_ERRORS['OS_ENOENT'], 'tables after a refused XSDT', result)
        check(int(result.value('rsdp').split()[0]) == OS_ERRORS['OS_ENOENT'], 'RSDP after a refused XSDT',
              result)
    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.put(at['RSDP'], rsdp(2, xsdt=0x7FFF0000))
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) != OS_EOK, 'an XSDT in missing memory is accepted', result)


def case_duplicates(binary, directory, build):
    """The same address twice, and a byte-identical copy elsewhere, are kept
    once. Two tables with one signature and other bytes are both kept."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    copy = BANK + 0xD000
    scenario.put(copy, table('SSDT', b'\x10\x05\x5c\x00', revision=2))
    entries = [at['FACP'], at['SSDT0'], at['SSDT0'], copy, at['SSDT1'], at['FACP']]
    scenario.put(at['XSDT'], root_table('XSDT', entries, 8))
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    scenario.step('find SSDT 0')
    scenario.step('find SSDT 1')
    scenario.step('find SSDT 2')
    scenario.step('find FACP 1')
    scenario.step('find DSDT 1')
    result = run(binary, scenario, directory)
    check([entry[0] for entry in result.tables()] == ['FACP', 'DSDT', 'FACS', 'SSDT', 'SSDT'], 'kept tables',
          result)
    check(result.find('SSDT', 0) == (OS_EOK, at['SSDT0']) and result.find('SSDT', 1) == (OS_EOK, at['SSDT1']),
          'SSDT instances', result)
    for signature, instance in (('SSDT', 2), ('FACP', 1), ('DSDT', 1)):
        check(result.find(signature, instance)[0] == OS_ERRORS['OS_ENOENT'], f'duplicate {signature}', result)
    check(not result.warnings(), 'duplicates must not warn', result)
    check(int(result.value('maps').split()[4]) == 5, 'skipped duplicates must not stay mapped', result)


def case_fadt(binary, directory, build):
    """The FADT copy: a revision 1 FADT of 116 bytes, an FADT of revision 2
    length with reserved fields set, a full FADT with 64-bit blocks, a
    hardware-reduced FADT and an FADT longer than the kernel's layout."""
    def read(fadt_bytes, extra=()):
        scenario = base_scenario()
        at = standard_tables(scenario)
        scenario.put(at['FACP'], fadt_bytes)
        scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
        scenario.step('init')
        scenario.step('fadt')
        scenario.step('find DSDT 0')
        scenario.step('find FACS 0')
        for line in extra:
            scenario.step(line)
        return run(binary, scenario, directory), at

    dsdt = BANK + 0x7000
    result, at = read(fadt(length=116, revision=1, dsdt=dsdt, facs=BANK + 0x8000, boot_flags=0x3,
                           century=0x32, profile=2, pstate=0x80, cst=0x85,
                           blocks32={'pm1a-event': (0x400, 4), 'pm1a-control': (0x404, 2),
                                     'pm-timer': (0x408, 4), 'gpe0': (0x420, 0x40)}))
    values = result.fadt()
    check(values['length'] == 276 and values['revision'] == 1, 'the copy gets the current length', result)
    check(values['xdsdt'] == dsdt and values['century'] == 0x32 and values['sci'] == 9, 'copied fields', result)
    check(values['boot'] == 0 and values['profile'] == 0 and values['pstate'] == 0 and values['cst'] == 0,
          'reserved ACPI 1.0 fields must be cleared', result)
    check(values['arm'] == 0 and values['minor'] == 0 and values['xfacs'] == 0, 'missing fields are zero', result)
    gas_values = values['gas']
    check(gas_values['pm1a-event'] == (1, 0x400, 32, 0, 0), '32-bit PM1a event block not converted', result)
    check(gas_values['pm1a-control'] == (1, 0x404, 16, 0, 0), '32-bit PM1a control block', result)
    check(gas_values['gpe0'] == (1, 0x420, 255, 0, 0), 'a block of 64 bytes gets the largest bit width', result)
    check(gas_values['pm1b-control'] == (0, 0, 0, 0, 0), 'an empty block was filled', result)
    check(result.find('DSDT', 0) == (OS_EOK, dsdt), 'the DSDT from the 32-bit field', result)
    check(result.find('FACS', 0) == (OS_EOK, BANK + 0x8000), 'the FACS from the 32-bit field', result)
    check(not result.warnings(), 'a revision 1 FADT warns', result)

    # Revision 3 and later keep the boot flags. 64-bit blocks win, and a
    # mismatch with the 32-bit field is a warning. So is a DSDT mismatch.
    result, at = read(fadt(dsdt=BANK + 0xE000, xdsdt=dsdt, boot_flags=0x3, facs=BANK + 0x8000,
                           blocks32={'pm1a-control': (0x404, 2), 'pm1a-event': (0x400, 4)},
                           blocks64={'pm1a-control': gas(1, 0x504, 16), 'pm-timer': gas(0, 0xFED00000, 32)}))
    values = result.fadt()
    check(values['boot'] == 3 and values['xdsdt'] == dsdt, 'boot flags or the 64-bit DSDT', result)
    check(values['gas']['pm1a-control'] == (1, 0x504, 16, 0, 0), 'the 64-bit block must win', result)
    check(values['gas']['pm1a-event'] == (1, 0x400, 32, 0, 0), 'the 32-bit event block', result)
    check(values['gas']['pm-timer'] == (0, 0xFED00000, 32, 0, 0), 'a 64-bit block without 32-bit field', result)
    warnings = result.warnings()
    check(any('Pm1aControlBlock' in line for line in warnings) and any('DSDT' in line for line in warnings) and
          len(warnings) == 2, 'address mismatches must warn once each', result)

    # Hardware-reduced: no block is filled from the 32-bit fields.
    result, at = read(fadt(flags=1 << 20, xdsdt=dsdt, blocks32={'pm1a-control': (0x404, 2)}))
    values = result.fadt()
    check(values['gas']['pm1a-control'] == (0, 0, 0, 0, 0), 'a hardware-reduced FADT got blocks', result)

    # An FADT longer than the kernel's layout is cut down, with a warning.
    long_fadt = bytearray(fadt(length=300, xdsdt=dsdt, century=0x11))
    result, at = read(bytes(long_fadt))
    values = result.fadt()
    check(values['length'] == 276 and values['century'] == 0x11, 'a long FADT', result)
    check(any('longer than' in line for line in result.warnings()), 'a long FADT must warn', result)


def case_classifier(binary, directory, build):
    """The classifier decides the mapping flags of each table. A table in
    memory the classifier refuses is skipped with a warning."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.step(f'flags {at["APIC"]:x} 1000 {MAPPING_NOCACHE:x}')
    scenario.step(f'flags {at["DSDT"]:x} 1000 {MAPPING_DEVICE | MAPPING_NOCACHE:x}')
    scenario.step(f'refuse {at["SSDT1"]:x} 1000')
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    scenario.step('find SSDT 1')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_EOK, 'a refused table refused all tables', result)
    check([entry[0] for entry in result.tables()] == ['FACP', 'DSDT', 'FACS', 'APIC', 'SSDT', 'MCFG'],
          'kept tables', result)
    check(result.find('SSDT', 1)[0] == OS_ERRORS['OS_ENOENT'], 'a refused table is found', result)
    check(len(result.warnings()) == 1 and f'0x{at["SSDT1"]:x}' in result.warnings()[0],
          'one warning for the refused table', result)

    # A refused RSDP leaves ACPI off.
    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.step(f'refuse {BANK:x} 1000')
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(int(result.value('init')) == OS_ERRORS['OS_ENOENT'], 'a refused RSDP', result)


def case_memory(binary, directory, build):
    """A table that can't be kept for lack of memory is skipped with an
    error. The list grows past its first size."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    scenario.step('kmalloc-fail 1')
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    result = run(binary, scenario, directory)
    check(any('no memory to keep table FACP' in line for line in result.all('log error')), 'no memory error',
          result)
    check([entry[0] for entry in result.tables()] == ['APIC', 'SSDT', 'SSDT', 'MCFG'], 'kept tables', result)

    scenario = base_scenario()
    at = standard_tables(scenario)
    entries = [at['FACP']]
    for i in range(40):
        address = BANK + 0x10000 + i * 0x100
        scenario.put(address, table('SSDT', struct.pack('<I', i), revision=2))
        entries.append(address)
    scenario.put(at['XSDT'], root_table('XSDT', entries, 8))
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    scenario.step(f'find SSDT {27:x}')
    scenario.step(f'find SSDT {39:x}')
    result = run(binary, scenario, directory)
    check(len(result.tables()) == 43, 'tables lost while the list grows', result)
    check(result.find('SSDT', 39) == (OS_EOK, BANK + 0x10000 + 39 * 0x100), 'the last SSDT', result)
    check(result.find('SSDT', 27) == (OS_EOK, BANK + 0x10000 + 27 * 0x100), 'an SSDT after growing', result)


def case_high_entry(binary, directory, build):
    """An XSDT entry above 4 GiB. On i386 it is skipped with a warning, as it
    can't be reached (ACPICA would cut it to 32 bits). Elsewhere the address
    is used as it is (here it holds no memory)."""
    scenario = base_scenario()
    at = standard_tables(scenario)
    high = (1 << 32) + at['APIC']
    scenario.put(at['XSDT'], root_table('XSDT', [at['FACP'], high, at['MCFG']], 8))
    scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
    scenario.step('init')
    scenario.step('find APIC 0')
    result = run(binary, scenario, directory)
    check(result.find('APIC', 0)[0] == OS_ERRORS['OS_ENOENT'], 'a high entry was cut to the low table', result)
    expected = 'above the physical address range' if build == 'i386' else "can't be mapped"
    check(any(f'0x{high:x}' in line and expected in line for line in result.warnings()),
          f'the high entry must warn with "{expected}"', result)


def case_x86_search(binary, directory, build):
    """The BIOS area search of x86: the EBDA first, then 0xE0000 to 0xFFFFF,
    on 16-byte steps, skipping candidates with a bad checksum or extended
    checksum."""
    if build != 'x86':
        return
    ebda = 0x9FC00
    for where in ('ebda', 'bios', 'none', 'rom-ebda', 'end'):
        scenario = base_scenario(uefi=False)
        at = standard_tables(scenario)
        good = rsdp(2, xsdt=at['XSDT'])
        scenario.put(0x40E, struct.pack('<H', ebda >> 4))
        # Candidates that look like an RSDP but must be passed over.
        scenario.put(0xE0010, rsdp(2, xsdt=at['XSDT'], bad_checksum=True))
        scenario.put(0xE0040, rsdp(2, xsdt=at['XSDT'], bad_extended=True))
        scenario.put(0xE0008, good)
        expected = None
        if where == 'ebda':
            scenario.put(ebda + 0x30, good)
            scenario.put(0xF0000, good)
            expected = ebda + 0x30
        elif where == 'bios':
            scenario.put(0xF0000, good)
            expected = 0xF0000
        elif where == 'rom-ebda':
            # A segment that points above 0xA0000 (here the option ROM area)
            # is not trusted.
            scenario.put(0x40E, struct.pack('<H', 0xC000))
            scenario.put(0xC0010, good)
            scenario.put(0xF0000, good)
            expected = 0xF0000
        elif where == 'end':
            # An ACPI 1.0 RSDP is 20 bytes, so it fits 0xFFFE0, the last
            # slot but one. Only those 20 bytes are in the window.
            rsdt = BANK + 0xA000
            scenario.put(rsdt, root_table('RSDT', [at['FACP']], 4))
            scenario.put(0xFFFE0, rsdp(0, rsdt=rsdt)[:20])
            expected = 0xFFFE0
        scenario.step('init')
        result = run(binary, scenario, directory)
        if expected is None:
            check(int(result.value('init')) == OS_ERRORS['OS_ENOENT'], 'an RSDP found where none is', result)
        else:
            check(result.value('rsdp').split()[1] == f'0x{expected:x}', f'search {where}', result)
        check(int(result.value('maps').split()[2]) >= 3, 'the search windows are unmapped', result)


def case_sleep(binary, directory, build):
    """The S5 values and the register writer of sleep.c."""
    scenario = base_scenario()
    scenario.step('sleep-get 5')
    scenario.step('sleep-set 3 1 1')
    scenario.step('sleep-set 5 8 0')
    scenario.step('sleep-set 5 0 8')
    scenario.step('sleep-get 5')
    scenario.step('sleep-set 5 5 7')
    scenario.step('sleep-get 3')
    scenario.step('sleep-get 5')
    result = run(binary, scenario, directory)
    gets = result.all('sleep-get')
    sets = result.all('sleep-set')
    enoent, einval = OS_ERRORS['OS_ENOENT'], OS_ERRORS['OS_EINVALPARAMS']
    check(gets[0].split()[0] == str(enoent) and gets[1].split()[0] == str(enoent), 'values before a set', result)
    check(sets[:3] == [str(einval)] * 3 and sets[3] == str(OS_EOK), 'refused sleep values', result)
    check(gets[2].split()[0] == str(einval), 'another state answered', result)
    check(gets[3] == f'{OS_EOK} 0x5 0x7', 'stored values', result)

    # The values are stored once. A second set is refused and keeps them.
    scenario = base_scenario()
    scenario.step('sleep-set 5 5 7')
    scenario.step('sleep-set 5 1 2')
    scenario.step('sleep-get 5')
    result = run(binary, scenario, directory)
    check(result.all('sleep-set') == [str(OS_EOK), str(OS_ERRORS['OS_EEXISTS'])], 'a second set', result)
    check(result.value('sleep-get') == f'{OS_EOK} 0x5 0x7', 'the first values are kept', result)

    # Register writes: I/O ports, memory, the access width rules, refusals.
    register = BANK + 0x20000
    scenario = base_scenario()
    scenario.step('write 1 cf9 8 0 0 6')              # port, 8 bits
    scenario.step('write 1 404 10 0 0 3c01')          # port, 16 bits
    scenario.step('write 1 408 40 0 0 1')             # port, 64 bits: more than one access
    scenario.step('write 1 410 3 0 1 5')              # port, region of 3 bits, byte access
    scenario.step(f'write 0 {register:x} 20 0 0 12345678')
    scenario.step(f'write 0 {register + 8:x} 8 0 0 1ff')
    scenario.step(f'write 0 {register + 0x11:x} 10 0 0 1')   # unaligned memory
    scenario.step('write 2 cf8 20 0 0 1')            # PCI configuration space
    scenario.step('write 1 0 8 0 0 1')               # no register
    scenario.step('write 1 400 8 0 5 1')             # access size code 5
    scenario.step('write 1 ffff 10 0 0 1')           # past the port range
    scenario.step(f'peek {register:x} 10')
    result = run(binary, scenario, directory)
    writes = [int(value) for value in result.all('write')]
    errors = OS_ERRORS
    check(writes == [OS_EOK, OS_EOK, errors['OS_ENOTSUPPORTED'], OS_EOK, OS_EOK, OS_EOK, errors['OS_EINVALPARAMS'],
                     errors['OS_ENOTSUPPORTED'], errors['OS_ENOENT'], errors['OS_ENOTSUPPORTED'],
                     errors['OS_EINVALPARAMS']], f'register write results {writes}', result)
    check(result.all('port') == ['0xcf9 8 0x6', '0x404 16 0x3c01', '0x410 8 0x5'], 'port writes', result)
    check(result.value('peek') == f'0x{register:x} 78 56 34 12 00 00 00 00 ff 00 00 00 00 00 00 00',
          'memory writes', result)

    # The reset register: an I/O port gets one 8-bit write whatever the
    # structure says, memory goes through the writer, and the FADT flag
    # must be set.
    for reset, flags, expected_status, expected_port, expected_peek in (
            (gas(1, 0xCF9, 16), 1 << 10, OS_EOK, ['0xcf9 8 0x6'], None),
            (gas(0, register, 8), 1 << 10, OS_EOK, [], f'0x{register:x} 06'),
            (gas(1, 0xCF9, 8), 0, OS_ERRORS['OS_ENOENT'], [], None),
            (gas(1, 0, 8), 1 << 10, OS_ERRORS['OS_ENOENT'], [], None),
            (gas(2, 0xCF9, 8), 1 << 10, OS_ERRORS['OS_ENOTSUPPORTED'], [], None)):
        scenario = base_scenario()
        at = standard_tables(scenario)
        scenario.put(at['FACP'], fadt(xdsdt=at['DSDT'], flags=flags, reset=reset, reset_value=6))
        scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
        scenario.step('init')
        scenario.step('reset')
        scenario.step(f'peek {register:x} 1')
        result = run(binary, scenario, directory)
        check(int(result.value('reset')) == expected_status, 'reset status', result)
        check(result.all('port') == expected_port, 'reset port writes', result)
        if expected_peek:
            check(result.value('peek') == expected_peek, 'reset memory write', result)

    scenario = base_scenario(uefi=False)
    scenario.step('init')
    scenario.step('reset')
    result = run(binary, scenario, directory)
    check(int(result.value('reset')) == OS_ERRORS['OS_ENOENT'], 'a reset without tables', result)


def case_sleep_enter(binary, directory, build):
    """AcpiSleepStateEnter: the PM1 writes of ACPICA's AcpiHwLegacySleep and
    the sleep control write of AcpiHwExtendedSleep."""
    def enter(fadt_bytes, steps):
        scenario = base_scenario()
        at = standard_tables(scenario)
        scenario.put(at['FACP'], fadt_bytes)
        scenario.step(f'uefi acpi2 {at["RSDP"]:x}')
        scenario.step('init')
        for line in steps:
            scenario.step(line)
        scenario.step('sleep-enter 5')
        return run(binary, scenario, directory)

    dsdt = BANK + 0x7000
    pm1a = {'pm1a-event': (0x600, 4), 'pm1a-control': (0x604, 2)}

    # Without values nothing is read or written.
    result = enter(fadt(xdsdt=dsdt, blocks32=pm1a), [])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_ENOENT'], 'entered without values', result)
    check(result.all('port') == [] and result.all('portread') == [], 'registers touched without values', result)

    # PM1a only. As in ACPICA's AcpiHwLegacySleep, WAK_STS is cleared first,
    # then every fixed event status bit, in the PM1a status register (the
    # first 2 bytes of the 4-byte event block). Then SCI_EN (bit 0) of PM1a
    # control is kept, an old SLP_TYP and SLP_EN are cleared, SLP_TYP is
    # written, then SLP_TYP with SLP_EN.
    result = enter(fadt(xdsdt=dsdt, blocks32=pm1a), ['port-value 604 3c01', 'sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_EOK, 'PM1a sleep entry', result)
    check(result.all('portread') == ['0x604 16 0x3c01'], 'PM1a control read', result)
    check(result.all('port') == ['0x600 16 0x8000', '0x600 16 0xc731', '0x604 16 0x1401', '0x604 16 0x3401'],
          'PM1a writes', result)

    # PM1a and PM1b: each status write goes to both status registers, the
    # control reads are or-ed, and each control register gets its value. The
    # PM1b status register has the width of half the PM1a event block, as in
    # ACPICA, even when the PM1b block says it is longer.
    blocks = dict(pm1a)
    blocks['pm1b-control'] = (0x640, 2)
    # The FADT has one 32-bit PM1 event length for both blocks, so the longer
    # PM1b block is given as a 64-bit block.
    result = enter(fadt(xdsdt=dsdt, blocks32=blocks, blocks64={'pm1b-event': gas(1, 0x620, 64)}),
                   ['port-value 604 1', 'port-value 640 100', 'sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_EOK, 'PM1a and PM1b sleep entry', result)
    check(result.all('port') == ['0x600 16 0x8000', '0x620 16 0x8000', '0x600 16 0xc731', '0x620 16 0xc731',
                                 '0x604 16 0x1501', '0x640 16 0x901', '0x604 16 0x3501', '0x640 16 0x2901'],
          'PM1a and PM1b writes', result)

    # Without a PM1a event block the status can't be cleared, and nothing is
    # written, as ACPICA's WAK_STS write fails on a register with address 0.
    result = enter(fadt(xdsdt=dsdt, blocks32={'pm1a-control': (0x604, 2)}), ['sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_ENOENT'], 'sleep without a PM1a event block', result)
    check(result.all('port') == [] and result.all('portread') == [], 'writes without a PM1a event block', result)

    # A PM1a event block of 1 byte has no room for a status register.
    result = enter(fadt(xdsdt=dsdt, blocks32={'pm1a-event': (0x600, 1), 'pm1a-control': (0x604, 2)}),
                   ['sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_ENOTSUPPORTED'], 'sleep with a short PM1a event block',
          result)
    check(result.all('port') == [] and result.all('portread') == [], 'writes with a short PM1a event block', result)

    # A PM1 status write that fails stops the sleep entry: a failed WAK_STS
    # write before the fixed event bits, a failed write of the fixed event
    # bits before PM1 control, and a failed PM1b write before PM1 control.
    result = enter(fadt(xdsdt=dsdt, blocks32={'pm1a-event': (0xFFFF, 4), 'pm1a-control': (0x604, 2)}),
                   ['sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_EINVALPARAMS'], 'sleep after a failed status write',
          result)
    check(result.all('port') == [] and result.all('portread') == [], 'PM1 control after a failed status write',
          result)
    result = enter(fadt(xdsdt=dsdt, blocks32=pm1a), ['port-write-fail 600 8000', 'sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_EUNKNOWN'], 'sleep after a failed WAK_STS write', result)
    check(result.all('port') == [] and result.all('portread') == [], 'writes after a failed WAK_STS write', result)
    result = enter(fadt(xdsdt=dsdt, blocks32=pm1a), ['port-write-fail 600 c731', 'sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_EUNKNOWN'], 'sleep after a failed fixed status write',
          result)
    check(result.all('port') == ['0x600 16 0x8000'] and result.all('portread') == [],
          'PM1 control after a failed fixed status write', result)
    blocks = dict(pm1a)
    blocks['pm1b-event'] = (0x620, 4)
    result = enter(fadt(xdsdt=dsdt, blocks32=blocks), ['port-write-fail 620 8000', 'sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_EUNKNOWN'], 'sleep after a failed PM1b status write',
          result)
    check(result.all('port') == ['0x600 16 0x8000'] and result.all('portread') == [],
          'writes after a failed PM1b status write', result)

    # A hardware-reduced FADT: the wake status, then SLP_TYPa with SLP_EN in
    # the sleep control register. No PM1 register is touched.
    reduced = {'sleep-control': gas(1, 0x700, 8), 'sleep-status': gas(1, 0x701, 8)}
    result = enter(fadt(xdsdt=dsdt, flags=1 << 20, blocks32=pm1a, blocks64=reduced), ['sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_EOK, 'extended sleep entry', result)
    check(result.all('port') == ['0x701 8 0x80', '0x700 8 0x34'], 'sleep control writes', result)
    check(result.all('portread') == [], 'a hardware-reduced FADT reads PM1', result)

    # Without the extended registers a hardware-reduced FADT can't sleep.
    result = enter(fadt(xdsdt=dsdt, flags=1 << 20), ['sleep-set 5 5 2'])
    check(int(result.value('sleep-enter')) == OS_ERRORS['OS_ENOENT'], 'sleep without sleep registers', result)
    check(result.all('port') == [], 'writes without sleep registers', result)


CASES = [case_standard, case_uefi_choice, case_rsdt, case_checksums, case_entries, case_truncated_root,
         case_duplicates, case_fadt, case_classifier, case_memory, case_high_entry, case_x86_search, case_sleep,
         case_sleep_enter]

MUTATIONS = [
    (READER, '        if (sum != 0) {\n            WARNING("ACPI: table %.4s',
     '        if (sum != 0) {\n            return;\n            WARNING("ACPI: table %.4s',
     'a table with a bad checksum is dropped'),
    (READER, '(uint8_t)(table->Checksum - sum)', 'table->Checksum', 'the expected checksum is not logged'),
    (READER, '        if (physical == 0) {\n            continue;\n        }\n',
     '', 'zero entries are read'),
    (READER, '    if (rsdp->Revision > 1 && rsdp->XsdtPhysicalAddress != 0) {',
     '    if (rsdp->XsdtPhysicalAddress != 0) {', 'an ACPI 1.0 RSDP uses the XSDT'),
    (READER, '    if (rsdp->Revision > 1 && rsdp->XsdtPhysicalAddress != 0) {',
     '    if (rsdp->Revision > 1) {', 'a zero XSDT address is used'),
    (READER, '    if (length < sizeof(ACPI_TABLE_HEADER) + entrySize) {',
     '    if (length < sizeof(ACPI_TABLE_HEADER)) {', 'a root table without an entry is read'),
    (READER, '    if (length < sizeof(ACPI_TABLE_HEADER)) {\n        WARNING(',
     '    if (length == 0) {\n        WARNING(', 'a table shorter than its header is kept'),
    (READER, '    if (__IsDuplicate(table)) {', '    if (0) {', 'duplicates are kept'),
    (READER, '            !memcmp(g_acpiTables.Records[i].Table, table, table->Length)) {',
     '            1) {', 'tables of the same length are taken as duplicates'),
    (READER, '        if (found++ == instance) {', '        if (++found == instance) {',
     'instances are counted from 1'),
    (READER, '    if (fadt->Header.Length <= ACPI_FADT_V2_SIZE) {', '    if (0) {',
     'reserved ACPI 1.0 fields are kept'),
    (READER, '    if (fadt->Flags & ACPI_FADT_HW_REDUCED) {\n        return;\n    }\n', '',
     'a hardware-reduced FADT gets blocks'),
    (READER, '        if (current != 0) {\n            if (current != address32) {',
     '        if (0) {\n            if (current != address32) {', 'the 32-bit block wins over the 64-bit one'),
    (READER, '        address64->BitWidth = byteLength > __GAS_BIT_WIDTH_MAXIMUM / 8 ?\n'
             '            __GAS_BIT_WIDTH_MAXIMUM : (uint8_t)(byteLength * 8);',
     '        address64->BitWidth = (uint8_t)(byteLength * 8);', 'a long block wraps its bit width'),
    (READER, '    fadt->XDsdt = __SelectAddress("DSDT", fadt->Dsdt, fadt->XDsdt);', '',
     'the 32-bit DSDT address is not used'),
    (READER, '        length = sizeof(ACPI_TABLE_FADT);\n    }\n    memset(', '    }\n    memset(',
     'a long FADT is copied whole'),
    (READER, '    if (fadt->Facs != 0) {\n        __AddTable(fadt->Facs, "FADT");\n    }\n', '',
     'the FACS is not added'),
    (READER, '    if (physical > (paddr_t)-1) {\n        WARNING(', '    if (0) {\n        WARNING(',
     'an entry above the physical address range is used'),
    (READER, '        physical = __CheckConfigurationTable(g_acpi2Guid);\n        if (physical == 0) {\n'
             '            physical = __CheckConfigurationTable(g_acpi1Guid);\n        }',
     '        physical = __CheckConfigurationTable(g_acpi1Guid);\n        if (physical == 0) {\n'
     '            physical = __CheckConfigurationTable(g_acpi2Guid);\n        }',
     'the ACPI 1.0 entry is preferred'),
    (READER, '    matches = !memcmp(signature, ACPI_SIG_RSDP, sizeof(ACPI_SIG_RSDP) - 1);',
     '    matches = 1;', 'a UEFI entry without an RSDP signature is used'),
    (READER, '            .Flags = MAPPING_COMMIT | MAPPING_PERSISTENT | classification.MappingFlags,',
     '            .Flags = MAPPING_COMMIT | MAPPING_PERSISTENT,', 'the classifier flags are not used'),
    (READER, '        AcpiTableUnmapPhysical(table, length);\n        return;\n    }\n\n    status = __AddRecord',
     '        return;\n    }\n\n    status = __AddRecord', 'a skipped duplicate stays mapped'),
    (READER, '    g_acpiTables.State = __AcpiTablesReady;\n    return OS_EOK;',
     '    return OS_EOK;', 'the tables are never published'),
    (READER, '        capacity = g_acpiTables.Capacity == 0 ? 32 : g_acpiTables.Capacity * 2;',
     '        capacity = g_acpiTables.Capacity == 0 ? 32 : g_acpiTables.Capacity + 1;\n'
     '        capacity = g_acpiTables.Count == 0 ? capacity : g_acpiTables.Count;',
     'the list does not grow'),
    (READER, '    if (rsdp->Revision >= 2) {', '    if (0) {', 'the extended RSDP checksum is not checked'),
    (SLEEP, '    if (sleepState != ACPI_STATE_S5 || sleepTypeA > ACPI_SLEEP_TYPE_MAX || sleepTypeB > ACPI_SLEEP_TYPE_MAX) {',
     '    if (sleepState != ACPI_STATE_S5) {', 'SLP_TYP values above 7 are stored'),
    (SLEEP, '    if (atomic_load(&g_s5Values.State) != __SleepValuesStored) {', '    if (0) {',
     'values are given before they were stored'),
    (SLEEP, '    if (!atomic_compare_exchange_strong(&g_s5Values.State, &expected, __SleepValuesStoring)) {',
     '    if (0) {', 'a second set changes the values'),
    (SLEEP, '    control &= ~(uint64_t)(__PM1_SLEEP_TYPE_MASK | __PM1_SLEEP_ENABLE);', '',
     'an old SLP_TYP is kept'),
    (SLEEP, '    status = __WritePm1Control(fadt, valueA, valueB);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '', 'SLP_TYP is not written before SLP_EN'),
    (SLEEP, '    return __WritePm1Control(fadt, valueA | __PM1_SLEEP_ENABLE, valueB | __PM1_SLEEP_ENABLE);',
     '    return __WritePm1Control(fadt, valueA, valueB);', 'SLP_EN is never set'),
    (SLEEP, '    if (status == OS_EOK) {\n        control |= controlB;', '    if (0) {\n        control |= controlB;',
     'PM1b control is not read'),
    (SLEEP, '    valueB = control | ((uint64_t)sleepTypeB << __PM1_SLEEP_TYPE_SHIFT);',
     '    valueB = control | ((uint64_t)sleepTypeA << __PM1_SLEEP_TYPE_SHIFT);', 'PM1b gets SLP_TYPa'),
    (SLEEP, '    if (fadt->Flags & ACPI_FADT_HW_REDUCED) {\n        return __EnterExtendedSleep',
     '    if (0) {\n        return __EnterExtendedSleep', 'a hardware-reduced FADT writes PM1'),
    (SLEEP, '    status = AcpiRegisterWrite(&fadt->SleepStatus, ACPI_X_WAKE_STATUS);\n    if (status != OS_EOK) {',
     '    status = OS_EOK;\n    if (status != OS_EOK) {', 'the wake status is not cleared'),
    (SLEEP, '    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_IO && width > __IO_ACCESS_MAXIMUM) {',
     '    if (0) {', 'port accesses wider than 32 bits'),
    (SLEEP, '    if ((unsigned int)reg->BitOffset + reg->BitWidth > width) {', '    if (0) {',
     'a register that needs two accesses is written once'),
    (SLEEP, '    if (address & ((width / 8) - 1)) {', '    if (0) {', 'an unaligned memory register is written'),
    (SLEEP, '    if (reg->AccessWidth > __ACCESS_SIZE_MAXIMUM) {', '    if (0) {', 'an unknown access size is used'),
    (SLEEP, '        return __WritePort(address, ACPI_RESET_REGISTER_WIDTH, fadt->ResetValue);',
     '        return AcpiRegisterWrite(&fadt->ResetRegister, fadt->ResetValue);',
     'an I/O reset register is written with its structure width'),
    (SLEEP, '    if (!(fadt->Flags & ACPI_FADT_RESET_REGISTER) || address == 0) {', '    if (address == 0) {',
     'the reset flag of the FADT is ignored'),
    (SLEEP, '    if (reg->SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY && reg->SpaceId != ACPI_ADR_SPACE_SYSTEM_IO) {',
     '    if (0) {', 'PCI configuration space is written as I/O'),
    (SLEEP, '    status = __WritePm1Status(fadt, __PM1_STATUS_WAKE);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '', 'WAK_STS is not cleared first'),
    (SLEEP, '    status = __WritePm1Status(fadt, __PM1_STATUS_ALL_FIXED);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '', 'the fixed event status is not cleared'),
    (SLEEP, '    status = __WritePm1Status(fadt, __PM1_STATUS_ALL_FIXED);\n    if (status != OS_EOK) {',
     '    status = __WritePm1Status(fadt, __PM1_STATUS_ALL_FIXED);\n    if (0) {',
     'a failed fixed event status write is ignored'),
    (SLEEP, '    status = __WritePm1Status(fadt, __PM1_STATUS_WAKE);\n    if (status != OS_EOK) {',
     '    status = __WritePm1Status(fadt, __PM1_STATUS_WAKE);\n    if (0) {',
     'a failed WAK_STS write is ignored'),
    (SLEEP, '#define __PM1_STATUS_ALL_FIXED     (0x0001U | 0x0010U | 0x0020U | 0x0100U | 0x0200U | \\\n'
            '                                    0x0400U | 0x4000U | __PM1_STATUS_WAKE)',
     '#define __PM1_STATUS_ALL_FIXED     (0x0001U | 0x0010U | 0x0020U | 0x0100U | 0x0200U | \\\n'
     '                                    0x0400U | 0x0800U | 0x4000U | __PM1_STATUS_WAKE)',
     'the preserved bit 11 of PM1 status is written'),
    (SLEEP, '    registerBytes = fadt->XPm1aEventBlock.BitWidth / 16U;',
     '    registerBytes = eventBlock->BitWidth / 16U;', 'PM1b status takes the width of its own block'),
    (SLEEP, '    registerBytes = fadt->XPm1aEventBlock.BitWidth / 16U;',
     '    registerBytes = fadt->XPm1aEventBlock.BitWidth / 8U;', 'the status register is the whole event block'),
    (SLEEP, '    if (registerBytes == 0) {', '    if (0) {', 'a status register of 0 bits is written'),
    (SLEEP, '    status = __Pm1StatusRegister(fadt, &fadt->XPm1bEventBlock, &statusRegister);\n    if (status == OS_ENOENT) {\n'
            '        return OS_EOK;',
     '    status = OS_ENOENT;\n    if (status == OS_ENOENT) {\n        return OS_EOK;',
     'PM1b status is not written'),
    (SLEEP, '    if (status == OS_ENOENT) {\n        ERROR("ACPI sleep: the FADT has no PM1a event block");\n'
            '        return status;\n    }',
     '    if (status == OS_ENOENT) {\n        ERROR("ACPI sleep: the FADT has no PM1a event block");\n'
     '        return OS_EOK;\n    }',
     'a missing PM1a event block is ignored'),
    (SLEEP, '    status = AcpiRegisterWrite(&statusRegister, value);\n    if (status != OS_EOK) {\n'
            '        ERROR("ACPI sleep: writing 0x%llx to PM1a status failed',
     '    status = AcpiRegisterWrite(&statusRegister, value);\n    if (0) {\n'
     '        ERROR("ACPI sleep: writing 0x%llx to PM1a status failed',
     'a failed PM1a status write is ignored'),
    (SLEEP, '    status = AcpiRegisterWrite(&statusRegister, value);\n    if (status != OS_EOK) {\n'
            '        ERROR("ACPI sleep: writing 0x%llx to PM1b status failed: %u", (unsigned long long)value, status);\n'
            '    }\n    return status;',
     '    status = AcpiRegisterWrite(&statusRegister, value);\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI sleep: writing 0x%llx to PM1b status failed: %u", (unsigned long long)value, status);\n'
     '    }\n    return OS_EOK;',
     'a failed PM1b status write is ignored'),
    (X86_SEARCH, '    if (ebda > 0x400 && ebda < 0xA0000) {', '    if (ebda > 0x400) {',
     'an EBDA inside the BIOS area is trusted'),
    (X86_SEARCH, '        if (AcpiTableCheckRootPointer(window + offset, length - offset) == OS_EOK) {',
     '        if (!memcmp(window + offset, "RSD PTR ", 8)) {', 'candidates are not checksummed'),
    (X86_SEARCH, '        status = __SearchRootPointer(ebda, ebdaLength, physicalOut);\n        if (status != OS_ENOENT) {\n'
                 '            return status;\n        }',
     '        (void)ebdaLength;', 'the EBDA is not searched'),
    (X86_SEARCH, '    for (size_t offset = 0; offset < length; offset += ACPI_RSDP_SCAN_STEP) {',
     '    for (size_t offset = 0; offset < length; offset += 32) {', 'the search skips paragraphs'),
]


def build(name, directory, replace=None):
    extra, sources = BUILDS[name]
    paths = []
    for source in sources:
        if replace and source in replace:
            copy = Path(directory) / ('mutant-' + Path(source).name)
            copy.write_text(replace[source])
            paths.append(str(copy))
        else:
            paths.append(str(ROOT / source))
    binary = Path(directory) / ('table-reader-' + name)
    subprocess.run(FLAGS + extra + [str(ROOT / TEST)] + paths + ['-o', str(binary)], check=True)
    return binary


def run_cases(binaries, directory):
    for name, binary in binaries.items():
        for case in CASES:
            case(binary, directory, name)


def place_dump(tables):
    """Places a directory of tables in fake memory the way the reader would
    meet them: the XSDT's own entry addresses for the listed tables, which
    entry holds which table chosen so no two overlap, the DSDT and FACS where
    the FADT points. Returns a Scenario and the RSDP address."""
    files = {}
    for path in sorted(tables.iterdir()):
        data = path.read_bytes()
        if len(data) >= 36 and struct.unpack_from('<I', data, 4)[0] == len(data):
            files.setdefault(data[:4].decode('latin-1'), []).append(data)
    if 'XSDT' not in files or 'FACP' not in files:
        raise SystemExit('the directory needs an XSDT and an FACP')
    xsdt = files.pop('XSDT')[0]
    count = (len(xsdt) - 36) // 8
    addresses = list(struct.unpack_from('<%dQ' % count, xsdt, 36))
    facp = files['FACP'][0]
    dsdt_address = struct.unpack_from('<Q', facp, 140)[0] or struct.unpack_from('<I', facp, 40)[0]
    facs_address = struct.unpack_from('<Q', facp, 132)[0] or struct.unpack_from('<I', facp, 36)[0]
    placed = []
    if 'DSDT' in files:
        placed.append((dsdt_address, files.pop('DSDT')[0]))
    if 'FACS' in files:
        placed.append((facs_address, files.pop('FACS')[0]))
    elif facs_address != 0:
        print(f'note: no FACS in the directory, a blank one is placed at 0x{facs_address:x}')
        placed.append((facs_address, facs()))
    listed = [data for name in sorted(files) for data in files[name]]
    if len(listed) != len([address for address in addresses if address]):
        print(f'note: {len(listed)} table files for {count} XSDT entries')

    # Each XSDT address can hold a table up to the next address in use. The
    # tables are matched to the addresses with augmenting paths, so a fit is
    # found whenever one exists.
    slots = sorted(address for address in addresses if address)
    fixed = sorted(address for address, _ in placed)
    capacity = {}
    for slot in slots:
        following = [address for address in slots + fixed if address > slot]
        capacity[slot] = (min(following) - slot) if following else 1 << 32
    holder = {}

    def match(index, seen):
        for slot in slots:
            if slot in seen or capacity[slot] < len(listed[index]):
                continue
            seen.add(slot)
            if slot not in holder or match(holder[slot], seen):
                holder[slot] = index
                return True
        return False
    for index in range(len(listed)):
        if not match(index, set()):
            raise SystemExit('the tables do not fit the XSDT addresses without overlap')
    result = placed + [(slot, listed[index]) for slot, index in holder.items()]
    low = min(address for address, _ in result) & ~0xFFF
    high = max(address + len(data) for address, data in result)
    xsdt_address = (high + 0xFFF) & ~0xFFF
    rsdp_address = xsdt_address + 0x1000
    scenario = Scenario()
    scenario.bank(low, (rsdp_address + 0x1000) - low)
    for address, data in result:
        scenario.put(address, data)
    scenario.put(xsdt_address, xsdt)
    scenario.put(rsdp_address, rsdp(2, xsdt=xsdt_address))
    return scenario, rsdp_address


def read_directory(binary, tables, directory):
    scenario, rsdp_address = place_dump(tables)
    scenario.step(f'uefi acpi2 {rsdp_address:x}')
    scenario.step('init')
    scenario.step('fadt')
    result = run(binary, scenario, directory)
    print('init status', result.value('init'))
    for signature, physical, length in result.tables():
        print(f'  {signature} 0x{physical:x} {length} bytes')
    for line in result.warnings():
        print('  warning:', line)
    values = result.fadt()
    print('FADT copy: revision {revision}.{minor} flags 0x{flags:x} arm boot flags 0x{arm:x} '
          'boot flags 0x{boot:x} DSDT 0x{xdsdt:x}'.format(**values))
    print('mapping counts:', result.value('maps'))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--tables', type=Path, help='Read a directory of tables and print what the reader finds')
    args = parser.parse_args()
    os_errors()

    with tempfile.TemporaryDirectory(prefix='vali-table-reader-') as directory:
        if args.tables:
            return read_directory(build('generic', directory), args.tables, directory)

        binaries = {name: build(name, directory) for name in BUILDS}
        run_cases(binaries, directory)
        print(f'ACPI table reader: {len(CASES)} cases on {", ".join(BUILDS)}: PASS', flush=True)
        if not args.mutation_check:
            return 0

        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            replace = {path: original.replace(old, new)}
            names = [name for name in BUILDS if path in BUILDS[name][1]]
            try:
                mutants = {name: build(name, directory, replace) for name in names}
                run_cases(mutants, directory)
            except (AssertionError, subprocess.CalledProcessError, subprocess.TimeoutExpired):
                print('Rejected mutation:', reason, flush=True)
                continue
            raise SystemExit('mutation not caught: ' + reason)
        print(f'{len(MUTATIONS)} mutations rejected')
    return 0


if __name__ == '__main__':
    sys.exit(main())
