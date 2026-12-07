"""Checks of record.py's analysis, on made up recordings. Needs no Mesa build.

Each check breaks one rule that record.py relies on, and record.py must stop:
- a byte that differs between the runs where no address can be: the first
  byte of a buffer, or a byte in the middle of other data,
- a word that changes by the step of no buffer,
- an address that points past the end of its buffer,
- buffers that differ in number, creation or size between the runs, or that
  do not lie where the layouts put them,
- a first recording that, moved to the second layout, is not the second,
- fewer or more address fields than Mesa's dump names, a field Mesa names
  in another buffer, and a field whose offset differs by more than the low
  bits,
- a recording that ends early, has bytes after its last buffer, or is no
  recording, each with its own message.
A recording that keeps every rule passes, and its addresses are found where
they were put, with the low bits of other fields kept in the offset.

Run from the repository root:

    python3 testing/v3drecord/record_test.py
"""
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import record  # noqa: E402

FIRST_BASE = 0x00100000


def first_addresses(sizes):
    """The first layout of recorder.c: one buffer after the other, page aligned."""
    addresses = []
    address = FIRST_BASE
    for size in sizes:
        addresses.append(address)
        address += (size + record.PAGE_SIZE - 1) // record.PAGE_SIZE * record.PAGE_SIZE
    return addresses


def make_recordings(sizes, fields, layout_change=None):
    """Two recordings of buffers of the given sizes, each with the address
    fields (buffer, offset, target, target offset) written for its layout.
    The other bytes are a pattern that both share. layout_change may change
    the second recording's buffers before they are returned."""
    first = first_addresses(sizes)
    second = [address + record.SECOND_STEP * (index + 1) for index, address in enumerate(first)]
    runs = []
    for layout, addresses in ((1, first), (2, second)):
        buffers = []
        for index, size in enumerate(sizes):
            data = bytearray((index * 31 + offset * 7 + 1) & 0xFF for offset in range(size))
            buffers.append([index, addresses[index], size, data])
        for buffer, offset, target, target_offset in fields:
            struct.pack_into('<I', buffers[buffer][3], offset, addresses[target] + target_offset)
        runs.append(buffers)
    if layout_change is not None:
        layout_change(runs[1])
    return tuple(record.Recording(71, layout, {}, [(i, a, s, bytes(d)) for i, a, s, d in buffers])
                 for layout, buffers in ((1, runs[0]), (2, runs[1])))


SIZES = (0x2000, 0x1000, 0x1000)
FIELDS = ((0, 0x10, 1, 0x61), (0, 0x14, 2, 0x0), (1, 0x7f, 0, 0x1000), (2, 0x0, 2, 0xab))


class FindAddresses(unittest.TestCase):

    def test_kept_rules_pass(self):
        first, second = make_recordings(SIZES, FIELDS)
        record.check_same_buffers(first, second)
        found = record.find_addresses(first, second)
        self.assertEqual([(f.buffer, f.offset, f.target, f.target_offset) for f in found], sorted(FIELDS))
        record.check_moved(first, second, found)

    def test_first_byte_differs(self):
        # The first byte of the address word at offset 0 of buffer 2.
        def change(buffers):
            buffers[2][3][0x0] ^= 0x01
        first, second = make_recordings(SIZES, FIELDS, change)
        with self.assertRaises(SystemExit):
            record.find_addresses(first, second)

    def test_byte_differs_in_other_data(self):
        # A byte in the middle of the data, where no address is.
        def change(buffers):
            buffers[1][3][0x301] ^= 0x10
        first, second = make_recordings(SIZES, FIELDS, change)
        with self.assertRaises(SystemExit):
            record.find_addresses(first, second)

    def test_change_of_no_step(self):
        def change(buffers):
            word = struct.unpack_from('<I', buffers[0][3], 0x10)[0]
            struct.pack_into('<I', buffers[0][3], 0x10, word + 0x01001000 * 7)
        first, second = make_recordings(SIZES, FIELDS, change)
        with self.assertRaises(SystemExit):
            record.find_addresses(first, second)

    def test_address_past_its_buffer(self):
        first, second = make_recordings(SIZES, ((0, 0x20, 1, 0x1001),))
        with self.assertRaises(SystemExit):
            record.find_addresses(first, second)

    def test_end_address_just_past_its_buffer(self):
        first, second = make_recordings(SIZES, ((0, 0x20, 1, 0x1000),))
        found = record.find_addresses(first, second)
        self.assertEqual([(f.buffer, f.offset, f.target, f.target_offset) for f in found], [(0, 0x20, 1, 0x1000)])

    def test_buffers_differ_between_runs(self):
        first, _ = make_recordings(SIZES, FIELDS)
        _, second = make_recordings(SIZES[:2], FIELDS[:1])
        with self.assertRaises(SystemExit):
            record.check_same_buffers(first, second)

    def test_buffer_size_differs_between_runs(self):
        # Only the size changes. The buffer stays where the layout puts it.
        def change(buffers):
            buffers[1][2] = 0x800
        first, second = make_recordings(SIZES, FIELDS, change)
        with self.assertRaises(SystemExit):
            record.check_same_buffers(first, second)

    def test_buffer_not_where_the_layout_puts_it(self):
        def change(buffers):
            buffers[2][1] += record.PAGE_SIZE
        first, second = make_recordings(SIZES, FIELDS, change)
        with self.assertRaises(SystemExit):
            record.check_same_buffers(first, second)

    def test_moved_first_run_is_not_the_second(self):
        first, second = make_recordings(SIZES, FIELDS)
        found = record.find_addresses(first, second)
        found[0].target_offset += 4
        with self.assertRaises(SystemExit):
            record.check_moved(first, second, found)


