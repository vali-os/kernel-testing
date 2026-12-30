"""Exercise socket inheritance and packet addressing with real client/netd code."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-socket-io-') as directory:
    output = Path(directory)
    for service in ('net', 'process', 'file', 'device'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(ROOT / 'protocols' / (service + '.gr')),
                        '--out', directory, '--lang-c', '--client', '--server'], check=True)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING',
             '-DMOLLENOS', '-D__time64_t=int64_t', '-DNDEBUG', '-fms-extensions',
             '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections',
             '-Wl,--gc-sections', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-mllvm', '-asan-globals=0', '-g', '-pthread', '-I' + directory]
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libc/include', 'librt/libos/include', 'librt/libds/include',
               'librt/libddk/system/include', 'librt/libgracht/include', 'services/netd')]
    binary = str(output / 'socket-io')
    command = flags + [str(ROOT / 'testing/socket_io_test.c'),
                       str(ROOT / 'librt/libds/streambuffer.c'),
                       str(ROOT / 'librt/libds/list.c'),
                       str(ROOT / 'librt/libds/queue.c'),
                       str(ROOT / 'librt/libos/volatile.c'), '-o', binary]
    environment = dict(os.environ)
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True, env=environment)
    if args.mutation_check:
        mutations = {
            'invert unconnected send guard': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'packet.destination == UUID_INVALID', 'packet.destination != UUID_INVALID'),
            'ignore inherited peer': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'packet.destination = atomic_load_explicit(&state->Peer, memory_order_acquire);',
                'packet.destination = UUID_INVALID;'),
            'redirect queued packet after reconnect': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                'NetworkManagerSocketGetUnsafe(Packet->destination)',
                'NetworkManagerSocketGetUnsafe(NetworkManagerSocketGetUnsafe(1)->Domain->ConnectedSocket)'),
            'leave shared peer unchanged': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                'atomic_store_explicit(&state->Peer, peer, memory_order_release);',
                '(void)state;'),
            'overflow short receive address': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'MIN(message->msg_namelen, packet.addresslen)', 'packet.addresslen'),
            'post credit for Internet sockets': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'if (socket->Domain == AF_INET) {', 'if (socket->Domain == AF_MAX) {'),
            'mark both sides of a pipe as multiple': (
                'services/netd/sockets/socket.c', 'SOCKET_SERVER_SOURCE',
                'unsigned int BufferOptions    = STREAMBUFFER_GLOBAL;',
                'unsigned int BufferOptions    = STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_READERS | '
                'STREAMBUFFER_MULTIPLE_WRITERS;'),
            'report a full pipe as sent': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '            return OS_EWOULDBLOCK;\n        }\n        return OS_EMSGSIZE;',
                '            return OS_EOK;\n        }\n        return OS_EMSGSIZE;'),
            'send without the datagram size check': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'meta_len + payload_len > stream->capacity - sizeof(size_t)', 'false'),
            'refuse the largest datagram': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'meta_len + payload_len > stream->capacity - sizeof(size_t)',
                'meta_len + payload_len >= stream->capacity - sizeof(size_t)'),
            'report a disabled send pipe as too small': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '        if (streambuffer_has_option(stream, STREAMBUFFER_DISABLED)) {\n'
                '            return OS_ELINKINVAL;\n        }\n', ''),
            'report an empty pipe as read': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '        return OS_EWOULDBLOCK;\n    }\n\n    // Every packet',
                '        return OS_EOK;\n    }\n\n    // Every packet'),
            'accept a packet without a packethdr': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '        return OS_ELINKINVAL;\n    }\n\n    // Reset the message flag',
                '        return OS_EOK;\n    }\n\n    // Reset the message flag'),
            'blocking read on a disabled pipe would block': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'if (streambuffer_has_option(stream, STREAMBUFFER_DISABLED) ||\n'
                '            !(rwOptions->flags & STREAMBUFFER_NO_BLOCK)) {',
                'if (false) {'),
            'end the payload at an empty iovec': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '        if (iov->iov_len == 0) {\n            continue;\n        }',
                '        if (iov->iov_len == 0) {\n            break;\n        }'),
            'write into the pipe of any socket': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                'if (TargetSocket != NULL && TargetSocket->DomainType != AF_LOCAL) {', 'if (false) {'),
            'accept a packet above the capacity of netd': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                'if (bytesRead > Socket->Send.Capacity - sizeof(size_t)) {', 'if (false) {'),
            'drop the largest packet of a send pipe': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                'if (bytesRead > Socket->Send.Capacity - sizeof(size_t)) {',
                'if (bytesRead >= Socket->Send.Capacity - sizeof(size_t)) {'),
            'keep the room of a dropped packet': (
                'services/netd/sockets/domains/local.c', 'SOCKET_LOCAL_SOURCE',
                '                streambuffer_read_packet_end(&packetCtx);\n                return OS_EPROTOCOL;',
                '                return OS_EPROTOCOL;'),
            'go on after a short stream send': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '        if (bytes_streamed < iov->iov_len) {\n            break;\n        }\n', ''),
            'accept reads the local state of the socket': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '    if (sys_socket_accept(GetGrachtClient(), &msg.base, handle->ID) != 0) {',
                '    if (((struct Socket*)handle->Payload)->Type == SOCK_DGRAM) {\n'
                '        return OS_ENOTSUPPORTED;\n    }\n'
                '    if (sys_socket_accept(GetGrachtClient(), &msg.base, handle->ID) != 0) {'),
            'listen of a datagram socket reaches netd': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                '    socket = handle->Payload;\n    if (socket->Type != SOCK_SEQPACKET && socket->Type != SOCK_STREAM) {',
                '    socket = handle->Payload;\n    if (false) {'),
            'forget truncated address length': (
                'librt/libos/services/net.c', 'SOCKET_CLIENT_SOURCE',
                'message->msg_name != NULL ? packet.addresslen : 0', 'addressBytes'),
        }
        for name, (filename, define, before, after) in mutations.items():
            source = (ROOT / filename).read_text()
            assert source.count(before) == 1, name
            mutant = output / Path(filename).name
            mutant.write_text(source.replace(before, after))
            subprocess.run(command + ['-I' + str((ROOT / filename).parent),
                                      f'-D{define}="{mutant}"'], check=True)
            result = subprocess.run([binary], env=environment, capture_output=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected socket mutation: ' + name)
            print('Rejected socket mutation: ' + name)
