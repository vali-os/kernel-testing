"""Reads the text of syslogd's console from a picture of the screen (QMP screendump).

The console draws with one font at fixed places (services/syslogd/console), so each cell
of a picture is one glyph or it is wrong. The font, its size, the margin and the colors
are read from the sources of syslogd. That makes a check possible that a colored or a
shifted picture cannot pass:

- Every pixel outside of the cells is black, and every cell holds a glyph of the font.
- Each line of the log has the color of its level. Exchanged colors do not pass.
- The rows on the screen are rows of the serial log, one after the other and without a
  gap. syslogd shows the same lines as the serial port, except those of the level trace.
  Above the first of them can be syslogd's own line about messages that were gone from
  the kernel's log before it read them.

Only the characters of ASCII are read. The log has no other ones on a normal boot.
"""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
CONSOLE = ROOT / 'services/syslogd/console'

FIRST_CHARACTER, LAST_CHARACTER = 0x20, 0x7E
BLACK = b'\0\0\0'

# "<milliseconds> [<level>-<core>-<thread>] <text>", on serial and on the screen.
LOG_LINE = re.compile(r'\d{9} \[(trace|debug|warn|error)-\d+-\d+\] ')

# The line of ConsoleShowDropped. It is not in the log.
DROPPED_LINE = re.compile(r'\[syslogd\] \d+ messages were dropped before they were shown$')

SERVING = re.compile(r'fb-display (\d+): serving the (\d+)x(\d+) framebuffer of the firmware')
IMAGE_SHOWN = re.compile(r'syslogd: console image \d+ is on the screen')


def _number(text, pattern):
    return int(re.search(pattern, text).group(1))


def _load_console():
    font = (CONSOLE / 'font.c').read_text()
    height = _number(font, r'g_fontHeight = (\d+);')
    width = _number(font, r'g_fontWidth = (\d+);')
    table = re.sub(r'//.*', '', font.split('g_font[] = {')[1].split('};')[0])
    glyphs = [int(value, 16) for value in re.findall(r'0x[0-9a-fA-F]+', table)]
    codes = [int(value) for value in re.findall(r'\d+', font.split('g_fontIndices[] = {')[1].split('};')[0])]
    margin = _number((CONSOLE / 'fb.h').read_text(), r'FRAMEBUFFER_MARGIN (\d+)')
    source = (CONSOLE / 'console.c').read_text()
    names = re.findall(r'"(\w+)"', source.split('g_levelNames[] = {')[1].split('};')[0])
    colors = [bytes.fromhex(value) for value in
              re.findall(r'0x([0-9A-F]{6})', source.split('g_levelColors[] = {')[1].split('};')[0])]
    # The gap of one pixel between two characters belongs to the cell.
    shapes = {}
    for index, code in enumerate(codes):
        if FIRST_CHARACTER <= code <= LAST_CHARACTER:
            rows = glyphs[index * height:(index + 1) * height]
            shapes[code] = tuple(tuple(bool(row & (0x80 >> x)) for x in range(width + 1)) for row in rows)
    return height, width + 1, margin, shapes, dict(zip(names, colors))


CELL_HEIGHT, CELL_WIDTH, MARGIN, SHAPES, LEVEL_COLORS = _load_console()
CHARACTERS = {shape: chr(code) for code, shape in SHAPES.items()}


class Picture:
    """A picture in the PPM form of QEMU: width, height and three bytes for each pixel."""

    def __init__(self, data):
        header = re.match(rb'P6\s+(?:#.*\s+)*(\d+)\s+(\d+)\s+255\s', data)
        if header is None:
            raise ValueError('not a PPM picture with 8 bits for each color')
        self.width, self.height = int(header.group(1)), int(header.group(2))
        self.pixels = data[header.end():]
        if len(self.pixels) != self.width * self.height * 3:
            raise ValueError('the PPM picture is cut off')

    @property
    def columns(self):
        return (self.width - 2 * MARGIN) // CELL_WIDTH

    @property
    def rows(self):
        return (self.height - 2 * MARGIN) // CELL_HEIGHT

    def line(self, y, first=0, last=None):
        """The bytes of the pixels first to last - 1 of a row of pixels."""
        last = self.width if last is None else last
        return self.pixels[(y * self.width + first) * 3:(y * self.width + last) * 3]


def _read_cell(lines, x):
    """The character and the color of one cell, or None for no glyph of the font.
    lines are the rows of pixels of the text row."""
    color = None
    shape = []
    for line in lines:
        bits = []
        for column in range(CELL_WIDTH):
            pixel = line[(x + column) * 3:(x + column + 1) * 3]
            if pixel != BLACK:
                if color is not None and pixel != color:
                    return None
                color = pixel
            bits.append(pixel != BLACK)
        shape.append(tuple(bits))
    character = CHARACTERS.get(tuple(shape))
    return None if character is None else (character, color)


