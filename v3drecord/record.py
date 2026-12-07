"""Record the triangle job of the V3D board test from Mesa, and write its tables.

The board test (testing/target/v3dtest) draws one triangle with a job that
Mesa's V3D driver made. This script makes that job again on the host and
turns it into C tables:

1. It builds the recorder (recorder.c, a device for Mesa's drm-shim) against
   the shim core of a native Mesa build, and the GLES program
   (triangle_gles.c) against that build's EGL and GLES libraries.
2. For V3D 4.2 and 7.1 it runs the GLES program twice through the recorder.
   The recorder hands out GPU addresses from a first layout in one run and a
   second layout in the other. The first run also prints Mesa's text dump of
   the job (V3D_DEBUG=clif).
3. It finds the addresses inside the buffers (find_addresses), proves the
   finding (check_moved, compare_with_dump), and works out the role of each
   buffer, the list positions, the tile ranges and the target layout.
4. It writes triangle_job_v42.c and triangle_job_v71.c. Their structures are
   in triangle_job.h, which is written by hand.

Every check that fails stops the script with a message. Two runs on the same
Mesa build write the same files.

Example, from the repository root:

    systemd-run --user --scope -q -p MemoryMax=2G -p MemorySwapMax=0 \\
        python3 testing/v3drecord/record.py --mesa-build build/v3d-work/mesa-host \\
        --work build/v3d-work/record

With --compare the tables are written into the work directory and compared
with the checked-in ones instead. See README.md next to this file.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
TABLE_DIR = ROOT / 'testing/target/v3dtest'
GPUS = (42, 71)

# The layouts of recorder.c. In the second layout buffer i lies
# SECOND_STEP * (i + 1) bytes above its place in the first.
SECOND_STEP = 0x01001000
PAGE_SIZE = 0x1000

# The recording file of recorder.c.
MAGIC = b'V3DREC01'
PARAMETERS = ('bcl_start', 'bcl_end', 'rcl_start', 'rcl_end', 'qma', 'qms', 'qts', 'flags', 'in_sync_bcl',
              'in_sync_rcl', 'out_sync', 'perfmon_id', 'extensions_low', 'extensions_high', 'bo_handle_count')

# An address field is a 32 bit word: the address, with other fields of the
# packet in the low bits that the address leaves free. In Mesa's packet
# description (src/broadcom/cle/v3d_packet.xml) an address starts at bit 6
# of its word at the latest, so those low bits are below 64.
ADDRESS_LOW_BITS = 64

# Mesa's names of the memory formats of a store, and the layout names of the
# tables (enum V3dTriangleTiling in triangle_job.h). Only these are known.
TILINGS = {
    'Raster': 'V3dTriangleTilingRaster',
    'UIF (No XOR)': 'V3dTriangleTilingUifNoXor',
    'UIF (XOR)': 'V3dTriangleTilingUifXor',
}

# Bytes for each pixel of the output formats of a store that are known.
FORMAT_BYTES = {'rgba8': 4}

# One microtile is 64 bytes. A UIF block is 2 by 2 microtiles. The height of
# a microtile in pixels for each size of a pixel (v3d_utile_height in
# src/broadcom/common/v3d_tiling.c).
UTILE_HEIGHT = {1: 8, 2: 4, 4: 4, 8: 2, 16: 2}

ROLES = ('V3dTriangleRoleBinningList', 'V3dTriangleRoleRenderList', 'V3dTriangleRoleTileAllocation',
         'V3dTriangleRoleTileState', 'V3dTriangleRoleRenderTarget', 'V3dTriangleRoleOtherData')
ROLE_WORDS = {
    'V3dTriangleRoleBinningList': 'binning list',
    'V3dTriangleRoleRenderList': 'render list',
    'V3dTriangleRoleTileAllocation': 'tile allocation',
    'V3dTriangleRoleTileState': 'tile state',
    'V3dTriangleRoleRenderTarget': 'render target',
    'V3dTriangleRoleOtherData': 'other data',
}


def fail(message):
    raise SystemExit('record: ' + message)


def run(command, log, **options):
    """Runs a command with its output in log. Stops the script when it fails."""
    with log.open('w') as handle:
        handle.write(shlex.join(str(word) for word in command) + '\n')
        handle.flush()
        result = subprocess.run(command, stdout=handle, stderr=subprocess.STDOUT, timeout=600, **options)
    if result.returncode != 0:
        fail(f'{command[0]} failed with {result.returncode}, see {log}')


#############################################################################
# Building the recorder and the GLES program.

class MesaBuild:
    """A native Mesa build directory: its source, configure options and libraries."""

    def __init__(self, path):
        self.path = path.resolve()
        info = self.path / 'meson-info/meson-info.json'
        if not info.exists():
            fail(f'{self.path} is not a Meson build directory (no {info})')
        self.source = Path(json.loads(info.read_text())['directories']['source'])
        self.options = self.configure_options()
        for library in ('src/egl/libEGL.so', 'src/mesa/glapi/es2api/libGLESv2.so', 'src/drm-shim/libdrm_shim.a',
                        'src/broadcom/drm-shim/libv3d_noop_drm_shim.so'):
            if not (self.path / library).exists():
                fail(f'{self.path} has no {library}. Build it with the options BUILDING.md names.')

    def configure_options(self):
        """The options Meson was configured with, from the first line that names them in meson-log.txt."""
        log = self.path / 'meson-logs/meson-log.txt'
        with log.open(errors='replace') as handle:
            for line in handle:
                if line.startswith('Build Options: '):
                    return line[len('Build Options: '):].strip()
        fail(f'{log} names no build options')

    def library_path(self):
        return ':'.join(str(self.path / part) for part in (
            'src/egl', 'src/mesa/glapi/es2api', 'src/gallium/targets/dri', 'src/gbm'))

    def shim_compile_command(self):
        """The compile command of Mesa's own V3D shim device (v3d_noop.c), as a list of words,
        without its source, output and dependency file. It holds every include and define the
        shim core needs."""
        commands = json.loads((self.path / 'compile_commands.json').read_text())
        for entry in commands:
            if entry['file'].endswith('src/broadcom/drm-shim/v3d_noop.c'):
                words = shlex.split(entry['command'])
                kept = []
                skip = False
                for word in words:
                    if skip:
                        skip = False
                    elif word in ('-o', '-c', '-MQ', '-MF'):
                        skip = True
                    elif word != '-MD':
                        kept.append(word)
                return kept
        fail('compile_commands.json has no command for src/broadcom/drm-shim/v3d_noop.c')

    def shim_link_arguments(self):
        """The link arguments of Mesa's own V3D shim device, from build.ninja."""
        target = 'build src/broadcom/drm-shim/libv3d_noop_drm_shim.so:'
        with (self.path / 'build.ninja').open() as handle:
            found = False
            for line in handle:
                if line.startswith(target):
                    found = True
                elif found and line.startswith(' LINK_ARGS = '):
                    words = shlex.split(line[len(' LINK_ARGS = '):])
                    return [word for word in words if not word.startswith('-Wl,-soname,')]
                elif found and not line.startswith(' '):
                    break
        fail('build.ninja has no link arguments for libv3d_noop_drm_shim.so')


