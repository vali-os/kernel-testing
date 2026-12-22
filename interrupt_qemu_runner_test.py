"""Exercise the actual boot runner with a deterministic clock and QEMU process."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import interrupt_qemu_test as runner


# A passing log of the one-shot EDU driver on line 20 (0x3: described and level).
ONESHOT_LINES = ('EDU one-shot reserved: line=20 pin=1 flags=0x3 handler=driver',) + \
    runner.EDU_ONESHOT_STEPS[:5] + \
    ('EDU one-shot reserved: line=20 pin=1 flags=0x3 handler=default',) + \
    runner.EDU_ONESHOT_STEPS[5:] + (runner.EDU_ONESHOT_PASS,)

# What follows when the driver ends with its line held.
ONESHOT_END_LINES = (
    '000030000 [warn-edu] EDU one-shot end with interrupts: ending the driver with line=20 held, status=0x1',
    '000030100 [debug-kernel] InterruptReleaseProcess: process 40: released 1 groups and 0 bus callbacks, '
    'disabled 0 groups of other processes, 0 failures',
    '000030200 [notice-deviced] __DriverExitJob: driver 3 (/initfs/modules/edu-msi.dll) process 40 ended '
    'with exit code 0, 1 devices',
    '000030300 [notice-deviced] __PciDriverLost: 0:0:16.0 bus mastering off, MSI unused, MSI-X unused',
    '000030400 [notice-deviced] DmDeviceDriverLost: device 9 (bus) is unbound: requests returned, '
    'DMA lease released, bus state released',
    '000060000 [warn-next] EDU next user: reserved line=20 flags=0x10',
    '000060100 [warn-next] EDU next user: line=20 flags=0x10 deliveries=8',
    '000060200 [warn-next] EDU next user: line=20 flags=0x0 deliveries=8',
    '000060300 [warn-next] EDU next user self-test: PASS',
)


class BootRunnerTest(unittest.TestCase):
    def run_boot(self, milestones=None, failure_at=None, exit_at=None,
                 timeout=100, edu=True, rocker=False, failure_marker='MSSync timeout',
                 kernel_selftest=True, intx=False, disk=False, extra=()):
        milestones = milestones if milestones is not None else {
            'Interrupt allocation self-test: PASS': 0,
            'Interrupt allocation self-test: CPUs=4 ': 0,
            'CpuCoreStart 1 is online': 0,
            'CpuCoreStart 2 is online': 0,
            'CpuCoreStart 3 is online': 0,
            'EDU MSI claims: skipped': 50,
            'EDU MSI self-test: PASS': 50,
            'storage ready': 50,
        }
        self.now = 0

        class Process:
            returncode = 1
            stopped = False

            def poll(process):
                return 1 if process.stopped or (
                    exit_at is not None and self.now >= exit_at) else None

            def terminate(process):
                process.stopped = True

            def wait(process, timeout):
                pass

        process = Process()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            variables = root / 'original-vars.fd'
            variables.write_bytes(b'firmware')
            output = root / 'boot'

            def serial_text():
                text = '\n'.join(marker for marker, at in milestones.items()
                                 if self.now >= at)
                if failure_at is not None and self.now >= failure_at:
                    text += '\n' + failure_marker
                return text

            def sleep(seconds):
                self.now += seconds
                (output / 'serial.log').write_text(serial_text())

            def launch(*args, **kwargs):
                self.command = args[0]
                (output / 'serial.log').write_text(serial_text())
                return process

            arguments = [
                'interrupt_qemu_test.py', '--qemu', str(root / 'qemu'),
                '--code', str(root / 'code.fd'), '--vars', str(variables),
                '--esp', str(root / 'esp'), '--output', str(output),
                '--smp', '4', '--require', 'storage ready',
                '--timeout', str(timeout),
            ]
            if edu:
                arguments.append('--edu')
            if rocker:
                arguments.append('--rocker')
            if kernel_selftest:
                arguments.append('--kernel-selftest')
            if intx:
                arguments.append('--intx')
            if intx or disk:
                arguments += ['--disk', str(root / 'disk.img')]
            arguments += extra
            try:
                with patch('sys.argv', arguments), \
                        patch.object(runner.subprocess, 'Popen', side_effect=launch), \
                        patch.object(runner.time, 'monotonic', side_effect=lambda: self.now), \
                        patch.object(runner.time, 'sleep', side_effect=sleep), \
                        contextlib.redirect_stdout(io.StringIO()):
                    runner.main()
            finally:
                self.assertIsNotNone(process.poll(), 'QEMU must be cleaned up')
                self.assertEqual(variables.read_bytes(), b'firmware')

    def test_late_userspace_gets_full_observation(self):
        self.run_boot()
        self.assertEqual(self.now, 90)

    def test_delayed_failure_after_readiness_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'Kernel boot failed'):
            self.run_boot(failure_at=60)
        self.assertEqual(self.now, 60)

    def test_each_required_milestone_starts_observation(self):
        markers = [
            'Interrupt allocation self-test: PASS',
            'Interrupt allocation self-test: CPUs=4 ',
            'CpuCoreStart 1 is online', 'CpuCoreStart 2 is online',
            'CpuCoreStart 3 is online', 'EDU MSI claims: skipped', 'EDU MSI self-test: PASS',
            'storage ready',
        ]
        for late in markers:
            with self.subTest(late=late):
                self.run_boot(milestones={marker: 50 if marker == late else 0
                                          for marker in markers})
                self.assertEqual(self.now, 90)

    def test_startup_cannot_consume_overall_timeout(self):
        with self.assertRaisesRegex(RuntimeError, 'before timeout'):
            self.run_boot(timeout=70)
        self.assertEqual(self.now, 70)

    def test_failure_at_acceptance_boundary_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'Kernel boot failed'):
            self.run_boot(failure_at=90)

    def test_exit_at_acceptance_boundary_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'QEMU exited'):
            self.run_boot(exit_at=90)

    def test_edu_is_optional_without_flag(self):
        markers = {
            'Interrupt allocation self-test: PASS': 0,
            'Interrupt allocation self-test: CPUs=4 ': 0,
            'CpuCoreStart 1 is online': 0,
            'CpuCoreStart 2 is online': 0,
            'CpuCoreStart 3 is online': 0,
            'storage ready': 0,
        }
        self.run_boot(milestones=markers, edu=False)
        self.assertEqual(self.now, 40)
        with self.assertRaisesRegex(RuntimeError, 'before timeout'):
            self.run_boot(milestones=markers)

    def test_rocker_requires_its_own_delivery_marker(self):
        markers = {
            'Interrupt allocation self-test: PASS': 0,
            'Interrupt allocation self-test: CPUs=4 ': 0,
            'CpuCoreStart 1 is online': 0,
            'CpuCoreStart 2 is online': 0,
            'CpuCoreStart 3 is online': 0,
            'EDU MSI claims: skipped': 0,
            'EDU MSI self-test: PASS': 0,
            'storage ready': 0,
        }
        with self.assertRaisesRegex(RuntimeError, 'before timeout'):
            self.run_boot(milestones=markers, rocker=True)
        markers['ROCKER MSI-X self-test: PASS'] = 50
        self.run_boot(milestones=markers, rocker=True)
        self.assertEqual(self.now, 90)
        with self.assertRaisesRegex(RuntimeError, 'Kernel boot failed'):
            self.run_boot(milestones=markers, rocker=True, failure_at=90,
                          failure_marker='ROCKER MSI-X self-test: FAILED')

    def test_current_kernel_requires_device_delivery_without_apic_test(self):
        markers = {
            'CpuCoreStart 1 is online': 0,
            'CpuCoreStart 2 is online': 0,
            'CpuCoreStart 3 is online': 0,
            'EDU MSI claims: skipped': 0,
            'EDU MSI self-test: PASS': 0,
            'ROCKER MSI-X self-test: PASS': 50,
            'storage ready': 0,
        }
        self.run_boot(milestones=markers, kernel_selftest=False, rocker=True)
        self.assertEqual(self.now, 90)
        del markers['ROCKER MSI-X self-test: PASS']
        with self.assertRaisesRegex(RuntimeError, 'before timeout'):
            self.run_boot(milestones=markers, kernel_selftest=False, rocker=True)

    def test_intx_requires_callback_and_consumed_completion(self):
        markers = {
            'CpuCoreStart 1 is online': 0,
            'CpuCoreStart 2 is online': 0,
            'CpuCoreStart 3 is online': 0,
            'storage ready': 0,
            'OnEvent interrupt status=0x1': 0,
            'VirtioSplitQueuePoll queue=0': 50,
        }
        self.run_boot(milestones=markers, kernel_selftest=False, edu=False, intx=True)
        self.assertEqual(self.now, 90)
        self.assertIn('virtio-blk-pci,drive=osdisk,vectors=0', self.command)
        self.run_boot(milestones=markers, kernel_selftest=False, edu=False, disk=True)
        self.assertIn('virtio-blk-pci,drive=osdisk', self.command)
        self.assertFalse(any('vectors=0' in argument for argument in self.command))
        for missing in ('OnEvent interrupt status=0x1', 'VirtioSplitQueuePoll queue=0'):
            with self.subTest(missing=missing), self.assertRaisesRegex(RuntimeError, 'before timeout'):
                self.run_boot(milestones={key: at for key, at in markers.items() if key != missing},
                              kernel_selftest=False, edu=False, intx=True)

    def run_oneshot(self, lines, extra=()):
        milestones = {f'CpuCoreStart {cpu} is online': 0 for cpu in (1, 2, 3)}
        milestones['storage ready'] = 0
        milestones.update({line: 50 for line in lines})
        self.run_boot(milestones=milestones, kernel_selftest=False,
                      extra=['--oneshot', '--machine', 'q35', *extra])

    def test_oneshot_accepts_the_exact_steps(self):
        self.run_oneshot(ONESHOT_LINES)
        self.assertEqual(self.now, 90)
        self.assertIn('q35', self.command)
        self.assertIn('edu,addr=0x10', self.command)
        self.assertFalse(any('e1000' in argument for argument in self.command))

    def test_oneshot_requires_each_line(self):
        for missing in ONESHOT_LINES:
            message = 'before timeout' if missing == runner.EDU_ONESHOT_PASS else 'one-shot \\['
            with self.subTest(missing=missing), self.assertRaisesRegex(RuntimeError, message):
                self.run_oneshot([line for line in ONESHOT_LINES if line != missing])

    def test_oneshot_requires_the_counts(self):
        for good, bad in (('deliveries=1 status=0x1', 'deliveries=2 status=0x1'),
                          ('deliveries=1 status=0x1', 'deliveries=1 status=0x0'),
                          ('deliveries=64', 'deliveries=65'), ('deliveries=2 with', 'deliveries=1 with'),
                          ('answer=0', 'answer=7'), ('events=2', 'events=3')):
            with self.subTest(bad=bad), self.assertRaisesRegex(RuntimeError, 'one-shot \\['):
                self.run_oneshot([line.replace(good, bad) for line in ONESHOT_LINES])

    def test_oneshot_checks_the_order_and_the_line(self):
        text = '\n'.join(ONESHOT_LINES)
        self.assertEqual(runner.check_oneshot(text), {'line': 20, 'trigger_flags': 3, 'problems': []})
        swapped = list(ONESHOT_LINES)
        swapped[1], swapped[2] = swapped[2], swapped[1]
        self.assertTrue(runner.check_oneshot('\n'.join(swapped))['problems'])
        self.assertTrue(runner.check_oneshot(text.replace('flags=0x3', 'flags=0x1'))['problems'])
        self.assertTrue(runner.check_oneshot(text.replace('line=20', 'line=21', 1))['problems'])

    def test_oneshot_failure_ends_the_run(self):
        for marker in ('EDU one-shot self-test: FAILED', runner.NEXT_USER_FAILED):
            with self.subTest(marker=marker), self.assertRaisesRegex(RuntimeError, 'Kernel boot failed'):
                self.run_oneshot(ONESHOT_LINES + (marker,))

    def test_oneshot_end_requires_the_next_user_of_the_line(self):
        lines = ONESHOT_LINES + ONESHOT_END_LINES
        extra = ['--end-with-interrupts']
        self.run_oneshot(lines, extra)
        self.assertIn('e1000,addr=0x14,romfile=', self.command)
        with self.assertRaisesRegex(RuntimeError, 'before timeout'):
            self.run_oneshot(lines[:-1], extra)
        for good, bad in (('user: line=20', 'user: line=21'), ('deliveries=8', 'deliveries=7'),
                          ('flags=0x0 ', 'flags=0x10 ')):
            with self.subTest(bad=bad), self.assertRaisesRegex(RuntimeError, 'next user \\['):
                self.run_oneshot([line.replace(good, bad) for line in lines], extra)
        early = ONESHOT_LINES + (ONESHOT_END_LINES[5],) + ONESHOT_END_LINES[:5] + ONESHOT_END_LINES[6:]
        with self.assertRaisesRegex(RuntimeError, 'next user \\['):
            self.run_oneshot(early, extra)

    def test_oneshot_end_checks_the_cleanup(self):
        text = '\n'.join(ONESHOT_LINES + ONESHOT_END_LINES)
        self.assertEqual(runner.check_end_with_interrupts(text, True)['problems'], [])
        for good, bad in (('0 failures', '1 failures'), ('released 1 groups', 'released 0 groups'),
                          ('MSI unused,', 'MSI released,'), ('exit code 0', 'exit code 1')):
            with self.subTest(bad=bad):
                self.assertTrue(runner.check_end_with_interrupts(text.replace(good, bad), True)['problems'])
        stopped = text + '\n__PciStopDma: 0:0:16.0 bus mastering off, its DMA is stopped'
        self.assertTrue(runner.check_end_with_interrupts(stopped, True)['problems'])

    def test_oneshot_refuses_other_self_tests(self):
        for edu, extra in ((False, ['--oneshot']), (True, ['--oneshot', '--sleep-probe']),
                           (True, ['--arch', 'arm64', '--machine', 'q35'])):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), \
                    patch('sys.argv', ['interrupt_qemu_test.py', '--qemu', 'q', '--code', 'c', '--vars', 'v',
                                       '--esp', 'e', '--output', 'o', *(['--edu'] if edu else []), *extra]), \
                    self.assertRaises(SystemExit):
                runner.main()


if __name__ == '__main__':
    unittest.main()
