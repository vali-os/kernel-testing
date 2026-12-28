#!/usr/bin/env python3
"""Check what testing/virtio_boot.py --iommu-testdev accepts, without QEMU.

testing/iommu-testdev/ holds excerpts of passing runs: the serial log and the
QEMU trace, cut to the lines that the checks read. Each excerpt must pass. A
copy with one line missing, added or changed must fail, as a wrong kernel would
make it. With --check <output directory of a run> the same is done with the
logs of that run.

The excerpt of unsupported-unit has no test device. It is here for the check that the
kernel left the unit alone, which reads the same two logs.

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
# The kind of a run is its --iommu value. The two reserved memory cases have a kind
# of their own, as the driver also runs case 6 there.
RESERVED_MEMORY = 'intel-reserved-memory'
VTD_KINDS = ('intel', RESERVED_MEMORY)
# The kind of unsupported-unit, whose unit the kernel leaves as firmware set it up.
LEFT_ALONE = 'intel-left-alone'
RUNS = {'vtd-translated': 'intel', 'vtd-caching-mode': 'intel', 'vtd-reserved-memory': RESERVED_MEMORY,
        'vtd-reserved-memory-caching': RESERVED_MEMORY, 'vtd-unsupported-unit': LEFT_ALONE,
        'smmuv3-translated': 'smmuv3', 'direct': 'none'}

# How many accesses the unit refuses in a passing run, one for each of the cases 2
# to 5 and one more in case 6, and how many fault lines the kernel logs. It logs the
# faults 1, 2 and 4.
REFUSED_ACCESSES = 4
RESERVED_REFUSED_ACCESSES = 5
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
     '    if passed != [count] or not TESTDEV_PASS_LINE.search(lines[-1]):', '    if False:'),
    ('the line about skipped cases is not needed', '    if len(skipped) != (0 if translated else 1):', '    if False:'),
    ('the addresses of the cases are not compared', "            if entry['address'] != address:",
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
    ('a missing line of the UEFI program is accepted', '    if [step for step, _ in steps] != DMAR_SWAP_STEPS:',
     '    if False:'),
    ('the kernel may read the table of QEMU', '    if entries != [(1, 1)]:', '    if False:'),
    ('the memory that the unit will map is not compared', '    if announced != [reserved]:', '    if False:'),
    ('the domain that maps the memory is not compared', '    if len(expected) != 1 or mapped != expected:',
     '    if [entry[1:] for entry in mapped] != [entry[1:] for entry in expected]:'),
    ('the memory that a domain maps is not compared', '    if len(expected) != 1 or mapped != expected:',
     '    if [entry[0] for entry in mapped] != [entry[0] for entry in expected]:'),
    ('the reserved memory needs no translation', "    if not translations['reserved_translations']:", '    if False:'),
    ('the reserved memory may be mapped elsewhere', '                if address != target:', '                if False:'),
    ('every device may reach the memory at its physical address',
     'if reserved is not None and hardware_id == reserved[0] and reserved[1] <= address',
     'if reserved is not None and reserved[1] <= address'),
    ('the device may reach the memory behind the entry at its physical address',
     'hardware_id == reserved[0] and reserved[1] <= address <= reserved[2]:',
     'hardware_id == reserved[0] and reserved[1] <= address:'),
    ('the device need not find its bytes', "    if reserved is not None and cases[5]['result'] != 0:", '    if False:'),
    ('the addresses of case 6 are not compared',
     '            addresses += [(cases[5], reserved[0]), (cases[6], reserved[1] + 1)]', '            addresses += []'),
    ('the functions that are passed through are not compared', '    if named != ([passed] if passed else []):',
     '    if False:'),
    ('a warning is not needed for a function that is passed through', '    if named != ([passed] if passed else []):',
     '    if named not in ([], [passed]):'),
    ('the end of the pass through is not compared', '    if [function for _, function in removed] != passed:',
     '    if False:'),
    ('the pass through may end before the memory is mapped',
     '    if removed and (not mapped or removed[0][0] < mapped[0]):', '    if False:'),
    ('the trace need not show the start of the unit',
     "        return {'problems': problems + ['the trace does not show the start of the unit']}\n"
     "    for event, arguments in events[started_at:]:",
     "        return {'problems': problems}\n    for event, arguments in events[started_at:]:"),
    ('the translation of the device at the start is not compared', '        if looks.get(function) != expected:',
     '        if looks.get(function, [])[1:] != expected[1:]:'),
    ('one invalidation is enough for the device', '        if looks.get(function) != expected:',
     '        if (looks.get(function) or [])[:3] != expected[:3]:'),
    ('other functions may be untranslated', "        if function not in passed and 'untranslated' in seen:",
     '        if False:'),
    ('a unit that is left alone may translate a function', "            if match is not None and match[4] == '0':",
     '            if match is not None:'),
    ('an unreadable switch of a function is accepted', "            if match is not None and match[4] == '0':",
     "            if match is None or match[4] == '0':"),
    ('events of a unit that is left alone are accepted',
     "    if counts:\n        problems.append(f'the trace has events of the unit",
     "    if False:\n        problems.append(f'the trace has events of the unit"),
)

# Mutations that make a check too strict. The test must refuse a passing run then.
STRICTER_MUTATIONS = (
    ('the switches that QEMU logs itself are counted', "            if match is not None and match[4] == '0':",
     '            if False:'),
)


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def check(iommu, serial, trace):
    """The problems of a log, with the checks that virtio_boot.py uses for faults."""
    if iommu == 'none':
        return runner.check_direct_testdev(serial, trace)['problems']
    domains, problems = runner.parse_domain_lines(serial)
    if iommu == LEFT_ALONE:
        policies = runner.ROOT_DMA_LINE.findall(serial)
        result = {'direct_policy': 'direct' in policies, 'translated_policy': 'translated' in policies}
        events = runner.read_trace_events(trace.splitlines())
        return problems + runner.check_vtd_unit_left_alone(serial, domains, events, result)['problems']
    prefixes = runner.VTD_FAULT_PATHS if iommu in VTD_KINDS else runner.SMMU_FAULT_PATHS
    fault_lines = [line for line in serial.splitlines() if any(prefix in line for prefix in prefixes)]
    events = runner.read_trace_events(trace.splitlines())
    reserved = runner.TESTDEV_RESERVED_MEMORY if iommu == RESERVED_MEMORY else None
    checked, fault_lines, events, _ = runner.check_testdev(
        'intel' if iommu in VTD_KINDS else iommu, serial, events, domains, fault_lines, [], reserved)
    errors = runner.VTD_ERROR_EVENTS if iommu in VTD_KINDS else runner.SMMU_ERROR_EVENTS
    problems += checked['problems']
    if reserved is not None:
        requester = runner.find_requester(events, 'iommu-testdev')
        translations = runner.check_vtd_translations(events, domains, (requester, *reserved))
        problems += translations['problems']
        problems += runner.check_reserved_memory(serial, domains, translations, requester, reserved)['problems']
        problems += runner.check_vtd_pass_through(serial, events, [requester])['problems']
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

    event = 'vtd_dmar_fault ' if iommu in VTD_KINDS else 'smmuv3_propagate_event '
    refused = [line for line in trace.splitlines() if event in line]
    expect(len(refused) == (RESERVED_REFUSED_ACCESSES if iommu == RESERVED_MEMORY else REFUSED_ACCESSES),
           f'{name}: {len(refused)} refused accesses in the trace')
    # The accesses of the cases 4 and 6 are only in the trace, as the kernel counts
    # the faults 3 and 5 without a line.
    lines = trace.splitlines()
    for index, position in enumerate([at for at, entry in enumerate(lines) if event in entry], start=1):
        refuse(serial, '\n'.join(lines[:position] + lines[position + 1:]) + '\n',
               f'refused access {index} is missing')
    sid = f'sid 0x{int(hardware_id):x} ' if iommu in VTD_KINDS else f'sid=0x{int(hardware_id):x}'
    other = refused[0].replace(sid, 'sid 0x40 ' if iommu in VTD_KINDS else 'sid=0x40')
    expect(other != refused[0], f'{name}: the trace line has no {sid}')
    refuse(serial, trace + other + '\n', 'a refused access of another device')
    refuse(serial, trace.replace(refused[0], other, 1), 'refused access 1 names another device')
    refuse(serial, trace + refused[0] + '\n', 'one refused access too many')
    if iommu in VTD_KINDS:
        record = line_with(trace, 'vtd_frr_new ')
        refuse(serial, without(trace, record), 'the unit dropped a fault')


def test_reserved_memory(name, serial, trace):
    """What a wrong table, a wrong kernel or a wrong driver would leave in a run of
    reserved-memory."""
    def refuse(text, events, reason):
        expect_refused(name, RESERVED_MEMORY, text, events, (serial, trace), reason)

    removed = line_with(serial, 'DMAR swap: removed ')
    installed = line_with(serial, 'DMAR swap: installed ')
    for line in (removed, installed, line_with(serial, 'DMAR swap: starting ')):
        refuse(without(serial, line), trace, f'missing line: {line}')
    refuse(without(serial, removed).replace(installed, installed + '\n' + removed, 1), trace,
           'the table was removed after the new one was installed')

    decoded = line_with(serial, 'DMAR: host address width')
    refuse(without(serial, decoded), trace, 'the kernel read no table')
    refuse(changed(serial, decoded, ' 1 reserved memory entries', ' 0 reserved memory entries'), trace,
           'the kernel read the table of QEMU')

    first, last = (f'0x{value:x}' for value in runner.TESTDEV_RESERVED_MEMORY)
    announced = line_with(serial, '__LogReservedMemory:')
    mapped = line_with(serial, '__MapFirmwareRange:')
    for line in (announced, mapped):
        refuse(without(serial, line), trace, f'missing line: {line}')
        refuse(serial.replace(line, line + '\n' + line, 1), trace, f'repeated line: {line}')
        refuse(changed(serial, line, first, '0x801000'), trace, f'another first byte: {line}')
        refuse(changed(serial, line, last, '0x801fff'), trace, f'another last byte: {line}')
    domain = re.search(r'domain (\d+) maps', mapped)[1]
    stranger = mapped.replace(f'domain {domain} ', 'domain 1 ')
    refuse(serial.replace(mapped, stranger, 1), trace, 'another domain maps the memory')
    refuse(serial.replace(mapped, mapped + '\n' + stranger, 1), trace, 'a second domain maps the memory')

    through = line_with(serial, 'IOMMU test device: case 6 ', 'went through')
    behind = line_with(serial, 'IOMMU test device: case 6 ', 'refused')
    refuse(without(serial, through), trace, 'the transfer to the reserved memory did not run')
    refuse(without(serial, behind), trace, 'the transfer behind the reserved memory did not run')
    refuse(changed(serial, through, 'went through', 'refused'), trace, 'the reserved memory was refused')
    refuse(changed(serial, behind, 'refused', 'went through'), trace, 'the page behind was not refused')
    refuse(changed(serial, through, 'result 0x0', 'result 0xdead0004'), trace, 'the bytes are somewhere else')
    refuse(serial.replace(f' at {first} ', ' at 0x900000 '), trace.replace(f'={first} ', '=0x900000 '),
           'case 6 used another page')
    refuse(serial.replace(' at 0x801000 ', ' at 0x802000 '),
           trace.replace('0x801000 ', '0x802000 ').replace('0x801000\n', '0x802000\n'),
           'case 6 did not use the page behind')

    translation = line_with(trace, 'vtd_dmar_translate ', f'iova {first} ')
    translations = [line for line in trace.splitlines() if line == translation]
    refuse(serial, trace.replace(translation + '\n', ''), f'{len(translations)} missing translations')
    refuse(serial, changed(trace, translation, f'gpa {first} ', 'gpa 0x7c000000 '), 'the memory is mapped elsewhere')
    refuse(serial, trace + translation.replace('00:03.00', '00:02.00') + '\n',
           'another device reaches the memory at its physical address')
    refuse(serial, trace + translation.replace(first, '0x900000') + '\n',
           'the device reaches other memory at its physical address')


def test_pass_through(name, serial, trace):
    """What a unit would leave that passes the wrong functions through, or for too long."""
    def refuse(text, events, reason):
        expect_refused(name, RESERVED_MEMORY, text, events, (serial, trace), reason)

    passed = line_with(serial, '__WarnFunctions:')
    removed = line_with(serial, '__RemovePassThrough:')
    mapped = line_with(serial, '__MapFirmwareRange:')
    for line in (passed, removed):
        refuse(without(serial, line), trace, f'missing line: {line}')
        refuse(serial.replace(line, line + '\n' + line, 1), trace, f'repeated line: {line}')
        refuse(changed(serial, line, '00:03.0', '00:02.0'), trace, f'another function: {line}')
    refuse(changed(serial, passed, '00:03.0', '00:02.0 00:03.0'), trace, 'a second function is passed through')
    refuse(changed(serial, passed, 'passes these functions through', 'can\'t pass through and refuses these functions'),
           trace, 'the unit can\'t pass a function through')
    refuse(without(serial, removed).replace(mapped, removed + '\n' + mapped, 1), trace,
           'the pass through ended before the memory was mapped')

    started = line_with(trace, 'vtd_dmar_enable ')
    refuse(serial, without(trace, started), 'the unit was not started')
    untranslated = line_with(trace, 'vtd_switch_address_space Device 00:03.0 ', 'enabled=0')
    translated = line_with(trace, 'vtd_switch_address_space Device 00:03.0 ', 'enabled=1')
    after = trace[trace.index(started):]
    before = trace[:trace.index(started)]
    refuse(serial, before + changed(after, untranslated, 'enabled=0', 'enabled=1'), 'the device was never passed through')
    refuse(serial, before + without(after, untranslated), 'the trace does not show the device at the start')
    refuse(serial, before + changed(after, translated, 'enabled=1', 'enabled=0'),
           'the old entry was still there after the first invalidation')
    invalidation = line_with(trace, 'vtd_inv_desc_cc_devices ', 'sid 0x18 ')
    refuse(serial, before + after.replace(invalidation + '\n' + translated + '\n', '', 1),
           'the new entry was written over the old one')
    other = line_with(after, 'vtd_switch_address_space Device 00:02.0 ', 'enabled=1')
    refuse(serial, before + changed(after, other, 'enabled=1', 'enabled=0'), 'another function is not translated')

    # The runs of the other cases use the same check with no function at all.
    events = runner.read_trace_events(trace.splitlines())
    expect(runner.check_vtd_pass_through(serial, events, [])['problems'],
           f'{name}: accepted: a function is passed through that no reserved memory entry names')
    rest = '\n'.join(line for line in trace.splitlines() if 'enabled=0' not in line)
    problems = runner.check_vtd_pass_through('', runner.read_trace_events(rest.splitlines()), [])['problems']
    expect(not problems, f'{name}: a run without a function that is passed through is refused: {problems}')


def test_left_alone(name, serial, trace):
    """What a kernel would leave that uses the unit of unsupported-unit."""
    def refuse(text, events, reason):
        expect_refused(name, LEFT_ALONE, text, events, (serial, trace), reason)

    for line in serial.splitlines():
        refuse(without(serial, line), trace, f'missing line: {line}')
    refuse(serial + '000009000 [debug-1-10] __StartWaitingUnits: IOMMU unit 0 started\n', trace,
           'the kernel started the unit')
    switch = line_with(trace, 'vtd_switch_address_space ', 'enabled=0')
    refuse(serial, changed(trace, switch, 'enabled=0', 'enabled=1'), 'the unit translates a function')
    refuse(serial, changed(trace, switch, 'enabled=0', 'enabled=?'), 'a switch of a function can\'t be read')
    refuse(serial, trace + 'vtd_dmar_enable enable 1\n', 'the trace shows the start of the unit')


def test_run(name, iommu, serial, trace):
    problems = check(iommu, serial, trace)
    if problems:
        FAILURES.append(f'{name}: a passing run is refused: {problems}')
        return
    if iommu == LEFT_ALONE:
        test_left_alone(name, serial, trace)
        return
    test_driver_lines(name, iommu, serial, trace)
    if iommu == 'none':
        test_direct_lines(name, serial, trace)
    else:
        test_faults(name, iommu, serial, trace)
    if iommu == RESERVED_MEMORY:
        test_reserved_memory(name, serial, trace)
        test_pass_through(name, serial, trace)


def cut_run(output, iommu):
    """The lines of a run that the checks read, as (serial log, trace)."""
    parts = (runner.TESTDEV_PREFIX, '__LogCreatedDomain:', 'DMA recovery: device ')
    event_parts = ('pci_cfg_write iommu-testdev ', 'iommu_testdev_')
    if iommu == RESERVED_MEMORY:
        parts += ('DMAR swap: ', 'DMAR: host address width', '__LogReservedMemory:', '__MapFirmwareRange:',
                  '__WarnFunctions:', '__RemovePassThrough:')
        event_parts += ('vtd_inv_desc_cc_devices ', 'vtd_dmar_translate dev 00:03.00 ', 'vtd_dmar_enable ',
                        'vtd_switch_address_space ')
    if iommu == LEFT_ALONE:
        parts = ('__CheckHardwareSupport:', '__LogUnit:', '__KeepSegmentBack:', '__StartWaitingUnits:',
                 '__LogCreatedDomain:', runner.IOMMU_FAULT_WORKER, 'acpi: PCI root ')
        event_parts = ('vtd_',)
    serial = (output / 'serial.log').read_text(errors='replace').splitlines()
    kept = [line for line in serial if any(part in line for part in (
        parts + runner.VTD_FAULT_PATHS + runner.SMMU_FAULT_PATHS))]
    trace = (output / 'trace.log').read_text(errors='replace').splitlines()
    events = [line for line in trace if any(part in line for part in (
        event_parts + runner.VTD_ERROR_EVENTS + runner.SMMU_ERROR_EVENTS))]
    # One configuration write is enough to find the device.
    writes = [line for line in events if 'pci_cfg_write ' in line]
    events = [line for line in events if line not in writes[:-1]]
    return '\n'.join(kept) + '\n', '\n'.join(events) + '\n'


def mutation_check():
    """Run this test with changed copies of virtio_boot.py. Each must fail."""
    source = (ROOT / 'testing/virtio_boot.py').read_text()
    test = Path(__file__).read_text()
    mutations = [(*mutation, ': accepted: ') for mutation in MUTATIONS]
    mutations += [(*mutation, ': a passing run is refused: ') for mutation in STRICTER_MUTATIONS]
    for reason, before, after, failure in mutations:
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
        if result.returncode != 1 or failure not in result.stdout:
            raise RuntimeError(f'Undetected regression: {reason}\n{result.stdout}{result.stderr}')
        print(f'Rejected mutation: {reason}', flush=True)
    print(f'{len(mutations)} mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', type=Path, help='Output directory of a virtio_boot.py run')
    parser.add_argument('--record', metavar='NAME', choices=sorted(RUNS),
                        help='With --check: write the excerpt of this name from the run')
    parser.add_argument('--iommu', choices=['none', 'intel', RESERVED_MEMORY, LEFT_ALONE, 'smmuv3'], default='none',
                        help=f'With --check: the --iommu value of the run, or {RESERVED_MEMORY} for a run of '
                             f'--vtd-case reserved-memory or reserved-memory-caching, or {LEFT_ALONE} for one '
                             'of --vtd-case unsupported-unit')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    if args.record and not args.check:
        parser.error('--record needs --check')

    if args.check:
        iommu = RUNS[args.record] if args.record else args.iommu
        serial, trace = cut_run(args.check, iommu)
        test_run(args.check.name, iommu, serial, trace)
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