def build_tools(mesa, work):
    """Builds recorder.so and triangle_gles. Returns both paths."""
    recorder_object = work / 'recorder.o'
    recorder = work / 'recorder.so'
    program = work / 'triangle_gles'
    compile_command = mesa.shim_compile_command() + ['-Wextra', '-Werror', '-c', str(HERE / 'recorder.c'),
                                                      '-o', str(recorder_object)]
    run(compile_command, work / 'recorder-compile.log', cwd=mesa.path)
    link_command = ['c++', '-o', str(recorder), str(recorder_object), '-Wl,-soname,v3d_recorder.so']
    link_command += mesa.shim_link_arguments()
    run(link_command, work / 'recorder-link.log', cwd=mesa.path)
    run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I' + str(mesa.source / 'include'),
         str(HERE / 'triangle_gles.c'), '-o', str(program),
         '-L' + str(mesa.path / 'src/egl'), '-L' + str(mesa.path / 'src/mesa/glapi/es2api'), '-lEGL', '-lGLESv2'],
        work / 'triangle-build.log')
    return recorder, program


#############################################################################
# Recording.

class Run:
    """One run of the GLES program through the recorder."""

    def __init__(self, gpu, layout, recording, dump, drawn):
        self.gpu = gpu
        self.layout = layout
        self.recording = recording
        self.dump = dump
        self.drawn = drawn


DRAWN_LINE = re.compile(r'^triangle: clear 0x([0-9a-f]{8}) triangle 0x([0-9a-f]{8}) '
                        r'corners (\d+),(\d+) (\d+),(\d+) (\d+),(\d+)$', re.M)


