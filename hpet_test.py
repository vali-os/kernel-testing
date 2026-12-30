"""Run the HPET driver (kernel/firmware/acpi/hpet) on a register block in memory.

hpet_test.c includes the production hpet.c and comparators.c. It checks the number
of comparators, the refusal of legacy routing with one timer, and the start of a
comparator with a line, an MSI and a legacy line, also when the interrupt can't be
registered. It also starts a comparator again with another delivery, stops it, and
runs the interrupt handler. No QEMU boot reaches the comparator code.

Set CC to the compiler. --mutation-check changes a copy of the driver in ways the
test must catch, each one with the check that belongs to the broken rule.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'kernel/firmware/acpi/hpet'
FILES = ('hpet.c', 'comparators.c', 'private.h')

MSI_CHECK = ('        if (comparator->Interrupt == UUID_INVALID) {\n'
             '            ERROR("__AllocateInterrupt: failed to register an MSI')
LINE_CHECK = ('        if (comparator->Interrupt == UUID_INVALID) {\n'
              '            ERROR("__AllocateInterrupt: failed to register a line')
ALLOCATE = ('        if (comparator->Interrupt == UUID_INVALID) {\n'
            '            oserr = __AllocateInterrupt(comparator, index);\n')
SEND_MESSAGE = '    if (delivery == HPET_DELIVERY_REGISTERED_MESSAGE) {'
DELIVERY = 'delivery = comparator->MsiSupport ? HPET_DELIVERY_REGISTERED_MESSAGE : HPET_DELIVERY_REGISTERED_LINE;'
LEGACY = '        delivery = HPET_DELIVERY_LEGACY_LINE;\n'
STOPPED = '    g_hpet.Timers[index].Enabled = false;\n'
STOP = '    reg32_t configuration = 0;\n\n    HPET_WRITE_32('
STARTED = '    comparator->Delivery = delivery;\n    comparator->Enabled  = true;\n    __HPETStart();\n'
LEVEL = ('    if (comparator->Delivery == HPET_DELIVERY_REGISTERED_LINE && '
         '__IsLevelLine(comparator->Irq)) {')
FAILED = 'HPETComparatorStart(2, 1000, 1, INTERRUPT_NONE) == OS_EUNKNOWN'

# Each mutation: the file, the text to change, its replacement, a part of the check
# that must fail, and what the change breaks.
MUTATIONS = (
    ('private.h', '((((Capabilities) >> 8) & 0x1F) + 1)', '(((Capabilities) >> 8) & 0x1F)',
     'g_hpet.TimerCount == count', 'the count is the field without the plus one'),
    ('private.h', '((((Capabilities) >> 8) & 0x1F) + 1)', '((((Capabilities) >> 8) & 0x0F) + 1)',
     'g_hpet.TimerCount == count', 'the highest bit of the count is lost'),
    ('hpet.c', 'for (int i = 0; i < g_hpet.TimerCount; i++) {', 'for (int i = 0; i <= g_hpet.TimerCount; i++) {',
     'config == TEST_CONFIG', 'a comparator past the last one is set up'),
    ('hpet.c', 'for (int i = 0; i < g_hpet.TimerCount; i++) {', 'for (int i = 0; i < g_hpet.TimerCount - 1; i++) {',
     'config == HPET_TIMER_CONFIG_PERIODICSUPPORT', 'the last comparator is not set up'),
    ('hpet.c', 'if (hpet->LegacySupport && hpet->TimerCount < 2) {', 'if (0) {',
     'g_registeredTimers == 0 && !HPETIsEmulatingLegacyController()', 'legacy routing with one timer accepted'),
    ('hpet.c', 'hpet->TimerCount < 2', 'hpet->TimerCount < 3',
     'g_registeredTimers == 1', 'legacy routing with two timers refused'),
    ('comparators.c', MSI_CHECK, MSI_CHECK.replace('comparator->Interrupt == UUID_INVALID', '0'),
     FAILED, 'a failed MSI registration ignored'),
    ('comparators.c', LINE_CHECK, LINE_CHECK.replace('comparator->Interrupt == UUID_INVALID', '0'),
     FAILED, 'a failed line registration ignored'),
    ('comparators.c', ALLOCATE + '            if (oserr != OS_EOK) {', ALLOCATE + '            if (0) {',
     FAILED, 'a comparator without an interrupt started'),
    ('comparators.c', ALLOCATE, '        comparator->Enabled = true;\n' + ALLOCATE,
     '!g_hpet.Timers[2].Enabled', 'the comparator enabled before its interrupt is registered'),
    ('comparators.c', LINE_CHECK, '        comparator->Irq = hpetInterrupt.Line;\n' + LINE_CHECK,
     'g_hpet.Timers[2].Irq == INTERRUPT_NONE', 'the line stored before the result is checked'),
    ('comparators.c', MSI_CHECK, '        comparator->MsiValue = (reg32_t)hpetInterrupt.MsiValue;\n' + MSI_CHECK,
     'g_hpet.Timers[2].MsiValue == 0', 'the MSI stored before the result is checked'),
    ('comparators.c', ALLOCATE, '        __HPETStop();\n' + ALLOCATE,
     'g_registerWrites == 0', 'the main counter stopped before the interrupt is registered'),
    ('comparators.c', 'failed to register a line for comparator %i", index', 'failed to register a line"',
     'strstr(g_errors, message)', 'the log of a failed line does not name the comparator'),
    ('comparators.c', 'failed to register an MSI for comparator %i", index', 'failed to register an MSI"',
     'strstr(g_errors, message)', 'the log of a failed MSI does not name the comparator'),
    ('comparators.c', '        if (__IsLevelLine(line)) {', '        if (0) {',
     '__Read32(HPET_TIMER_CONFIG(2))', 'a line above 15 is edge triggered'),
    ('comparators.c', 'HPET_TIMER_FSB(index), comparator->MsiValue', 'HPET_TIMER_FSB(index), comparator->MsiAddress',
     '__Read32(HPET_TIMER_FSB(2))', 'the address of the MSI written as its value'),
    ('comparators.c', '        line     = legacyIrq;\n', '        line     = comparator->Irq;\n',
     '__Read32(HPET_TIMER_CONFIG(1))', 'the legacy line ignored'),
    # A message is sent exactly without a legacy line and with support for messages.
    ('comparators.c', SEND_MESSAGE, '    if (comparator->MsiSupport) {',
     '!(g_writtenConfig & HPET_TIMER_CONFIG_FSBMODE)', 'message mode with a legacy line'),
    ('comparators.c', DELIVERY, 'delivery = HPET_DELIVERY_REGISTERED_LINE;',
     'HPET_TIMER_CONFIG_FSBMODE', 'a comparator with support for messages uses a line'),
    ('comparators.c', DELIVERY, 'delivery = HPET_DELIVERY_REGISTERED_MESSAGE;',
     '__Read32(HPET_TIMER_CONFIG(2))', 'message mode without support for messages'),
    # A comparator registers one interrupt and uses it again.
    ('comparators.c', ALLOCATE, ALLOCATE.replace('comparator->Interrupt == UUID_INVALID', '1'),
     ': g_registeredInterrupts == 1\n', 'every start registers an interrupt'),
    ('comparators.c', STOPPED, STOPPED + '    g_hpet.Timers[index].Interrupt = UUID_INVALID;\n',
     ': comparator->Interrupt == 1\n', 'a stop forgets the registered interrupt'),
    ('comparators.c', LEGACY, LEGACY + '        comparator->Interrupt = UUID_INVALID;\n',
     'g_registeredInterrupts == 1 && comparator->Interrupt == 1',
     'a legacy line makes the comparator forget its interrupt'),
    ('comparators.c', LEGACY, LEGACY + '        comparator->Irq = legacyIrq;\n',
     'HPET_TIMER_CONFIG_IRQ(20) | HPET_TIMER_CONFIG_POLARITY)', 'a legacy line replaces the registered line'),
    # A stop.
    ('comparators.c', STOPPED, '', ': !comparator->Enabled\n', 'a stopped comparator stays enabled'),
    ('comparators.c', STOP, STOP.replace('\n\n', '\n\n' + STOPPED.replace('false', '0')),
     ': g_enabledAtConfig\n', 'the handler refuses interrupts before the comparator is off'),
    # A start sets every field, whatever the start before it left.
    ('comparators.c', '                       HPET_TIMER_CONFIG_IRQFIELD | ', '                       ',
     '(g_writtenConfig & HPET_TIMER_CONFIG_IRQFIELD) == HPET_TIMER_CONFIG_IRQ(5)', 'the old line kept'),
    ('comparators.c', '~(HPET_TIMER_CONFIG_POLARITY | ', '~(',
     '!(g_writtenConfig & HPET_TIMER_CONFIG_POLARITY)', 'the old level bit kept'),
    ('comparators.c', 'HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_PERIODIC |', 'HPET_TIMER_CONFIG_IRQENABLED |',
     '!(g_writtenConfig & HPET_TIMER_CONFIG_PERIODIC)', 'the old periodic bit kept'),
    ('comparators.c', 'HPET_TIMER_CONFIG_SET_CMP_VALUE | HPET_TIMER_CONFIG_32BITMODE |', 'HPET_TIMER_CONFIG_32BITMODE |',
     '!(g_writtenConfig & HPET_TIMER_CONFIG_SET_CMP_VALUE)', 'the old set value bit kept'),
    ('comparators.c', 'HPET_TIMER_CONFIG_IRQFIELD | HPET_TIMER_CONFIG_FSBMODE);', 'HPET_TIMER_CONFIG_IRQFIELD);',
     '(g_writtenConfig & HPET_TIMER_CONFIG_FSBMODE) == 0', 'the old message mode kept'),
    ('comparators.c', '    configuration &= ~(HPET_TIMER_CONFIG_POLARITY |', '    configuration &= 0 & ~(HPET_TIMER_CONFIG_POLARITY |',
     'g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT |',
     'the capability bits not written as read'),
    ('comparators.c', LEGACY, LEGACY + '        comparator->Delivery = delivery;\n',
     'g_deliveryAtConfig == HPET_DELIVERY_REGISTERED_MESSAGE', 'the new delivery set before the old one is off'),
    ('comparators.c', STARTED, '    __HPETStart();\n' + STARTED.replace('    __HPETStart();\n', ''),
     'g_deliveryAtCounterStart == HPET_DELIVERY_LEGACY_LINE', 'the counter runs before the new delivery is set'),
    # The handler.
    ('comparators.c', LEVEL, '    if (1) {',
     ': __RunHandler(0) == IRQSTATUS_HANDLED\n', 'a message needs the status bit'),
    ('comparators.c', LEVEL, LEVEL.replace(' && __IsLevelLine(comparator->Irq)', ''),
     '__RunHandler(0) == IRQSTATUS_HANDLED && g_registerWrites == 0', 'an ISA line needs the status bit'),
    ('comparators.c', LEVEL, '    if (0) {',
     '__Read32(HPET_REGISTER_INTSTATUS) == other', 'a level triggered line ignores the status register'),
    ('comparators.c', 'if (!(interruptStatus & statusBit)) {', 'if (!interruptStatus) {',
     '__RunHandler(other) == IRQSTATUS_NOT_HANDLED', 'the status bit of another comparator handled'),
    ('comparators.c', 'HPET_WRITE_32(&g_hpet, HPET_REGISTER_INTSTATUS, statusBit);\n    }',
     'HPET_WRITE_32(&g_hpet, HPET_REGISTER_INTSTATUS, interruptStatus);\n    }',
     '__Read32(HPET_REGISTER_INTSTATUS) == other', 'the status bits of other comparators cleared'),
    ('comparators.c', '    if (!comparator->Enabled ||\n', '    if (\n',
     '__RunHandler(own | other) == IRQSTATUS_NOT_HANDLED', 'an interrupt of a stopped comparator handled'),
    ('comparators.c', '    if (!comparator->Enabled ||\n', '    if (!comparator->Enabled || 0 &&\n',
     '__RunHandler(own) == IRQSTATUS_NOT_HANDLED', 'the registered interrupt handled during a legacy start'),
    ('comparators.c', '    if (!comparator->PeriodicSupport) {', '    if (0) {',
     'NON-PERIODIC TIMER FIRED', 'no warning for a comparator without periodic support'),
    ('private.h', '#define HPET_LAST_ISA_LINE 15', '#define HPET_LAST_ISA_LINE 14',
     '!(g_writtenConfig & HPET_TIMER_CONFIG_POLARITY)', 'line 15 is level triggered'),
    ('private.h', '#define HPET_LAST_ISA_LINE 15', '#define HPET_LAST_ISA_LINE 16',
     ': g_writtenConfig & HPET_TIMER_CONFIG_POLARITY\n', 'line 16 is edge triggered'),
)


def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
             '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
             '-DNDEBUG', '-Wno-macro-redefined', '-fsanitize=undefined',
             '-fno-sanitize-recover=all']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include'):
        flags += ['-I', str(ROOT / include)]
    return flags


def run(flags, driver, binary):
    """Builds the test with the driver in a folder and runs it."""
    subprocess.run(flags + [f'-DHPET_SOURCE="{(driver / "hpet.c").as_posix()}"',
                            f'-DCOMPARATORS_SOURCE="{(driver / "comparators.c").as_posix()}"',
                            str(ROOT / 'testing/hpet_test.c'), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = compile_flags()
    with tempfile.TemporaryDirectory(prefix='vali-hpet-') as directory:
        output = Path(directory)
        binary = output / 'hpet-test'
        result = run(flags, DRIVER, binary)
        print(result.stdout + result.stderr, end='')
        if result.returncode != 0:
            raise SystemExit('HPET test failed')
        if not args.mutation_check:
            return
        # The sources include private.h from their own folder, so a mutant needs a
        # copy of all three files.
        mutant = output / 'hpet'
        mutant.mkdir()
        for name, before, after, check, reason in MUTATIONS:
            for file in FILES:
                shutil.copy(DRIVER / file, mutant / file)
            text = (mutant / name).read_text()
            assert text.count(before) == 1, reason
            (mutant / name).write_text(text.replace(before, after))
            result = run(flags, mutant, binary)
            if result.returncode == 0:
                raise SystemExit('Undetected regression: ' + reason)
            if check not in result.stdout:
                raise SystemExit(f'Wrong check for: {reason}\n{result.stdout}{result.stderr}')
            print(f'Rejected mutation: {reason} ({result.stdout.strip()})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
