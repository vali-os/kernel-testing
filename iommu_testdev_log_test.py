#!/usr/bin/env python3
"""Check what testing/virtio_boot.py --iommu-testdev accepts, without QEMU.

testing/iommu-testdev/ holds excerpts of passing runs: the serial log and the
QEMU trace, cut to the lines that the checks read. Each excerpt must pass. A
copy with one line missing, added or changed must fail, as a wrong kernel would
make it. With --check <output directory of a run> the same is done with the
logs of that run.

--mutation-check also changes the checks of virtio_boot.py, and this test must
notice each change. Run from anywhere.
"""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import virtio_boot as runner  # noqa: E402  The functions under test.

EXCERPTS = ROOT / 'testing/iommu-testdev'
# The excerpts, each with the --iommu value of its run.
RUNS = {'vtd-translated': 'intel', 'vtd-caching-mode': 'intel', 'smmuv3-translated': 'smmuv3', 'direct': 'none'}

# How many accesses the unit refuses in a passing run, one for each of the cases 2
# to 5, and how many fault lines the kernel logs. It logs the faults 1, 2 and 4.
REFUSED_ACCESSES = 4
FAULT_LINES = 3

FAILURES = []

# A mutation of virtio_boot.py: what it breaks, the text and its replacement.
MUTATIONS = (
    ('failure lines of the driver are ignored', '    if other:\n        problems.append(f\'the test driver logged',
     '    if False:\n        problems.append(f\'the test driver logged'),
    ('the cases of the driver are not compared', '    if seen != expected:\n        problems.append(f\'the test driver ran',
     '    if False:\n        problems.append(f\'the test driver ran'),
    ('the lengths of the cases are not compared',
     '    if seen != expected:\n        problems.append(f\'the test driver ran',
     '    if [entry[::2] for entry in seen] != [entry[::2] for entry in expected]:\n'
     '        problems.append(f\'the test driver ran'),
    ('a missing final line is accepted',
     '    if passed != [len(expected)] or not TESTDEV_PASS_LINE.search(lines[-1]):', '    if False:'),
    ('the line about skipped cases is not needed', '    if len(skipped) != (0 if translated else 1):', '    if False:'),
    ('the addresses of the cases are not compared', "            if by_number[number]['address'] != address:",
     '            if False:'),
    ('the kernel\'s fault lines are not compared', '    if seen != expected:\n        problems.append(f\'the kernel logged',
     '    if False:\n        problems.append(f\'the kernel logged'),
    ('a missing line of fault 4 is accepted', '    if seen != expected:\n        problems.append(f\'the kernel logged',
     '    if seen != expected[:max(len(seen), 2)]:\n        problems.append(f\'the kernel logged'),
    ('only the numbers of the kernel\'s faults are compared',
     '    if seen != expected:\n        problems.append(f\'the kernel logged',
     '    if [entry[0] for entry in seen] != [entry[0] for entry in expected]:\n'
     '        problems.append(f\'the kernel logged'),
    ('faults of other devices are taken for expected', '        if match is None or int(match[1]) != requester:',
     '        if match is None:'),
    ('a fault line of another kind is dropped', '            other.append(line)\n            continue',
     '            continue'),
    ('deviced\'s lines are not checked',
     '    if not reported or len(reported) > len(expected) or any(device not in devices for device in reported):',
     '    if False:'),
    ('the refused accesses in the trace are not compared',
     '    if seen != expected:\n        return [f\'the trace shows', '    if False:\n        return [f\'the trace shows'),
    ('a fault without a record is accepted', "        if records != [f'{address:#x}' for _, address in refused]:", '        if False:'),
    ('trace events of other devices are taken for expected',
     'if match is not None and int(match[1], 16) & 0xffff == requester:', 'if match is not None:'),
    ('the transfers of the device are not compared', '    if transfers != logged:', '    if False:'),
    ('fault lines without an IOMMU are accepted',
     "    if fault_lines:\n        checked['problems'].append(", "    if False:\n        checked['problems'].append("),
)


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def check(iommu, serial, trace):
    """The problems of a log, with the checks that virtio_boot.py uses for faults."""
    if iommu == 'none':
        return runner.check_direct_testdev(serial, trace)['problems']
    domains, problems = runner.parse_domain_lines(serial)
    prefixes = runner.VTD_FAULT_PATHS if iommu == 'intel' else runner.SMMU_FAULT_PATHS
    fault_lines = [line for line in serial.splitlines() if any(prefix in line for prefix in prefixes)]
    events = runner.read_trace_events(trace.splitlines())
    checked, fault_lines, events, _ = runner.check_testdev(iommu, serial, events, domains, fault_lines, [])
    errors = runner.VTD_ERROR_EVENTS if iommu == 'intel' else runner.SMMU_ERROR_EVENTS
    problems += checked['problems']
    problems += [f'line from a fault path: {line}' for line in fault_lines]
    problems += [f'error event: {event} {arguments}' for event, arguments in events if event in errors]
    return problems


