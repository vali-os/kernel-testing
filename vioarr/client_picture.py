"""The pictures that the window client test (testing/target/vioarrclient) must leave on the screen.

testing/vioarr_client_boot.py compares a screen of QEMU with them, and testing/vioarr_client_test.py the
screen of its host run, so both runs are held to the same pictures. The numbers are read from scenes.c and
steady.c. The module stops with a message when one of them has another form than the one it knows.
"""
from pathlib import Path
import re

from scene_picture import read_definition, require_form

DIRECTORY = Path(__file__).resolve().parents[1] / "target/vioarrclient"
BYTES = 3

# The scenes whose last picture is known, and the state after the first program is gone.
SCENES = ("small", "stride", "replace", "full", "refused")
AFTER = "after"

NUMBER, COLOR = r"(\d+)", r"0x([0-9A-F]{8})U"
RECTANGLE = r"\{ (\d+), (\d+), (\d+), (\d+) \}"

# What the pictures take for granted besides the numbers: the text that must be in the file once.
SCENES_FORM = (
    "    return (struct ClientRect) { frame * __SMALL_BAR_STEP, 0, __SMALL_BAR_WIDTH, __SMALL_HEIGHT };\n",
    "__FULL_COLOR + (uint32_t)frame * __FULL_STEP);\n",
    "if (ClientWindowCreate(client, window, 0, 0, WM_PIXEL_FORMAT_X8R8G8B8) != 0) {\n",
    "    ClientWindowFill(window, 0, mark, __STRIDE_MARK_COLOR);\n",
)
STEADY_FORM = (
    "    int x = client->ScreenWidth - __WIDTH - __DISTANCE;\n",
    "    int y = client->ScreenHeight - __HEIGHT - __DISTANCE;\n",
    "__EDGE, __EDGE, __WIDTH - 2 * __EDGE,\n",
    "buffer == 0 ? __BLOCK_COLOR : __BLOCK_OTHER);\n",
    "    if (steady->Commits % 2 == 0 && __Pulse(client, steady, 0) != 0) {\n",
)


class Source:
    """One file of the test programs."""

    def __init__(self, path, form):
        self.path, self.text = path, path.read_text()
        require_form(self.text, path, form)

    def number(self, name):
        return int(read_definition(self.text, self.path, "__" + name, NUMBER).group(1))

    def color(self, name):
        return to_bytes(read_definition(self.text, self.path, "__" + name, COLOR).group(1))

    def rectangle(self, name):
        return tuple(int(value) for value in read_definition(self.text, self.path, "__" + name, RECTANGLE).groups())


def to_bytes(value):
    """The red, green and blue byte of a colour. The first byte is the opacity, which is always full."""
    return bytes.fromhex(value)[1:]