def record(mesa, recorder, program, work, gpu, layout, dump):
    """Runs the program once with the given GPU and layout. With dump, Mesa
    prints its text dump of the job (V3D_DEBUG=clif) to the log."""
    name = f'v{gpu}-{layout}'
    recording = work / f'{name}.rec'
    log = work / f'{name}.log'
    environment = {
        'PATH': os.environ.get('PATH', '/usr/bin:/bin'),
        'LD_LIBRARY_PATH': mesa.library_path(),
        'LD_PRELOAD': str(recorder),
        'V3D_RECORD_GPU': str(gpu),
        'V3D_RECORD_LAYOUT': layout,
        'V3D_RECORD_OUTPUT': str(recording),
        # No shader cache, so a run does not depend on an earlier one and
        # writes nothing into the home directory.
        'MESA_SHADER_CACHE_DISABLE': 'true',
        'MESA_LOADER_DRIVER_OVERRIDE': 'v3d',
    }
    if dump:
        environment['V3D_DEBUG'] = 'clif'
    with log.open('w') as handle:
        result = subprocess.run([str(program)], env=environment, stdout=subprocess.PIPE, stderr=handle,
                                timeout=300, text=True)
    if result.returncode != 0:
        fail(f'the GLES program failed with {result.returncode} for {name}, see {log}')
    if not recording.exists():
        fail(f'the recorder wrote no recording for {name}, see {log}')
    drawn = DRAWN_LINE.search(result.stdout)
    if drawn is None:
        fail(f'the GLES program printed no line about what it drew for {name}: {result.stdout!r}')
    return Run(gpu, layout, read_recording(recording), log.read_text(errors='replace') if dump else None, drawn)


class Recording:
    """A recording file of recorder.c.
    buffers: (creation index, GPU address, size, bytes) in the order of creation."""

    def __init__(self, gpu, layout, parameters, buffers):
        self.gpu = gpu
        self.layout = layout
        self.parameters = parameters
        self.buffers = buffers


def read_recording(path):
    """Reads a recording file."""
    return parse_recording(path.read_bytes(), path)


def parse_recording(data, path):
    """Parses the bytes of a recording. path names it in messages. Each buffer
    is taken only as far as the bytes go."""
    if sys.byteorder != 'little':
        fail('recordings are read in little-endian byte order, the order of the recorder\'s host')
    if data[:8] != MAGIC:
        fail(f'{path} is no recording')
    position = 8
    header_words = 2 + len(PARAMETERS)
    if len(data) < position + 4 * header_words:
        fail(f'{path} ends inside its header')
    words = struct.unpack_from(f'<{header_words}I', data, position)
    position += 4 * header_words
    parameters = dict(zip(PARAMETERS, words[2:]))
    buffers = []
    for _ in range(parameters['bo_handle_count']):
        if len(data) < position + 12:
            fail(f'{path} ends inside a buffer header')
        index, address, size = struct.unpack_from('<3I', data, position)
        position += 12
        if size > len(data) - position:
            fail(f'{path} ends inside buffer {index}')
        buffers.append((index, address, size, data[position:position + size]))
        position += size
    if position != len(data):
        fail(f'{path} has {len(data) - position} bytes after its last buffer')
    return Recording(words[0], words[1], parameters, buffers)


#############################################################################
# Finding the addresses.

class Field:
    """One address field: the 32 bit word at offset of buffer holds the GPU
    address of buffer target plus target_offset. Buffers are positions in the
    recording's list. target_offset includes the low bits of other fields
    that share the word. name is Mesa's name of the field, from the dump."""

    def __init__(self, buffer, offset, target, target_offset):
        self.buffer = buffer
        self.offset = offset
        self.target = target
        self.target_offset = target_offset
        self.name = None


def check_same_buffers(first, second):
    """Both recordings hold the same buffers in the same order, with the same
    sizes, at the addresses of their layouts."""
    if len(first.buffers) != len(second.buffers):
        fail(f'V3D {first.gpu}: the two runs sent {len(first.buffers)} and {len(second.buffers)} buffers')
    for (index, address, size, _), (index2, address2, size2, _) in zip(first.buffers, second.buffers):
        if index != index2 or size != size2:
            fail(f'V3D {first.gpu}: buffer {index} differs in creation or size between the runs')
        if address % PAGE_SIZE != 0 or address2 != address + SECOND_STEP * (index + 1):
            fail(f'V3D {first.gpu}: buffer {index} is not where the layouts put it')


