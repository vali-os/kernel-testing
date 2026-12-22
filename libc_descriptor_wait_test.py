"""Test the uses that libc's socket, IPC and I/O set calls take on a descriptor.

The test runs twice: under ASan/UBSan with leak checks, and under TSan when the
compiler supports it. --mutation-check changes the sources of the calls:

- Each stdio_handle_release is left out once and doubled once. So every way out
  of every call is covered, also of a call that is added to these files later.
- Each call that needs only the ID of its OS handle holds its use over the wait.
- Each call that uses memory of its handle takes no use.
"""
import argparse
from pathlib import Path
import re
import tempfile

from libc_descriptor_runner import (CHECK, FREED, GET_DECLARATION, LIBC, RELEASE, build,
                                    reject, release_mutations, run_sanitizers)

PASSED = ('descriptor waits: 16 calls closed after and during their wait, refused calls, pairs '
          'and threads passed')
# The calls that copy the OS handle and give their use back before the wait.
ID_SOURCES = ('inet/accept.c', 'inet/bind.c', 'inet/connect.c', 'inet/getpeername.c',
              'inet/getsockname.c', 'inet/getsockopt.c', 'inet/setsockopt.c', 'inet/shutdown.c',
              'inet/socketpair.c')
# The calls that hold their use for the whole call.
MEMORY_SOURCES = ('inet/listen.c', 'inet/recv.c', 'inet/send.c')
# These two have calls of both kinds.
MIXED_SOURCES = ('os/ipc.c', 'compat/ioset.c')
CALL_SOURCES = ID_SOURCES + MEMORY_SOURCES + MIXED_SOURCES
SOURCES = CALL_SOURCES + ('inet/socket.c', 'io/close.c', 'io/ioctl.c')

# The copy of one or two OS handles, and the releases that follow it.
COPIES = re.compile(r'((?: *\w+ = \w+->OSHandle;\n)+)((?: *stdio_handle_release\(\w+\);\n)+)')
HOLD = '''
static void __hold_end(stdio_handle_t** handle) { stdio_handle_release(*handle); }
'''


def hold_over_wait(source, match):
    """Moves the releases of a call that copies its OS handle to the end of it."""
    holds = RELEASE.sub(r'\1__attribute__((cleanup(__hold_end))) stdio_handle_t* held_\2 = \2;\n',
                        match.group(2))
    held = source[:match.start(2)] + holds + source[match.end(2):]
    last = [include.end() for include in re.finditer(r'^#include .*\n', held, re.MULTILINE)][-1]
    return held[:last] + HOLD + held[last:]


def function(source, name):
    """Returns the start and end of a function of source."""
    start = re.search(r'^\w[\w ]*\b%s\(' % name, source, re.MULTILINE).start()
    return start, source.index('\n}\n', start) + 3


def without_use(source, name):
    """Takes the use away from one call."""
    start, end = function(source, name)
    body = source[start:end]
    changed = RELEASE.sub('', body).replace('stdio_handle_acquire(', 'stdio_handle_get(')
    assert changed != body, name
    return GET_DECLARATION + source[:start] + changed + source[end:]


def mutations():
    """Yields the name, source path, text and allowed failures."""
    yield from release_mutations(CALL_SOURCES)

    for path in ID_SOURCES + MIXED_SOURCES:
        source = (LIBC / path).read_text()
        copies = list(COPIES.finditer(source))
        assert len(copies) == 1, path
        yield ('use held over the wait in ' + path, path, hold_over_wait(source, copies[0]), (CHECK,))

    for path, name in (('inet/listen.c', 'listen'), ('inet/recv.c', 'recvmsg'), ('inet/send.c', 'sendmsg'),
                       ('os/ipc.c', 'iprecv'), ('compat/ioset.c', 'ioset_ctrl')):
        source = without_use((LIBC / path).read_text(), name)
        yield ('%s without a use' % name, path, source, (FREED,))


def build_test(directory, name, sanitizer, path=None, mutant=None):
    return build(directory, name, 'libc_descriptor_wait_test.c', SOURCES, sanitizer, path, mutant)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-descriptor-wait-') as directory:
        run_sanitizers(directory, build_test, PASSED)
        if not args.mutation_check:
            return
        for name, path, source, expected in mutations():
            mutant = Path(directory) / ('mutant-' + Path(path).name)
            mutant.write_text(source)
            reject(name, build_test(directory, 'mutant', 'address', path, mutant), expected)


if __name__ == '__main__':
    main()
