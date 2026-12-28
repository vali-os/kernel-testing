#!/usr/bin/env python3
"""Check what testing/virtio_boot.py --pci-acpi-node accepts, without QEMU.

LOG holds the lines of a passing run that the check reads, with a few others around
them. It must pass. A copy with one line missing, repeated, changed or moved must
fail. With --check <serial.log> the same is done with the log of a real run.

--mutation-check also changes the check in virtio_boot.py, and this test must notice
each change. Run from anywhere.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import virtio_boot as runner  # noqa: E402  The function under test.

LOG = """\
000005563 [trace-2-75] PCI: 0:0:0.0 has the ACPI node \\_SB_.PCI0.S00_
000005567 [trace-2-75] PCI: 0:0:1.0 has the ACPI node \\_SB_.PCI0.S08_
000005583 [trace-2-75] PCI: 0:0:2.0 has the ACPI node \\_SB_.PCI0.S10_
000005589 [trace-2-75] PCI: 0:0:6.0 has the ACPI node \\_SB_.PCI0.S30_
000005596 [trace-2-75] PCI: 0:0:31.0 has the ACPI node \\_SB_.PCI0.SF8_
000005618 [trace-2-75] PCI: 0:0:31.2 has the ACPI node \\_SB_.PCI0.SFA_
000005628 [trace-2-75] PCI: 0:0:31.3 has the ACPI node \\_SB_.PCI0.SFB_
000006715 [trace-2-75] acpi: wait \\_SB_.PCI0.S30_.TCHD for PCI0.S30_
000006715 [trace-2-75] acpi: wait \\_SB_.PCI0.S30_.TPIN for PCI0.S30_,PCI0.S30_.TGPC
000006716 [debug-2-75] acpi: 2 devices wait for controllers: PCI0.S30_.TCHD PCI0.S30_.TPIN
000006799 [warn-0-183] PCI ACPI node test: TMNG returned 440, 591, 30
000006803 [warn-2-75] acpi: the driver of \\_SB_.PCI0.S30_ asked to evaluate _PS0, a reserved name, refused
000006934 [debug-2-75] acpi: binding enabled for 6 devices, kernel-managed devices are never bound
000007007 [warn-2-75] PciAcpiNodeController: \\_SB_.PCI0.S30_ must be prepared before it works as a controller (10)
000007331 [warn-2-75] PciAcpiNodeController: \\_SB_.PCI0.S30_ is the node of a PCI function, which can't work as a GPIO controller (8)
000012593 [trace-2-75] acpi: \\_SB_.PCI0.S30_ works as a controller (gpio no, i2c yes)
000012637 [trace-2-75] acpi: \\_SB_.PCI0.S30_.TCHD has its controllers, binding its driver
000012638 [debug-2-75] acpi: \\_SB_.PCI0.S30_.TPIN still waits for gpio PCI0.S30_.TGPC
000012703 [warn-2-75] PciAcpiNodeStop: 0:0:6.0 still works as the controller \\_SB_.PCI0.S30_, it can't be stopped (10)
000012827 [warn-0-183] PCI ACPI node test: PASS, 12 checks
"""

LINES = (runner.PCI_NODE_FOUND_LINE, runner.PCI_NODE_WAITING_LINE, runner.PCI_NODE_TIMING_LINE,
         runner.PCI_NODE_CONTROLLER_LINE, runner.PCI_NODE_RELEASED_LINE, runner.PCI_NODE_STILL_LINE,
         runner.PCI_NODE_PASS_LINE)
# The lines of deviced, which have an order.
ORDERED = (runner.PCI_NODE_FOUND_LINE, runner.PCI_NODE_WAITING_LINE, runner.PCI_NODE_CONTROLLER_LINE,
           runner.PCI_NODE_RELEASED_LINE, runner.PCI_NODE_STILL_LINE)

FAILURES = []

# A mutation of virtio_boot.py: what it breaks, the text and its replacement.
MUTATIONS = (
    ('a missing or repeated line of deviced is accepted',
     '        if messages.count(line) != 1:\n            problems.append(f\'expected "{line}" once, found it '
     '{messages.count(line)} times\')\n            continue',
     '        if messages.count(line) == 0:\n            continue'),
    ('the level and the number of the lines about waiting devices are not checked',
     '    if still != [PCI_NODE_STILL_LINE]:', '    if False:'),
    ('the order of the lines is not checked', '        if messages.index(line) < last:', '        if False:'),
    ('the lines of the driver are not needed', '    for line in (PCI_NODE_TIMING_LINE, PCI_NODE_PASS_LINE):',
     '    for line in ():'),
    ('a wrong result of the driver is accepted', '    wrong = [message for message in messages if re.match(r\'PCI ACPI',
     '    wrong = [message for message in () if re.match(r\'PCI ACPI'),
)


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def check(text):
    expect(not runner.check_pci_acpi_node(text), f'the log of a passing run fails: {runner.check_pci_acpi_node(text)}')
    lines = text.splitlines()

    def place(message):
        found = [index for index, line in enumerate(lines) if line.endswith('] ' + message)]
        expect(len(found) == 1, f'the log has "{message}" {len(found)} times')
        return found[0] if found else 0

    def refused(changed, what):
        expect(runner.check_pci_acpi_node('\n'.join(changed) + '\n'), what)

    for message in LINES:
        index = place(message)
        refused(lines[:index] + lines[index + 1:], f'a log without "{message}" passes')
        refused(lines[:index] + [lines[index]] + lines[index:], f'a log with "{message}" twice passes')
    for first, second in zip(ORDERED, ORDERED[1:]):
        changed = list(lines)
        a, b = place(first), place(second)
        changed[a], changed[b] = changed[b], changed[a]
        refused(changed, f'a log with "{second}" before "{first}" passes')
    refused([line.replace('[debug-', '[trace-') if line.endswith(runner.PCI_NODE_STILL_LINE) else line
             for line in lines], 'a log whose line about the waiting device is not on the screen passes')
    refused(lines + ['000012900 [debug-2-75] acpi: \\_SB_.PCI0.S30_.TCHD still waits for i2c PCI0.S30_'],
            'a log in which the released device still waits passes')
    for wrong in ('_PS0 answered 0, expected 9', 'FAILED, 1 of 12 checks had the wrong result',
                  "element 0 of TMNG can't be read: 3"):
        refused(lines + [f'000006860 [error-3-131] PCI ACPI node test: {wrong}'],
                f'a log with the driver line "{wrong}" passes')


def run_mutations():
    source = (ROOT / 'testing/virtio_boot.py').read_text()
    for name, before, after in MUTATIONS:
        if source.count(before) != 1:
            raise SystemExit(f'mutation anchor found {source.count(before)} times: {name}')
        with tempfile.TemporaryDirectory(prefix='vali-pci-node-log-') as folder:
            copy = Path(folder) / 'testing'
            shutil.copytree(ROOT / 'testing', copy, ignore=lambda path, names: [
                entry for entry in names if not entry.endswith('.py')])
            (copy / 'virtio_boot.py').write_text(source.replace(before, after))
            result = subprocess.run([sys.executable, str(copy / Path(__file__).name)], capture_output=True, text=True)
        if result.returncode == 0:
            raise SystemExit(f'mutation survived: {name}')
        if 'FAILED:' not in result.stdout:
            raise SystemExit(f'mutation did not reach a check: {name}\n{result.stderr}')
        print(f'Mutation rejected: {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', type=Path, help='the serial log of a real run')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    check(args.check.read_text(errors='replace') if args.check else LOG)
    for failure in FAILURES:
        print('FAILED:', failure)
    if FAILURES:
        raise SystemExit(1)
    print('PCI ACPI node log check: PASS')
    if args.mutation_check:
        run_mutations()


if __name__ == '__main__':
    main()
