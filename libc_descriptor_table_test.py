"""Test the lock of libc's descriptor table on several threads on a POSIX host.

The test runs twice: under ASan/UBSan, and under TSan when the compiler
supports it. --mutation-check also builds copies of the libc sources with one
known mistake each. A missing lock must be reported by TSan as a data race, and
work done with the lock held must fail at a check of the test. The copies run with
the threads in a fixed order, so the timing of a run does not matter.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'librt/libc/stdio/core'
PASSED = 'descriptor table: create, look up, enumerate and delete on several threads passed'
RUN_TIMEOUT = 120
SANITIZERS = {
    'address': ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                '-mllvm', '-asan-globals=0'],
    'thread': ['-fsanitize=thread'],
}
# The macro of the test that names each source.
MACROS = {'core.c': 'STDIO_CORE_SOURCE', 'file_stream.c': 'FILE_STREAM_SOURCE',
          'export.c': 'EXPORT_SOURCE'}

ACQUIRE = '    spinlock_acquire(&g_stdioObjectsLock);\n'
RELEASE = '    spinlock_release(&g_stdioObjectsLock);\n'


def unlocked(body):
    """Returns the anchor and the replacement that take the lock away from body."""
    return ACQUIRE + body + RELEASE, body


# Name, source, sanitizer of the build, anchor and replacement.
MUTATIONS = (
    ('no lock around the set', 'core.c', 'thread',
     *unlocked('    hashtable_set(&g_stdioObjects, &entry);\n'
               '    stored = hashtable_get(&g_stdioObjects, &entry) != NULL;\n')),
    ('no lock around the remove', 'core.c', 'thread',
     *unlocked('    entry = hashtable_get(&g_stdioObjects, &key);\n'
               '    if (entry != NULL && (expected == NULL || entry->handle == expected)) {\n'
               '        handle = entry->handle;\n'
               '        hashtable_remove(&g_stdioObjects, &key);\n    }\n')),
    ('no lock around the get', 'core.c', 'thread',
     *unlocked('    result = hashtable_get(&g_stdioObjects, &(struct stdio_object_entry) { .id = iod });\n'
               '    if (result != NULL) {\n        handle = result->handle;\n    }\n')),
    ('no lock around the lookup that takes a use', 'core.c', 'thread',
     *unlocked('    entry = hashtable_get(&g_stdioObjects, &(struct stdio_object_entry) { .id = iod });\n'
               '    if (entry != NULL) {\n        handle = entry->handle;\n'
               '        atomic_fetch_add(&handle->Uses, 1);\n    }\n')),
    ('entry read after the lock is released', 'core.c', 'thread',
     '    if (result != NULL) {\n        handle = result->handle;\n    }\n' + RELEASE,
     RELEASE + '    if (result != NULL) {\n        handle = result->handle;\n    }\n'),
    ('no lock around the enumerate', 'core.c', 'thread',
     *unlocked('    hashtable_enumerate(&g_stdioObjects, callback, context);\n')),
    ('no lock around the count', 'core.c', 'thread',
     *unlocked('    context.capacity = (int)g_stdioObjects.element_count;\n')),
    # Each caller of the accessor going to the table itself. The table is
    # visible to the other sources, as the test builds them as one file.
    ('collection of the descriptors to close without the lock', 'core.c', 'thread',
     '    stdio_handle_enumerate(__collect_entry, &context);\n',
     '    hashtable_enumerate(&g_stdioObjects, __collect_entry, &context);\n'),
    # The flush of all streams and the close without a list both search with it.
    ('search for the next handle without the lock', 'core.c', 'thread',
     *unlocked('    hashtable_enumerate(&g_stdioObjects, __find_entry, &context);\n'
               '    if (context.handle != NULL) {\n'
               '        atomic_fetch_add(&context.handle->Uses, 1);\n    }\n')),
    ('export enumerates without the lock', 'export.c', 'thread',
     '        stdio_handle_enumerate(__SelectInheritedFile, selected);\n',
     '        hashtable_enumerate(&g_stdioObjects, __SelectInheritedFile, selected);\n'),
    ('descriptors closed with the lock held', 'core.c', 'address',
     '    context->handles[context->count++] = entry->handle;\n',
     '    __close_handle(entry->handle);\n    context->count++;\n'),
    ('close without a list closes with the lock held', 'core.c', 'address',
     '        context->handle = entry->handle;\n',
     '        context->handle = entry->handle;\n        close(entry->id);\n'),
    ('streams flushed with the lock held', 'file_stream.c', 'address',
     '    return handle->Stream != NULL && (handle->Stream->Flags & flags) != 0;\n',
     '    return handle->Stream != NULL && fflush(handle->Stream) == 0;\n'),
    ('list allocated with the lock held', 'core.c', 'address',
     RELEASE + '    if (context.capacity == 0) {\n        return 0;\n    }\n\n'
     '    context.handles = malloc(sizeof(stdio_handle_t*) * context.capacity);\n',
     '    context.handles = malloc(sizeof(stdio_handle_t*) * context.capacity);\n' + RELEASE),
    ('list written past its end', 'core.c', 'address',
     '    if (context->count == context->capacity) {\n        return;\n    }\n', ''),
    ('failed flush is tried again', 'file_stream.c', 'address',
     '        after = handle->IOD;\n', '        after = handle->IOD - 1;\n'),
)


def compiler():
    return os.environ.get('CC', 'clang')


def build(directory, name, sanitizer, extra=()):
    binary = str(Path(directory) / name)
    flags = [compiler(), '-std=gnu11', '-DVALI', '-DTESTING', '-DMOLLENOS',
             '-D__time64_t=int64_t', '-fms-extensions', '-Wno-macro-redefined',
             '-Wno-incompatible-library-redeclaration', '-ffunction-sections',
             '-fdata-sections', '-Wl,--gc-sections', '-g', '-O1', '-pthread',
             '-I' + str(directory)] + SANITIZERS[sanitizer]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libgracht/include', 'librt/libc/stdio/core')]
    subprocess.run(flags + list(extra) +
                   [str(ROOT / 'testing/libc_descriptor_table_test.c'),
                    str(ROOT / 'librt/libds/hashtable.c'), '-o', binary], check=True)
    return binary


def run(binary, arguments=()):
    """Returns whether the test ended without a failure, and its output."""
    # A table that was damaged by a race can send a lookup around in circles, so
    # TSan ends the process at the first race.
    environment = dict(os.environ)
    environment['TSAN_OPTIONS'] = environment.get('TSAN_OPTIONS', '') + ':halt_on_error=1'
    try:
        result = subprocess.run([binary] + list(arguments), capture_output=True, text=True, env=environment,
                                timeout=RUN_TIMEOUT)
    except subprocess.TimeoutExpired:
        return False, 'line 0: timed out after %d seconds' % RUN_TIMEOUT
    return result.returncode == 0, result.stdout + result.stderr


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


def reason(name, sanitizer, output):
    """Returns why a mutant failed. A missing lock must be a data race."""
    if sanitizer == 'thread':
        if 'WARNING: ThreadSanitizer: data race' not in output:
            raise RuntimeError('Mutation failed without a data race: %s\n%s' % (name, output))
        return 'data race'
    for line in output.splitlines():
        if line.startswith('line ') or 'ERROR: AddressSanitizer' in line:
            return line.strip()
    raise RuntimeError('Mutation failed for another reason: %s\n%s' % (name, output))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-descriptor-table-') as directory:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols/process.gr'), '--out', directory,
                        '--lang-c', '--client'], check=True)
        threads = thread_sanitizer_supported(directory)
        for sanitizer in SANITIZERS:
            if sanitizer == 'thread' and not threads:
                print('TSan is not supported by', compiler(), 'here, skipping the TSan run')
                continue
            passed, output = run(build(directory, 'test-' + sanitizer, sanitizer))
            if not passed or PASSED not in output:
                print(output)
                raise RuntimeError('descriptor table test failed under the %s sanitizer' % sanitizer)
            print('%s: %s' % (sanitizer, PASSED), flush=True)

        if not args.mutation_check:
            return
        if not threads:
            raise RuntimeError('The mutations need TSan')

        for name, path, sanitizer, anchor, replacement in MUTATIONS:
            source = (CORE / path).read_text()
            assert source.count(anchor) == 1, name
            mutant = Path(directory) / ('mutant-' + path)
            mutant.write_text(source.replace(anchor, replacement))
            passed, output = run(build(directory, 'mutant', sanitizer,
                                       ['-D%s="%s"' % (MACROS[path], mutant)]), ['fixed-order'])
            if passed:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: %s (%s)' % (name, reason(name, sanitizer, output)), flush=True)


if __name__ == '__main__':
    main()
