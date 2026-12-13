"""Compile probes against the public C library headers in librt/libc/include with
the Vali compiler for i386, amd64 and aarch64.

The probes check that:
  - crtdefs.h, assert.h, sys/types.h, inttypes.h, malloc.h, stdlib.h and stdio.h
    each compile when they are the only include (C11, C17 and C++17, with and
    without _FILE_OFFSET_BITS=64).
  - _M_IX86 is defined on i386 only, and no x86 macro is defined on aarch64.
  - static_assert works in C11, C17 and C23 after <assert.h> without a feature
    macro, and is not a macro in C++.
  - every PRI* and SCN* macro in inttypes.h matches the stdint.h type it is
    for, checked by -Werror=format.
  - off_t and off64_t have one type, whichever of stdio.h and sys/types.h comes
    first, with and without _FILE_OFFSET_BITS=64.

Each probe is compiled twice per target. The "in-tree" flag set mirrors the
CMake platform files (freestanding). The "hosted" flag set mirrors the Meson
cross file used for ports such as Mesa.

Use --libc-include to run the probes against another copy of the headers, for
example one extracted from an older revision with git show.
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TARGETS = ('i386', 'amd64', 'aarch64')

STANDALONE_HEADERS = ('crtdefs.h', 'assert.h', 'sys/types.h', 'inttypes.h',
                      'malloc.h', 'stdlib.h', 'stdio.h')

# Signed and unsigned stdint.h type names for each inttypes.h macro suffix.
# The 8-bit SCN macros only exist from C99 on, which every probe uses.
FORMAT_GROUPS = (
    [('8', 'int8_t', 'uint8_t'), ('16', 'int16_t', 'uint16_t'),
     ('32', 'int32_t', 'uint32_t'), ('64', 'int64_t', 'uint64_t')] +
    [('LEAST' + width, 'int_least' + width + '_t', 'uint_least' + width + '_t')
     for width in ('8', '16', '32', '64')] +
    [('FAST' + width, 'int_fast' + width + '_t', 'uint_fast' + width + '_t')
     for width in ('8', '16', '32', '64')] +
    [('MAX', 'intmax_t', 'uintmax_t'), ('PTR', 'intptr_t', 'uintptr_t')]
)

ARCH_MACRO_PROBE = r'''
#include <crtdefs.h>
#include <assert.h>
#include <inttypes.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

#if defined(__i386__)
#ifndef _M_IX86
#error "_M_IX86 must be defined on i386"
#endif
#elif defined(_M_IX86)
#error "_M_IX86 is defined on a target that is not i386"
#endif

#if defined(__aarch64__)
#if defined(__i386__) || defined(__i386) || defined(i386) || \
    defined(__x86_64__) || defined(__x86_64) || defined(__amd64__) || \
    defined(__amd64) || defined(_M_X64) || defined(_M_AMD64) || \
    defined(_M_IX86_FP) || defined(_X86_)
#error "an x86 macro is defined on aarch64"
#endif
#endif

#if defined(__x86_64__) && defined(__i386__)
#error "both __x86_64__ and __i386__ are defined"
#endif

int vali_probe_anchor;
'''

STATIC_ASSERT_C_PROBE = r'''
#include <assert.h>
static_assert(1, "x");
static_assert(sizeof(int) >= 2, "int is at least 16 bits");
int vali_probe_anchor;
'''

STATIC_ASSERT_CXX_PROBE = r'''
#include <assert.h>
#ifdef static_assert
#error "static_assert must not be a macro in C++"
#endif
static_assert(true, "x");
int vali_probe_anchor;
'''

# Code that flex generates tests BUFSIZ in a preprocessor #if
# ("#if defined(BUFSIZ) && BUFSIZ >= 8192"), so BUFSIZ must be a plain number.
# A cast in its definition makes that line an error. C asks for at least 256.
BUFSIZ_PROBE = r'''
#include <stdio.h>
#if !defined(BUFSIZ) || BUFSIZ < 256
#error "BUFSIZ must be a number of at least 256 that #if can test"
#endif
int vali_probe_anchor;
'''

OFF_T_PROBE = r'''
#include <{first}>
#include <{second}>

// Use both types before redeclaring them, so a missing type is an error.
_Static_assert(sizeof(off64_t) == 8, "off64_t is 64 bits wide");
_Static_assert(sizeof(off_t) >= 4, "off_t is at least 32 bits wide");

// A second typedef is accepted only when it names the same type. This
// catches a header pair that disagrees on off_t or off64_t.
typedef long long off64_t;
#if defined(_FILE_OFFSET_BITS) && _FILE_OFFSET_BITS == 64
typedef long long off_t;
_Static_assert(sizeof(off_t) == 8, "off_t is 64 bits wide");
#else
typedef long off_t;
#endif
_Static_assert(_Generic((off64_t)0, long long: 1, default: 0), "off64_t is long long");
int vali_probe_anchor;
'''


def format_probe(suffix, signed_type, unsigned_type):
    """Builds a probe that passes one stdint.h type pair to its PRI and SCN macros.

    The probe declares its own printf-like and scanf-like functions with the
    format attribute. The in-tree flags use -ffreestanding, which turns off the
    format checks clang applies to the library printf and scanf.
    """
    lines = ['#include <inttypes.h>', '',
             'extern void probe_printf(const char* format, ...)',
             '    __attribute__((format(printf, 1, 2)));',
             'extern void probe_scanf(const char* format, ...)',
             '    __attribute__((format(scanf, 1, 2)));', '',
             'void probe_formats(void)', '{',
             f'    {signed_type} s = 0;',
             f'    {unsigned_type} u = 0;']
    for conversion in ('d', 'i'):
        lines.append(f'    probe_printf("%" PRI{conversion}{suffix}, s);')
        lines.append(f'    probe_scanf("%" SCN{conversion}{suffix}, &s);')
    for conversion in ('o', 'u', 'x', 'X'):
        lines.append(f'    probe_printf("%" PRI{conversion}{suffix}, u);')
    for conversion in ('o', 'u', 'x'):
        lines.append(f'    probe_scanf("%" SCN{conversion}{suffix}, &u);')
    lines.append('}')
    return '\n'.join(lines) + '\n'


def resource_include(compiler):
    """Returns the compiler's own header directory (stdint.h, stddef.h ...)."""
    result = subprocess.run([compiler, '-print-resource-dir'], capture_output=True,
                            text=True, check=True)
    return str(Path(result.stdout.strip()) / 'include')