def find_addresses(first, second):
    """Finds every address field in the buffers of the job.

    The layouts move every buffer by a different step, which changes the
    second and the fourth byte of every address word and never its first
    byte. So the first differing byte of a word is its second byte, and the
    word starts one byte earlier. Each such word must hold one buffer's
    address plus the same offset in both runs: its change must be exactly
    the step of one buffer, and the offset must lie within that buffer (an
    end address may point just past it). Any other difference stops the
    script. A difference that starts in a word's first or third byte gives a
    change that is no step, because the step always changes the fourth."""
    steps = {SECOND_STEP * (index + 1): position for position, (index, _, _, _) in enumerate(first.buffers)}
    fields = []
    for position, ((index, _, size, data), (_, _, _, data2)) in enumerate(zip(first.buffers, second.buffers)):
        offset = 0
        while offset < size:
            if data[offset] == data2[offset]:
                offset += 1
                continue
            start = offset - 1
            if start < 0 or start + 4 > size:
                fail(f'V3D {first.gpu}: buffer {index} differs at byte 0x{offset:x} in a way no address explains')
            word = struct.unpack_from('<I', data, start)[0]
            word2 = struct.unpack_from('<I', data2, start)[0]
            target = steps.get((word2 - word) & 0xFFFFFFFF)
            if target is None:
                fail(f'V3D {first.gpu}: the word at 0x{start:x} of buffer {index} changed by '
                     f'0x{(word2 - word) & 0xFFFFFFFF:x}, which is the step of no buffer')
            target_offset = word - first.buffers[target][1]
            if target_offset < 0 or target_offset > first.buffers[target][2]:
                fail(f'V3D {first.gpu}: the word at 0x{start:x} of buffer {index} is not inside buffer '
                     f'{first.buffers[target][0]}')
            fields.append(Field(position, start, target, target_offset))
            offset = start + 4
    return fields


def load(buffers, fields, addresses):
    """The bytes of every buffer with every address field set for the given
    GPU addresses, one for each buffer. The same work as the board program's
    loader (V3dTriangleLoadBuffer)."""
    loaded = [bytearray(data) for (_, _, _, data) in buffers]
    for field in fields:
        struct.pack_into('<I', loaded[field.buffer], field.offset,
                         (addresses[field.target] + field.target_offset) & 0xFFFFFFFF)
    return loaded


def check_moved(first, second, fields):
    """The self-check: the first recording, moved to the second layout,
    equals the second recording byte for byte."""
    moved = load(first.buffers, fields, [address for (_, address, _, _) in second.buffers])
    for (index, _, _, data), data2 in zip(second.buffers, moved):
        if bytes(data2) != data:
            fail(f'V3D {first.gpu}: buffer {index} moved to the second layout differs from the second run')


#############################################################################
# Mesa's text dump of the job.

class Dump:
    """What record.py reads from Mesa's text dump (V3D_DEBUG=clif).
    fields: (source buffer name, name of the field, target buffer name,
             offset) for every address field that is not null, in the order
             of the dump, which is the order of the bytes in each buffer.
    stores: the STORE packets with an address: (target name, offset, memory
            format, height in UIF blocks, output format).
    image: (width, height) of TILE_RENDERING_MODE_CFG_COMMON.
    binning, render: the positions of @add_bin and @add_render as (name,
             offset) or numbers."""

    def __init__(self):
        self.fields = []
        self.stores = []
        self.image = None
        self.binning = []
        self.render = []


DUMP_PREFIX = 'MESA: info: '
ADDRESS_VALUE = re.compile(r'^\[(\w+)\+0x([0-9a-f]+)\]')
FIELD_LINE = re.compile(r'^\s*/\*\s*(.*?): \*/ (.*)$')
PACKET_LINE = re.compile(r'^[A-Z][A-Z0-9_]+$')
POSITION_LINE = re.compile(r'^\s+(?:\[(\w+)\+0x([0-9a-f]+)\].*|(\d+))$')


def read_dump(text):
    """Reads the parts of Mesa's dump that the checks need."""
    dump = Dump()
    source = None
    packet = None
    values = {}
    positions = None
    for raw in text.splitlines():
        if not raw.startswith(DUMP_PREFIX):
            continue
        line = raw[len(DUMP_PREFIX):]
        if line.startswith('@buffer '):
            source = line.split()[1]
            positions = None
        elif line.startswith('@format '):
            packet = line.split()[1]
            positions = None
        elif line.startswith('@add_bin'):
            positions = dump.binning
        elif line.startswith('@add_render'):
            positions = dump.render
        elif line.startswith('@'):
            positions = None
        elif positions is not None and POSITION_LINE.match(line):
            match = POSITION_LINE.match(line)
            positions.append((match[1], int(match[2], 16)) if match[1] else int(match[3]))
        elif PACKET_LINE.match(line):
            finish_packet(dump, packet, values)
            packet = line
            values = {}
        elif FIELD_LINE.match(line):
            name, value = FIELD_LINE.match(line).groups()
            values[name] = value
            address = ADDRESS_VALUE.match(value)
            if address:
                dump.fields.append((source, f'{packet}.{name}', address[1], int(address[2], 16)))
    finish_packet(dump, packet, values)
    return dump