def line_with(text, *parts):
    """The first line that holds all parts."""
    for line in text.splitlines():
        if all(part in line for part in parts):
            return line
    raise AssertionError(f'no line with {parts}')


def without(text, line):
    return text.replace(line + '\n', '', 1)


def changed(text, line, old, new):
    assert old in line, f'{old} is not in {line}'
    return text.replace(line, line.replace(old, new), 1)


def expect_refused(name, iommu, serial, trace, original, reason):
    expect((serial, trace) != original, f'{name}: the log was not changed: {reason}')
    expect(check(iommu, serial, trace), f'{name}: accepted: {reason}')


def test_driver_lines(name, iommu, serial, trace):
    """Wrong lines of the driver, for every run."""
    def refuse(text, reason):
        expect_refused(name, iommu, text, trace, (serial, trace), reason)

    last = line_with(serial, 'IOMMU test device: PASS, ')
    first = line_with(serial, 'IOMMU test device: case 1 ')
    third = line_with(serial, 'IOMMU test device: case 3 ')
    refuse(without(serial, last), 'no final line')
    refuse(without(serial, third), 'case 3 did not run')
    refuse(serial.replace(first, first + '\n' + first, 1), 'case 1 ran twice')
    refuse(without(serial, last).replace(first, last + '\n' + first, 1), 'the final line is not the last one')
    refuse(changed(serial, last, 'PASS, ', 'PASS, 1'), 'another number of cases')
    refuse(changed(serial, first, 'went through', 'refused'), 'case 1 was refused')
    refuse(changed(serial, first, ': 4 bytes', ': 8 bytes'), 'case 1 had another length')
    refuse(changed(serial, first, ': PASS', ': FAILED, expected: went through'), 'case 1 failed')
    refuse(serial.replace(last, '000009000 [error-1-90] IOMMU test device: closing the DMA context failed: 5\n'
                          + last, 1), 'a failed call')
    refuse(re.sub(r'IOMMU test device: .*', 'IOMMU test device: device 5 is left alone: its result register reads 0x0',
                  serial), 'the device was left alone')
    transfer = line_with(trace, 'iommu_testdev_dma_write ')
    expect_refused(name, iommu, changed(serial, first, ': 4 bytes', ': 64 bytes'),
                   changed(trace, transfer, ' len=4', ' len=64'), (serial, trace),
                   'case 1 had another length in the log and in the trace')
    expect_refused(name, iommu, serial, without(trace, transfer), (serial, trace), 'a transfer the device did not run')
    expect_refused(name, iommu, serial, trace + transfer + '\n', (serial, trace), 'a transfer the driver did not log')


def test_direct_lines(name, serial, trace):
    skipped = line_with(serial, 'are skipped')
    expect_refused(name, 'none', without(serial, skipped), trace, (serial, trace), 'no line about the skipped cases')
    fault = ('000009000 [warn-1-10] DMAManagerReportFault: unit 0000000012345678 hardware ID 24 no mapping fault at '
             'device address 0x8000 (code 0x5, fault 1 of this domain)\n')
    expect_refused(name, 'none', serial + fault, trace, (serial, trace), 'a fault without an IOMMU')