class Pictures:
    """The pictures for a screen of this size, which must be one that the programs accept."""

    def __init__(self, width, height, directory=DIRECTORY):
        self.width, self.height = width, height
        scenes = Source(directory / "scenes.c", SCENES_FORM)
        steady = Source(directory / "steady.c", STEADY_FORM)
        self.place = scenes.number("PLACE_X"), scenes.number("PLACE_Y")
        self.windows = {name: self.read_window(scenes, name) for name in SCENES if name != "full"}
        color = int.from_bytes(scenes.color("FULL_COLOR"), "big")
        step = int.from_bytes(scenes.color("FULL_STEP"), "big")
        self.full = (color + (scenes.number("FULL_FRAMES") - 1) * step).to_bytes(BYTES, "big")

        size = steady.number("WIDTH"), steady.number("HEIGHT")
        distance, edge = steady.number("DISTANCE"), steady.number("EDGE")
        self.steady_place = width - size[0] - distance, height - size[1] - distance
        self.steady = [((0, 0) + size, steady.color("EDGE_COLOR")),
                       ((edge, edge, size[0] - 2 * edge, size[1] - 2 * edge), steady.color("COLOR"))]
        self.block = steady.rectangle("BLOCK")
        self.block_colors = steady.color("BLOCK_COLOR"), steady.color("BLOCK_OTHER")

    @staticmethod
    def read_window(source, name):
        """The rectangles of a scene from the back to the front, from the corner of the window."""
        prefix = name.upper()
        whole = 0, 0, source.number(prefix + "_WIDTH"), source.number(prefix + "_HEIGHT")
        if name == "replace":
            colors = read_definition(source.text, source.path, "__REPLACE_COLORS", r"\{ (?:0x\w+U, )+0x(\w+)U \}")
            return [(whole, to_bytes(colors.group(1)))]
        parts = [(whole, source.color(prefix + "_COLOR"))]
        if name == "small":
            left = (source.number("SMALL_FRAMES") - 1) * source.number("SMALL_BAR_STEP")
            parts.append(((left, 0, source.number("SMALL_BAR_WIDTH"), whole[3]), source.color("SMALL_BAR_COLOR")))
        if name == "stride":
            parts.append((source.rectangle("STRIDE_MARK"), source.color("STRIDE_MARK_COLOR")))
        return parts

    def draw(self, scene, block=0, steady=True):
        """Returns the rows of a picture. block picks the colour of the block that changes. Without steady
        the window of the second program is missing. scene is None for a screen without the first one."""
        if scene == "full":
            return [self.full * self.width] * self.height
        parts = []
        if steady:
            left, top = self.steady_place
            parts += [((left + x, top + y, w, h), color) for (x, y, w, h), color in
                      self.steady + [(self.block, self.block_colors[block])]]
        if scene not in (None, AFTER):
            left, top = self.place
            parts += [((left + x, top + y, w, h), color) for (x, y, w, h), color in self.windows[scene]]

        rows = []
        known = {}
        for y in range(self.height):
            # rows with the same parts are the same
            inside = tuple(index for index, ((_, top, _, h), _) in enumerate(parts) if top <= y < top + h)
            if inside not in known:
                row = bytearray(self.width * BYTES)
                for index in inside:
                    (left, _, width, _), color = parts[index]
                    row[left * BYTES:(left + width) * BYTES] = color * width
                known[inside] = bytes(row)
            rows.append(known[inside])
        return rows

    def find_difference(self, pixels, scene, **wrong):
        """Compares a screen with a scene. The block may have both colours while the first program runs.
        Returns None, or a text that names the first wrong pixel. wrong has the arguments of draw."""
        size = self.width * BYTES
        if len(pixels) != size * self.height:
            return "the picture has %d bytes, expected %d" % (len(pixels), size * self.height)
        difference = None
        for block in (0,) if scene in (AFTER, "full") else (1, 0):
            expected = b"".join(self.draw(scene, block, **wrong))
            if expected == pixels:
                return None
            # the rows first, as a look at every pixel takes long
            start = next(i for i in range(0, len(pixels), size) if pixels[i:i + size] != expected[i:i + size])
            index = next(i for i in range(start, start + size, BYTES) if pixels[i:i + BYTES] != expected[i:i + BYTES])
            if difference is None or index > difference[0]:
                difference = index, expected[index:index + BYTES]
        index, color = difference
        return "the pixel %d, %d is %s, expected %s" % (index // BYTES % self.width, index // size,
                                                        pixels[index:index + BYTES].hex(), color.hex())


def read_open_tries(directory=DIRECTORY):
    """How often a program asks for a session before it gives up."""
    path = directory / "connection.c"
    return int(read_definition(path.read_text(), path, "__OPEN_TRIES", r"(\d+)U").group(1))


def read_picture(path):
    """Returns the width, the height and the pixels of a PPM image."""
    content = Path(path).read_bytes()
    header = re.match(rb"P6\n(\d+) (\d+)\n255\n", content)
    if not header:
        raise SystemExit("%s is no PPM image" % path)
    return int(header.group(1)), int(header.group(2)), content[header.end():]
