"""Check the power system call on a POSIX host with ASan and UBSan: the shared
kernel code in kernel/api/power.c, the generic AArch64 PSCI hook in
kernel/arch/aarch64/common/power-psci.c with the PSCI call it shares
(psci-power.h), the Raspberry Pi hook in kernel/arch/aarch64/rpi/power.c and
the x86 hook in kernel/arch/x86/power/power.c. The Raspberry Pi build
links the real device tree code and reads the bundled Raspberry Pi trees and
small trees that this runner builds.

Set CC to the compiler. --mutation-check builds changed copies of the sources
and fails if the test does not catch each change.
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

POWER_SOURCE = ROOT / 'kernel/api/power.c'
PSCI_SOURCE = Path(arm64_modules.source('board-generic', 'power.c', absolute=True))
PSCI_HEADER = Path(arm64_modules.source('psci', 'psci.h', absolute=True))
RPI_SOURCE = Path(arm64_modules.source('board-rpi', 'power.c', absolute=True))
X86_SOURCE = ROOT / 'kernel/arch/x86/power/power.c'

# The builds: a name, the define that selects the hook, more defines, the
# hook's source, the test file that builds it as its own translation unit,
# and more sources to link.
RPI_EXTRA_SOURCES = ('kernel/firmware/devicetree/tree.c', 'kernel/firmware/devicetree/resources.c', 'librt/libfdt/parser.c')
BUILDS = (('psci', 'POWER_HOOK_PSCI', (), PSCI_SOURCE, 'testing/system_power_psci.c', ()),
          ('x86', 'POWER_HOOK_X86', (), X86_SOURCE, 'testing/system_power_x86.c', ()),
          ('rpi', 'POWER_HOOK_RPI', (), RPI_SOURCE, 'testing/system_power_rpi.c', RPI_EXTRA_SOURCES))

# Each mutation puts a plausible mistake into one source and must make the
# test fail: (source, define that names it, text, replacement, reason).
MUTATIONS = (
    (POWER_SOURCE, 'POWER_SOURCE',
     '    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {\n        return OS_EINVALPARAMS;\n    }\n\n'
     '    // CapabilityVerify',
     '    // CapabilityVerify',
     'an unknown kind is not refused'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    oserr = CapabilityVerify(CAPABILITY_POWER_CONTROL);\n    if (oserr != OS_EOK) {',
     '    oserr = CapabilityVerify(CAPABILITY_POWER_CONTROL);\n    if (false) {',
     'a caller without the capability gets through'),
    (POWER_SOURCE, 'POWER_SOURCE',
     'CapabilityVerify(CAPABILITY_POWER_CONTROL)', 'CapabilityVerify(CAPABILITY_BOOT_VIDEO)',
     'the call checks another capability'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    halting = ProcessorHaltOthers();\n', '    halting = 3;\n',
     'the other cores are not halted'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    oserr = ProcessorWaitForOthersHalted(__HALT_WAIT_MS);\n', '    oserr = OS_EOK;\n',
     'the call does not wait for the other cores'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    LogEnterPanicMode();\n', '',
     'the log can still wait for a halted core during the platform step'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    DMAIOMMUBootUnitsStop();\n', '',
     'the IOMMU units are left translating'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    DMAIOMMUBootUnitsStop();\n\n    oserr = ArchPlatformPower(kind);\n',
     '    oserr = ArchPlatformPower(kind);\n    DMAIOMMUBootUnitsStop();\n',
     'the IOMMU units are turned off after the platform step'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    halting = ProcessorHaltOthers();\n',
     '    DMAIOMMUBootUnitsStop();\n    halting = ProcessorHaltOthers();\n',
     'the IOMMU units are turned off while the other cores run'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    DMAIOMMUBootUnitsStop();\n',
     '    if (kind == OSSYSTEMPOWER_REBOOT) {\n        DMAIOMMUBootUnitsStop();\n    }\n',
     'the IOMMU units are left translating at a power-off'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    DMAIOMMUBootUnitsStop();\n',
     '    if (kind == OSSYSTEMPOWER_OFF) {\n        DMAIOMMUBootUnitsStop();\n    }\n',
     'the IOMMU units are left translating at a reboot'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    for (;;) {\n        ArchProcessorHalt();\n    }\n}',
     '    return oserr;\n}',
     'a failed platform step returns to the caller instead of halting'),
    (PSCI_HEADER, 'HOOK_SOURCE',
     '            function = ARM64_PSCI_SYSTEM_OFF;', '            function = ARM64_PSCI_SYSTEM_RESET;',
     'a power-off resets the machine'),
    (PSCI_HEADER, 'HOOK_SOURCE',
     '            function = ARM64_PSCI_SYSTEM_RESET;', '            function = ARM64_PSCI_SYSTEM_OFF;',
     'a reboot turns the machine off'),
    (PSCI_HEADER, 'HOOK_SOURCE',
     '    status = Arm64PsciCall(function, 0, 0, 0);', '    status = Arm64PsciCall(function, kind, 0, 0);',
     'PSCI gets an argument the call does not take'),
    (PSCI_HEADER, 'HOOK_SOURCE',
     '    if (!Arm64PsciAvailable()) {\n        ERROR', '    if (0) {\n        ERROR',
     'PSCI is called without a call method'),
    (PSCI_HEADER, 'HOOK_SOURCE',
     '    ArchIrqStateDisable();\n    status = Arm64PsciCall', '    status = Arm64PsciCall',
     'PSCI is called with interrupts enabled'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '#define __PM_PASSWORD              0x5a000000U', '#define __PM_PASSWORD              0x5a000001U',
     'the watchdog writes go without the password'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '#define __PM_RSTC_WRCFG_FULL_RESET 0x00000020U', '#define __PM_RSTC_WRCFG_FULL_RESET 0x00000030U',
     'the watchdog is set to another reset'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    control &= __PM_RSTC_WRCFG_CLR;\n', '',
     'the old reset configuration is kept'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    control = __PmRead(__PM_RSTC);\n', '    control = 0;\n',
     'the other bits of PM_RSTC are not kept'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    __PmWrite(__PM_WDOG, __PM_PASSWORD | __PM_WDOG_RESET_TICKS);\n', '',
     'the watchdog is never started'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '#define __PM_WDOG_RESET_TICKS      10U', '#define __PM_WDOG_RESET_TICKS      0xfffffU',
     'the watchdog runs for its longest time'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    ArchIrqStateDisable();\n    __PmWrite', '    __PmWrite',
     'the watchdog is set with interrupts enabled'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    if (length < __PM_LENGTH) {', '    if (0) {',
     'a range too short for PM_WDOG is used'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    oserr = DeviceTreeReadRegister(node, 0, &address, &length);',
     '    oserr = DeviceTreeReadRegisterRaw(node, 0, &address, &length);',
     'the bus address is used without the translation of the bus ranges'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '        if (!DeviceTreeIsEnabled(node)) {', '        if (0) {',
     'a disabled block is used'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    "brcm,bcm2835-pm",\n', '',
     'the compatible of newer BCM2835 trees is not found'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    g_pmRegisters = registers;\n', '',
     'the mapped block is not kept'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '#define __PM_RSTS_RASPBERRYPI_HALT 0x555U', '#define __PM_RSTS_RASPBERRYPI_HALT 0x03fU',
     'partition 63 is written without spreading its bits'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    status |= __PM_PASSWORD | __PM_RSTS_RASPBERRYPI_HALT;',
     '    status = __PM_PASSWORD | __PM_RSTS_RASPBERRYPI_HALT;',
     'the other bits of PM_RSTS are not kept'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    status |= __PM_PASSWORD | __PM_RSTS_RASPBERRYPI_HALT;',
     '    status |= __PM_RSTS_RASPBERRYPI_HALT;',
     'the partition is written without the password'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    __PmWrite(__PM_RSTS, status);\n    DEBUG(', '    DEBUG(',
     'the power-off resets without the halt partition'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    __PmWrite(__PM_RSTS, status);\n    DEBUG("ArchPlatformPower: PM_RSTS is 0x%x, the firmware halts after the watchdog reset "\n'
     '          "and the board stays off until its power is cycled", status);\n    return __WatchdogReset();',
     '    (void)__WatchdogReset();\n    __PmWrite(__PM_RSTS, status);\n'
     '    DEBUG("ArchPlatformPower: PM_RSTS is 0x%x, the firmware halts after the watchdog reset "\n'
     '          "and the board stays off until its power is cycled", status);\n    return OS_ETIMEOUT;',
     'the halt partition is written after the reset'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    g_pmUse = powerController ? __PmResetAndHalt : __PmResetOnly;', '    g_pmUse = __PmResetAndHalt;',
     'a block that is not the power controller turns the machine off'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '            return __WatchdogHalt();\n', '',
     'the power-off never uses the firmware halt'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    if (Arm64PsciAvailable()) {', '    if (0) {',
     'PSCI is not used when the tree describes it'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '        if (kind == OSSYSTEMPOWER_OFF || g_pmRegisters == 0) {', '        if (g_pmRegisters == 0) {',
     'a failed PSCI power-off resets the machine'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '        WARNING("ArchPlatformPower: the PSCI reset returned (%u), trying the watchdog", oserr);\n'
     '        return __WatchdogReset();',
     '        return oserr;',
     'a failed PSCI reset does not try the watchdog'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    if (kind == OSSYSTEMPOWER_OFF) {\n        if (g_pmRegisters != 0',
     '    if (0) {\n        if (g_pmRegisters != 0',
     'a power-off without PSCI resets the machine'),
    (RPI_SOURCE, 'HOOK_SOURCE',
     '    if (g_pmRegisters == 0) {\n        ERROR("ArchPlatformPower: no power management block',
     '    if (0) {\n        ERROR("ArchPlatformPower: no power management block',
     'a reset without a block writes to no registers'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '        oserr = AcpiResetRegisterWrite();', '        oserr = OS_ENOENT;',
     'the ACPI reset register is never tried'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '        } else if (oserr != OS_EOK) {\n            WARNING("ArchPlatformPower: the ACPI reset failed',
     '        } else if (0) {\n            WARNING("ArchPlatformPower: the ACPI reset failed',
     'a failed ACPI reset is taken as written'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    oserr = AcpiSleepValuesGet(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB);\n    if (oserr != OS_EOK) {',
     '    oserr = AcpiSleepValuesGet(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB);\n    if (0) {',
     'S5 is entered without the S5 values'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    ArchIrqStateDisable();\n    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);',
     '    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);',
     'the sleep registers are written with interrupts enabled'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    ArchIrqStateDisable();\n    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);',
     '    ArchIrqStateDisable();\n    { extern void __wbinvd(void); __wbinvd(); }\n    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);',
     'the caches are written back at S5, which ACPICA does not do'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);\n    if (oserr != OS_EOK) {',
     '    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);\n    if (0) {',
     'a failed sleep register write is taken as written'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    oserr = __ResetThroughControlRegister();\n', '    oserr = OS_EUNKNOWN;\n',
     'port 0xCF9 is never tried'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '__RESET_CONTROL_PORT, 1, __RESET_CONTROL_HARD | __RESET_CONTROL_START);',
     '__RESET_CONTROL_PORT, 1, __RESET_CONTROL_START);',
     'port 0xCF9 starts a soft reset'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    for (size_t i = 0; i < __PORT_READS_PER_WAIT && (status & __KBC_STATUS_INPUT_FULL); i++) {',
     '    for (size_t i = 0; i < 0 && (status & __KBC_STATUS_INPUT_FULL); i++) {',
     'the reset is written while the keyboard controller is busy'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '#define __KBC_PULSE_RESET        0xFE', '#define __KBC_PULSE_RESET        0xFF',
     'the keyboard controller gets another command'),
)


def fixture(mode):
    """A small tree with a power management block on a bus whose ranges move
    bus address 0x100000 to CPU address 0x20100000. mode: 'pm' (compatible
    "brcm,bcm2835-pm"), 'disabled' (the block is disabled), 'missing' (no
    block), 'short' (a 0x20 byte range, too short for PM_WDOG) and
    'no-ranges' (the bus has no ranges, so the address cannot be
    translated) and 'bad-controller' (a "system-power-controller" property
    that carries data, which a flag must not). No tree has a well-formed
    "system-power-controller", so these blocks are only used for a reset."""
    strings = bytearray()
    data = bytearray()

    def cells(*values):
        return struct.pack('>' + 'I' * len(values), *values)

    def begin(name):
        data.extend(cells(1) + name.encode() + b'\0')
        data.extend(bytes(-len(data) % 4))

    def end():
        data.extend(cells(2))

    def prop(name, value):
        data.extend(cells(3, len(value), len(strings)) + value)
        data.extend(bytes(-len(data) % 4))
        strings.extend(name.encode() + b'\0')

    begin('')
    prop('#address-cells', cells(1))
    prop('#size-cells', cells(1))
    begin('soc')
    prop('compatible', b'simple-bus\0')
    prop('#address-cells', cells(1))
    prop('#size-cells', cells(1))
    if mode != 'no-ranges':
        prop('ranges', cells(0, 0x20000000, 0x1000000))
    if mode != 'missing':
        begin('watchdog@100000')
        prop('compatible', b'brcm,bcm2835-pm\0')
        prop('reg', cells(0x100000, 0x20 if mode == 'short' else 0x114))
        if mode == 'disabled':
            prop('status', b'disabled\0')
        if mode == 'bad-controller':
            prop('system-power-controller', cells(1))
        end()
    end()
    end()
    data.extend(cells(9))

    header_size = 40
    reserve = bytes(16)
    structure_offset = header_size + len(reserve)
    strings_offset = structure_offset + len(data)
    total = strings_offset + len(strings)
    header = struct.pack('>IIIIIIIIII', 0xd00dfeed, total, structure_offset, strings_offset, header_size,
                         17, 16, 0, len(strings), len(data))
    return header + reserve + data + strings


def compile_command(binary, define, defines, hook_test, extra_sources=(), fixtures=None):
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
               '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_SUPPORT', '-DKERNELAPI=',
               '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t', f'-D{define}',
               *[f'-D{extra}' for extra in defines],
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-Wno-unused-function', '-Wno-sign-compare', '-Wno-macro-redefined',
               '-Wno-unknown-warning-option', '-g', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-fuse-ld=lld']
    for include in ('kernel/include', 'kernel/components', 'boot/include',
                    'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
                    'librt/libds/include', 'librt/libfdt/include', 'librt/libacpi/source/include'):
        command += ['-I', str(ROOT / include)]
    command += arm64_modules.include_flags()
    if fixtures is not None:
        command += [f'-DRPI_FIRMWARE_DIR="{ROOT / "boot/rpi/firmware"}"', f'-DRPI_FIXTURE_DIR="{fixtures}"']
    command += [str(ROOT / 'testing/system_power_test.c'), str(ROOT / hook_test)]
    command += [str(ROOT / source) for source in extra_sources]
    return command + ['-o', str(binary)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-system-power-') as directory:
        output = Path(directory)
        fixtures = output / 'trees'
        fixtures.mkdir()
        for mode in ('pm', 'disabled', 'missing', 'short', 'no-ranges', 'bad-controller'):
            (fixtures / f'{mode}.dtb').write_bytes(fixture(mode))
        commands = {}
        for name, define, defines, source, hook_test, extra_sources in BUILDS:
            binary = output / name
            trees = fixtures if define == 'POWER_HOOK_RPI' else None
            command = compile_command(binary, define, defines, hook_test, extra_sources, trees)
            commands.setdefault(source, []).append((command, binary))
            subprocess.run(command, check=True)
            subprocess.run([str(binary)], check=True)
        if not args.mutation_check:
            return
        for source, macro, before, after, reason in MUTATIONS:
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / ('mutant-' + source.name)
            # The copy is outside the source tree, so a local include must
            # name the header's full path.
            for header in ('private.h', 'power.h'):
                text = text.replace(f'#include "{header}"', f'#include "{(source.parent / header).resolve()}"')
            mutant.write_text(text.replace(before, after))
            extra_flags = []
            if source == PSCI_HEADER:
                mutant_inc = output / 'mutant-inc'
                arm64_dir = mutant_inc / 'arm64'
                arm64_dir.mkdir(parents=True, exist_ok=True)
                (arm64_dir / 'psci.h').write_text(text.replace(before, after))
                extra_flags = ['-I', str(mutant_inc)]
                mutant = PSCI_SOURCE
            # The shared code is tested by every build, and each build must
            # catch the change. A hook is tested by its own builds.
            # The PSCI header is used by the generic hook and the Raspberry Pi hook.
            if source == POWER_SOURCE:
                builds = [build for group in commands.values() for build in group]
            elif source == PSCI_HEADER:
                builds = commands[PSCI_SOURCE]
            else:
                builds = commands[source]
            caught = 0
            for command, binary in builds:
                compiled = subprocess.run([command[0], *extra_flags, *command[1:], f'-D{macro}="{mutant}"'], capture_output=True)
                if compiled.returncode != 0:
                    raise RuntimeError('mutation does not build: ' + reason + '\n' + compiled.stderr.decode())
                result = subprocess.run([str(binary)], capture_output=True, timeout=60)
                if result.returncode != 0:
                    caught += 1
                elif source == POWER_SOURCE:
                    raise RuntimeError('Undetected regression: ' + reason)
            if caught == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)


if __name__ == '__main__':
    main()