def read_rows(picture):
    """Reads the text rows of a picture. Returns a list of (text, colors), where colors is
    the set of colors in the row, and a list of what is no console."""
    problems = []
    rows = []
    right = MARGIN + picture.columns * CELL_WIDTH
    for y in list(range(MARGIN)) + list(range(MARGIN + picture.rows * CELL_HEIGHT, picture.height)):
        if picture.line(y).strip(b'\0'):
            problems.append(f'row {y} of the pixels is outside of the text and not black')
            break
    for row in range(picture.rows):
        lines = [picture.line(MARGIN + row * CELL_HEIGHT + y) for y in range(CELL_HEIGHT)]
        if any(line[:MARGIN * 3].strip(b'\0') or line[right * 3:].strip(b'\0') for line in lines):
            problems.append(f'text row {row} has pixels in the margin')
        text, colors = '', set()
        for column in range(picture.columns):
            cell = _read_cell(lines, MARGIN + column * CELL_WIDTH)
            if cell is None:
                problems.append(f'text row {row}, column {column} is no character of the font')
                text += '\ufffd'
                continue
            text += cell[0]
            if cell[1] is not None:
                colors.add(cell[1])
        rows.append((text.rstrip(), colors))
    return rows, problems


def expected_rows(log, columns):
    """The rows that the console makes of a serial log, as (text, color): no line of the
    level trace, and a line that is longer than the screen goes on in the next row."""
    rows = []
    for line in log.splitlines():
        match = LOG_LINE.match(line)
        if match is None or match.group(1) == 'trace':
            continue
        color = LEVEL_COLORS[match.group(1)]
        for start in range(0, len(line), columns):
            rows.append((line[start:start + columns].rstrip(), color))
    return rows


def find_position(picture, log):
    """Finds the rows of a picture in the log. Returns the number of the expected row after
    the last one on the screen, or None, and the list of problems."""
    rows, problems = read_rows(picture)
    if problems:
        return None, problems
    while rows and not rows[-1][0]:
        rows.pop()
    if rows and DROPPED_LINE.match(rows[0][0]):
        rows = rows[1:]
    if not rows:
        return None, ['the screen shows no text']

    expected = expected_rows(log, picture.columns)
    texts = [text for text, _ in rows]
    for start in range(len(expected) - len(rows), -1, -1):
        window = expected[start:start + len(rows)]
        if [text for text, _ in window] == texts:
            wrong = [row for row, (shown, wanted) in enumerate(zip(rows, window)) if shown[1] - {wanted[1]}]
            if wrong:
                return None, [f'text row {wrong[0]} has another color than its level: ' + rows[wrong[0]][0]]
            return start + len(rows), []
    return None, ['the rows on the screen are not in the serial log one after the other, the last one is: ' + texts[-1]]


def check_console(first, last, log):
    """Checks two pictures of a boot whose log is on an image of fb-display. first was taken
    soon after the image came on the screen, last at the end. Returns the problems and what
    was found."""
    serving = SERVING.search(log)
    if serving is None:
        return ['fb-display does not serve the framebuffer'], {}
    if not IMAGE_SHOWN.search(log):
        return ['the console image never came on the screen'], {}
    if first is None:
        return ['no picture after the console image came on the screen shows the log'], {}

    size = (int(serving.group(2)), int(serving.group(3)))
    if (first.width, first.height) != size or (last.width, last.height) != size:
        return [f'a picture has another size than the {size[0]}x{size[1]} of the framebuffer'], {}
    first_end, problems = find_position(first, log)
    last_end, more = find_position(last, log)
    problems = ['first picture: ' + text for text in problems] + ['last picture: ' + text for text in more]
    found = {'size': list(size), 'first_picture_ends_at_row': first_end, 'last_picture_ends_at_row': last_end,
             'rows_in_the_log': len(expected_rows(log, last.columns))}
    if problems:
        return problems, found

    # The guest was idle before the last picture, so every line is on the screen by then.
    if last_end != found['rows_in_the_log']:
        problems.append('the last lines of the log are not on the screen')
    if last_end <= first_end:
        problems.append('no line came on the screen after the first picture')
    return problems, found


def dump(qmp, path):
    """Lets QEMU write a picture of the screen to a file, and reads it."""
    qmp('screendump', {'filename': str(Path(path).resolve())})
    return Picture(Path(path).read_bytes())
