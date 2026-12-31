#!/usr/bin/env python3
"""Check deviced's ACPI EC (ECDT / PNP0C09), battery (PNP0C0A), and AC adapter
(ACPI0003) drivers on a POSIX host with the real ACPICA core.

Runs four scenarios:
  ecdt-and-bind  ECDT read via FirmwareTableRead, EmbeddedControl active during
                 _INI (8/16/32/64-bit reads/writes and _REG(3,1)), PNP0C09
                 reconciles with ECDT and enables _GLK=1 global lock.
  pnp0c09-only   No ECDT; PNP0C09 _CRS (Data 0x62 first, Control 0x66 second),
                 _GPE 5, PNP0C0A (_BIX + _BST with charge limiting + buffer
                 strings, _BIF fallback, absent battery _STA=0x0F), ACPI0003
                 (_PSR), live EC updates + GPE -> QR_EC -> _Q10/_Q21 -> Notify
                 updating snapshots.
  mmio-ec        EC registers placed in ACPI_ADR_SPACE_SYSTEM_MEMORY.
  errors-and-stop Malformed ECDT entries, stuck IBF timeout (AE_TIME), floating
                 0xFF status skipping initial drain, malformed _BIX falling
                 back to _BIF, malformed _BST/_PSR, and S5 power-off stopping
                 EC query dispatch.
"""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aml  # noqa: E402
import namespace_test as ns  # noqa: E402
import osl_user_test as osl  # noqa: E402

ROOT = osl.ROOT
EC_SOURCE = 'services/deviced/firmware/acpi/ec.c'
POWER_SOURCE = 'services/deviced/firmware/acpi/power.c'
TEST = 'testing/acpi/ec_power_test.c'

DEVICED_NO_POWER_IPC = [
    path for path in ns.DEVICED if path != 'services/deviced/firmware/acpi/power-ipc.c'
]
EC_TIMEOUT_FLAGS = ['-DACPI_EC_TIMEOUT_MS=50U', '-DACPI_EC_POLL_US=10U',
                    '-DACPI_EC_GLOBAL_LOCK_TIMEOUT_MS=100U']


def make_gas(space_id, bit_width, address):
    return struct.pack('<BBBBQ', space_id, bit_width, 0, 1, address)


def make_ecdt(ec_path, control_addr=0x66, data_addr=0x62, gpe=5, uid=0,
              control_space=0x01, data_space=0x01, nul_terminate=True):
    path_bytes = ec_path.encode('ascii') + (b'\x00' if nul_terminate else b'')
    body = make_gas(control_space, 8, control_addr) + make_gas(data_space, 8, data_addr) + \
        struct.pack('<IB', uid, gpe) + path_bytes
    return aml.table('ECDT', body, oem_table_id=b'TESTECDT')


def dsdt_ecdt_and_bind():
    # _SB.EC0 has an EmbeddedControl region; _SB.PROBE._INI reads/writes 8, 16,
    # 32, and 64-bit fields during AcpiInitializeObjects, which only succeeds
    # because ECDT installed the EC handler before _INI ran!
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device(
            'EC0',
            aml.name('_HID', aml.eisa_id('PNP0C09')),
            aml.name('_UID', aml.integer(7)),
            aml.name('_GPE', aml.integer(5)),
            aml.name('_GLK', aml.ONE),
            aml.name('_CRS', aml.resource_template(aml.io(0x62, 1), aml.io(0x66, 1))),
            aml.name('REGV', aml.ZERO),
            aml.method('_REG', 2,
                       aml.if_(aml.lequal(aml.ARG0, aml.integer(3)),
                               aml.store(aml.integer(1), aml.reference('REGV')))),
            aml.operation_region('ECOR', aml.EMBEDDED_CONTROL, 0, 0x100),
            aml.field('ECOR', 1,
                      ('F8__', 8),
                      ('F16_', 16),
                      ('F32_', 32),
                      ('F64_', 64)),
            aml.method('_INI', 0,
                       aml.store(aml.integer(0xAB), aml.reference('F8__')),
                       aml.store(aml.integer(0x3412), aml.reference('F16_')),
                       aml.store(aml.integer(0x78563412), aml.reference('F32_')),
                       aml.store(aml.integer(0x0102030405060708), aml.reference('F64_')))),
        aml.device(
            'PRB0',
            aml.name('_HID', aml.string('VALI0001')),
            aml.name('V8__', aml.ZERO),
            aml.name('V16_', aml.ZERO),
            aml.name('V32_', aml.ZERO),
            aml.name('V64_', aml.ZERO),
            aml.method('_INI', 0,
                       aml.store(aml.reference('\\_SB.EC0.F8__'), aml.reference('V8__')),
                       aml.store(aml.reference('\\_SB.EC0.F16_'), aml.reference('V16_')),
                       aml.store(aml.reference('\\_SB.EC0.F32_'), aml.reference('V32_')),
                       aml.store(aml.reference('\\_SB.EC0.F64_'), aml.reference('V64_'))))))


