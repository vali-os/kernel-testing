"""The picture that the scene of testing/target/vioarr/main_vali.c must give.

server_picture_test.py and the QEMU runner compare a screen with it. The numbers of the scene are
read from its source, and the numbers of the shadow from the canvas of the Vioarr server
(core/engine/vioarr_canvas.c). So a changed number changes the picture here as well. The module stops
with a message when one of the files has another form than the one it knows.

Plain colours must match exactly. The soft shadow may differ by ROUNDING in each channel.
"""
from fractions import Fraction
import re
import sys

ROUNDING = 2
BYTES = 3

COLORS = ("BACKGROUND_COLOR", "WINDOW_COLOR", "TOP_LEFT", "TOP_RIGHT", "BOTTOM_LEFT", "BOTTOM_RIGHT")
NUMBERS = ("LEAST_WIDTH", "LEAST_HEIGHT", "BACKGROUND_SQUARE", "WINDOW_SQUARE", "WINDOW_WIDTH",
           "WINDOW_HEIGHT", "PLACE_DIVISOR", "MOVE_X", "MOVE_Y", "SHADOW_X", "SHADOW_Y", "SHADOW_WIDTH",
           "SHADOW_HEIGHT")

# What the model takes for granted besides the numbers: the text that must be in the file once.
SCENE_FORM = (
    "        pixels[i] = __OPAQUE | color;\n",
    "    __Fill(pixels, width, 0, 0, square, __TOP_LEFT);\n",
    "    __Fill(pixels, width, width - square, 0, square, __TOP_RIGHT);\n",
    "    __Fill(pixels, width, 0, height - square, square, __BOTTOM_LEFT);\n",
    "    __Fill(pixels, width, width - square, height - square, square, __BOTTOM_RIGHT);\n",
    "    __Paint((uint32_t*)pixels, width, height, __BACKGROUND_COLOR, __BACKGROUND_SQUARE);\n",
    "    __Paint((uint32_t*)(pixels + background), __WINDOW_WIDTH, __WINDOW_HEIGHT, __WINDOW_COLOR, "
    "__WINDOW_SQUARE);\n",
    "screen, 0, 0, width, height, &scene->Background)",
    "screen, width / __PLACE_DIVISOR, height / __PLACE_DIVISOR,\n",
    "vioarr_surface_set_drop_shadow(scene->Window, __SHADOW_X, __SHADOW_Y, __SHADOW_WIDTH, __SHADOW_HEIGHT);\n",
    "vioarr_surface_set_position(scene->Window, x + __MOVE_X, y + __MOVE_Y);\n",
)
CANVAS_FORM = (
    "(float)window->y + halfHeight + SHADOW_OFFSET_Y, halfWidth, halfHeight);\n",
    "u_strength * clamp(0.5 - edge / u_blur, 0.0, 1.0));\\n\"\n",
    "all(greaterThanEqual(v_point, u_window.xy)) && all(lessThan(v_point, u_window.zw))",
)


def read_definition(text, file, name, form):
    """Returns the match of a definition with one value, or stops."""
    found = re.findall(r"^#define %s[ \t]+(.*?)[ \t]*(?://.*)?$" % re.escape(name), text, re.MULTILINE)
    if len(found) != 1:
        sys.exit("%s defines %s %d times, expected once" % (file, name, len(found)))
    match = re.fullmatch(form, found[0])
    if not match:
        sys.exit("%s defines %s as '%s', which this model can not read" % (file, name, found[0]))
    return match


def require_form(text, file, parts):
    for part in parts:
        if text.count(part) != 1:
            sys.exit("%s has another form than this model knows. It has %d times: %s" %
                     (file, text.count(part), part.strip()))