def test_faults(name, iommu, serial, trace):
    """What a wrong kernel or a wrong unit would leave in the log or the trace."""
    def refuse(text, events, reason):
        expect_refused(name, iommu, text, events, (serial, trace), reason)

    # Case 4 starts at another byte. Its fault is on the same page, so only the
    # check of the addresses sees it.
    fourth = re.search(r'case 4 .* at (0x[0-9a-f]+)ffc ', serial)[1]
    refuse(serial.replace(f'{fourth}ffc', f'{fourth}ff8'), trace.replace(f'{fourth}ffc', f'{fourth}ff8'),
           'case 4 had another address')

    faults = [line for line in serial.splitlines() if 'DMAManagerReportFault:' in line]
    expect(len(faults) == FAULT_LINES, f'{name}: {len(faults)} fault lines')
    for fault in faults:
        refuse(without(serial, fault), trace, f'missing fault line: {fault}')
        refuse(serial.replace(fault, fault + '\n' + fault, 1), trace, f'repeated fault line: {fault}')
        address = re.search(r'device address (0x[0-9a-f]+)', fault)[1]
        refuse(changed(serial, fault, address, '0x7000000'), trace, f'fault at another address: {fault}')
    permission = line_with(serial, ' permission fault at ')
    refuse(changed(serial, permission, ' permission fault', ' no mapping fault'), trace,
           'the read-only page had no mapping')
    refuse(changed(serial, faults[-1], ' no mapping fault', ' permission fault'), trace,
           'the freed page still had a mapping')
    count = re.search(r'fault (\d+) of this domain', faults[-1])[1]
    refuse(changed(serial, faults[-1], f'fault {count} of', f'fault {int(count) * 2} of'), trace, 'too many faults')
    code = re.search(r'\(code (0x[0-9a-f]+)', faults[0])[1]
    refuse(changed(serial, faults[0], f'(code {code}', '(code 0x1'), trace, 'another code')

    hardware_id = re.search(r'hardware ID (\d+)', faults[0])[1]
    stranger = faults[0].replace(f'hardware ID {hardware_id} ', 'hardware ID 64 ')
    refuse(serial + stranger + '\n', trace, 'a fault of another device')
    refuse(serial.replace(faults[0], stranger, 1), trace, 'fault 1 names another device')
    refuse(serial + '000009000 [error-1-10] __HandleUnitFailure: IOMMU unit 0 (0000000012345678) has failed and is no '
           'longer polled\n', trace, 'the unit was given up')
    refuse(serial + '000009000 [error-1-10] DMAManagerReportFault: unit 0000000012345678 dropped an unknown number of '
           'fault reports (code 0x1)\n', trace, 'lost faults')

    deviced = [line for line in serial.splitlines() if 'DMA recovery: device ' in line]
    refuse('\n'.join(line for line in serial.splitlines() if line not in deviced) + '\n', trace,
           'deviced got no event')
    refuse(re.sub(r'DMA recovery: device \d+', 'DMA recovery: device 999', serial), trace,
           'deviced names another device')
    requester = next(line for line in serial.splitlines()
                     if re.search(rf'has hardware ID {int(hardware_id):#x}$', line))
    refuse(without(serial, requester), trace, 'the device has no domain')

    event = 'vtd_dmar_fault ' if iommu == 'intel' else 'smmuv3_propagate_event '
    refused = [line for line in trace.splitlines() if event in line]
    expect(len(refused) == REFUSED_ACCESSES, f'{name}: {len(refused)} refused accesses in the trace')
    # The access of case 4 is only in the trace, as the kernel counts fault 3
    # without a line.
    lines = trace.splitlines()
    for index, position in enumerate([at for at, entry in enumerate(lines) if event in entry], start=1):
        refuse(serial, '\n'.join(lines[:position] + lines[position + 1:]) + '\n',
               f'refused access {index} is missing')
    sid = f'sid 0x{int(hardware_id):x} ' if iommu == 'intel' else f'sid=0x{int(hardware_id):x}'
    other = refused[0].replace(sid, 'sid 0x40 ' if iommu == 'intel' else 'sid=0x40')
    expect(other != refused[0], f'{name}: the trace line has no {sid}')
    refuse(serial, trace + other + '\n', 'a refused access of another device')
    refuse(serial, trace.replace(refused[0], other, 1), 'refused access 1 names another device')
    refuse(serial, trace + refused[0] + '\n', 'one refused access too many')
    if iommu == 'intel':
        record = line_with(trace, 'vtd_frr_new ')
        refuse(serial, without(trace, record), 'the unit dropped a fault')