def finish_packet(dump, packet, values):
    """Keeps what a finished packet tells about the store and the image."""
    if packet == 'STORE' and ADDRESS_VALUE.match(values.get('Address', '')):
        address = ADDRESS_VALUE.match(values['Address'])
        memory_format = re.match(r'\d+ /\* (.*) \*/', values['Memory Format'])[1]
        output_format = re.match(r'\d+ /\* (.*) \*/', values['Output Image Format'])[1]
        dump.stores.append((address[1], int(address[2], 16), memory_format, int(values['Height in UB or Stride']),
                            output_format))
    if packet == 'TILE_RENDERING_MODE_CFG_COMMON':
        dump.image = (int(values['Image Width (pixels)']), int(values['Image Height (pixels)']))


def dump_names(recording):
    """The names Mesa's dump gives the buffers: a kind, then the address in the first layout."""
    return {address: position for position, (_, address, _, _) in enumerate(recording.buffers)}


def buffer_of(names, name, gpu):
    """The position of the buffer that a dump name such as CL_0x8000 means."""
    match = re.match(r'^\w+?_0x([0-9a-f]+)$', name)
    if match is None or int(match[1], 16) not in names:
        fail(f'V3D {gpu}: the dump names a buffer {name} that the job does not have')
    return names[int(match[1], 16)]


def compare_with_dump(recording, fields, dump):
    """The number and the place of the address fields agree with Mesa's dump.

    The dump names every address field of the lists and the shader records,
    one buffer after the other in the order of the bytes. The fields found
    must be the same ones in the same order: the same buffer, the same
    target buffer and the same target offset, apart from the low bits that
    other fields of the word hold. Each field then takes Mesa's name. A field
    Mesa does not name, for example an address inside data that the dump
    shows only as numbers, stops the script."""
    gpu = recording.gpu
    names = dump_names(recording)
    named = [(buffer_of(names, source, gpu), name, buffer_of(names, target, gpu), offset)
             for (source, name, target, offset) in dump.fields]
    found = sorted(fields, key=lambda field: (field.buffer, field.offset))
    expected = sorted(named, key=lambda entry: entry[0])
    if len(found) != len(expected):
        fail(f'V3D {gpu}: {len(found)} address fields found, Mesa\'s dump names {len(expected)}')
    for field, (source, name, target, offset) in zip(found, expected):
        difference = field.target_offset - offset
        if field.buffer != source or field.target != target or not 0 <= difference < ADDRESS_LOW_BITS:
            fail(f'V3D {gpu}: the field at 0x{field.offset:x} of buffer {field.buffer} does not match '
                 f'Mesa\'s {name}')
        field.name = name


#############################################################################
# The job.

class Job:
    """Everything one table holds."""

    def __init__(self, gpu):
        self.gpu = gpu
        self.buffers = []
        self.roles = []
        self.fields = []
        self.positions = {}
        self.tile_allocation = None
        self.tile_state = None
        self.target = None
        self.picture = None
        self.dump_names = []


def find_position(recording, address, end):
    """The buffer and offset of a GPU address, as Mesa's device layer for
    Vali finds them (v3d_vali_submit_find_address): a start lies inside a
    buffer, an end may lie just past its last byte."""
    for position, (_, first, size, _) in enumerate(recording.buffers):
        inside = first < address <= first + size if end else first <= address < first + size
        if inside:
            return position, address - first
    fail(f'V3D {recording.gpu}: no buffer of the job holds 0x{address:x}')


def check_submit(recording, dump):
    """The submit parameters are those a Vali job can take, and they agree with the dump."""
    gpu = recording.gpu
    parameters = recording.parameters
    if parameters['flags'] != 0 or parameters['extensions_low'] != 0 or parameters['extensions_high'] != 0:
        fail(f'V3D {gpu}: the job uses flags or extensions, which the Vali service refuses')
    if parameters['perfmon_id'] != 0:
        fail(f'V3D {gpu}: the job names a performance monitor')
    if parameters['bcl_start'] == parameters['bcl_end']:
        fail(f'V3D {gpu}: the job has no binning list')
    names = dump_names(recording)
    binning = [(buffer_of(names, entry[0], gpu), entry[1]) if isinstance(entry, tuple) else entry
               for entry in dump.binning]
    render = [(buffer_of(names, entry[0], gpu), entry[1]) if isinstance(entry, tuple) else entry
              for entry in dump.render]
    addresses = [address for (_, address, _, _) in recording.buffers]

    def place(entry):
        return addresses[entry[0]] + entry[1] if isinstance(entry, tuple) else None

    if len(binning) != 5 or len(render) != 3:
        fail(f'V3D {gpu}: the dump has no @add_bin with 5 values or no @add_render with 3')
    if ([place(entry) for entry in binning[:3]] + [binning[3], place(binning[4])] !=
            [parameters['bcl_start'], parameters['bcl_end'], parameters['qma'], parameters['qms'],
             parameters['qts']]):
        fail(f'V3D {gpu}: the binning positions of the dump differ from the submit')
    if [place(entry) for entry in render] != [parameters['rcl_start'], parameters['rcl_end'], parameters['qma']]:
        fail(f'V3D {gpu}: the render positions of the dump differ from the submit')


