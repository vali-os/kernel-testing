"""Pin what deviced's parser of driver manifests makes of each input.

The parser (services/deviced/core/configparser.c) decides which driver a device
gets. testing/driver_manifest_record.txt holds a list of inputs, each with the
result: the log lines, accepted or refused, and the parsed fields. The
inputs are every manifest under modules/ and testing/modules, and small
manifests that bring the parser into each of its states and meet it there with
each kind of YAML event.

This test and testing/firmware/platform-test.sh link the libyaml of the host
(-lyaml), not the copy in librt/libyaml. A few recorded lines hold an error text
of that library. testing/capability_manifest_test.py builds the copy.

--record writes the results of today's parser into the record. Use it after a
change that is meant to change a result, or after a change to a manifest, and
review the difference.
"""
import argparse
import difflib
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PARSER = ROOT / 'services/deviced/core/configparser.c'
RECORD = ROOT / 'testing/driver_manifest_record.txt'
MANIFEST_FOLDERS = ('modules', 'testing/modules')

# Each mutation is: name, the exact text in configparser.c, its replacement.
# Each must change a recorded result.
MUTATIONS = (
    ('key spelled differently', 'strcmp(value, "register-windows") == 0', 'strcmp(value, "register-window") == 0'),
    ('field spelled differently', 'strcmp(value, "controller-clock") == 0', 'strcmp(value, "controller_clock") == 0'),
    ('refused route number kept',
     "    if (end == value || *end != '\\0' || errno != 0 || result > UINT32_MAX) {",
     '    if (end == value || errno != 0 || result > UINT32_MAX) {'),
    ('negative window number kept',
     "    if (strchr(value, '-') != NULL) {\n        ERROR(\"__ParseWindowNumber",
     '    if (0) {\n        ERROR("__ParseWindowNumber'),
    ('kept class number refused',
     '                    WARNING("__ConsumeType: invalid class value %s; keeping conversion result", value);',
     '                    return -1;'),
    ('kept vendor number refused',
     '                        WARNING("__ConsumeVendors: invalid vendor value %s; keeping conversion result", value);',
     '                        return -1;'),
    ('two type fields in one mapping accepted', '            if (s->TypeValues != 0) {', '            if (0) {'),
    ('repeated type field accepted', '                if (s->TypeKeys & key) {', '                if (0) {'),
    ('second type list accepted', '                if (s->SingleKeys & __SINGLE_KEY_TYPE) {',
     '                if (0) {'),
    ('second capabilities list accepted', '                if (s->SingleKeys & __SINGLE_KEY_CAPABILITIES) {',
     '                if (0) {'),
    ('second vendors list accepted', '                if (s->SingleKeys & __SINGLE_KEY_VENDORS) {',
     '                if (0) {'),
    ('"resources" is a known key', 'strcmp(value, "vendors") == 0) {',
     'strcmp(value, "vendors") == 0 || strcmp(value, "resources") == 0) {'),
    ('product 0 kept', '                    if (!productId) {', '                    if (0) {'),
    ('one compatible byte too many', 'length >= PLATFORM_DEVICE_MAX_COMPATIBLES',
     'length > PLATFORM_DEVICE_MAX_COMPATIBLES'),
    ('one ACPI ID byte too few', 'length >= ACPI_DEVICE_MAX_ID)', 'length >= ACPI_DEVICE_MAX_ID - 1)'),
    ('one controller compatible byte too few', 'length >= DRIVER_CONTROLLER_COMPATIBLE_MAX)',
     'length >= DRIVER_CONTROLLER_COMPATIBLE_MAX - 1)'),
    ('one controller compatible too few', 'CompatibleCount == DRIVER_MAX_CONTROLLER_COMPATIBLES)',
     'CompatibleCount == DRIVER_MAX_CONTROLLER_COMPATIBLES - 1)'),
    ('one clock route too few', 'ClockRouteCount == DRIVER_MAX_CLOCK_ROUTES)',
     'ClockRouteCount == DRIVER_MAX_CLOCK_ROUTES - 1)'),
    ('one register window too few', 'RegisterWindows.Count == DRIVER_MAX_REGISTER_WINDOWS)',
     'RegisterWindows.Count == DRIVER_MAX_REGISTER_WINDOWS - 1)'),
    ('second list accepted', 'if (s->Driver.Compatibles.count != 0) {', 'if (0) {'),
    ('empty list accepted', 'if (s->Driver.AcpiIds.count == 0) {', 'if (0) {'),
    ('repeated field accepted', '    if (state->RouteKeys & key) {', '    if (0) {'),
    ('window at the end of the address space refused', 'window->Length - 1 > UINT64_MAX - window->Address',
     'window->Length > UINT64_MAX - window->Address'),
    ('windows without acpi-ids accepted',
     'if (state.Driver.RegisterWindows.Count != 0 && state.Driver.AcpiIds.count == 0) {', 'if (0) {'),
    ('states in another order', '    STATE_WINDOW_ADDRESS,  // Physical address of the window.\n'
     '    STATE_WINDOW_LENGTH,   // Length of the window.\n',
     '    STATE_WINDOW_LENGTH,   // Length of the window.\n'
     '    STATE_WINDOW_ADDRESS,  // Physical address of the window.\n'),
)


