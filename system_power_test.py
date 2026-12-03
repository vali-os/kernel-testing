"""Check the power system call on a POSIX host with ASan and UBSan: the shared
kernel code in kernel/api/power.c, the generic AArch64 PSCI hook in
kernel/arch/aarch64/common/power-psci.c and the x86 hook in
kernel/arch/x86/components/power.c.

Set CC to the compiler. --mutation-check builds changed copies of the sources
and fails if the test does not catch each change.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
POWER_SOURCE = ROOT / 'kernel/api/power.c'
PSCI_SOURCE = ROOT / 'kernel/arch/aarch64/common/power-psci.c'
X86_SOURCE = ROOT / 'kernel/arch/x86/components/power.c'

# The two builds: the define that selects the hook, the hook's source, and
# the test file that builds it as its own translation unit.
BUILDS = (('POWER_HOOK_PSCI', PSCI_SOURCE, 'testing/system_power_psci.c'),
          ('POWER_HOOK_X86', X86_SOURCE, 'testing/system_power_x86.c'))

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
     '    LogEnterPanicMode();\n\n    oserr = ArchSystemPower(kind);',
     '    oserr = ArchSystemPower(kind);\n    LogEnterPanicMode();',
     'the log can still wait for a halted core during the platform step'),
    (POWER_SOURCE, 'POWER_SOURCE',
     '    for (;;) {\n        ArchProcessorHalt();\n    }\n}',
     '    return oserr;\n}',
     'a failed platform step returns to the caller instead of halting'),
    (PSCI_SOURCE, 'HOOK_SOURCE',
     '            function = ARM64_PSCI_SYSTEM_OFF;', '            function = ARM64_PSCI_SYSTEM_RESET;',
     'a power-off resets the machine'),
    (PSCI_SOURCE, 'HOOK_SOURCE',
     '            function = ARM64_PSCI_SYSTEM_RESET;', '            function = ARM64_PSCI_SYSTEM_OFF;',
     'a reboot turns the machine off'),
    (PSCI_SOURCE, 'HOOK_SOURCE',
     '    status = Arm64PsciCall(function, 0, 0, 0);', '    status = Arm64PsciCall(function, kind, 0, 0);',
     'PSCI gets an argument the call does not take'),
    (PSCI_SOURCE, 'HOOK_SOURCE',
     'g_arm64Platform.PsciConduit != VBOOT_PSCI_SMC && g_arm64Platform.PsciConduit != VBOOT_PSCI_HVC',
     'false',
     'PSCI is called without a call method'),
    (PSCI_SOURCE, 'HOOK_SOURCE',
     '    InterruptDisable();\n    status = Arm64PsciCall', '    status = Arm64PsciCall',
     'PSCI is called with interrupts enabled'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    status = AcpiEnterSleepStatePrep(ACPI_STATE_S5);', '    status = AE_OK;',
     'S5 is entered without the preparation'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '    InterruptDisable();\n    status = AcpiEnterSleepState(ACPI_STATE_S5);',
     '    status = AcpiEnterSleepState(ACPI_STATE_S5);',
     'S5 is entered with interrupts enabled'),
    (X86_SOURCE, 'HOOK_SOURCE',
     '        ACPI_STATUS acpiStatus = AcpiReset();', '        ACPI_STATUS acpiStatus = AE_NOT_EXIST;',
     'the ACPI reset register is never tried'),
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


def compile_command(binary, define, hook_test):
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
               '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_SUPPORT', '-DKERNELAPI=',
               '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t', f'-D{define}',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-Wno-unused-function', '-Wno-sign-compare', '-Wno-macro-redefined',
               '-Wno-unknown-warning-option', '-g', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-fuse-ld=lld']
    for include in ('kernel/include', 'kernel/components', 'boot/include',
                    'librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include', 'librt/libfdt/include', 'librt/libacpi/source/include'):
        command += ['-I', str(ROOT / include)]
    command += [str(ROOT / 'testing/system_power_test.c'), str(ROOT / hook_test), '-o', str(binary)]
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-system-power-') as directory:
        output = Path(directory)
        commands = {}
        for define, source, hook_test in BUILDS:
            binary = output / define
            commands[source] = (compile_command(binary, define, hook_test), binary)
            subprocess.run(commands[source][0], check=True)
            subprocess.run([str(binary)], check=True)
        if not args.mutation_check:
            return
        for source, macro, before, after, reason in MUTATIONS:
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / ('mutant-' + source.name)
            # The copy is outside the source tree, so a local include must
            # name the header's full path.
            text = text.replace('#include "private.h"', f'#include "{source.parent / "private.h"}"')
            mutant.write_text(text.replace(before, after))
            # The shared code is tested by both builds, a hook by its own.
            builds = commands.values() if source == POWER_SOURCE else (commands[source],)
            for command, binary in builds:
                subprocess.run(command + [f'-D{macro}="{mutant}"'], check=True)
                result = subprocess.run([str(binary)], capture_output=True, timeout=60)
                if result.returncode == 0:
                    raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)


if __name__ == '__main__':
    main()