def describe_job(first, fields, dump, drawn):
    """Builds the table contents from the first recording, the fields and the dump."""
    gpu = first.gpu
    parameters = first.parameters
    job = Job(gpu)
    job.buffers = first.buffers
    job.fields = sorted(fields, key=lambda field: (field.buffer, field.offset))
    for name in ('bcl_start', 'bcl_end', 'rcl_start', 'rcl_end'):
        job.positions[name] = find_position(first, parameters[name], name.endswith('_end'))
    tile_allocation = find_position(first, parameters['qma'], False)
    if parameters['qms'] == 0 or parameters['qms'] > first.buffers[tile_allocation[0]][2] - tile_allocation[1]:
        fail(f'V3D {gpu}: the tile allocation does not fit its buffer')
    job.tile_allocation = tile_allocation + (parameters['qms'],)
    tile_state = find_position(first, parameters['qts'], False)
    # The contract wants the size of the tile state array, and the DRM
    # structure has none. Mesa's device layer for Vali gives the rest of the
    # buffer, so the table does too.
    job.tile_state = tile_state + (first.buffers[tile_state[0]][2] - tile_state[1],)

    if len(dump.stores) != 1:
        fail(f'V3D {gpu}: the job has {len(dump.stores)} stores to memory, the board test reads exactly one')
    target_name, target_offset, memory_format, height_blocks, output_format = dump.stores[0]
    if memory_format not in TILINGS:
        fail(f'V3D {gpu}: the target is stored as {memory_format}, which the tables do not know')
    if output_format not in FORMAT_BYTES:
        fail(f'V3D {gpu}: the target format {output_format} is not known')
    if dump.image is None:
        fail(f'V3D {gpu}: the dump has no TILE_RENDERING_MODE_CFG_COMMON')
    bytes_per_pixel = FORMAT_BYTES[output_format]
    padded_height = height_blocks * 2 * UTILE_HEIGHT[bytes_per_pixel] if memory_format != 'Raster' else 0
    target = buffer_of(dump_names(first), target_name, gpu)
    job.target = (target, target_offset, TILINGS[memory_format], dump.image[0], dump.image[1], bytes_per_pixel,
                  padded_height, memory_format)

    roles = ['V3dTriangleRoleOtherData'] * len(first.buffers)
    for buffer, role in ((job.positions['bcl_start'][0], 'V3dTriangleRoleBinningList'),
                         (job.positions['rcl_start'][0], 'V3dTriangleRoleRenderList'),
                         (tile_allocation[0], 'V3dTriangleRoleTileAllocation'),
                         (tile_state[0], 'V3dTriangleRoleTileState'),
                         (target, 'V3dTriangleRoleRenderTarget')):
        if roles[buffer] != 'V3dTriangleRoleOtherData':
            fail(f'V3D {gpu}: buffer {first.buffers[buffer][0]} has two roles')
        roles[buffer] = role
    job.roles = roles

    clear, triangle = int(drawn[1], 16), int(drawn[2], 16)
    corners = [(int(drawn[3 + 2 * i]), int(drawn[4 + 2 * i])) for i in range(3)]
    job.picture = (clear, triangle, corners)
    return job


def dump_buffer_names(text):
    """Mesa's names of the buffers it created (@createbuf_aligned), by address in the first layout."""
    names = {}
    for line in text.splitlines():
        match = re.search(r'@createbuf_aligned \d+ (\w+?_0x([0-9a-f]+))$', line)
        if match:
            names[int(match[2], 16)] = match[1]
    return names


#############################################################################
# Writing the tables.

class Provenance:
    """Where the tables come from."""

    def __init__(self, mesa, mesa_build_argument):
        self.version = (mesa.source / 'VERSION').read_text().strip()
        self.commit = subprocess.run(['git', '-C', str(mesa.source), 'rev-parse', 'HEAD'], check=True,
                                     capture_output=True, text=True, timeout=60).stdout.strip()
        changes = subprocess.run(['git', '-C', str(mesa.source), 'status', '--porcelain', '--untracked-files=no'],
                                 check=True, capture_output=True, text=True, timeout=60).stdout
        self.changed = bool(changes.strip())
        self.options = mesa.options
        self.command = ('python3 testing/v3drecord/record.py --mesa-build ' + mesa_build_argument)