class CompareWithDump(unittest.TestCase):

    def dump(self, recording, fields):
        """A dump that names the given fields as (source buffer, name, target buffer, offset)."""
        dump = record.Dump()
        names = {position: f'CL_0x{address:x}' for position, (_, address, _, _) in enumerate(recording.buffers)}
        dump.fields = [(names[source], name, names[target], offset) for source, name, target, offset in fields]
        return dump

    def setUp(self):
        self.first, second = make_recordings(SIZES, FIELDS)
        self.found = record.find_addresses(self.first, second)
        self.named = [(0, 'GL_SHADER.address', 1, 0x60), (0, 'shadrec.Address', 2, 0x0),
                      (1, 'STORE.Address', 0, 0x1000), (2, 'GENERIC_TILE_LIST.end', 2, 0xab)]

    def test_same_fields_take_their_names(self):
        record.compare_with_dump(self.first, self.found, self.dump(self.first, self.named))
        self.assertEqual([field.name for field in self.found], [name for _, name, _, _ in self.named])

    def test_one_field_too_few_or_too_many(self):
        with self.assertRaises(SystemExit):
            record.compare_with_dump(self.first, self.found, self.dump(self.first, self.named[:3]))
        with self.assertRaises(SystemExit):
            record.compare_with_dump(self.first, self.found,
                                     self.dump(self.first, self.named + [(2, 'extra', 0, 0)]))

    def test_field_in_another_buffer(self):
        named = list(self.named)
        named[1] = (0, 'shadrec.Address', 1, 0x0)
        with self.assertRaises(SystemExit):
            record.compare_with_dump(self.first, self.found, self.dump(self.first, named))

    def test_field_named_in_another_source_buffer(self):
        named = list(self.named)
        named[1] = (1, 'shadrec.Address', 2, 0x0)
        with self.assertRaises(SystemExit):
            record.compare_with_dump(self.first, self.found, self.dump(self.first, named))

    def test_offset_differs_by_more_than_low_bits(self):
        named = list(self.named)
        named[0] = (0, 'GL_SHADER.address', 1, 0x61 - record.ADDRESS_LOW_BITS)
        with self.assertRaises(SystemExit):
            record.compare_with_dump(self.first, self.found, self.dump(self.first, named))


class ReadRecording(unittest.TestCase):

    def recording_bytes(self, sizes):
        parameters = [0] * len(record.PARAMETERS)
        parameters[-1] = len(sizes)
        data = record.MAGIC + struct.pack('<2I', 71, 1) + struct.pack(f'<{len(parameters)}I', *parameters)
        for index, size in enumerate(sizes):
            data += struct.pack('<3I', index, FIRST_BASE + index * record.PAGE_SIZE, size) + bytes(size)
        return data

    def test_whole_recording(self):
        recording = record.parse_recording(self.recording_bytes((16, 32)), 'whole')
        self.assertEqual([(i, s) for i, _, s, _ in recording.buffers], [(0, 16), (1, 32)])

    def test_broken_recordings(self):
        whole = self.recording_bytes((16, 32))
        broken = (
            (whole[:-1], 'ends inside buffer 1'),
            (whole[:-40], 'ends inside a buffer header'),
            (whole + b'\0', 'has 1 bytes after its last buffer'),
            (b'V3DREC02' + whole[8:], 'is no recording'),
            (whole[:20], 'ends inside its header'),
        )
        for data, message in broken:
            with self.assertRaises(SystemExit) as stopped:
                record.parse_recording(data, 'broken')
            self.assertIn(message, str(stopped.exception))


if __name__ == '__main__':
    unittest.main()
