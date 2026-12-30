#!/usr/bin/env python3
"""Run testing/device_match_test.c, the host test of deviced's driver matching.

With --mutation-check, each mutation of services/deviced/core/match.c must
make the test fail: the rules it breaks are the ones the B3 stage of
docs/acpi-device-bus-design.md depends on.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MATCH = ROOT / 'services/deviced/core/match.c'

# Each mutation: a name, the exact text in match.c, and its replacement.
MUTATIONS = [
    # ACPI devices matched against the Device Tree list.
    ('acpi uses compatibles',
     '__MatchFirmwareIds(&configuration->AcpiIds, identification, ACPI_DEVICE_MAX_IDS)',
     '__MatchFirmwareIds(&configuration->Compatibles, identification, ACPI_DEVICE_MAX_IDS)'),
    # The score no longer follows the device's order (a _CID could win).
    ('score ignores position', '                best = rank;', '                best = 1;'),
    # The last match wins instead of the first.
    ('last match wins', '            if (!best && strlen(name->Name) == length &&',
     '            if (strlen(name->Name) == length &&'),
    # The length of the ACPI list is not checked.
    ('acpi length unchecked', '        identification->FirmwareIdLength > limit) {',
     '        0) {'),
    # A prefix of a name counts as a match.
    ('prefix matches', '            if (!best && strlen(name->Name) == length &&',
     '            if (!best && strlen(name->Name) >= length &&'),
    # An empty entry is not refused.
    ('empty entry accepted', '        if (end == NULL || end == entry) {', '        if (end == NULL) {'),
    # An ACPI device falls back to the numeric bus identity.
    ('acpi falls back to bus', '        case DriverIdentityAcpi:\n',
     '        case DriverIdentityAcpi:\n            score = __MatchBusDevice(configuration, identification);\n            if (score) break;\n'),
]


def build(directory, source=None):
    binary = Path(directory) / 'test'
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DMOLLENOS',
               '-D__time64_t=int64_t', '-fms-extensions', '-Wno-macro-redefined',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    command += ['-I' + str(ROOT / path) for path in
                ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
                 'librt/libddk/system/include', 'services/deviced/include', 'services/deviced/core')]
    if source is not None:
        command.append(f'-DMATCH_SOURCE="{source}"')
    command += [str(ROOT / 'testing/device_match_test.c'), '-o', str(binary)]
    subprocess.run(command, check=True)
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-device-match-') as directory:
        subprocess.run([str(build(directory))], check=True, timeout=30)
        if not args.mutation_check:
            return
        original = MATCH.read_text()
        for name, before, after in MUTATIONS:
            if original.count(before) != 1:
                raise SystemExit(f'mutation anchor missing or repeated: {name}')
            mutant = Path(directory) / 'match-mutant.c'
            mutant.write_text(original.replace(before, after))
            binary = build(directory, mutant)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            if result.returncode == 0:
                raise SystemExit(f'Mutation survived: {name}')
            # A check line, or the sanitizer catching a read past the list.
            if 'line ' not in result.stdout and 'AddressSanitizer' not in result.stderr:
                raise SystemExit(f'Mutation {name} failed without a check line: {result.stdout}{result.stderr}')
            print(f'Rejected mutation: {name}')


if __name__ == '__main__':
    main()
