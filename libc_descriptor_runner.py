"""Shared by the use, wait and stream tests of libc's descriptor handles.

Builds a test of the descriptor handles of libc, runs it under a sanitizer and
says how a mutant failed.
"""
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
LIBC = ROOT / 'librt/libc'
CORE = 'stdio/core/core.c'
RUN_TIMEOUT = 120
SANITIZERS = {
    'address': ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'],
    'thread': ['-fsanitize=thread'],
}

# The ways a mutant can fail.
CHECK = 'check'
FREED = 'use after free'
LEAK = 'leak'

# Goes in front of a mutant that looks a handle up without a use. Only the start-up
# code sees the real declaration.
GET_DECLARATION = 'struct StdioDescriptor;\nstruct StdioDescriptor* stdio_handle_get(int iod);\n'

RELEASE = re.compile(r'^([ \t]*)stdio_handle_release\(([\w\[\]]+)\);\n', re.MULTILINE)


def compiler():
    return os.environ.get('CC', 'clang')


def build(directory, name, test, sources, sanitizer, path=None, mutant=None, extra=()):
    """Builds testing/<test> with the given libc sources. mutant takes the place of
    the source path, if given. core.c is included by the test itself. extra holds
    more compiler flags."""
    binary = str(Path(directory) / name)
    flags = [compiler(), '-std=gnu11', '-DVALI', '-DTESTING', '-DMOLLENOS',
             '-D__time64_t=int64_t', '-fms-extensions', '-Wno-macro-redefined',
             '-Wno-incompatible-library-redeclaration', '-ffunction-sections',
             '-fdata-sections', '-Wl,--gc-sections',
             # The operation tables of the descriptors reach functions that the
             # tests never call, such as reads of a ring.
             '-Wl,--unresolved-symbols=ignore-all', '-no-pie',
             '-g', '-O1', '-pthread', '-I' + str(directory)] + SANITIZERS[sanitizer] + list(extra)
    flags += ['-I' + str(ROOT / include) for include in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libgracht/include', 'librt/libc/stdio/core')]
    if path == CORE:
        flags.append('-DSTDIO_CORE_SOURCE="%s"' % mutant)
    files = [str(mutant if source == path else LIBC / source) for source in sources]
    subprocess.run(flags + [str(ROOT / 'testing' / test)] + files +
                   [str(ROOT / 'librt/libds/hashtable.c'),
                    str(ROOT / 'librt/libos/error_codes.c'), '-o', binary], check=True)
    return binary


def run(binary, arguments=(), symbols=True):
    """Returns the exit code and the output of a test. symbols says whether the
    reports of ASan name functions and lines."""
    # A damaged table can send a lookup around in circles, so TSan ends the
    # process at the first race.
    environment = dict(os.environ)
    environment['TSAN_OPTIONS'] = environment.get('TSAN_OPTIONS', '') + ':halt_on_error=1'
    # With automatic colours ASan calls isatty(), which can be the one of the test.
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':color=never'
    if not symbols:
        environment['ASAN_OPTIONS'] += ':symbolize=0'
    try:
        result = subprocess.run([binary] + list(arguments), capture_output=True, text=True, env=environment,
                                timeout=RUN_TIMEOUT)
    except subprocess.TimeoutExpired:
        return -1, 'timed out after %d seconds' % RUN_TIMEOUT
    return result.returncode, result.stdout + result.stderr


def thread_sanitizer_supported(directory):
    """Returns whether the compiler can build and run a TSan program here."""
    source = Path(directory) / 'tsan_probe.c'
    binary = Path(directory) / 'tsan_probe'
    source.write_text('int main(void) { return 0; }\n')
    built = subprocess.run([compiler(), '-fsanitize=thread', str(source), '-o', str(binary)],
                           capture_output=True)
    if built.returncode != 0:
        return False
    return subprocess.run([str(binary)], capture_output=True).returncode == 0


def run_sanitizers(directory, build_test, passed):
    """Runs the unchanged test under every sanitizer."""
    threads = thread_sanitizer_supported(directory)
    for sanitizer in SANITIZERS:
        if sanitizer == 'thread' and not threads:
            print('TSan is not supported by', compiler(), 'here, skipping the TSan run')
            continue
        code, output = run(build_test(directory, 'test-' + sanitizer, sanitizer))
        if code != 0 or passed not in output:
            print(output)
            raise RuntimeError('The test failed under the %s sanitizer' % sanitizer)
        print('%s: %s' % (sanitizer, passed), flush=True)


def failure(output):
    """Returns the kind of a failure and the line that shows it."""
    for line in output.splitlines():
        if line.startswith('line '):
            return CHECK, line.strip()
        if 'heap-use-after-free' in line:
            return FREED, 'heap-use-after-free'
        if 'attempting double-free' in line:
            return FREED, 'double free'
        if 'ERROR: LeakSanitizer' in line:
            return LEAK, 'memory leak'
    return None, output


def release_mutations(paths):
    """Leaves each stdio_handle_release of the sources out once, and doubles it
    once. Yields the name, source path, text and allowed failures."""
    for path in paths:
        source = (LIBC / path).read_text()
        releases = list(RELEASE.finditer(source))
        assert releases, path
        for match in releases:
            where = '%s:%d' % (path, source.count('\n', 0, match.start()) + 1)
            yield ('use not given back at ' + where, path,
                   source[:match.start()] + source[match.end():], (CHECK, LEAK))
            yield ('use given back twice at ' + where, path,
                   source[:match.end()] + match.group(0) + source[match.end():], (CHECK, FREED))


def reject(name, binary, expected):
    """Runs a mutant and requires that it fails in one of the expected ways. The
    argument leaves out the tests with real threads, as what these find depends on
    the timing of the run."""
    # Looking symbols up runs code in the process, which can reach the read() and
    # close() of the test and hide the report. Only the kind of failure matters.
    code, output = run(binary, ['no-threads'], symbols=False)
    if code == 0:
        raise RuntimeError('Undetected mutation: ' + name)
    kind, reason = failure(output)
    if kind not in expected:
        raise RuntimeError('Mutation failed for another reason than a %s: %s\n%s' %
                           (' or a '.join(expected), name, reason))
    print('Rejected mutation: %s (%s)' % (name, reason), flush=True)