def c_bytes(data, indent):
    """A C initializer list of bytes, 16 on each line."""
    lines = []
    for start in range(0, len(data), 16):
        lines.append(indent + ', '.join(f'0x{byte:02x}' for byte in data[start:start + 16]) + ',')
    return '\n'.join(lines)


def wrap_comment(text, width=76):
    """A paragraph as lines of a C comment block."""
    words = text.split()
    lines = []
    line = ''
    for word in words:
        if line and len(line) + 1 + len(word) > width:
            lines.append(line)
            line = word
        else:
            line = f'{line} {word}' if line else word
    if line:
        lines.append(line)
    return '\n'.join(' * ' + entry for entry in lines)


def write_table(job, provenance, names, path):
    """Writes the generated C file of one GPU version."""
    gpu = job.gpu
    prefix = f'g_v3dTriangle{gpu}'
    out = []
    out.append('/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */')
    out.append('/**')
    out.append(f' * The triangle job of the V3D board test for V3D {gpu // 10}.{gpu % 10}, as Mesa made it.')
    out.append(' *')
    out.append(' * Generated, do not edit. The structures are documented in triangle_job.h.')
    out.append(' *')
    out.append(f' * Mesa {provenance.version}, commit {provenance.commit}' +
               (', with the local changes of the checkout' if provenance.changed else '') + '.')
    out.append(wrap_comment('Configured with: ' + provenance.options))
    out.append(' * Made with, from the repository root:')
    out.append(' *   ' + provenance.command)
    out.append(' * See testing/v3drecord/README.md.')
    out.append(' */')
    out.append('#include "triangle_job.h"')
    out.append('')
    for position, (index, address, size, data) in enumerate(job.buffers):
        trimmed = data.rstrip(b'\x00')
        if not trimmed:
            continue
        out.append(f'// Buffer {position}, {ROLE_WORDS[job.roles[position]]}: Mesa\'s '
                   f'{names.get(address, "buffer")} in the first layout.')
        out.append(f'static const uint8_t {prefix}Bytes{position}[{len(trimmed)}] = {{')
        out.append(c_bytes(trimmed, '    '))
        out.append('};')
        out.append('')
    out.append(f'static const struct V3dTriangleBuffer {prefix}Buffers[{len(job.buffers)}] = {{')
    for position, (index, address, size, data) in enumerate(job.buffers):
        trimmed = len(data.rstrip(b'\x00'))
        bytes_name = f'{prefix}Bytes{position}' if trimmed else 'NULL'
        out.append(f'    {{ {job.roles[position]}, {size}U, {bytes_name}, {trimmed}U }},')
    out.append('};')
    out.append('')
    out.append('// The address fields, with Mesa\'s name of each: packet.field.')
    out.append(f'static const struct V3dTriangleAddress {prefix}Addresses[{len(job.fields)}] = {{')
    for field in job.fields:
        out.append(f'    {{ {field.buffer}U, 0x{field.offset:x}U, {field.target}U, 0x{field.target_offset:x}U, '
                   f'"{field.name}" }},')
    out.append('};')
    out.append('')
    target = job.target
    clear, triangle, corners = job.picture
    out.append(f'const struct V3dTriangleJob {prefix} = {{')
    out.append(f'    .Version = {gpu}U,')
    out.append(f'    .Buffers = {prefix}Buffers,')
    out.append(f'    .BufferCount = {len(job.buffers)}U,')
    out.append(f'    .Addresses = {prefix}Addresses,')
    out.append(f'    .AddressCount = {len(job.fields)}U,')
    for member, name in (('BinningStart', 'bcl_start'), ('BinningEnd', 'bcl_end'),
                         ('RenderingStart', 'rcl_start'), ('RenderingEnd', 'rcl_end')):
        buffer, offset = job.positions[name]
        out.append(f'    .{member} = {{ {buffer}U, 0x{offset:x}U }},')
    out.append(f'    .TileAllocation = {{ {job.tile_allocation[0]}U, 0x{job.tile_allocation[1]:x}U, '
               f'{job.tile_allocation[2]}U }},')
    out.append(f'    .TileState = {{ {job.tile_state[0]}U, 0x{job.tile_state[1]:x}U, {job.tile_state[2]}U }},')
    out.append(f'    // Mesa stores the target as {target[7]}.')
    out.append(f'    .Target = {{ {target[0]}U, 0x{target[1]:x}U, {target[2]}, {target[3]}U, {target[4]}U, '
               f'{target[5]}U, {target[6]}U }},')
    out.append(f'    .ClearColor = 0x{clear:08x}U,')
    out.append(f'    .TriangleColor = 0x{triangle:08x}U,')
    out.append('    .Corners = { ' + ', '.join(f'{{ {x}U, {y}U }}' for x, y in corners) + ' }')
    out.append('};')
    path.write_text('\n'.join(out) + '\n')