def dsdt_pnp0c09_only():
    # _SB.EC0 has Data 0x62 first, Control 0x66 second.
    # EC RAM layout:
    #   0x00: AC online (0/1)
    #   0x01: BAT0 state (bitmask, supports charge limiting 0x08)
    #   0x02..0x03: BAT0 remaining capacity (LE16)
    #   0x04..0x05: BAT0 present rate (LE16)
    ec = aml.device(
        'EC0',
        aml.name('_HID', aml.eisa_id('PNP0C09')),
        aml.name('_GPE', aml.integer(5)),
        aml.name('_CRS', aml.resource_template(aml.io(0x62, 1), aml.io(0x66, 1))),
        aml.operation_region('ECOR', aml.EMBEDDED_CONTROL, 0, 0x100),
        aml.field('ECOR', 1,
                  ('ACON', 8),
                  ('B0ST', 8),
                  ('B0RM', 16),
                  ('B0RT', 16)),
        aml.method('_Q10', 0, aml.notify(aml.reference('\\_SB.AC0'), aml.integer(0x80))),
        aml.method('_Q21', 0, aml.notify(aml.reference('\\_SB.BAT0'), aml.integer(0x80))),
        aml.method('_Q22', 0, aml.notify(aml.reference('\\_SB.BAT2'), aml.integer(0x81))))

    # BAT0: _BIX (Rev 1, 21 elements) with ASCII buffer strings + dynamic _BST backed by EC RAM.
    bix0 = aml.package(
        aml.integer(1),          # 0 Revision
        aml.integer(0),          # 1 PowerUnit (mWh)
        aml.integer(50000),      # 2 DesignCapacity
        aml.integer(40000),      # 3 LastFullCapacity
        aml.integer(1),          # 4 Technology (secondary)
        aml.integer(11400),      # 5 DesignVoltage
        aml.integer(4000),       # 6 WarningCapacity
        aml.integer(2000),       # 7 LowCapacity
        aml.integer(42),         # 8 CycleCount
        aml.integer(95000),      # 9 MeasurementAccuracy
        aml.integer(0),          # 10 MaxSampleTime
        aml.integer(0),          # 11 MinSampleTime
        aml.integer(0),          # 12 MaxAvgInterval
        aml.integer(0),          # 13 MinAvgInterval
        aml.integer(100),        # 14 Granularity1
        aml.integer(100),        # 15 Granularity2
        aml.buffer(b'BUFMOD0'),  # 16 Model (ASCII buffer, no NUL)
        aml.string('SN001'),     # 17 Serial
        aml.buffer(b'LION\x00'), # 18 BatteryType
        aml.string('VALI'),      # 19 OemInfo
        aml.integer(0))          # 20 SwappingCapability (Rev 1)

    bat0 = aml.device(
        'BAT0',
        aml.name('_HID', aml.eisa_id('PNP0C0A')),
        aml.name('_UID', aml.integer(0)),
        aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
        aml.method('_BIX', 0, aml.return_(bix0)),
        aml.method('_BST', 0,
                   aml.return_(aml.package(
                       aml.reference('\\_SB.EC0.B0ST'),
                       aml.reference('\\_SB.EC0.B0RT'),
                       aml.reference('\\_SB.EC0.B0RM'),
                       aml.integer(12000)))))

    # BAT1: no _BIX, falls back to _BIF.
    bif1 = aml.package(
        aml.integer(1),          # 0 PowerUnit (mAh)
        aml.integer(4000),       # 1 DesignCapacity
        aml.integer(3000),       # 2 LastFullCapacity
        aml.integer(1),          # 3 Technology (secondary)
        aml.integer(10800),      # 4 DesignVoltage
        aml.integer(400),        # 5 WarningCapacity
        aml.integer(200),        # 6 LowCapacity
        aml.integer(50),         # 7 Granularity1
        aml.integer(50),         # 8 Granularity2
        aml.string('BIFBAT1'),   # 9 Model
        aml.string('SN002'),     # 10 Serial
        aml.string('NIMH'),      # 11 BatteryType
        aml.string('OEM1'))      # 12 OemInfo

    bat1 = aml.device(
        'BAT1',
        aml.name('_HID', aml.eisa_id('PNP0C0A')),
        aml.name('_UID', aml.integer(1)),
        aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
        aml.method('_BIF', 0, aml.return_(bif1)),
        aml.method('_BST', 0,
                   aml.return_(aml.package(
                       aml.integer(0x01),  # discharging
                       aml.integer(500),
                       aml.integer(1500),
                       aml.integer(11000)))))

    # BAT2: present device (_STA=0x0F), but battery bay empty (bit 4 clear).
    bat2 = aml.device(
        'BAT2',
        aml.name('_HID', aml.eisa_id('PNP0C0A')),
        aml.name('_UID', aml.integer(2)),
        aml.method('_STA', 0, aml.return_(aml.integer(0x0F))),
        aml.method('_BIF', 0, aml.return_(bif1)),
        aml.method('_BST', 0,
                   aml.return_(aml.package(aml.ZERO, aml.ZERO, aml.ZERO, aml.ZERO))))

    # AC0: reads online flag from EC RAM.
    ac0 = aml.device(
        'AC0',
        aml.name('_HID', aml.string('ACPI0003')),
        aml.method('_STA', 0, aml.return_(aml.integer(0x0F))),
        aml.method('_PSR', 0, aml.return_(aml.reference('\\_SB.EC0.ACON'))))

    return aml.table('DSDT', aml.scope('\\_SB', ec, bat0, bat1, bat2, ac0))


