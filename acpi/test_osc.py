#!/usr/bin/env python3
"""Exercise the platform-wide _OSC handshake and the _OSI strings with ASan/UBSan.

The cases run twice: against kernel/acpi/osl.c, which the kernel builds when
it runs the AML interpreter (AMD64, i386 and the kernel build of generic
AArch64), and against its copy in deviced, services/deviced/firmware/acpi/osl.c,
built when deviced runs it (cmake/AcpiInterpreter.cmake). The mutations are
applied to both files.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = "kernel/acpi/osl.c"
DEVICED_SOURCE = "services/deviced/firmware/acpi/osl.c"
FIXTURE = "testing/acpi/osc_test.c"
flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions',
         '-fasm-blocks', '-DKERNELAPI=', '-DKERNELABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__',
         '-D__OSCONFIG_ACPI_INTERPRETER_KERNEL',
         '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
         '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
         '-Wno-sign-compare', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include',
                  'librt/libacpi/source/include']:
    flags += ['-I' + str(ROOT / directory)]
for directory in ['librt/libds/include', 'librt/libddk/include', 'boot/include']:
    flags += ['-isystem', str(ROOT / directory)]
# The deviced copy, built as in a build where deviced runs AML.
DEVICED_FLAGS = ['-DTEST_DEVICED', '-U__OSCONFIG_ACPI_INTERPRETER_KERNEL', '-D__OSCONFIG_ACPI_INTERPRETER_DEVICED',
                 '-I' + str(ROOT / 'services/deviced'), '-I' + str(ROOT / 'services/deviced/include'),
                 '-I' + str(ROOT / 'librt/libacpi/source/include/platform')]
SIDES = ((SOURCE, []), (DEVICED_SOURCE, DEVICED_FLAGS))

mutations = (
    ("DWORD count in Arg2", "parameters[2].Integer.Value = count;",
     "parameters[2].Integer.Value = count * sizeof(UINT32) / sizeof(UINT64);"),
    ("masked bit in query", "if (isQuery || cleared == 0) {", "if (cleared == 0) {"),
    ("masked bit with kept bits", "if (isQuery || cleared == 0) {", "if (isQuery || cleared == ~0u) {"),
    ("real call errors", "if (isQuery || (errors & ACPI_OSC_INVALID_UUID)) {", "if (isQuery || errors) {"),
    ("invalid UUID", "if (isQuery || (errors & ACPI_OSC_INVALID_UUID)) {", "if (isQuery) {"),
    ("real call flag", "capabilities[ACPI_OSC_QUERY_INDEX] = 0;",
     "capabilities[ACPI_OSC_QUERY_INDEX] = ACPI_OSC_QUERY_ENABLE;"),
    ("accepted bits in real call", "capabilities[ACPI_OSC_SUPPORT_INDEX] = supported & results[ACPI_OSC_SUPPORT_INDEX];",
     "capabilities[ACPI_OSC_SUPPORT_INDEX] = supported;"),
    ("agreed bits", "*agreedOut = capabilities[ACPI_OSC_SUPPORT_INDEX] & results[ACPI_OSC_SUPPORT_INDEX];",
     "*agreedOut = capabilities[ACPI_OSC_SUPPORT_INDEX];"),
    ("reply length", "reply->Buffer.Length != count * sizeof(UINT32)", "false"),
    ("_OSI install failure", 'if (ACPI_FAILURE(status)) {\n            WARNING("AcpiOsiInstall',
     'if (false) {\n            WARNING("AcpiOsiInstall'),
)


def build_and_run(output, name, extra):
    binary = output / name
    subprocess.run(flags + extra + [str(ROOT / FIXTURE), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, timeout=30,
                          env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1'})


def run_mutations(output):
    for source, extra in SIDES:
        original = (ROOT / source).read_text()
        for name, before, after in mutations:
            assert original.count(before) == 1, name
            mutant = output / "mutant.c"
            mutant.write_text(original.replace(before, after))
            result = build_and_run(output, "mutant", extra + [f'-DACPI_OSL_SOURCE="{mutant}"'])
            sanitizer = b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr
            if result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr or sanitizer:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {result.stderr.decode()}")
            print(f"Rejected ACPI _OSC mutation ({source}):", name, flush=True)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true")
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-acpi-osc-') as temporary:
    for source, extra in SIDES:
        result = build_and_run(Path(temporary), "osc", extra)
        print(source + ': ' + result.stdout.decode(), end='', flush=True)
        if result.returncode != 0:
            raise SystemExit(result.stderr.decode())
    if args.mutation_check:
        run_mutations(Path(temporary))