def test_run(name, iommu, serial, trace):
    problems = check(iommu, serial, trace)
    if problems:
        FAILURES.append(f'{name}: a passing run is refused: {problems}')
        return
    test_driver_lines(name, iommu, serial, trace)
    if iommu == 'none':
        test_direct_lines(name, serial, trace)
    else:
        test_faults(name, iommu, serial, trace)


def cut_run(output):
    """The lines of a run that the checks read, as (serial log, trace)."""
    serial = (output / 'serial.log').read_text(errors='replace').splitlines()
    kept = [line for line in serial if any(part in line for part in (
        runner.TESTDEV_PREFIX, '__LogCreatedDomain:', 'DMA recovery: device ') + runner.VTD_FAULT_PATHS
        + runner.SMMU_FAULT_PATHS)]
    trace = (output / 'trace.log').read_text(errors='replace').splitlines()
    events = [line for line in trace if any(part in line for part in (
        'pci_cfg_write iommu-testdev ', 'iommu_testdev_') + runner.VTD_ERROR_EVENTS + runner.SMMU_ERROR_EVENTS)]
    # One configuration write is enough to find the device.
    writes = [line for line in events if 'pci_cfg_write ' in line]
    events = [line for line in events if line not in writes[:-1]]
    return '\n'.join(kept) + '\n', '\n'.join(events) + '\n'


def mutation_check():
    """Run this test with changed copies of virtio_boot.py. Each must fail."""
    source = (ROOT / 'testing/virtio_boot.py').read_text()
    test = Path(__file__).read_text()
    for reason, before, after in MUTATIONS:
        if source.count(before) != 1:
            raise RuntimeError(f'The text of the mutation is not in virtio_boot.py once: {reason}')
        with tempfile.TemporaryDirectory(prefix='vali-iommu-testdev-log-') as directory:
            testing = Path(directory) / 'testing'
            testing.mkdir()
            (testing / 'virtio_boot.py').write_text(source.replace(before, after))
            # The boot runner imports this module.
            shutil.copy(ROOT / 'testing/qemu_pci_registers.py', testing)
            (testing / Path(__file__).name).write_text(test)
            (testing / 'iommu-testdev').symlink_to(EXCERPTS)
            result = subprocess.run([sys.executable, str(testing / Path(__file__).name)], capture_output=True,
                                    text=True, timeout=60)
        if result.returncode != 1 or ': accepted: ' not in result.stdout:
            raise RuntimeError(f'Undetected regression: {reason}\n{result.stdout}{result.stderr}')
        print(f'Rejected mutation: {reason}', flush=True)
    print(f'{len(MUTATIONS)} mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', type=Path, help='Output directory of a virtio_boot.py --iommu-testdev run')
    parser.add_argument('--record', metavar='NAME', choices=sorted(RUNS),
                        help='With --check: write the excerpt of this name from the run')
    parser.add_argument('--iommu', choices=['none', 'intel', 'smmuv3'], default='none',
                        help='With --check: the --iommu value of the run')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    if args.record and not args.check:
        parser.error('--record needs --check')

    if args.check:
        serial, trace = cut_run(args.check)
        test_run(args.check.name, RUNS[args.record] if args.record else args.iommu, serial, trace)
        if args.record and not FAILURES:
            EXCERPTS.mkdir(exist_ok=True)
            (EXCERPTS / f'{args.record}.serial.txt').write_text(serial)
            (EXCERPTS / f'{args.record}.trace.txt').write_text(trace)
    else:
        for name, iommu in RUNS.items():
            test_run(name, iommu, (EXCERPTS / f'{name}.serial.txt').read_text(),
                     (EXCERPTS / f'{name}.trace.txt').read_text())
    for failure in FAILURES:
        print('FAILED:', failure)
    if FAILURES:
        sys.exit(1)
    print('iommu-testdev checks of virtio_boot.py: passed', flush=True)
    if args.mutation_check:
        mutation_check()


if __name__ == '__main__':
    main()
