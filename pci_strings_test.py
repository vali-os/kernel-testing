"""Test the names of PCI class codes in deviced on a POSIX host."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'services/deviced/bus/pci/strings.c'

# Each mutation is: name, the exact text in strings.c, its replacement. Each
# must fail a check of pci_strings_test.c.
MUTATIONS = (
    ('wrong name of one entry',
     '    { 0x0C,       0x03,       0x20,       "USB EHCI (Intel Enhanced Host Controller)" },\n',
     '    { 0x0C,       0x03,       0x20,       "USB OHCI (Intel Enhanced Host Controller)" },\n'),
    ('wrong subclass of one entry',
     '    { 0x01,       0x07,       __CODE_ANY, "Serial Attached SCSI (SAS)" },\n',
     '    { 0x01,       0x08,       __CODE_ANY, "Serial Attached SCSI (SAS)" },\n'),
    ('wrong interface of one entry',
     '    { 0x0C,       0x03,       0x30,       "USB XHCI (Intel xHanced Host Controller)" },\n',
     '    { 0x0C,       0x03,       0x31,       "USB XHCI (Intel xHanced Host Controller)" },\n'),
    ('entry missing',
     '    { 0x02,       0x00,       __CODE_ANY, "Ethernet Controller" },\n',
     ''),
    ('entry with an interface covers every interface',
     '    { 0x01,       0x05,       0x20,       "ATA Controller (Single DMA)" },\n',
     '    { 0x01,       0x05,       __CODE_ANY, "ATA Controller (Single DMA)" },\n'),
    ('interface fallback missing',
     '    { 0x0C,       0x03,       __CODE_ANY, "Unclassified USB Controller" },\n',
     ''),
    ('subclass fallback missing',
     '    { 0x06,       __CODE_ANY, __CODE_ANY, "Unclassified Bridge Device" },\n',
     ''),
    ('subclass fallback of another class',
     '    { 0x0B,       __CODE_ANY, __CODE_ANY, "Unclassified Processor" },\n',
     '    { 0x0B,       __CODE_ANY, __CODE_ANY, "Unclassified Input Controller" },\n'),
    ('class not compared',
     'entry->Class == Class && ',
     ''),
    ('subclass not compared',
     '__CodeMatches(entry->SubClass, SubClass)',
     '1'),
    ('interface not compared',
     '__CodeMatches(entry->Interface, Interface)',
     '1'),
    ('fallbacks match nothing',
     'expected == __CODE_ANY || ',
     ''),
    ('wrong name of an unknown class',
     '    return "Unclassified Device";',
     '    return "Other Device";'),
    ('last entry not searched',
     'i < SIZEOF_ARRAY(g_classNames)',
     'i < SIZEOF_ARRAY(g_classNames) - 1'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

with tempfile.TemporaryDirectory(prefix='vali-pci-strings-') as directory:
    binary = str(Path(directory) / 'test')
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-D__time64_t=int64_t', '-fms-extensions',
               '-Wall', '-Wextra', '-Werror', '-Wno-macro-redefined', '-Wno-unused-parameter', '-O2', '-g',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    command += ['-I' + str(ROOT / path) for path in
                ('librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include', 'services/deviced',
                 'services/deviced/include')]
    command += [str(ROOT / 'testing/pci_strings_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, timeout=120)

    if args.mutation_check:
        source = SOURCE.read_text()
        mutant = Path(directory) / 'strings-mutant.c'
        for name, before, after in MUTATIONS:
            assert source.count(before) == 1, before
            mutant.write_text(source.replace(before, after))
            subprocess.run(command + [f'-DPCI_STRINGS_SOURCE="{mutant}"'], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=120)
            if result.returncode == 0:
                raise SystemExit('Mutation survived: ' + name)
            if not any(line.startswith('line ') for line in result.stdout.splitlines()):
                raise SystemExit('Mutation failed no check: ' + name + '\n' + result.stderr)
            print('Mutation rejected: ' + name)
