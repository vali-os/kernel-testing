"""Fail the service calls of libos and libusb at each step, with the generated protocol
code and the real libgracht client, on a POSIX host with ASan/UBSan.

A call can fail when it is sent, during the wait, after the send has returned, or because
its answer cannot be read. None of these may look like success, whatever the stack holds.
The sources are built twice, with every variable without a start value set to 0 (OS_EOK)
and to another value.

--sources builds the libraries from another copy of the tree, for example the one from
before a change. Files that the copy does not have are taken from this tree.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SERVICES = 'librt/libos/services/'
HEADER = 'librt/libos/include/internal/_gracht.h'
FILE = SERVICES + 'file.c'
MOUNT = SERVICES + 'mount.c'
NET = SERVICES + 'net.c'
PATH = SERVICES + 'path.c'
PROCESS = SERVICES + 'process.c'
LIBRARY = SERVICES + 'shared_objects.c'
DEVICE = 'librt/libos/device.c'
UNWIND = 'librt/libos/unwind.c'
USB = 'librt/libusb/functions.c'
SOURCES = (FILE, MOUNT, NET, PATH, PROCESS, LIBRARY, DEVICE, UNWIND, USB)
RUNTIME = ('client_config.c', 'buffer_pool.c', 'stream_pool_registry.c', 'shared.c', 'hashtable.c',
           'control.c', 'crc.c', 'stack.c')
PROTOCOLS = ('file', 'mount', 'net', 'process', 'device', 'storage', 'contracts/driver',
             'contracts/usbhost', 'contracts/usbhub', 'contracts/filesystem')
CLIENTS = ('sys_file', 'sys_mount', 'sys_socket', 'sys_process', 'sys_library', 'ctt_driver', 'ctt_usbhost')
# The first value is OS_EOK for a result that was never set.
START_VALUES = ('zero', 'pattern')

# The wait without a time limit, and the one of libusb with a limit.
WAIT = re.compile(r'( *)(\w+) = (__GrachtAwaitCompleted\(GetGrachtClient\(\), &msg\.base, \w+\)'
                  r'|__AwaitAnswerOrForget\(&msg\.base, \w+\));\n'
                  r' *if \(\2 != OS_EOK\) \{\n *return \2;\n *\}\n')
RESULT = re.compile(r'(    )(\w+ = )((?:sys|ctt)_\w+_result\((?:[^;]*)\);\n)'
                    r'((?:\n|    //[^\n]*\n)*)    if \((?:status|rpcStatus)[^\n]*\) \{\n        return [^\n]*;\n    \}\n')
SENT = re.compile(r'    if \((?:status|rpcStatus)(?: != 0)?\) \{\n        return OS_E(?:UNKNOWN|PROTOCOL);\n    \}\n\n'
                  r'(?=(?:    //[^\n]*\n)*    \w+ = __(?:GrachtAwaitCompleted|AwaitAnswerOrForget)\()')

# Name, source, anchor and replacement.
MUTATIONS = (
    ('failed wait mapped to success', HEADER, '        return OS_EUNKNOWN;\n', '        return OS_EOK;\n'),
    ('status of the call ignored', HEADER,
     '        gracht_client_get_status(client, context) != GRACHT_MESSAGE_COMPLETED) {', '        0) {'),
    ('failed request kept', HEADER, 'if (gracht_client_abandon(client, context) != 0) {', 'if (0) {'),
    ('unreadable text mapped to success', HEADER, '    return OS_EPROTOCOL;\n', '    return OS_EOK;\n'),
    ('long text mapped to success', HEADER, '        return OS_EBUFFER;\n', '        return OS_EOK;\n'),
    ('long address refused', NET, 'status != 0 && errno != ENOBUFS', 'status != 0'),
    ('exit code written by a refused join', PROCESS,
     '    if (oserr == OS_EOK) {\n        *exitCodeOut = exitCode;\n    }\n', '    *exitCodeOut = exitCode;\n'),
    ('tick base written by a refused call', PROCESS,
     '    if (oserr == OS_EOK) {\n        *tickOut = (clock_t)tick.QuadPart;\n    }\n',
     '    *tickOut = (clock_t)tick.QuadPart;\n'),
    ('position written by a refused call', FILE,
     '    if (oserr == OS_EOK) {\n        *position = value;\n    }\n', '    *position = value;\n'),
    ('size written by a refused call', FILE,
     '    if (oserr == OS_EOK) {\n        *size = value;\n    }\n', '    *size = value;\n'),
    ('unload without an answer keeps the library', LIBRARY,
     'if (requestStatus != OS_EOK || status == OS_EOK) {', 'if (requestStatus == OS_EOK && status == OS_EOK) {'),
    ('unload without an answer reported as success', LIBRARY, '            status = requestStatus;\n', ''),
    ('full path looked up without a working directory', PATH,
     '        status = OSGetWorkingDirectory(&buffer[0], maxLength);\n'
     '        if (status != OS_EOK) {\n            return status;\n        }\n',
     '        OSGetWorkingDirectory(&buffer[0], maxLength);\n'),
    ('failed module list not logged', UNWIND,
     '        ERROR("UnwindGetSection: failed to get the modules of the process: %u", oserr);\n', ''),
)


def site_mutations(sources):
    """Leaves out each check of a send, a wait and a result call once, in the functions
    that the test calls. Yields the name, the source path and the text."""
    skipped = ('OSOpenPath', 'OSFlushFile', 'OSProcessSpawn', 'OSSocketAcquire', 'OSSocketOpen', 'OSSocketAccept',
               'OSDeviceIOCtl', '__QueueTransfer', 'OSSocketShutdown')
    for path in SOURCES:
        text = (sources(path)).read_text()
        for kind, pattern in (('send', SENT), ('wait', WAIT), ('result', RESULT)):
            for match in pattern.finditer(text):
                start = text.rfind('\n{\n', 0, match.start())
                function = re.findall(r'^(\w+)\(', text[:start], re.MULTILINE)[-1]
                # The other functions of libusb are not called by this test.
                if function in skipped or (path == USB and 'Periodic' not in function):
                    continue
                if kind == 'send':
                    new = ''
                elif kind == 'wait':
                    new = '%s(void)%s;\n' % (match.group(1), match.group(3))
                else:
                    new = '%s(void)%s' % (match.group(1), match.group(3))
                yield ('%s ignored in %s' % (kind, function), path, text[:match.start()] + new + text[match.end():])


class Builder:
    def __init__(self, directory, sources):
        self.output = Path(directory)
        self.sources = sources
        for service in PROTOCOLS:
            subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                            '--service', str(ROOT / 'protocols' / (service + '.gr')),
                            '--out', directory, '--lang-c', '--client'], check=True)
        # libgracht normally gets this file from CMake.
        (self.output / 'gracht-config').mkdir()
        (self.output / 'gracht-config/config.h').write_text(
            '#ifndef __GRACHT_CONFIG_H__\n#define __GRACHT_CONFIG_H__\n#define HAVE_PTHREAD\n#endif\n')
        base = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-ffunction-sections',
                '-fdata-sections', '-g', '-pthread', '-fno-pie', '-fsanitize=address,undefined',
                '-fno-sanitize-recover=all', '-mllvm', '-asan-globals=0']
        # The client runtime uses the host's headers.
        self.host = base + ['-w', '-D_GNU_SOURCE', '-I' + str(self.output / 'gracht-config'),
                            '-I' + str(ROOT / 'librt/libgracht/include')]
        # Everything else uses the headers of Vali.
        self.vali = base + ['-DVALI', '-DTESTING', '-DMOLLENOS', '-DNDEBUG', '-D__time64_t=int64_t',
                            '-Wno-macro-redefined', '-Wno-incompatible-library-redeclaration',
                            '-I' + str(self.output / 'mutant'), '-I' + directory]
        self.vali += ['-I' + str(ROOT / path) for path in (
            'librt/libc/include', 'librt/libos/include', 'librt/libds/include', 'librt/libddk/include',
            'librt/libusb/include', 'librt/libgracht/include')]
        (self.output / 'mutant/internal').mkdir(parents=True)
        (self.output / 'mutant/internal/_gracht.h').write_text(sources(HEADER).read_text())

        self.common = []
        for path in RUNTIME:
            self.common.append(self.compile(self.host, ROOT / 'librt/libgracht/runtime' / path, 'gracht-' + path))
        self.common.append(self.compile(self.host, ROOT / 'testing/libos_result_host.c', 'host'))
        for name in CLIENTS:
            self.common.append(self.compile(self.vali, self.output / (name + '_service_client.c'), name))
        self.common.append(self.compile(self.vali, ROOT / 'librt/libds/hashtable.c', 'hashtable'))
        self.common.append(self.compile(self.vali, ROOT / 'testing/libos_result_test.c', 'test'))
        self.objects = {value: self.compile_sources(value) for value in START_VALUES}

    def compile(self, flags, source, name):
        target = str(self.output / (name + '.o'))
        subprocess.run(flags + ['-c', str(source), '-o', target], check=True)
        return target

    def compile_sources(self, value, only=None, mutant=None):
        """Compiles the libraries with one start value. mutant takes the place of the
        source only, when given."""
        flags = self.vali + ['-O0', '-ftrivial-auto-var-init=' + value]
        prefix = 'mutant-' if only or mutant else value + '-'
        return {path: self.compile(flags, mutant or self.sources(path), prefix + path.replace('/', '-'))
                for path in SOURCES if only is None or path == only}

    def run(self, objects):
        binary = str(self.output / 'run')
        # The sources also hold functions that the test never calls, such as the system calls.
        subprocess.run([os.environ.get('CC', 'clang'), '-pthread', '-no-pie', '-fsanitize=address,undefined',
                        '-Wl,--gc-sections', '-Wl,--unresolved-symbols=ignore-all',
                        '-Wl,--wrap=gracht_client_await', '-Wl,--wrap=gracht_client_await_timeout'] + self.common + list(objects.values()) +
                       ['-o', binary], check=True)
        environment = dict(os.environ)
        environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
        result = subprocess.run([binary], capture_output=True, text=True, env=environment, timeout=60)
        return result.returncode, result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--sources', type=Path, help='another copy of the tree')
    args = parser.parse_args()

    def sources(path):
        if args.sources and (args.sources / path).is_file():
            return args.sources / path
        return ROOT / path

    with tempfile.TemporaryDirectory(prefix='vali-libos-result-') as directory:
        builder = Builder(directory, sources)
        failed = False
        for value in START_VALUES:
            code, output = builder.run(builder.objects[value])
            print('start value %s:\n%s' % (value, output.strip()), flush=True)
            failed |= code != 0
        if failed:
            raise SystemExit(1)
        if not args.mutation_check:
            return

        mutations = list(site_mutations(sources))
        for name, path, before, after in MUTATIONS:
            text = sources(path).read_text()
            assert text.count(before) == 1, name
            mutations.append((name, path, text.replace(before, after)))
        header = Path(directory) / 'mutant/internal/_gracht.h'
        original = header.read_text()
        for name, path, text in mutations:
            if path == HEADER:
                header.write_text(text)
                objects = builder.compile_sources('zero', mutant=None, only=None)
                header.write_text(original)
            else:
                mutant = Path(directory) / 'mutant.c'
                mutant.write_text(text)
                objects = dict(builder.objects['zero'])
                objects.update(builder.compile_sources('zero', only=path, mutant=mutant))
            code, output = builder.run(objects)
            if code != 1 or 'FAIL ' not in output:
                raise RuntimeError('Undetected mutation: %s\n%s' % (name, output))
            print('rejected: %s (%s)' % (name, output.splitlines()[0]), flush=True)
            if path == HEADER:
                builder.objects['zero'] = builder.compile_sources('zero')
        print('%d mutations rejected' % len(mutations))


if __name__ == '__main__':
    main()
