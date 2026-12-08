"""Compile mesa_khronos_types_test.c against the Khronos and Mesa headers in
librt/mesa with the Vali compiler.

The probe checks, at compile time, that:
  - khronos_intptr_t, khronos_uintptr_t, khronos_ssize_t, khronos_usize_t,
    GLintptr, GLsizeiptr and EGLsizeiANDROID have the size of a pointer.
  - eglplatform.h has a Vali case, and the EGL native display, window and
    pixmap types have the size of a pointer.
  - the EGL_ANDROID_blob_cache callback types of EGL, the DRI frontend
    (dri_interface.h, mesa_interface.h) and the shader cache (disk_cache.h)
    are one type. C only, with -Werror=incompatible-pointer-types.

64-bit Vali is LLP64: long is 32 bits there. The probe runs for aarch64 (the
Mesa target), amd64 (the other 64-bit target) and i386 (where long and
pointers are both 32 bits). Each target is compiled as C++17 and twice as
C11, once with each of the two DRI frontend headers.

The headers come from librt/mesa. The C library headers come from the source
tree (librt/libc/include and librt/libos/include), so the test does not need
an installed SDK. --sysroot is still passed, so the compiler never adds host
include paths.

--mutation-check also undoes each Vali change in a copy of the header and
checks that the probe then fails, so a probe that passes for the wrong reason
is found.
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MESA = ROOT / 'librt/mesa'
PROBE = Path(__file__).resolve().parent / 'mesa_khronos_types_test.c'
TARGETS = ('aarch64', 'amd64', 'i386')

# Each mutation undoes one Vali change: (header relative to librt/mesa, text
# in the header now, text it is replaced with, targets where the probe must
# then fail). The headers are copied into an overlay directory that comes
# first on the include path.
VALI64_BLOB_TYPES = '#if defined(__VALI64__)\ntypedef void\n'
MUTATIONS = (
    ('include/KHR/khrplatform.h',
     '#if defined(_WIN64) || defined(__VALI64__)\ntypedef signed   long long int khronos_ssize_t;',
     '#if defined(_WIN64)\ntypedef signed   long long int khronos_ssize_t;',
     ('aarch64', 'amd64')),
    ('include/EGL/eglplatform.h',
     '#elif defined(__VALI__)\n',
     '#elif defined(__VALI_MUTATED__)\n',
     TARGETS),
    ('include/GL/internal/dri_interface.h', VALI64_BLOB_TYPES,
     '#if 0\ntypedef void\n', ('aarch64', 'amd64')),
    ('src/gallium/include/mesa_interface.h', VALI64_BLOB_TYPES,
     '#if 0\ntypedef void\n', ('aarch64', 'amd64')),
    ('src/util/disk_cache.h', VALI64_BLOB_TYPES,
     '#if 0\ntypedef void\n', ('aarch64', 'amd64')),
)


def resource_include(compiler):
    """Returns the compiler's own header directory (stddef.h, stdint.h ...)."""
    result = subprocess.run([compiler, '-print-resource-dir'], capture_output=True,
                            text=True, check=True)
    return str(Path(result.stdout.strip()) / 'include')


def overlay_path(relative):
    """Returns where a header goes in the overlay, matching its include path."""
    for prefix in ('include/', 'src/gallium/include/', 'src/'):
        if relative.startswith(prefix):
            return relative[len(prefix):]
    raise ValueError(f'no include path for {relative}')


def compile_commands(compiler, resource, sdk, overlay):
    """Returns (target, language, command) for every probe compile."""
    commands = []
    for target in TARGETS:
        flags = [compiler, '--target=' + target + '-uml-vali', '--sysroot=' + sdk,
                 '-fsyntax-only', '-nostdinc',
                 '-isystem', str(ROOT / 'librt/libc/include'),
                 '-isystem', str(ROOT / 'librt/libos/include'),
                 '-isystem', resource, '-fms-extensions', '-Wall', '-Werror']
        if overlay is not None:
            flags += ['-I', overlay]
        flags += ['-I', str(MESA / 'include'), '-I', str(MESA / 'src/gallium/include'),
                  '-I', str(MESA / 'src')]
        for header, number in (('dri_interface.h', 1), ('mesa_interface.h', 2)):
            commands.append((target, 'c11 ' + header, flags + [
                '-x', 'c', '-std=c11', f'-DPROBE_BLOB_CALLBACKS={number}',
                '-Werror=incompatible-pointer-types', str(PROBE)]))
        commands.append((target, 'c++17', flags + ['-x', 'c++', '-std=c++17', str(PROBE)]))
    return commands


def run_all(commands):
    """Compiles each probe. Returns {(target, language): (returncode, output)}."""
    results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
        jobs = {pool.submit(subprocess.run, command, capture_output=True, text=True):
                (target, language) for target, language, command in commands}
        for future, key in jobs.items():
            result = future.result()
            results[key] = (result.returncode, result.stderr)
    return results


def check_tree(compiler, resource, sdk, verbose):
    """Compiles the probe against the headers as they are. Returns the failure count."""
    results = run_all(compile_commands(compiler, resource, sdk, None))
    failures = 0
    for (target, language), (returncode, output) in sorted(results.items()):
        if returncode != 0:
            failures += 1
            print(f'FAIL {target} {language}')
            if verbose:
                print(output)
    print(f'{len(results) - failures} of {len(results)} probes passed')
    return failures


def check_mutations(compiler, resource, sdk, verbose):
    """Undoes each Vali change in turn. Returns the number of mutations the probe missed."""
    missed = 0
    for relative, current, mutated, failing_targets in MUTATIONS:
        name = f'{relative}: {mutated.splitlines()[0]}'
        text = (MESA / relative).read_text()
        if text.count(current) != 1:
            print(f'STALE mutation {name}: the expected text is not in the header once')
            missed += 1
            continue
        with tempfile.TemporaryDirectory(prefix='vali-mesa-khronos-') as overlay:
            path = Path(overlay) / overlay_path(relative)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text.replace(current, mutated))
            results = run_all(compile_commands(compiler, resource, sdk, overlay))
        caught = sorted(target for (target, language), (returncode, output)
                        in results.items() if returncode != 0)
        expected = sorted(failing_targets)
        if sorted(set(caught)) != expected:
            missed += 1
            print(f'MISSED mutation {name}: probes failed for {sorted(set(caught))}, '
                  f'expected {expected}')
            if verbose:
                for key, (returncode, output) in sorted(results.items()):
                    print(key, returncode, output)
        else:
            print(f'caught mutation {name}')
    return missed


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sdk', default=str(ROOT / 'build/valisdk/aarch64'),
                        help='SDK passed as --sysroot (no files are read from it)')
    parser.add_argument('--mutation-check', action='store_true',
                        help='also check that undoing each Vali change makes the probe fail')
    parser.add_argument('--verbose', action='store_true',
                        help='print the compiler output of each failed probe')
    args = parser.parse_args()

    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    resource = resource_include(compiler)

    failures = check_tree(compiler, resource, args.sdk, args.verbose)
    if args.mutation_check:
        failures += check_mutations(compiler, resource, args.sdk, args.verbose)
    if failures:
        sys.exit(1)


if __name__ == '__main__':
    main()