class Scene:
    """The numbers of the scene. scene and canvas are the paths of the two files."""

    def __init__(self, scene, canvas):
        text = scene.read_text()
        require_form(text, scene, SCENE_FORM)
        for name in COLORS:
            value = int(read_definition(text, scene, "__" + name, r"0x([0-9A-Fa-f]{6})U").group(1), 16)
            setattr(self, name.lower(), value.to_bytes(BYTES, "big"))
        for name in NUMBERS:
            value = read_definition(text, scene, "__" + name, r"\(?(-?\d+)\)?").group(1)
            setattr(self, name.lower(), int(value))

        text = canvas.read_text()
        require_form(text, canvas, CANVAS_FORM)
        number = r"(\d+)\.0f"
        self.shadow_offset = int(read_definition(text, canvas, "SHADOW_OFFSET_Y", number).group(1))
        self.shadow_blur = int(read_definition(text, canvas, "SHADOW_BLUR", number).group(1))
        strength = read_definition(text, canvas, "SHADOW_STRENGTH", r"\((\d+)\.0f / (\d+)\.0f\)")
        self.shadow_strength = Fraction(int(strength.group(1)), int(strength.group(2)))

    def place(self, number, width, height):
        """Returns the left and the top of the window at place 1 or 2."""
        moves = number - 1
        return (width // self.place_divisor + moves * self.move_x,
                height // self.place_divisor + moves * self.move_y)

    def painted_row(self, y, width, height, color, square):
        """Returns a row of a surface: one colour with a square in each corner."""
        left, right = color, color
        if y < square:
            left, right = self.top_left, self.top_right
        elif y >= height - square:
            left, right = self.bottom_left, self.bottom_right
        return left * square + color * (width - 2 * square) + right * square

    def shadow_opacity(self, x, y, left, top):
        """Returns the opacity of the shadow at a pixel, for a window at left and top."""
        point_x, point_y = x + 0.5, y + 0.5
        box_top = top + self.shadow_offset
        outside_x = max(left - point_x, point_x - (left + self.window_width))
        outside_y = max(box_top - point_y, point_y - (box_top + self.window_height))
        distance = (max(outside_x, 0) ** 2 + max(outside_y, 0) ** 2) ** 0.5 + min(max(outside_x, outside_y), 0)
        return float(self.shadow_strength) * min(max(0.5 - distance / self.shadow_blur, 0), 1)

    def draw_row(self, y, width, height, number, window=True, shadow=(0, 0), shadow_inside=False):
        """Returns a row of the screen at a place, and the bytes in it that may differ by ROUNDING. The
        last three arguments draw a wrong scene: without the window, with the shadow moved to the right and
        down or without one (None), and with a shadow that also lies on the window."""
        left, top = self.place(number, width, height)
        right, bottom = left + self.window_width, top + self.window_height
        row = bytearray(self.painted_row(y, width, height, self.background_color, self.background_square))
        if window and top <= y < bottom:
            row[left * BYTES:right * BYTES] = self.painted_row(
                y - top, self.window_width, self.window_height, self.window_color, self.window_square)
        soft = set()
        if shadow is None:
            return row, soft

        box_left, box_top = left + shadow[0], top + shadow[1]
        area_left, area_top = box_left + self.shadow_x, box_top + self.shadow_y
        if area_top <= y < area_top + self.window_height + self.shadow_height:
            for x in range(max(area_left, 0), min(area_left + self.window_width + self.shadow_width, width)):
                if window and not shadow_inside and top <= y < bottom and left <= x < right:
                    continue
                light = 1 - self.shadow_opacity(x, y, box_left, box_top)
                for index in range(x * BYTES, (x + 1) * BYTES):
                    row[index] = round(row[index] * light)
                    soft.add(index)
        return row, soft

    def find_difference(self, pixels, width, height, number, **wrong):
        """Compares a screen with the scene at a place. pixels has the red, green and blue byte of each
        pixel, from the top left. Returns None, or a text that names the first wrong pixel. wrong has the
        arguments of draw_row that draw a wrong scene."""
        if len(pixels) != width * height * BYTES:
            return "the picture has %d bytes, expected %d" % (len(pixels), width * height * BYTES)
        for y in range(height):
            row = pixels[y * width * BYTES:(y + 1) * width * BYTES]
            expected, soft = self.draw_row(y, width, height, number, **wrong)
            if row == expected:
                continue
            for index in range(width * BYTES):
                if abs(row[index] - expected[index]) > (ROUNDING if index in soft else 0):
                    x = index // BYTES
                    return "the pixel %d, %d is %s, expected %s" % (
                        x, y, row[x * BYTES:(x + 1) * BYTES].hex(), expected[x * BYTES:(x + 1) * BYTES].hex())
        return None