def decode_input(text):
    """The bytes of an "input" line. It has the escapes \\n, \\t, \\\\ and
    \\xNN, and <c*N> stands for N times the character c."""
    text = re.sub(r'<(.)\*(\d+)>', lambda match: match[1] * int(match[2]), text)
    return re.sub(r'\\(x[0-9a-f]{2}|.)',
                  lambda match: {'n': '\n', 't': '\t', '\\': '\\'}.get(match[1]) or chr(int(match[1][1:], 16)),
                  text).encode('latin-1')


class Entry:
    """One input of the record: the lines before it, its own line and its result."""
    def __init__(self, before, line):
        self.before = before
        self.line = line
        self.result = []

    def data(self):
        kind, _, value = self.line.partition(' ')
        if kind == 'manifest':
            return (ROOT / value).read_bytes()
        assert kind == 'input', self.line
        return decode_input(value)


def read_record():
    entries = []
    before = []
    for line in RECORD.read_text(encoding='utf-8').splitlines():
        if line.startswith('  '):
            entries[-1].result.append(line)
        elif line == '' or line.startswith('#'):
            before.append(line)
        else:
            entries.append(Entry(before, line))
            before = []
    return entries


def check_manifests(entries):
    recorded = [entry.line.split(' ', 1)[1] for entry in entries if entry.line.startswith('manifest ')]
    present = sorted(str(path.relative_to(ROOT)) for folder in MANIFEST_FOLDERS
                     for path in (ROOT / folder).rglob('*.yaml'))
    if sorted(recorded) != present:
        raise SystemExit(f'{RECORD.name} must name each manifest once: '
                         f'missing {sorted(set(present) - set(recorded))}, '
                         f'gone {sorted(set(recorded) - set(present))}')


def build(directory, name, source):
    binary = directory / name
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
             '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DVALI',
             '-DMOLLENOS', '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
             f'-DCONFIGPARSER_SOURCE="{source}"']
    # deviced first: its firmware/acpi headers have the names of the kernel's.
    for include in ('services/deviced', 'services/deviced/include', 'services/deviced/core', 'kernel/include',
                    'boot/include', 'librt/libc/include', 'librt/libos/include', 'librt/libfdt/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include', 'librt/libyaml/include'):
        flags.append('-I' + str(ROOT / include))
    sources = ('testing/driver_manifest_test.c', 'librt/libddk/system/core/capabilities.c', 'librt/libds/list.c')
    subprocess.run(flags + [str(ROOT / path) for path in sources] + ['-lyaml', '-o', str(binary)], check=True)
    return binary


def run(binary, files):
    """The result lines of every file. Fails when the parser crashes or leaks."""
    result = subprocess.run([str(binary)] + files, capture_output=True, timeout=120)
    if result.returncode != 0:
        raise RuntimeError(result.stdout[-1000:].decode('latin-1') + result.stderr[:4000].decode('latin-1'))
    # A log line may hold a byte of the input that is no text.
    text = re.sub(r'[^\n -~]', lambda match: '\\x%02x' % ord(match[0]), result.stdout.decode('latin-1'))
    return [part.splitlines() for part in text.split('@\n')[1:]]


def write_record(entries, results):
    lines = []
    for entry, result in zip(entries, results):
        lines += entry.before + [entry.line] + result
    RECORD.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--record', action='store_true', help='write the results into the record')
    args = parser.parse_args()

    entries = read_record()
    check_manifests(entries)
    with tempfile.TemporaryDirectory(prefix='vali-driver-manifest-') as name:
        directory = Path(name)
        files = []
        for index, entry in enumerate(entries):
            path = directory / f'{index:04}.yaml'
            path.write_bytes(entry.data())
            files.append(str(path))

        results = run(build(directory, 'test', PARSER), files)
        if args.record:
            write_record(entries, results)
            print(f'Recorded {len(entries)} inputs in {RECORD.relative_to(ROOT)}')
            return
        for entry, result in zip(entries, results):
            if result != entry.result:
                print(entry.line)
                print('\n'.join(difflib.unified_diff(entry.result, result, 'recorded', 'now', lineterm='')))
                raise SystemExit('The parser gives another result than the record')
        print(f'Driver manifests: {len(entries)} recorded inputs passed')

        if args.mutation_check:
            source = PARSER.read_text()
            mutant = directory / 'configparser-mutant.c'
            for title, before, after in MUTATIONS:
                assert source.count(before) == 1, before
                mutant.write_text(source.replace(before, after))
                results = run(build(directory, 'mutant', mutant), files)
                if results == [entry.result for entry in entries]:
                    raise SystemExit('Mutation survived: ' + title)
                print('Mutation rejected: ' + title)


main()
