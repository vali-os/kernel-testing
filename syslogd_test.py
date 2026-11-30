"""Check the syslog service in services/syslogd on a POSIX host with ASan,
UBSan and the leak checker: the text grid, drawing on a framebuffer in
memory, the console, the reader that walks the records returned by
OSKernelLogRead, and the serial output that prints the log through a serial
port driver (syslogd_serial_test.c).

Set CC to the host compiler. --mutation-check builds changed copies of the
sources and fails if the test does not catch each change. When the Vali
compiler exists (VALI_CLANG, default /usr/local/valicc/bin/clang), the
sources are also compiled for i386, AMD64 and AArch64.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SYSLOGD = ROOT / 'services/syslogd'

# Sources linked into each of the three test binaries. The reader binary
# replaces the console and OSKernelLogRead with stubs. The serial binary
# replaces the kernel log, deviced, the port driver and usched with fakes.
CONSOLE_SOURCES = ('console/text.c', 'console/fb.c', 'console/font.c', 'console/console.c')
READER_SOURCES = ('reader.c',)
SERIAL_SOURCES = ('serial.c', 'reader.c')

# Contracts whose generated client headers serial.c includes.
CONTRACTS = (ROOT / 'protocols/contracts/serial.gr', ROOT / 'protocols/device.gr')

# The text grid decodes UTF-8 with mstr_next from libds. These libds sources,
# relative to librt/libds, are linked into the console binary. The generated
# tables are only needed by mstr_unicode.c and are built without -Werror, the
# same way testing/libds_utf8_test.py builds them. mstr_next itself is tested
# there.
LIBDS = ROOT / 'librt/libds'
LIBDS_SOURCE = 'mstring/unicode/mstr_unicode.c'
LIBDS_TABLE_SOURCES = (
    'mstring/unicode/mstr_conv.c',
    'mstring/unicode/mstr_digits.c',
    'mstring/unicode/mstr_props.c',
)

# Each mutation must make a check in syslogd_test.c fail or make a sanitizer
# stop the test.
MUTATIONS = (
    ('console/text.c',
     '    if (grid->CursorColumn == grid->Columns) {\n        __NewLine(grid);\n    }\n',
     '',
     'text past the right edge is written outside the row'),
    ('console/text.c',
     '    grid->FirstRow = (grid->FirstRow + 1) % grid->Rows;\n',
     '',
     'scrolling does not move the rows up'),
    ('console/text.c',
     '    __ClearRow(grid, grid->Rows - 1);\n    TextGridMarkAllDirty(grid);',
     '    __ClearRow(grid, grid->Rows - 1);',
     'scrolling does not redraw the moved rows'),
    ('console/text.c',
     '    __MarkDirty(grid, grid->CursorRow);\n',
     '    if (false) {\n        __MarkDirty(grid, grid->CursorRow);\n    }\n',
     'a written row is not redrawn'),
    ('console/fb.c',
     '        if (g_fontIndices[middle] < character) {',
     '        if (g_fontIndices[middle] > character) {',
     'the glyph search looks in the wrong half'),
    ('console/fb.c',
     '    return ((value * component->Mask) / 0xFF) << component->Position;',
     '    return value << component->Position;',
     'a color component is not scaled to its mask'),
    ('console/fb.c',
     '    if (video->Type != OSBOOTVIDEO_FRAMEBUFFER || video->DepthBits != 32 ||',
     '    if (video->Type != OSBOOTVIDEO_FRAMEBUFFER ||',
     'modes that are not 32 bit are accepted'),
    ('console/fb.c',
     '    if (top < framebuffer->Height) {',
     '    if (false) {',
     'clearing leaves the rows below the last text row'),
    ('console/fb.c',
     '        __CopyScratch(framebuffer, FRAMEBUFFER_MARGIN + row * g_fontHeight);',
     '        __CopyScratch(framebuffer, row * g_fontHeight);',
     'text is drawn over the top margin'),
    ('console/console.c',
     '    status = FramebufferCheckMode(&video);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '',
     'a framebuffer is mapped in a mode that cannot be drawn on'),
    ('console/console.c',
     '    if (record->Level == OSSYSLOGLEVEL_TRACE ||',
     '    if (false ||',
     'trace messages are shown'),
    ('console/console.c',
     '    if (state == __CONSOLE_STATE_INHIBITED) {\n        return;\n    }',
     '',
     'an inhibited console still draws'),
    ('console/console.c',
     '        FramebufferClear(&g_console.Framebuffer);\n        TextGridMarkAllDirty(&g_console.Grid);',
     '        TextGridMarkAllDirty(&g_console.Grid);',
     'an uninhibit keeps what others drew on the screen'),
    ('reader.c',
     '    reader->NextSequence = result.NextSequence;\n',
     '',
     'the reader reads the same messages again'),
    ('reader.c',
     '    if (result.Dropped != 0) {\n        ConsoleShowDropped(result.Dropped);\n    }',
     '',
     'dropped messages are not reported'),
    ('reader.c',
     '        record->Size < sizeof(OSKernelLogRecord_t) + record->Length ||',
     '',
     'a record shorter than its text is accepted'),
    ('reader.c',
     "        text[record->Length] = '\\0';",
     '',
     'the padding after a message is shown as text'),
    ('reader.c',
     '        if (recordCount != 0) {',
     '        if (false) {',
     'the reader sleeps while a backlog is waiting'),
    ('reader.c',
     '    LogReaderDestroy(reader);\n    free(reader);\n}',
     '}',
     'the job leaks its reader'),
    ('serial.c',
     '    if (protocolId != __SERIAL_PROTOCOL_ID) {\n        return;\n    }\n',
     '',
     'a device of another protocol is taken as a serial port'),
    ('serial.c',
     '        status = __SkipRecords(&result);',
     '        (void)__SkipRecords;\n        status = __PrintBatch(&result, cancellationToken);',
     'the log is printed twice when the kernel has a serial console'),
    ('serial.c',
     '    (void)__ChangeState(SERIAL_OUTPUT_STOPPED, UUID_INVALID);\n    LogReaderDestroy(&g_output.Reader);',
     '    (void)__ChangeState(SERIAL_OUTPUT_STOPPED, UUID_INVALID);',
     'the job leaks its read buffer'),
    ('serial.c',
     '    if (state == SERIAL_OUTPUT_WAITING && (wanted == UUID_INVALID || wanted == deviceId)) {',
     '    if (state != SERIAL_OUTPUT_PRINTING && (wanted == UUID_INVALID || wanted == deviceId)) {',
     'a port is taken before the job waits for one'),
    ('serial.c',
     '(wanted == UUID_INVALID || wanted == deviceId)',
     '(1)',
     'a port with another device ID is taken in the driver state'),
    ('serial.c',
     '    g_output.Reader.NextSequence = result->NextSequence;\n    if (result->BytesRead != 0 || result->Dropped != 0) {',
     '    if (result->BytesRead != 0 || result->Dropped != 0) {',
     'the kernel state does not move past the records it read'),
    ('serial.c',
     '    if (usched_job_sleep_us(__SERIAL_KERNEL_POLL_US) != 0) {',
     '    if (usched_job_sleep_us(__SERIAL_POLL_US) != 0) {',
     'the kernel state polls as fast as printing'),
    ('serial.c',
     '            portInUse = __ChangeState(SERIAL_OUTPUT_KERNEL_CONSOLE, UUID_INVALID);',
     '            portInUse = UUID_INVALID;',
     'the port is kept when the kernel takes its port back'),
    ('serial.c',
     '            g_output.Reader.NextSequence = result->ConsoleSequence;\n',
     '',
     'the driver state does not start at ConsoleSequence'),
    ('serial.c',
     '(unsigned long long)result->ConsoleSequence);\n            return __FindPorts();',
     '(unsigned long long)result->ConsoleSequence);\n            return OS_EOK;',
     'the ports are not asked for again in the driver state'),
    ('serial.c',
     '            if (g_output.Reader.NextSequence != readFrom) {\n                continue;\n            }',
     '            (void)readFrom;',
     'records read before the cursor moved are printed'),
    ('serial.c',
     '           result->ConsoleDevice != g_output.Console.Device ||\n',
     '',
     'a new device in the driver state is not a change'),
    ('serial.c',
     ' ||\n           result->ConsoleSequence != g_output.Console.Sequence;',
     ';',
     'a new release to the same device is not a change'),
    ('serial.c',
     '    if (g_output.Console.State == OSLOGCONSOLE_DRIVER) {\n        __Acknowledge(&port);\n    }',
     '    (void)__Acknowledge;',
     'printed batches are not acknowledged'),
    ('serial.c',
     '    if (g_output.Console.State == OSLOGCONSOLE_DRIVER) {\n        __Acknowledge(&port);',
     '    if (true) {\n        __Acknowledge(&port);',
     'batches are acknowledged without a driver state'),
    ('serial.c',
     '    status = OSKernelLogConsoleAcknowledge(g_output.Reader.NextSequence);',
     '    status = OSKernelLogConsoleAcknowledge(g_output.Reader.NextSequence - 1);',
     'the acknowledge names the wrong message'),
    ('serial.c',
     '    if (status == OS_EOK || status == OS_ENOTSUPPORTED) {',
     '    if (status == OS_EOK) {',
     'a resumed port is logged as a failed acknowledge'),
    ('serial.c',
     '    if (g_output.AcknowledgeReport == __SERIAL_ACKNOWLEDGE_REPORTED) {\n        return;\n    }',
     '',
     'a failed acknowledge is logged for every batch'),
    ('serial.c',
     '    switch (result->ConsoleState) {',
     '    switch (result->ConsoleState == 7 ? OSLOGCONSOLE_NONE : result->ConsoleState) {',
     'an unknown console state is followed'),
    ('serial.c',
     '    if (g_output.State == SERIAL_OUTPUT_PRINTING && g_output.DeviceId == deviceId) {\n'
     '        g_output.State    = SERIAL_OUTPUT_WAITING;',
     '    if (g_output.State == SERIAL_OUTPUT_PRINTING) {\n'
     '        g_output.State    = SERIAL_OUTPUT_WAITING;',
     'removing any device drops the port in use'),
    ('serial.c',
     "            line[length++] = '\\r';",
     '',
     'lines end without CR'),
    ('serial.c',
     '        offset += written;',
     '        offset += chunk;',
     'the bytes a driver did not take are lost'),
    ('serial.c',
     '    if (written > length) {',
     '    if (false) {',
     'a driver that claims too many bytes is trusted'),
    ('serial.c',
     '    if (result->Dropped != 0) {',
     '    if (false) {',
     'dropped messages are not reported on serial'),
    ('serial.c',
     '        g_output.Reader.NextSequence = record->Sequence + 1;\n',
     '',
     'a message is printed again on the next port after it was sent'),
    ('serial.c',
     '        status = __WriteText(port, &line[0], length, cancellationToken);\n        if (status != OS_EOK) {\n'
     '            return status;\n        }\n\n        g_output.Reader.NextSequence',
     '        (void)__WriteText(port, &line[0], length, cancellationToken);\n'
     '        g_output.Reader.NextSequence',
     'a failed write is not noticed'),
    ('serial.c',
     '    if (status == OS_EOK && !__IsPortInUse(port)) {\n        status = OS_ENOENT;\n    }',
     '',
     'a write keeps waiting on a removed port'),
    ('serial.c',
     '        status = __SubscribeToDevices();\n        if (status != OS_EOK) {\n            return status;\n        }',
     '        (void)__SubscribeToDevices();',
     'a failed device subscription is not noticed'),
    ('serial.c',
     '        g_output.Deviced = __SERIAL_DEVICED_SUBSCRIBED;',
     '',
     'the job subscribes to deviced every time it asks for ports'),
    ('serial.c',
     '        if (!LogReaderRecordIsValid(offset, result->BytesRead, record)) {\n            break;\n        }',
     '',
     'a malformed record is printed'),
    ('serial.c',
     '    g_output.Reader.NextSequence = result->NextSequence;\n    return OS_EOK;',
     '    return OS_EOK;',
     'a read with a malformed record is read again'),
    ('serial.c',
     '    } else if (status != OS_EOK) {\n        __DropPort(&port, status);',
     '    } else if (false) {\n        __DropPort(&port, status);',
     'a port whose write failed is kept'),
)


def generate_contracts(output):
    # Generated the same way the build does. Only the headers are used: the
    # test fakes the calls the generated client sources would make.
    generated = output / 'generated'
    generated.mkdir(exist_ok=True)
    for contract in CONTRACTS:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(contract), '--out', str(generated),
                        '--lang-c', '--client'], check=True, capture_output=True)
    return generated


def host_flags():
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-DTESTING',
               '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('testing/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include'):
        command += ['-I', str(ROOT / include)]
    command += ['-idirafter', str(ROOT / 'librt/libc/include')]
    return command


def build_libds(output):
    compiler = [os.environ.get('CC', 'clang'), '-std=gnu11',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
                '-I', str(LIBDS / 'include')]
    objects = []
    for source in (LIBDS_SOURCE,) + LIBDS_TABLE_SOURCES:
        warnings = ['-Wall', '-Wextra', '-Werror'] if source == LIBDS_SOURCE else ['-w']
        target = output / (Path(source).stem + '.o')
        subprocess.run(compiler + warnings + ['-c', str(LIBDS / source), '-o', str(target)],
                       check=True)
        objects.append(str(target))
    return objects


def build(source_directory, output, libds, generated):
    flags = host_flags()
    flags += ['-I', str(source_directory), '-I', str(source_directory / 'console')]
    test_source = str(ROOT / 'testing/syslogd_test.c')
    console = output / 'syslogd_console'
    reader = output / 'syslogd_reader'
    serial = output / 'syslogd_serial'
    subprocess.run(flags + [test_source] +
                   [str(source_directory / source) for source in CONSOLE_SOURCES] +
                   libds + ['-o', str(console)], check=True)
    subprocess.run(flags + ['-DSYSLOGD_TEST_READER', test_source] +
                   [str(source_directory / source) for source in READER_SOURCES] +
                   ['-o', str(reader)], check=True)
    # The generated headers are not held to the warning rules of syslogd.
    subprocess.run(flags + ['-I', str(ROOT / 'librt/libgracht/include'), '-isystem', str(generated),
                            str(ROOT / 'testing/syslogd_serial_test.c')] +
                   [str(source_directory / source) for source in SERIAL_SOURCES] +
                   ['-o', str(serial)], check=True)
    return console, reader, serial


def run(binaries, capture):
    for binary in binaries:
        result = subprocess.run([str(binary)], capture_output=capture, timeout=60)
        if result.returncode != 0:
            return False
    return True


def cross_compile(output, generated):
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if not Path(compiler).exists():
        print('Vali compiler not found, cross-compilation skipped:', compiler, flush=True)
        return
    includes = ['-isystem', str(generated)]
    for include in ('librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include', 'librt/libgracht/include', 'services/syslogd',
                    'services/syslogd/console'):
        includes += ['-I', str(ROOT / include)]
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [compiler, '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions',
                 '-ffreestanding', '-nostdlibinc', '-O2', '-Wall', '-Wextra', '-Werror']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in CONSOLE_SOURCES + SERIAL_SOURCES:
            subprocess.run(flags + includes + ['-c', str(SYSLOGD / source),
                           '-o', str(output / (Path(source).stem + '.o'))], check=True)
        print('syslogd production compilation:', arch, 'passed', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-syslogd-') as directory:
        output = Path(directory)
        generated = generate_contracts(output)
        cross_compile(output, generated)
        libds = build_libds(output)
        if not run(build(SYSLOGD, output, libds, generated), capture=False):
            raise RuntimeError('syslogd tests failed')
        if not args.mutation_check:
            return
        for name, before, after, reason in MUTATIONS:
            text = (SYSLOGD / name).read_text()
            assert text.count(before) == 1, before
            mutant = output / 'mutant'
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(SYSLOGD, mutant)
            (mutant / name).write_text(text.replace(before, after))
            if run(build(mutant, output, libds, generated), capture=True):
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)


if __name__ == '__main__':
    main()
