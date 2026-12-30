"""Test the requests of deviced to controller drivers on a POSIX host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'services/deviced/dependency/controller/calls.c'
CONTRACTS = ('clock', 'firmware', 'gpio', 'pins', 'power_domain', 'reset')

# Each mutation is: name, the exact text in calls.c, its replacement. Each must
# fail a check of controller_calls_test.c.
MUTATIONS = (
    ('ended controller asked',
     '    if (!DmControllerIsWorking(controller)) {',
     '    if (0) {'),
    ('unsent request waited for',
     '    if (sent != 0) {',
     '    if (0) {'),
    ('lost driver kept',
     '    return DmControllerEndIfDriverLost(request->Controller, status);',
     '    return status;'),
    ('OS_ECONNABORTED from the driver ignored',
     '    return DmControllerEndIfDriverLost(request->Controller, result);',
     '    return result;'),
    ('undecoded answer used',
     '    if (decoded != 0) {',
     '    if (0) {'),
    ('undecoded answer ends the controller',
     'request->Controller->Target.DeviceId, OS_EPROTOCOL);\n    return OS_EPROTOCOL;',
     'request->Controller->Target.DeviceId, OS_EPROTOCOL);\n    return OS_ECONNABORTED;'),
    ('request without a deadline not abandoned',
     '        RequestAbandon(context, request);\n',
     ''),
    ('display stop with the common deadline',
     '        DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS\n    );',
     '        DM_CONTROLLER_CALL_DEADLINE_MS\n    );'),
    ('wrong driver asked',
     'VALI_MSG_INIT_HANDLE(controller->Target.DriverHandle)',
     'VALI_MSG_INIT_HANDLE(controller->Target.DeviceId)'),
    ('number missing in the log',
     '        .Number = number,\n',
     ''),
    ('wrong name of one request',
     '&request, controller, "reset assert", line',
     '&request, controller, "reset deassert", line'),
    ('assert sent as deassert',
     '    sent = ctt_reset_assert(',
     '    sent = ctt_reset_deassert('),
    ('output of a failed request written',
     '    status = __RequestEnd(&request, decoded, result);\n    if (status == OS_EOK) {\n        *value = level;',
     '    status = __RequestEnd(&request, decoded, result);\n    if (1) {\n        *value = level;'),
    ('clock state not reduced to 0 or 1',
     '        *enabled = running != 0;',
     '        *enabled = running;'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='vali-controller-calls-') as directory:
    for contract in CONTRACTS:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / f'protocols/contracts/{contract}.gr'),
                        '--out', directory, '--lang-c', '--client'], check=True)
    binary = str(Path(directory) / 'test')
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
               '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DVALI',
               '-DMOLLENOS', '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-I' + directory]
    # deviced first: its firmware/acpi headers have the names of the kernel's.
    command += ['-I' + str(ROOT / path) for path in
                ('services/deviced', 'services/deviced/include', 'kernel/include', 'boot/include',
                 'librt/libc/include', 'librt/libos/include', 'librt/libfdt/include', 'librt/libddk/system/include',
                 'librt/libds/include', 'librt/libgracht/include', 'librt/libacpi/source/include')]
    command += [str(ROOT / 'testing/controller_calls_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, timeout=60)

    if args.mutation_check:
        source = SOURCE.read_text()
        mutant = Path(directory) / 'calls-mutant.c'
        for name, before, after in MUTATIONS:
            assert source.count(before) == 1, before
            mutant.write_text(source.replace(before, after))
            subprocess.run(command + [f'-DCONTROLLER_CALLS_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=60)
            if result.returncode == 0:
                raise SystemExit('Mutation survived: ' + name)
            if not any(line.startswith('line ') for line in result.stdout.splitlines()):
                raise SystemExit('Mutation failed no check: ' + name + '\n' + result.stderr)
            print('Mutation rejected: ' + name)