def target_flags(compiler, target, mode, libc_include, resource):
    """Returns the compile flags for one target and flag set."""
    flags = [compiler, '--target=' + target + '-uml-vali', '-fsyntax-only',
             '-nostdinc', '-isystem', libc_include,
             '-isystem', str(ROOT / 'librt/libos/include'), '-isystem', resource,
             '-fms-extensions', '-Wall', '-Wformat', '-Werror']
    if mode == 'in-tree':
        # Same as SHARED_FLAGS and WARNINGS_FLAGS in cmake/<arch>PlatformConfig.cmake.
        flags += ['-ffreestanding', '-Wno-address-of-packed-member',
                  '-Wno-self-assign', '-Wno-unused-function']
        if target == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
    return flags


def build_probes(directory):
    """Writes the probe sources and returns (name, source path, extra flags)."""
    probes = []

    def add(name, text, suffix, extra):
        path = Path(directory) / (name.replace('/', '_').replace(' ', '_') + suffix)
        path.write_text(text)
        probes.append((name, str(path), extra))

    for header in STANDALONE_HEADERS:
        text = f'#include <{header}>\nint vali_probe_anchor;\n'
        for offset_bits in (None, '64'):
            offset_flags = [] if offset_bits is None else ['-D_FILE_OFFSET_BITS=64']
            offset_name = '' if offset_bits is None else ' offset64'
            for std in ('c11', 'c17'):
                add(f'alone {header} {std}{offset_name}', text, '.c',
                    ['-x', 'c', '-std=' + std] + offset_flags)
            add(f'alone {header} c++17{offset_name}', text, '.cpp',
                ['-x', 'c++', '-std=c++17'] + offset_flags)

    for std in ('c11', 'c17'):
        add(f'arch macros {std}', ARCH_MACRO_PROBE, '.c', ['-x', 'c', '-std=' + std])
    add('arch macros c++17', ARCH_MACRO_PROBE, '.cpp', ['-x', 'c++', '-std=c++17'])

    for std in ('c11', 'c17', 'c23'):
        add(f'static_assert {std}', STATIC_ASSERT_C_PROBE, '.c', ['-x', 'c', '-std=' + std])
    add('static_assert c++17', STATIC_ASSERT_CXX_PROBE, '.cpp', ['-x', 'c++', '-std=c++17'])

    for std in ('c11', 'c17'):
        add(f'BUFSIZ in #if {std}', BUFSIZ_PROBE, '.c', ['-x', 'c', '-std=' + std])
    add('BUFSIZ in #if c++17', BUFSIZ_PROBE, '.cpp', ['-x', 'c++', '-std=c++17'])

    for suffix, signed_type, unsigned_type in FORMAT_GROUPS:
        text = format_probe(suffix, signed_type, unsigned_type)
        for std in ('c11', 'c17'):
            add(f'formats {suffix} {std}', text, '.c', ['-x', 'c', '-std=' + std])

    for first, second in (('sys/types.h', 'stdio.h'), ('stdio.h', 'sys/types.h')):
        text = OFF_T_PROBE.format(first=first, second=second)
        for offset_flags, offset_name in (([], ''), (['-D_FILE_OFFSET_BITS=64'], ' offset64')):
            add(f'off_t {first} then {second}{offset_name}', text, '.c',
                ['-x', 'c', '-std=c11'] + offset_flags)
    return probes


def run_probe(command):
    result = subprocess.run(command, capture_output=True, text=True)
    return result.returncode, result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--libc-include', default=str(ROOT / 'librt/libc/include'),
                        help='directory with the C library headers to test')
    parser.add_argument('--verbose', action='store_true',
                        help='print the compiler output of each failed probe')
    args = parser.parse_args()

    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    resource = resource_include(compiler)
    libc_include = str(Path(args.libc_include).resolve())

    with tempfile.TemporaryDirectory(prefix='vali-libc-headers-') as directory:
        probes = build_probes(directory)
        jobs = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
            for target in TARGETS:
                for mode in ('in-tree', 'hosted'):
                    flags = target_flags(compiler, target, mode, libc_include, resource)
                    for name, path, extra in probes:
                        command = flags + extra + [path]
                        jobs[pool.submit(run_probe, command)] = (target, mode, name)
            failures = []
            for future, (target, mode, name) in jobs.items():
                returncode, output = future.result()
                if returncode != 0:
                    failures.append((target, mode, name, output))

    for target, mode, name, output in sorted(failures):
        print(f'FAIL {target} {mode}: {name}')
        if args.verbose:
            print(output)
    print(f'{len(jobs) - len(failures)} of {len(jobs)} probes passed')
    if failures:
        sys.exit(1)


if __name__ == '__main__':
    main()
