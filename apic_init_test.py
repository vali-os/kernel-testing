"""Exercise production APIC initialization with checked hardware-register mocks.

apic_init_test.c checks the setup of a local APIC, on the boot CPU and on a
secondary CPU, and which NMI entries of the MADT count for a core. apic_boot_test.c
runs ApicInitialize on machines without, with one and with two I/O APICs, and
creates their line controllers. It also runs
ArchInterruptInitialize, which must create them after ApicInitialize and before
the message controller. The lines that get a penalty are checked against the
production interrupt table. The output for the machines is every hardware access in
order, and it must equal apic_boot_access.txt. The log was
recorded on 2026-12-26 from the kernel sources before the I/O APICs got records of
their own (ioapic.c), with the same model (apic_boot_model.inc). It shows that the
change moved no hardware access. A change that has to alter the accesses replaces
the log with the output of apic_boot_test.c, after a review of the difference. That
was done twice: for the ID of the boot CPU, the EOIs sent before the I/O APICs are
mapped and the lines that get a penalty, and for the entries of the firmware. An SMI
entry no longer blocks its line, and the pin of the 8259 is masked and cleared.

The runner also checks that one function reads the ID register of the local APIC.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
APIC = 'kernel/arch/x86/interrupts/apic/'
BOOT_SOURCES = {
    'APIC_INIT_SOURCE': APIC + 'apicinit.c',
    'APIC_HELPERS_SOURCE': APIC + 'apichelpers.c',
    'IOAPIC_SOURCE': APIC + 'ioapic.c',
    'LINES_SOURCE': 'kernel/arch/x86/interrupts/lines.c',
    'INIT_SOURCE': 'kernel/arch/x86/interrupts/init.c',
}
# The helper that gives the table index of a line. A mutant of this header is found
# before the original.
LINE_HEADER = ROOT / x86_modules.source('interrupt-lock', 'interrupt_lines.h')
ACCESS_LOG = ROOT / 'testing/apic_boot_access.txt'

# Each mutation breaks one rule of the I/O APIC setup and must make the boot test
# or the comparison with the log fail: (source macro, text, replacement, reason).
BOOT_MUTATIONS = [
    ('INIT_SOURCE', '    X86InterruptCreateLineControllers();\n', '', 'the boot creates no line controllers'),
    ('INIT_SOURCE', '        status = ApicInitialize();\n', '        X86InterruptCreateLineControllers();\n        status = ApicInitialize();\n',
     'the line controllers are created before ApicInitialize'),
    ('INIT_SOURCE', '    X86InterruptCreateLineControllers();\n\n    status = X86InterruptRegisterMessageController();\n',
     '    status = X86InterruptRegisterMessageController();\n    X86InterruptCreateLineControllers();\n',
     'the line controllers are created after the message controller'),
    ('LINES_SOURCE', '    if (ioApic == NULL) {\n        status', '    if (ioApic == NULL || ioApic->Registers == 0) {\n        status',
     'the PIC gets the lines when an I/O APIC is not mapped'),
    ('LINES_SOURCE', '    if (ioApic == NULL) {\n        status', '    if (0) {\n        status', 'the PIC never gets the lines'),
    ('LINES_SOURCE', '            0,\n            NUM_ISA_INTERRUPTS,', '            0,\n            NUM_ISA_INTERRUPTS + 1,',
     'the PIC controller has a line 16'),
    ('LINES_SOURCE', '            ioApic->PinCount,\n', '            24,\n', 'the controller has 24 lines whatever the hardware says'),
    ('LINES_SOURCE', '            ioApic->GsiBase,\n            ioApic->PinCount', '            0,\n            ioApic->PinCount',
     'the controller starts at line 0'),
    ('LINES_SOURCE', '        if (ioApic->Registers == 0) {', '        if (0) {', 'an unmapped I/O APIC gets a controller'),
    ('LINES_SOURCE', '            &g_ioApicOperations,\n            ioApic\n', '            &g_ioApicOperations,\n            ApicGetNextIoApic(NULL)\n',
     'every controller uses the first I/O APIC'),
    ('APIC_INIT_SOURCE', '    ioApic->PinCount = (int)(ioEntryCount + 1);', '    ioApic->PinCount = (int)ioEntryCount;',
     'the last pin is not counted'),
    ('APIC_INIT_SOURCE', '    remappedAddress += (originalAddress & 0xFFF);\n', '', 'the offset of the registers in the page is lost'),
    ('APIC_INIT_SOURCE', 'for (i = ioApic->GsiBase, j = 0;', 'for (i = 0, j = 0;', 'the EOI and the penalty use the pin as the line'),
    ('APIC_INIT_SOURCE', '            ioApic = ApicGetNextIoApic(ioApic);\n', '            ioApic = NULL;\n', 'the second I/O APIC is not set up'),
    ('APIC_INIT_SOURCE', '        g_interruptMode = InterruptMode_PIC;\n', '', 'the mode stays APIC without an I/O APIC'),
    ('APIC_INIT_SOURCE', '    ioApic->Registers = remappedAddress;\n    ioApic->PinCount = (int)(ioEntryCount + 1);\n',
     '    ioApic->Registers = remappedAddress;\n', 'the record has no pins when the EOI needs them'),
    ('APIC_INIT_SOURCE', '    bspApicId = ApicGetLocalId();', '    bspApicId = ApicReadLocal(APIC_PROCESSOR_ID);',
     'the ID of the boot CPU is not shifted'),
    ('APIC_HELPERS_SOURCE', '    if (!ApicIsX2Apic()) {', '    if (1) {', 'an x2APIC ID is shifted'),
    ('APIC_HELPERS_SOURCE', '        value = (value >> 24) & 0xFF;\n', '', 'an xAPIC ID is not shifted'),
    ('APIC_INIT_SOURCE', '                ApicSendEoi(APIC_NO_GSI);\n', '                ApicSendEoi(0);\n',
     'an EOI looks for an I/O APIC before one is mapped'),
    ('APIC_INIT_SOURCE', '__PenalizeLine(ioApic, ioApic->GsiBase + i);', '__PenalizeLine(ioApic, i);',
     'the pin of the 8259 gets the penalty'),
    ('APIC_INIT_SOURCE', '    oserr = InterruptIncreasePenalty(index);', '    oserr = InterruptIncreasePenalty(line);',
     'the penalty of a firmware line goes to the bare line'),
    ('APIC_INIT_SOURCE', 'int     index = X86InterruptLineToTableIndex(line);', 'int     index = INTERRUPT_PHYSICAL_BASE + line;',
     'the penalty of a line without a table index goes to a software interrupt'),
    ('APIC_INIT_SOURCE', '        WARNING("__PenalizeLine: line %d of I/O APIC %u has no table index, its penalty is skipped",\n                line, ioApic->Id);\n',
     '', 'a skipped penalty is not logged'),
    ('APIC_INIT_SOURCE', '        if (ApicIsSmiEntry(Entry)) {\n', '        if (Entry & APIC_DELIVERY_MODE(APIC_MODE_SMI)) {\n',
     'one bit of the delivery mode makes an SMI entry'),
    ('APIC_INIT_SOURCE', '        if (ApicIsSmiEntry(Entry)) {\n            continue;\n', '        if (0) {\n            continue;\n',
     'an SMI entry is masked and cleared'),
    ('APIC_INIT_SOURCE', '        if (ApicIsSmiEntry(Entry)) {\n', '        if (ApicIsSmiEntry(Entry) && !(Entry & APIC_MASKED)) {\n',
     'a masked SMI entry is cleared'),
    ('APIC_INIT_SOURCE', '        if (ApicIsSmiEntry(Entry)) {\n', '        if (ApicIsSmiEntry(Entry) && (Entry & APIC_MASKED)) {\n',
     'an unmasked SMI entry is cleared'),
    ('APIC_INIT_SOURCE', '        if (ApicIsSmiEntry(Entry)) {\n',
     '        if (ApicIsSmiEntry(Entry)) {\n            __PenalizeLine(ioApic, i);\n', 'the line of an SMI entry is blocked'),
    ('APIC_INIT_SOURCE', '        if ((Entry & (APIC_MASKED | APIC_EXTINT_ROUTE)) == APIC_EXTINT_ROUTE) {',
     '        if ((Entry & APIC_EXTINT_ROUTE) == APIC_EXTINT_ROUTE) {', 'the line of a masked ExtINT entry is blocked'),
    ('APIC_INIT_SOURCE', '        if ((Entry & (APIC_MASKED | APIC_EXTINT_ROUTE)) == APIC_EXTINT_ROUTE) {', '        if (0) {',
     'the line of the 8259 is not blocked'),
    ('APIC_INIT_SOURCE', '        __LogFirmwareEntry(ioApic, j, Entry, legacyPin);\n', '', 'the entries of the firmware are not logged'),
    ('APIC_INIT_SOURCE', '    if ((entry & APIC_MASKED) && (entry', '    if ((entry', 'an unmasked entry is not logged'),
    ('APIC_INIT_SOURCE', ' && (entry & APIC_DELIVERY_MODE_MASK) == APIC_DELIVERY_MODE(APIC_MODE_FIXED)) {', ') {',
     'a masked entry with another delivery mode is not logged'),
    ('APIC_INIT_SOURCE', '            legacyPin = i;\n', '', 'the log does not name the pin of the 8259'),
    ('APIC_INIT_SOURCE', 'ioApic->Id, pin, ioApic->GsiBase + pin, (unsigned', 'ioApic->Id, pin, pin, (unsigned',
     'the log names the pin as the GSI'),
    ('APIC_INIT_SOURCE', '    if (oserr != OS_EOK) {\n        ERROR("__PenalizeLine', '    if (0) {\n        ERROR("__PenalizeLine',
     'a failed penalty is not logged'),
    ('APIC_HELPERS_SOURCE', 'ApicClearIoEntryRemoteIrr(ioApic->Registers, Gsi - ioApic->GsiBase);',
     'ApicClearIoEntryRemoteIrr(ioApic->Registers, Gsi);', 'the EOI uses the line as the pin'),
    ('APIC_HELPERS_SOURCE', '            __ReportUnmappedIoApics(Gsi);\n', '', 'an EOI without an I/O APIC is not explained'),
    ('IOAPIC_SOURCE', '    for (link = &g_ioApics; *link != NULL; link = &(*link)->Link) { }\n    *link = ioApic;',
     '    link = &g_ioApics;\n    ioApic->Link = *link;\n    *link = ioApic;', 'the I/O APICs are set up in another order'),
    ('IOAPIC_SOURCE', '    if (gsiBase > INT_MAX - (__IOAPIC_MAX_PINS - 1)) {', '    if (0) {', 'a GSI base without room for the pins accepted'),
    ('IOAPIC_SOURCE', 'gsi - ioApic->GsiBase < ioApic->PinCount', 'gsi - ioApic->GsiBase <= ioApic->PinCount',
     'a line after the last pin has an I/O APIC'),
    ('IOAPIC_SOURCE', 'gsi >= ioApic->GsiBase && ', '', 'a line before the first pin has an I/O APIC'),
]

# Mutations of the lookup of the NMI entries in the MADT (__GetSystemLvtByAcpi):
# (name, text, replacement).
NMI_MUTATIONS = [
    ('nmi-compared-with-apic-id', '    oserr = __GetAcpiProcessorId(madt, apicId, &processorId);\n',
     '    processorId = (uint8_t)apicId;\n    oserr = OS_EOK;\n'),
    ('apic-id-used-without-an-entry', '    if (oserr != OS_EOK) {\n        TRACE("__GetSystemLvtByAcpi',
     '    if (oserr != OS_EOK) {\n        processorId = (uint8_t)apicId;\n        TRACE("__GetSystemLvtByAcpi'),
    ('processor-0-used-without-an-entry', 'processorId = __MADT_ALL_PROCESSORS;', 'processorId = 0;'),
    ('first-local-apic-entry-used', ' && localApic->Id == apicId) {', ') {'),
    ('entry-found-by-processor-id', 'localApic->Id == apicId', 'localApic->ProcessorId == apicId'),
    ('disabled-local-apic-entry-used', '(localApic->LapicFlags & ACPI_MADT_ENABLED) && ', ''),
    ('nmi-for-all-processors-ignored', 'nmi->ProcessorId != __MADT_ALL_PROCESSORS && ', ''),
    ('nmi-of-any-processor-used', ' && nmi->ProcessorId != processorId) {', ' && 0) {'),
    ('nmi-of-any-lint-used', '                if (nmi->Lint == lvt) {', '                if (1) {'),
    ('short-local-apic-entry-read', ' || entry->Length < sizeof(ACPI_MADT_LOCAL_APIC)) {', ') {'),
    ('short-nmi-entry-read', '                if (entry->Length < sizeof(ACPI_MADT_LOCAL_APIC_NMI)) {',
     '                if (0) {'),
    ('entry-after-the-table-read', ' || entry->Length > end - address) {', ') {'),
    ('entry-shorter-than-its-header-read', '    if (entry->Length < sizeof(ACPI_SUBTABLE_HEADER) || ', '    if ('),
]

# Mutations of the helper in the header: (text, replacement, reason).
LINE_BOUNDS = '    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {'
LINE_MUTATIONS = [
    (LINE_BOUNDS, '    if (0) {', 'the helper has no bounds check'),
    (LINE_BOUNDS, LINE_BOUNDS.replace('line >=', 'line >'), 'the helper accepts line 96'),
    (LINE_BOUNDS, LINE_BOUNDS.replace('BASE)', 'BASE - 1)'), 'the helper refuses line 95'),
    (LINE_BOUNDS, LINE_BOUNDS.replace('line < 0', 'line <= 0'), 'the helper refuses line 0'),
    ('    return INTERRUPT_PHYSICAL_BASE + line;', '    return INTERRUPT_PHYSICAL_BASE + line + 1;', 'the helper gives the next index'),
]


def boot_failure(flags, directory, sources):
    """Returns the first failure of the boot test, or None. A build error is no test failure."""
    failure = refusals_failure(flags, directory, sources)
    if failure is not None:
        return failure
    result = subprocess.run([str(Path(directory) / 'apic-boot')], capture_output=True, text=True, timeout=10)
    if result.returncode != 0:
        return 'machines: ' + (result.stdout + result.stderr).strip().splitlines()[-1]
    accesses = result.stdout.splitlines()
    expected = ACCESS_LOG.read_text().splitlines()
    for number, (access, wanted) in enumerate(zip(accesses, expected), 1):
        if access != wanted:
            return f'access {number} is {access!r}, not {wanted!r}'
    if len(accesses) != len(expected):
        return f'{len(accesses)} accesses, not {len(expected)}'
    return None


def refusals_failure(flags, directory, sources):
    """Builds the boot test and returns the first failure of the checks without the log, or None."""
    binary = Path(directory) / 'apic-boot'
    subprocess.run(flags + [f'-D{macro}="{Path(path).as_posix()}"' for macro, path in sources.items()]
                   + [str(ROOT / 'testing/apic_boot_test.c'), '-o', str(binary)], check=True)
    result = subprocess.run([str(binary), 'refusals'], capture_output=True, text=True, timeout=10)
    if result.returncode != 0:
        return 'refusals: ' + (result.stdout + result.stderr).strip().splitlines()[-1]
    return None


def id_readers(read):
    """The x86 kernel files that read the ID register. read gives the text of a file."""
    return [source.relative_to(ROOT).as_posix() for source in sorted((ROOT / 'kernel/arch/x86').rglob('*.c'))
            if 'ApicReadLocal(APIC_PROCESSOR_ID)' in read(source)]


def check_id_readers(mutation_check):
    if id_readers(Path.read_text) != [APIC + 'apichelpers.c']:
        raise SystemExit(f'the APIC ID register is read in {id_readers(Path.read_text)}')
    if not mutation_check:
        return
    api = ROOT / x86_modules.source('interrupts', 'api.c')
    original = api.read_text()
    assert original.count('ApicGetLocalId()') == 1
    mutant = original.replace('ApicGetLocalId()', 'ApicReadLocal(APIC_PROCESSOR_ID)')
    if len(id_readers(lambda source: mutant if source == api else source.read_text())) == 1:
        raise SystemExit('mutation not caught: api.c reads the ID register itself')
    print('Rejected mutation: api.c reads the ID register itself')


def check_boot(flags, directory, mutation_check):
    sources = {macro: ROOT / path for macro, path in BOOT_SOURCES.items()}
    failure = boot_failure(flags, directory, sources)
    if failure is not None:
        raise SystemExit('APIC boot test failed: ' + failure)
    print('APIC boot: hardware accesses as recorded, controllers of 0, 1 and 2 I/O APICs, refusals, boot order passed')
    if not mutation_check:
        return
    for macro, before, after, reason in BOOT_MUTATIONS:
        original = sources[macro].read_text()
        assert original.count(before) == 1, reason
        # The headers next to the original are on the include path.
        mutant = Path(directory) / ('boot-' + sources[macro].name)
        mutant.write_text(original.replace(before, after))
        failure = boot_failure(flags, directory, {**sources, macro: mutant})
        if failure is None:
            raise SystemExit('mutation not caught: ' + reason)
        print(f'Rejected mutation: {reason} ({failure})')


def check_line_mutations(flags, directory):
    sources = {macro: ROOT / path for macro, path in BOOT_SOURCES.items()}
    include = Path(directory) / 'line-header'
    mutant = include / 'x86/interrupt_lines.h'
    mutant.parent.mkdir(parents=True)
    original = LINE_HEADER.read_text()
    for before, after, reason in LINE_MUTATIONS:
        assert original.count(before) == 1, reason
        mutant.write_text(original.replace(before, after))
        failure = boot_failure([flags[0], '-I', str(include)] + flags[1:], directory, sources)
        if failure is None:
            raise SystemExit('mutation not caught: ' + reason)
        print(f'Rejected mutation: {reason} ({failure})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions",
             "-DMOLLENOS", "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=",
             "-DKERNELABI=", "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t",
             "-DNDEBUG", "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections",
             "-Wl,--gc-sections", "-fsanitize=undefined", "-fno-sanitize-recover=all"]
    flags += x86_modules.include_flags('cpu', 'firmware-mp', 'interrupts', 'interrupt-lock', 'apic', 'pic', private=('apic',))
    for include in ("kernel/include",
                    "kernel/interrupts/core/include", "kernel/interrupts/controller/include",
                    "kernel/interrupts/resources/include", "kernel/interrupts/bus_handler/include",
                    "boot/include", "librt/libc/include",
                    "librt/libos/include", "librt/libddk/system/include", "librt/libds/include",
                    "librt/libgracht/include", "librt/libacpi/source/include"):
        flags += ["-I", str(ROOT / include)]
    with tempfile.TemporaryDirectory(prefix="vali-apic-init-") as directory:
        binary = Path(directory) / "apic-init"
        subprocess.run(flags + [str(ROOT / "testing/apic_init_test.c"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=10)
        check_id_readers(args.mutation_check)
        check_boot(flags, directory, args.mutation_check)
        if args.mutation_check:
            check_line_mutations(flags, directory)
            original = (ROOT / "kernel/arch/x86/interrupts/apic/apicinit.c").read_text()
            writes = "    if (!ApicIsX2Apic()) {"
            enable = "        (void)ApicEnableX2Apic();"
            assert original.count(writes) == 1
            assert original.count(enable) == 1
            mutations = {
                "x2apic-logical-destination": original.replace(writes, "    if (1) {"),
                "secondary-mode-enable": original.replace(enable, "        // Missing per-CPU enable."),
            }
            for name, before, after in NMI_MUTATIONS:
                assert original.count(before) == 1, name
                mutations[name] = original.replace(before, after)
            for name, source in mutations.items():
                mutant = Path(directory) / (name + ".c")
                mutant.write_text(source)
                subprocess.run(flags + [f'-DAPIC_INIT_SOURCE="{mutant.as_posix()}"',
                                        str(ROOT / "testing/apic_init_test.c"), "-o", str(binary)],
                               check=True)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
                if result.returncode == 0 or "APIC initialization check failed" not in result.stdout:
                    raise RuntimeError(f"Mutation was not rejected by a register check: {name}")
                print(f"{name}: mutation rejected")


if __name__ == "__main__":
    main()
