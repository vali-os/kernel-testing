#!/usr/bin/env python3
"""Check how testing/power_boot.py judges the stop of the VT-d unit, without QEMU.

testing/power-boot/ holds excerpts of real runs: the serial log, cut to the
lines that the check reads, and the QEMU trace of the unit. The excerpts of the
passing runs must pass. negative-reboot is a run with a kernel that did not turn
the unit off, so only QEMU's own reset did, and it must fail. A copy with one
line missing, added or moved must fail the checks that are about it.

--record NAME --run DIRECTORY cuts a new excerpt from the output directory of a
run. --mutation-check changes the checks of power_boot.py in copies, and this
test must notice each change. Run from anywhere.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import power_boot as runner  # noqa: E402  The functions under test.

EXCERPTS = ROOT / 'testing/power-boot'
# The excerpts, each with the --mode and --iommu value of its run.
RUNS = {
    'off': ('off', 'intel'),
    'reboot': ('reboot', 'intel'),
    'shutdown': ('shutdown', 'intel'),
    'refused': ('refused', 'intel'),
    'negative-reboot': ('reboot', 'intel'),
    'pc-reboot': ('reboot', 'none'),
}
# The modes of the excerpts in which the kernel turned the unit off.
STOPPED = ('off', 'reboot', 'shutdown')

# What an excerpt keeps of the serial log.
SERIAL_PARTS = ('__LogUnit: VT-d unit at', '__StartWaitingUnits:', 'the IOMMU fault worker polls',
                'powertest: calling SystemPower', 'ScSystemPower:', 'ArchPlatformPower:', 'VTDUnitStop:')

STOP_LINE = 'VTDUnitStop: unit at'
TRACE_OFF = 'vtd_dmar_enable enable 0'
TRACE_OFF_WRITE = 'vtd_reg_write_gcmd status 0xc4000000 value 0x4000000'

FAILURES = []

# A mutation of power_boot.py: what it breaks, the text and its replacement.
MUTATIONS = (
    ('a missing or second stop line is accepted',
     "checks['one_unit_stop_line'] = len(stopped) == 1", "checks['one_unit_stop_line'] = True"),
    ('a second stop line is accepted',
     "checks['one_unit_stop_line'] = len(stopped) == 1", "checks['one_unit_stop_line'] = len(stopped) >= 1"),
    ('a stop line before the cores halted is accepted',
     'and stopped[0].start() > halting.start())', 'and stopped[0].start() != halting.start())'),
    ('the unit of the stop line is not compared',
     "                                          == [address for address, _, _ in unit['waiting']])",
     "                                          or True)"),
    ('a unit that did not start is accepted', "checks = {'unit_started': not unit['problems'],",
     "checks = {'unit_started': True,"),
    ('the start of the second boot counts',
     'text[:halting.start()] if halting else text)', 'text)'),
    ('a trace without the start of the unit is accepted',
     "trace['on_write'] is not None and trace['on'] is not None}", 'True}'),
    ('a stop line without an IOMMU is accepted',
     "return {'no_unit_stop_line': not stopped}, evidence", "return {'no_unit_stop_line': True}, evidence"),
    ('a stop line of a refused call is accepted',
     "checks['no_unit_stop_line'] = not stopped\n", "checks['no_unit_stop_line'] = True\n"),
    ('translation may go off after a refused call',
     "checks['trace_translation_stayed_on'] = (trace['off_writes'] == 0 and trace['offs'] == 0\n",
     "checks['trace_translation_stayed_on'] = (True\n"),
    ('a reset after a refused call is accepted',
     "                                                 and trace['end'] is None)",
     '                                                 )'),
    ('the write of the guest is not needed',
     "(trace['off_writes'] == 1 and trace['offs'] == 1\n                                                    "
     "and trace['off_write'][0] < trace['off'][0])", "trace['offs'] == 1"),
    ('the effect of the write is not needed',
     "(trace['off_writes'] == 1 and trace['offs'] == 1\n                                                    "
     "and trace['off_write'][0] < trace['off'][0])", "trace['off_writes'] == 1"),
    ('the trace is read past the reset',
     "            seen['end'] = [number, line.strip()]\n            break",
     "            seen['end'] = seen['end'] or [number, line.strip()]"),
    ('a trace without the reset or power-off is accepted',
     "trace['end'] is not None and end in trace['end'][1]", 'True'),
    ('any end of the machine is accepted',
     "trace['end'] is not None and end in trace['end'][1]", "trace['end'] is not None"),
)


def failed_checks(mode, iommu, serial, trace):
    """The names of the checks that a run with these lines fails."""
    checks, _ = runner.check_unit_stop(mode, iommu, '\n'.join(serial) + '\n', trace if iommu == 'intel' else None)
    return sorted(name for name, passed in checks.items() if not passed)


def expect(name, change, found, expected):
    if found != expected:
        FAILURES.append(f'{name}: {change}: the failed checks are {found}, not {expected}')


def without(lines, part):
    return [line for line in lines if part not in line]


def moved(lines, part, position):
    """The lines with the one line that holds part at another position."""
    line = next(line for line in lines if part in line)
    rest = [entry for entry in lines if entry is not line]
    return rest[:position] + [line] + rest[position:]


def position_of(lines, part, occurrence=0):
    return [index for index, line in enumerate(lines) if part in line][occurrence]


def test_stopped_run(name, mode, serial, trace):
    """A run in which the kernel turned the unit off, and wrong copies of it."""
    def check(change, changed_serial, changed_trace, *expected):
        expect(name, change, failed_checks(mode, 'intel', changed_serial, changed_trace), sorted(expected))

    stop = next(line for line in serial if STOP_LINE in line)
    end = 'vtd_reset_exit' if mode in runner.REBOOT_MODES else 'qemu_system_shutdown_request'
    # The first reset of the trace is QEMU's start.
    end_at = position_of(trace, end, 1 if mode in runner.REBOOT_MODES else 0)

    check('unchanged', serial, trace)

    # The serial log.
    check('no stop line', without(serial, STOP_LINE), trace, 'one_unit_stop_line', 'stop_line_after_cores_halted',
          'stop_line_names_the_unit')
    check('two stop lines', serial + [stop], trace, 'one_unit_stop_line', 'stop_line_names_the_unit')
    check('the stop line before the cores halted', moved(serial, STOP_LINE, position_of(serial, 'asked to halt')), trace,
          'stop_line_after_cores_halted')
    check('the stop line of another unit', [line.replace('unit at fed90000 no', 'unit at fed91000 no') for line in serial],
          trace, 'stop_line_names_the_unit')
    started = next(line for line in serial if 'IOMMU unit 0 started' in line)
    check('no start of the unit', without(serial, 'IOMMU unit 0 started'), trace, 'unit_started')
    check('the unit starts in the second boot only', without(serial, 'IOMMU unit 0 started') + [started], trace,
          'unit_started')

    # The trace.
    off_checks = ('trace_guest_turned_translation_off',)
    check('translation never goes off', serial, without(without(trace, TRACE_OFF), TRACE_OFF_WRITE), *off_checks)
    check('no write of the guest', serial, without(trace, TRACE_OFF_WRITE), *off_checks)
    check('a write without an effect', serial, without(trace, TRACE_OFF), *off_checks)
    late = [line for line in trace if TRACE_OFF in line or TRACE_OFF_WRITE in line]
    kept = without(without(trace, TRACE_OFF), TRACE_OFF_WRITE)
    end_kept = end_at - len(late)
    check('translation goes off after the end of the machine only', serial,
          kept[:end_kept + 1] + late + kept[end_kept + 1:], *off_checks)
    check('no end of the machine', serial, trace[:end_at], 'trace_machine_ended_after')
    other = 'qemu_system_shutdown_request reason=6' if mode in runner.REBOOT_MODES else 'vtd_reset_exit '
    check('another end of the machine', serial, trace[:end_at] + [other], 'trace_machine_ended_after')
    check('an empty trace', serial, [], 'trace_guest_turned_translation_off', 'trace_guest_turned_translation_on',
          'trace_machine_ended_after')


def test_refused_run(name, serial, trace, stop, off):
    """A run in which the call was refused, and wrong copies of it."""
    def check(change, changed_serial, changed_trace, *expected):
        expect(name, change, failed_checks('refused', 'intel', changed_serial, changed_trace), sorted(expected))

    check('unchanged', serial, trace)
    check('a stop line', serial + [stop], trace, 'no_unit_stop_line')
    check('translation goes off', serial, trace + off, 'trace_translation_stayed_on')
    check('the machine resets', serial, trace + ['vtd_reset_exit '], 'trace_translation_stayed_on')


def test_excerpts():
    logs = {name: tuple((EXCERPTS / f'{name}.{kind}.txt').read_text().splitlines() for kind in ('serial', 'trace'))
            for name in RUNS}
    for name in STOPPED:
        test_stopped_run(name, RUNS[name][0], *logs[name])

    stop = next(line for line in logs['off'][0] if STOP_LINE in line)
    off = [line for line in logs['off'][1] if TRACE_OFF in line or TRACE_OFF_WRITE in line]
    test_refused_run('refused', *logs['refused'], stop, off)

    # QEMU's own reset turns translation off as well. It must not count.
    expect('negative-reboot', 'unchanged', failed_checks('reboot', 'intel', *logs['negative-reboot']),
           ['one_unit_stop_line', 'stop_line_after_cores_halted', 'stop_line_names_the_unit',
            'trace_guest_turned_translation_off'])

    # Without a unit no kernel may log its stop.
    serial = logs['pc-reboot'][0]
    expect('pc-reboot', 'unchanged', failed_checks('reboot', 'none', serial, []), [])
    expect('pc-reboot', 'a stop line', failed_checks('reboot', 'none', serial + [stop], []), ['no_unit_stop_line'])


def record(name, run):
    """Cuts the excerpt of this name from the output directory of a run."""
    EXCERPTS.mkdir(exist_ok=True)
    with (run / 'serial.log').open(errors='replace') as serial:
        kept = [line for line in serial if any(part in line for part in SERIAL_PARTS)]
    (EXCERPTS / f'{name}.serial.txt').write_text(''.join(kept))
    trace = run / 'trace.log'
    events = []
    if trace.exists():
        with trace.open(errors='replace') as lines:
            events = [line for line in lines if any(event in line for event in runner.UNIT_TRACE_EVENTS)]
    (EXCERPTS / f'{name}.trace.txt').write_text(''.join(events))


def mutation_check():
    """Run this test with changed copies of power_boot.py. Each must fail."""
    source = (ROOT / 'testing/power_boot.py').read_text()
    test = Path(__file__).read_text()
    for reason, before, after in MUTATIONS:
        if source.count(before) != 1:
            raise RuntimeError(f'The text of the mutation is not in power_boot.py once: {reason}')
        with tempfile.TemporaryDirectory(prefix='vali-power-boot-test-') as directory:
            testing = Path(directory) / 'testing'
            testing.mkdir()
            (testing / 'power_boot.py').write_text(source.replace(before, after))
            (testing / Path(__file__).name).write_text(test)
            (testing / 'power-boot').symlink_to(EXCERPTS)
            # The other modules that power_boot.py imports come from the tree.
            result = subprocess.run([sys.executable, str(testing / Path(__file__).name)], capture_output=True,
                                    text=True, timeout=60, env={**os.environ, 'PYTHONPATH': str(ROOT / 'testing')})
        if result.returncode != 1 or 'the failed checks are' not in result.stdout:
            raise RuntimeError(f'Undetected regression: {reason}\n{result.stdout}{result.stderr}')
        print(f'Rejected mutation: {reason}', flush=True)
    print(f'{len(MUTATIONS)} mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--record', metavar='NAME', choices=sorted(RUNS), help='Write the excerpt of this name')
    parser.add_argument('--run', type=Path, help='With --record: the output directory of a power_boot.py run')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    if (args.record is None) != (args.run is None):
        parser.error('--record and --run need each other')
    if args.record:
        record(args.record, args.run)
        return

    test_excerpts()
    for failure in FAILURES:
        print('FAILED:', failure)
    if FAILURES:
        sys.exit(1)
    print('unit stop checks of power_boot.py: passed', flush=True)
    if args.mutation_check:
        mutation_check()


if __name__ == '__main__':
    main()