def dsdt_mmio_ec():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device(
            'EC0',
            aml.name('_HID', aml.eisa_id('PNP0C09')),
            aml.name('_CRS', aml.resource_template(
                aml.fixed_memory32(0xfed10000, 1),
                aml.fixed_memory32(0xfed10004, 1))),
            aml.operation_region('ECOR', aml.EMBEDDED_CONTROL, 0, 0x10),
            aml.field('ECOR', 1, ('VAL0', 8))),
        aml.device(
            'AC0',
            aml.name('_HID', aml.string('ACPI0003')),
            aml.method('_PSR', 0, aml.return_(aml.reference('\\_SB.EC0.VAL0'))))))


def dsdt_errors():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.name('_S5', aml.package(aml.integer(5), aml.integer(5), aml.ZERO, aml.ZERO)),
        aml.device(
            'EC0',
            aml.name('_HID', aml.eisa_id('PNP0C09')),
            aml.name('_GPE', aml.integer(5)),
            aml.name('_CRS', aml.resource_template(aml.io(0x62, 1), aml.io(0x66, 1))),
            aml.operation_region('ECOR', aml.EMBEDDED_CONTROL, 0, 0x100),
            aml.field('ECOR', 1, ('V0__', 8)),
            aml.method('RD0_', 0, aml.return_(aml.reference('V0__')))),
        # Malformed _BIX (too short) falls back to _BIF; malformed _BST.
        aml.device(
            'BAT0',
            aml.name('_HID', aml.eisa_id('PNP0C0A')),
            aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
            aml.method('_BIX', 0, aml.return_(aml.package(aml.ZERO, aml.ZERO))),
            aml.method('_BIF', 0, aml.return_(aml.package(
                aml.ZERO, aml.integer(20000), aml.integer(10000), aml.ONE,
                aml.integer(11000), aml.integer(1000), aml.integer(500),
                aml.integer(50), aml.integer(50),
                aml.string('FBK'), aml.string('S'), aml.string('LI'), aml.string('O')))),
            aml.method('_BST', 0, aml.return_(aml.integer(42)))),
        # Malformed _PSR.
        aml.device(
            'AC0',
            aml.name('_HID', aml.string('ACPI0003')),
            aml.method('_PSR', 0, aml.return_(aml.integer(9)))),
        # Zero LastFullCapacity must report unknown percentage without dividing by zero.
        aml.device(
            'BATZ',
            aml.name('_HID', aml.eisa_id('PNP0C0A')),
            aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
            aml.method('_BIF', 0, aml.return_(aml.package(
                aml.ZERO, aml.integer(10000), aml.ZERO, aml.ONE,
                aml.integer(11000), aml.integer(500), aml.integer(200),
                aml.integer(50), aml.integer(50),
                aml.string('ZERO'), aml.string('SZ'), aml.string('LI'), aml.string('O')))),
            aml.method('_BST', 0, aml.return_(aml.package(
                aml.ZERO, aml.ZERO, aml.integer(500), aml.integer(11000)))))))


