"""Build and run the host tests of the socket manager of netd.

inet_domain_test runs the Internet domain (sockets/domains/internet.c) on the
fake Internet socket layer of testing/net/inet_layer_fake.c. socket_manager_test
runs the manager itself (sockets/manager.c) with socket.c, every domain and the
same fake layer: the I/O set subscription of each domain, the events of
Internet sockets, the destroy that waits for the stack, and the bind replies
of both domains. Both use the C library headers of Vali, with kernel calls and
Gracht replaced by recording stubs. --mutation-check builds changed copies of
the production sources and expects each to fail.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOCKETS = ROOT / 'services/netd/sockets'

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

# The production sources and C library files of each test. The test file
# itself includes the source named by its define, so a mutation can swap it.
LIBDS = ([ROOT / 'librt/libds' / name for name in ('streambuffer.c', 'list.c', 'queue.c', 'rbtree.c')] +
         [ROOT / 'librt/libos/volatile.c'])
FAKE = ROOT / 'testing/net/inet_layer_fake.c'
TESTS = {
    'inet_domain_test': {
        'source': ROOT / 'testing/net/inet_domain_test.c',
        'define': 'INET_DOMAIN_SOURCE',
        'included': SOCKETS / 'domains/internet.c',
        'others': [FAKE, ROOT / 'librt/libos/error_codes.c'],
        'passed': 'Internet domain: hooks, deferred replies, peers, close and release, addresses and errors passed',
    },
    'socket_manager_test': {
        'source': ROOT / 'testing/socket_manager_test.c',
        'define': 'SOCKET_MANAGER_SOURCE',
        'included': SOCKETS / 'manager.c',
        'others': [SOCKETS / name for name in ('socket.c', 'domains/domains.c', 'domains/local.c',
                                               'domains/internet.c', 'domains/bt.c', 'domains/unspec.c')] +
                  [FAKE, ROOT / 'librt/libos/error_codes.c'] + LIBDS,
        'passed': 'Socket manager: subscriptions, Internet events, waiting destroys, bind replies and pairs passed',
    },
}

# Each mutation names the test that must catch it, the text to replace in the
# production file that the test includes, and its replacement.
MUTATIONS = {
    'received datagrams post a control event': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        'event == NET_INET_EVENT_RECEIVED ? IOSETIN : IOSETCTL', 'IOSETCTL'),
    'the release posts received data': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    __PostEvents(key, IOSETSYN);', '    __PostEvents(key, IOSETIN);'),
    'a connect publishes no peer': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '            __PublishPeer(socket);\n', ''),
    'a close frees a socket the stack still uses': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    domain->State = INTERNET_SOCKET_CLOSING;\n    return OS_EINPROGRESS;',
        '    domain->State = INTERNET_SOCKET_RELEASED;\n    return OS_EOK;'),
    'a close leaves the waiting request unanswered': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    if (domain->Request != INTERNET_REQUEST_NONE) {\n        __FinishRequest(domain, OS_ECONNABORTED);\n'
        '    }\n\n    switch (domain->State) {',
        '    switch (domain->State) {'),
    'the release of a closing socket destroys nothing': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '            return NetworkManagerSocketShutdown(socket->Handle.ID, SYS_CLOSE_OPTIONS_DESTROY);',
        '            return OS_EOK;'),
    'the release of an open socket destroys it': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '                __FinishRequest(domain, OS_ECONNABORTED);\n            }\n            return OS_EOK;',
        '                __FinishRequest(domain, OS_ECONNABORTED);\n            }\n'
        '            return NetworkManagerSocketShutdown(socket->Handle.ID, SYS_CLOSE_OPTIONS_DESTROY);'),
    'a result of another request is taken as the answer': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '        status = OS_EUNKNOWN;\n', ''),
    'a closing socket still marks sends': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        "if ((events & IOSETOUT) && domain->State == INTERNET_SOCKET_OPEN) {",
        "if (events & IOSETOUT) {"),
    'SO_ERROR returns the code of libos': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '        value = OsErrToErrNoCode(error);\n', '        value = (int)error;\n'),
    'a full socket table is reported as busy': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '        return OS_EBUFFER;\n', '        return OS_EBUSY;\n'),
    'SO_BROADCAST is read as SO_ERROR': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    if (option == SO_BROADCAST) {', '    if (false) {'),
    'SO_BROADCAST is read inverted': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        'value = broadcast == NET_INET_BROADCAST_ALLOWED ? 1 : 0;',
        'value = broadcast == NET_INET_BROADCAST_ALLOWED ? 0 : 1;'),
    'a short SO_BROADCAST value is taken': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    if (data == NULL || length < (socklen_t)sizeof(value)) {', '    if (data == NULL) {'),
    'SO_BROADCAST zero allows broadcasts': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        'value != 0 ? NET_INET_BROADCAST_ALLOWED : NET_INET_BROADCAST_DENIED', 'NET_INET_BROADCAST_ALLOWED'),
    'the Internet domain sets no options': (
        'inet_domain_test', SOCKETS / 'domains/internet.c',
        '    domain->Ops.SetOption       = __InternetSetOption;\n', ''),
    'Internet sockets get credit events': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '(IOSETOUT | IOSETCTL | IOSETSYN) : (IOSETOUT | IOSETCREDIT)',
        '(IOSETOUT | IOSETCREDIT) : (IOSETOUT | IOSETCREDIT)'),
    'the address is never allocated': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    oserr = DomainAllocateAddress(socket);\n', '    oserr = OS_EOK;\n'),
    'a destroy does not wait for the domain': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (SocketDisconnectImpl(socket) == OS_EINPROGRESS) {',
        '    if (SocketDisconnectImpl(socket) == OS_EINPROGRESS && false) {'),
    'Internet events go to the send queue': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (DomainHandlesEvents(socket)) {\n        status = DomainEvents',
        '    if (false) {\n        status = DomainEvents'),
    'every bind is answered by the handler': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (status != OS_EOK) {\n        sys_socket_bind_response(message, status);\n    }',
        '    sys_socket_bind_response(message, status);'),
    'a bind of a connected socket waits instead of failing': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (Socket->Configuration.Connecting || Socket->Configuration.Connected) {\n'
        '        return OS_EINVALPARAMS;',
        '    if (Socket->Configuration.Connecting || Socket->Configuration.Connected) {\n'
        '        return OS_EINPROGRESS;'),
    'a concurrent SOCK_DGRAM connect clears Connecting': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (socket->Configuration.Connecting) {\n        return OS_EINPROGRESS;\n    }',
        '    if (socket->Type != SOCK_DGRAM && socket->Configuration.Connecting) {\n'
        '        return OS_EINPROGRESS;\n    }'),
    'an accept without a listen is taken': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (!socket->Configuration.Passive) {\n        return OS_ENOTSUPPORTED;\n    }\n'
        '    return DomainAccept', '    return DomainAccept'),
    'sockets of two domains are paired': (
        'socket_manager_test', SOCKETS / 'manager.c',
        '    if (Socket1->DomainType != Socket2->DomainType) {', '    if (false) {'),
}


def compile_test(directory, name):
    """Returns the command that builds one test, and the binary it makes."""
    test = TESTS[name]
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING', '-DMOLLENOS',
             '-D__time64_t=int64_t', '-DNDEBUG', '-fms-extensions', '-Wno-macro-redefined',
             '-Wall', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-but-set-variable',
             '-Wno-incompatible-library-redeclaration', '-Wno-pointer-sign',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-mllvm', '-asan-globals=0',
             '-g', '-I' + str(directory)]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/include', 'librt/libgracht/include', 'services/netd',
               'services/netd/sockets', 'services/netd/sockets/domains')]
    others = [str(path) for path in test['others']]
    binary = Path(directory) / name
    command = flags + [str(test['source'])] + others + ['-o', str(binary)]
    return command, binary


def run(binary):
    environment = dict(os.environ)
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=1'
    return subprocess.run([str(binary)], env=environment, capture_output=True, text=True)


with tempfile.TemporaryDirectory(prefix='vali-socket-manager-') as directory:
    output = Path(directory)
    for service in ('net', 'process', 'file', 'device'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (service + '.gr')),
                        '--out', directory, '--lang-c', '--client', '--server'], check=True)
    for name, test in TESTS.items():
        command, binary = compile_test(output, name)
        subprocess.run(command, check=True)
        result = run(binary)
        if result.returncode != 0 or test['passed'] not in result.stdout:
            print(result.stdout + result.stderr)
            raise RuntimeError(name + ' failed')
        print(result.stdout.strip())

    if args.mutation_check:
        for mutation, (name, path, before, after) in MUTATIONS.items():
            test = TESTS[name]
            assert path == test['included'], mutation
            source = path.read_text()
            assert source.count(before) == 1, mutation
            mutant = output / ('mutant-' + path.name)
            mutant.write_text(source.replace(before, after))
            command, binary = compile_test(output, name)
            command += [f'-D{test["define"]}="{mutant}"']
            subprocess.run(command, check=True)
            result = run(binary)
            if result.returncode == 0:
                raise RuntimeError('Undetected socket manager mutation: ' + mutation)
            print('Rejected socket manager mutation: ' + mutation)