def describe(job):
    """A short report of one job, for the person who runs the script."""
    lines = [f'V3D {job.gpu // 10}.{job.gpu % 10}: {len(job.buffers)} buffers, {len(job.fields)} address fields']
    for position, (index, address, size, data) in enumerate(job.buffers):
        lines.append(f'  buffer {position}: {ROLE_WORDS[job.roles[position]]}, {size} bytes, '
                     f'{len(data.rstrip(bytes(1)))} recorded')
    for field in job.fields:
        lines.append(f'  address at buffer {field.buffer} + 0x{field.offset:x} -> buffer {field.target} + '
                     f'0x{field.target_offset:x}  {field.name}')
    for name, (buffer, offset) in job.positions.items():
        lines.append(f'  {name}: buffer {buffer} + 0x{offset:x}')
    lines.append(f'  tile allocation: buffer {job.tile_allocation[0]} + 0x{job.tile_allocation[1]:x}, '
                 f'{job.tile_allocation[2]} bytes')
    lines.append(f'  tile state: buffer {job.tile_state[0]} + 0x{job.tile_state[1]:x}, {job.tile_state[2]} bytes')
    lines.append(f'  target: buffer {job.target[0]} + 0x{job.target[1]:x}, {job.target[7]}, {job.target[3]} by '
                 f'{job.target[4]}, {job.target[5]} bytes a pixel, padded height {job.target[6]}')
    return '\n'.join(lines)


#############################################################################
# The whole recording.

def record_gpu(mesa, recorder, program, work, gpu):
    """Records one GPU version twice, finds and checks the addresses, and returns the job."""
    first = record(mesa, recorder, program, work, gpu, 'first', dump=True)
    second = record(mesa, recorder, program, work, gpu, 'second', dump=False)
    if first.recording.gpu != gpu or first.recording.layout != 1 or second.recording.layout != 2:
        fail(f'V3D {gpu}: the recordings do not say what was asked for')
    if first.drawn.groups() != second.drawn.groups():
        fail(f'V3D {gpu}: the two runs drew different things')
    check_same_buffers(first.recording, second.recording)
    if first.recording.parameters['bo_handle_count'] != len(first.recording.buffers):
        fail(f'V3D {gpu}: the recording lost buffers')
    fields = find_addresses(first.recording, second.recording)
    check_moved(first.recording, second.recording, fields)
    dump = read_dump(first.dump)
    compare_with_dump(first.recording, fields, dump)
    check_submit(first.recording, dump)
    for name in PARAMETERS[:7]:
        first_value = first.recording.parameters[name]
        second_value = second.recording.parameters[name]
        if name == 'qms':
            moved = first_value
        else:
            position, offset = find_position(first.recording, first_value, name.endswith('_end'))
            moved = second.recording.buffers[position][1] + offset
        if moved != second_value:
            fail(f'V3D {gpu}: {name} of the second run is not that of the first, moved')
    job = describe_job(first.recording, fields, dump, first.drawn)
    return job, dump_buffer_names(first.dump)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mesa-build', required=True,
                        help='Native Mesa build directory, with the options BUILDING.md names')
    parser.add_argument('--work', type=Path, required=True,
                        help='Directory for the tools, the recordings and the logs. Created when missing.')
    parser.add_argument('--compare', action='store_true',
                        help='Write the tables into --work and compare them with the checked-in ones')
    args = parser.parse_args()

    mesa = MesaBuild(Path(args.mesa_build))
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    argument = args.mesa_build
    if Path(argument).resolve().is_relative_to(ROOT):
        argument = str(Path(argument).resolve().relative_to(ROOT))
    provenance = Provenance(mesa, argument)
    recorder, program = build_tools(mesa, work)

    output = work if args.compare else TABLE_DIR
    differences = []
    for gpu in GPUS:
        job, names = record_gpu(mesa, recorder, program, work, gpu)
        print(describe(job))
        path = output / f'triangle_job_v{gpu}.c'
        write_table(job, provenance, names, path)
        checked_in = TABLE_DIR / path.name
        if args.compare and (not checked_in.exists() or path.read_bytes() != checked_in.read_bytes()):
            differences.append(path.name)
    if differences:
        fail('the recorded tables differ from the checked-in ones: ' + ', '.join(differences) +
             f'. Compare {output} with {TABLE_DIR}.')
    print('record: the tables of V3D 4.2 and 7.1 are ' + ('the same as the checked-in ones' if args.compare
                                                          else f'written to {TABLE_DIR}'))


if __name__ == '__main__':
    main()