def build(temporary, archive, replace=None):
    replace = replace or {}
    objects = []
    flags = osl.COMMON + osl.STRICT + ns.DEVICED_FLAGS + ns.DEADLINE_FLAGS + EC_TIMEOUT_FLAGS
    for path in DEVICED_NO_POWER_IPC + ns.PCI_HOST + ns.LAYER_SOURCES + [TEST, ns.SCI_FAKE] + ns.EVALUATE_SOURCES:
        text = osl.absolute_includes(replace.get(path, (ROOT / path).read_text()), path)
        source = Path(temporary) / ('ec-' + Path(path).name)
        source.write_text(text)
        output = source.with_suffix('.o')
        extra = list(ns.PCI_HOST_FLAGS) if path in ns.PCI_HOST + [TEST] else []
        if path == EC_SOURCE:
            extra += ['-DAcpiOsReadMemory=TestEcReadMemory',
                      '-DAcpiOsWriteMemory=TestEcWriteMemory',
                      '-DAcpiAcquireGlobalLock=TestEcAcquireGlobalLock',
                      '-DAcpiReleaseGlobalLock=TestEcReleaseGlobalLock',
                      '-include', str(Path(temporary) / 'ec_mem_decls.h')]
        subprocess.run(flags + extra + ['-c', str(source), '-o', str(output)], check=True)
        objects.append(str(output))
    uuid = Path(temporary) / 'ec-utuuid.o'
    subprocess.run(osl.COMMON + ['-w', '-DACPI_LIBRARY', '-UACPI_USE_LOCAL_CACHE', '-c', str(ROOT / ns.UUID_SOURCE),
                                 '-o', str(uuid)], check=True)
    objects.append(str(uuid))
    binary = Path(temporary) / 'ec-power-test'
    subprocess.run(flags + objects + [str(archive), '-o', str(binary)], check=True)
    return binary


def run_case(binary, dsdt_bytes, options, temporary, ecdt_bytes=None):
    dsdt_path = Path(temporary) / 'dsdt.aml'
    dsdt_path.write_bytes(dsdt_bytes)
    args = list(options)
    if ecdt_bytes is not None:
        ecdt_path = Path(temporary) / 'ecdt.aml'
        ecdt_path.write_bytes(ecdt_bytes)
        args.append(f'ecdt={ecdt_path}')
    result = subprocess.run([str(binary), str(dsdt_path)] + args, capture_output=True, timeout=60,
                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    text = result.stdout.decode(errors='replace')
    if result.returncode != 0:
        raise AssertionError(f'ec-power-test failed ({result.returncode}):\n{text}\n{result.stderr.decode()}')
    return text


def parse_lines(text, prefix):
    return [line[len(prefix) + 1:] for line in text.splitlines() if line.startswith(prefix + ' ')]


def run_scenarios(binary, temporary):
    # 1. ECDT early init + 8/16/32/64-bit accesses + PNP0C09 reconcile + _GLK=1.
    out = run_case(binary, dsdt_ecdt_and_bind(),
                   ['read=\\_SB.EC0.REGV', 'read=\\_SB.PRB0.V8__', 'read=\\_SB.PRB0.V16_',
                    'read=\\_SB.PRB0.V32_', 'read=\\_SB.PRB0.V64_', 'read=\\_SB.EC0.F8__',
                    'global-lock-check'],
                   temporary, ecdt_bytes=make_ecdt('\\_SB.EC0'))
    assert 'EC \\_SB_.EC0_ from ECDT (cmd=0x66 data=0x62 gpe=0x5 uid=0)' in out, out
    assert 'EC \\_SB_.EC0_ bound (ECDT matched, cmd=0x66 data=0x62 gpe=0x5 glk=1)' in out, out
    reads = dict((line.split()[0], (int(line.split()[1]), int(line.split()[2])))
                 for line in parse_lines(out, 'read'))
    assert reads['\\_SB.EC0.REGV'] == (0, 1), reads
    assert reads['\\_SB.PRB0.V8__'] == (0, 0xAB), reads
    assert reads['\\_SB.PRB0.V16_'] == (0, 0x3412), reads
    assert reads['\\_SB.PRB0.V32_'] == (0, 0x78563412), reads
    assert reads['\\_SB.PRB0.V64_'] == (0, 0x0102030405060708), reads
    assert reads['\\_SB.EC0.F8__'] == (0, 0xAB), reads
    gl = int(parse_lines(out, 'globallock')[0])
    assert gl > 0, (gl, out)

    # 2. PNP0C09-only, batteries (_BIX/_BIF/absent/charge-limiting), AC (_PSR),
    #    live GPE -> QR_EC -> _Q10/_Q21 -> Notify.
    out = run_case(binary, dsdt_pnp0c09_only(),
                   ['ec-init=00:01', 'ec-init=01:0A', 'ec-init=02:20', 'ec-init=03:4E',
                    'ec-init=04:E8', 'ec-init=05:03',
                    'set-ec=00:00', 'ec-query=10', 'fire-gpe=5',
                    'set-ec=01:09', 'set-ec=02:10', 'set-ec=03:27', 'ec-query=21', 'fire-gpe=5'],
                   temporary)
    batteries = parse_lines(out, 'battery')
    acs = parse_lines(out, 'ac')
    assert any('\\_SB_.BAT0 presence=1 unit=0 tech=1 state=0xa pct=50 design=50000 full=40000 '
               'volt=11400 warn=4000 low=2000 cycles=42 rate=1000 rem=20000 pvolt=12000 '
               'model=BUFMOD0 serial=SN001 type=LION oem=VALI' in b for b in batteries), batteries
    assert any('\\_SB_.BAT1 presence=1 unit=1 tech=1 state=0x1 pct=50 design=4000 full=3000 '
               'volt=10800 warn=400 low=200 cycles=4294967295 rate=500 rem=1500 pvolt=11000 '
               'model=BIFBAT1 serial=SN002 type=NIMH oem=OEM1' in b for b in batteries), batteries
    assert any('\\_SB_.BAT2 presence=0 ' in b for b in batteries), batteries
    # Live update after _Q21: state=0x9 (discharging + charge limiting), rem=10000 -> 25%.
    assert any('\\_SB_.BAT0 presence=1 unit=0 tech=1 state=0x9 pct=25 ' in b for b in batteries), batteries
    assert any('\\_SB_.AC0_ state=1' in a for a in acs), acs
    assert any('\\_SB_.AC0_ state=0' in a for a in acs), acs

    # 3. MMIO EC.
    out = run_case(binary, dsdt_mmio_ec(), ['mmio', 'ec-init=00:01'], temporary)
    assert 'EC \\_SB_.EC0_ bound (cmd=0xfed10004 data=0xfed10000' in out, out
    assert any('\\_SB_.AC0_ state=1' in a for a in parse_lines(out, 'ac')), out

    # 4. Floating 0xFF skips initial drain; malformed ECDT rejected; malformed
    #    _BIX falls back to _BIF; malformed _BST/_PSR handled safely.
    out = run_case(binary, dsdt_errors(), ['ec-float', 'ec-stats'], temporary,
                   ecdt_bytes=aml.table('ECDT', b'\x01\x02\x03'))
    assert 'ECDT is too short' in out, out
    assert 'ecstats reads=0 writes=0 queries=0' in out, out
    assert 'query command failed' not in out, out
    assert any('\\_SB_.BAT0 presence=1 unit=0 tech=1 state=0x0 pct=4294967295 design=20000 full=10000 '
               'volt=11000 warn=1000 low=500 cycles=4294967295 rate=4294967295 rem=4294967295 '
               'pvolt=4294967295 model=FBK' in b for b in parse_lines(out, 'battery')), out
    assert any('\\_SB_.AC0_ state=2' in a for a in parse_lines(out, 'ac')), out
    assert any('\\_SB_.BATZ presence=1 unit=0 tech=1 state=0x0 pct=4294967295 design=10000 full=0 '
               in b for b in parse_lines(out, 'battery')), out

    # 4b. ECDT with unsupported Control address space (PCI_Config = 2) rejected.
    out = run_case(binary, dsdt_errors(), ['ec-float'], temporary,
                   ecdt_bytes=make_ecdt('\\_SB.EC0', control_space=2))
    assert 'ECDT control register uses unsupported address space 2' in out, out

    # 5. Stuck IBF returns AE_TIME (not hang), and S5 stop suppresses late _Qxx.
    out = run_case(binary, dsdt_errors(),
                   ['ec-stuck', 'read=\\_SB.EC0.RD0_', 'poweroff', 'ec-query-late=10', 'fire-gpe=5'],
                   temporary)
    assert re.search(r'read \\_SB\.EC0\.RD0_ (\d+) 0', out) is not None, out
    rc = int(re.search(r'read \\_SB\.EC0\.RD0_ (\d+) 0', out).group(1))
    assert rc != 0, out
    assert 'poweroff 0' in out, out
    assert 'no _Q10 method' not in out, out


MUTATIONS = (
    ('CRS swaps data and control', EC_SOURCE,
     '    ec->Data = crs.Registers[0];\n    ec->Control = crs.Registers[1];',
     '    ec->Data = crs.Registers[1];\n    ec->Control = crs.Registers[0];'),
    ('ECDT ignores control space check', EC_SOURCE,
     '    if (ecdt->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO &&\n'
     '        ecdt->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY) {',
     '    if (0) {'),
    ('ECDT short table check disabled', EC_SOURCE,
     '    if (tableInfo.Length < sizeof(ACPI_TABLE_ECDT) + 1) {',
     '    if (0) {'),
    ('EC float 0xFF drain guard removed', EC_SOURCE,
     '        if (ACPI_SUCCESS(status) && statusByte != 0xFFU &&\n'
     '            (statusByte & ACPI_EC_STATUS_SCI_EVT)) {',
     '        if (ACPI_SUCCESS(status) &&\n'
     '            (statusByte & ACPI_EC_STATUS_SCI_EVT)) {'),
    ('EC global lock skipped', EC_SOURCE,
     '    if (ec->LockMode == __AcpiEcLockGlobalLock) {\n'
     '        status = AcpiAcquireGlobalLock(ACPI_EC_GLOBAL_LOCK_TIMEOUT_MS, globalLockHandleOut);',
     '    if (0) {\n'
     '        status = AcpiAcquireGlobalLock(ACPI_EC_GLOBAL_LOCK_TIMEOUT_MS, globalLockHandleOut);'),
    ('EC query command wrong opcode', EC_SOURCE,
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_QUERY);',
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_READ);'),
    ('EC read command wrong opcode', EC_SOURCE,
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_READ);',
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_WRITE);'),
    ('EC write command wrong opcode', EC_SOURCE,
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_WRITE);',
     '    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_READ);'),
    ('battery percentage ignores zero full capacity', POWER_SOURCE,
     '        snapshot->LastFullCapacity == ACPI_POWER_VALUE_UNKNOWN ||\n'
     '        snapshot->LastFullCapacity == 0) {',
     '        snapshot->LastFullCapacity == ACPI_POWER_VALUE_UNKNOWN) {'),
    ('battery charge limiting bit masked off', POWER_SOURCE,
     '        (uint32_t)(elements[0].Integer.Value & 0x0FU) : 0U;',
     '        (uint32_t)(elements[0].Integer.Value & 0x07U) : 0U;'),
    ('battery BIF fallback disabled', POWER_SOURCE,
     '    status = AcpiEvaluateObject(battery->Handle, "_BIF", NULL, &buffer);',
     '    status = AE_NOT_FOUND;'),
    ('battery presence ignores STA bit 4', POWER_SOURCE,
     '    if (!(sta & ACPI_STA_BATTERY_PRESENT)) {',
     '    if (0) {'),
    ('AC adapter notify ignored', POWER_SOURCE,
     '            case __ACPI_NOTIFY_STATUS_CHANGE:\n'
     '            case __ACPI_NOTIFY_BUS_CHECK:\n'
     '            case __ACPI_NOTIFY_DEVICE_CHECK:\n'
     '                __EvaluateAcAdapter(&g_acAdapters[i]);',
     '            case __ACPI_NOTIFY_STATUS_CHANGE:\n'
     '            case __ACPI_NOTIFY_BUS_CHECK:\n'
     '            case __ACPI_NOTIFY_DEVICE_CHECK:\n'
     '                break;'),
    ('AC adapter rejects unexpected PSR disabled', POWER_SOURCE,
     '    } else if (psr == 1) {\n        adapter->Snapshot.State = AcpiAcOnline;\n    } else {',
     '    } else if (psr >= 1) {\n        adapter->Snapshot.State = AcpiAcOnline;\n    } else {'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-acpi-ec-') as temporary:
        archive = osl.compile_acpica(temporary)
        decls = Path(temporary) / 'ec_mem_decls.h'
        decls.write_text(
            '#include <acpi.h>\n'
            'extern ACPI_STATUS TestEcReadMemory(ACPI_PHYSICAL_ADDRESS, UINT64*, UINT32);\n'
            'extern ACPI_STATUS TestEcWriteMemory(ACPI_PHYSICAL_ADDRESS, UINT64, UINT32);\n'
            'extern ACPI_STATUS TestEcAcquireGlobalLock(UINT16, UINT32*);\n'
            'extern ACPI_STATUS TestEcReleaseGlobalLock(UINT32);\n'
        )
        binary = build(temporary, archive)
        run_scenarios(binary, temporary)
        print('ACPI EC, battery, and AC adapter tests: PASS', flush=True)

        if args.mutation_check:
            for name, path, before, after in MUTATIONS:
                original = (ROOT / path).read_text()
                assert original.count(before) == 1, f'mutation text not unique: {name}'
                mutant_binary = build(temporary, archive, {path: original.replace(before, after)})
                try:
                    run_scenarios(mutant_binary, temporary)
                except AssertionError:
                    print('Rejected mutation:', name, flush=True)
                else:
                    raise AssertionError(f'mutation not caught: {name}')
            print(f'{len(MUTATIONS)} mutations rejected', flush=True)


if __name__ == '__main__':
    main()
