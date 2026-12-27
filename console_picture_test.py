"""Checks testing/console_picture.py with pictures that this test draws, good ones and one
for each fault that the check is there for. Needs Python 3 alone.

The good pictures are drawn with the glyphs that the check reads from syslogd's font. The
boot runs show that the check fits what syslogd really draws.
"""
import console_picture as console

WIDTH, HEIGHT = 640, 100
COLUMNS = (WIDTH - 2 * console.MARGIN) // console.CELL_WIDTH
ROWS = (HEIGHT - 2 * console.MARGIN) // console.CELL_HEIGHT


def check(condition, text):
    if not condition:
        raise SystemExit('FAIL: ' + text)


def draw(rows, exchange=False, shift=0, height=HEIGHT):
    """Draws rows of (text, color) as the console does. exchange swaps red and blue, and
    shift moves the picture down by some rows of pixels. The rows must fit the height."""
    pixels = bytearray(WIDTH * height * 3)
    for row, (text, color) in enumerate(rows):
        color = color[::-1] if exchange else color
        for column, character in enumerate(text):
            for y, bits in enumerate(console.SHAPES[ord(character)]):
                for x, bit in enumerate(bits):
                    if bit:
                        position = ((console.MARGIN + shift + row * console.CELL_HEIGHT + y) * WIDTH +
                                    console.MARGIN + column * console.CELL_WIDTH + x) * 3
                        pixels[position:position + 3] = color
    return bytes(pixels)


def picture(pixels, height=HEIGHT):
    return console.Picture(b'P6\n%d %d\n255\n' % (WIDTH, height) + pixels)


def make_log():
    lines = ['000000001 [trace-0-1] fb-display 7: serving the 640x100 framebuffer of the firmware',
             '000000002 [trace-0-1] syslogd: console image 1 is on the screen']
    levels = ('debug', 'trace', 'warn', 'error')
    lines += [f'{number:09} [{levels[number % 4]}-0-{number}] line {number}: "~{{|}}"' for number in range(3, 40)]
    lines.insert(20, '000000019 [warn-1-3] a long line that goes on in the next row of the screen ' + 'x' * 60)
    return '\n'.join(lines) + '\nno line of the log\n'


def refused(first, last, log, text):
    problems, _ = console.check_console(first, last, log)
    check(problems and any(text in problem for problem in problems), f'"{text}" expected, got {problems}')


def main():
    log = make_log()
    rows = console.expected_rows(log, COLUMNS)
    check(len(rows) > 3 * ROWS and any(text.startswith('xxx') for text, _ in rows), 'the log has a wrapped line')
    check(not any('[trace' in text for text, _ in rows), 'trace lines are not drawn')
    first = picture(draw(rows[:ROWS]))
    last = picture(draw(rows[-ROWS:]))
    problems, found = console.check_console(first, last, log)
    check(not problems and found['first_picture_ends_at_row'] == ROWS, f'the good pictures are refused: {problems}')
    middle = picture(draw(rows[5:5 + ROWS]))
    check(not console.check_console(middle, last, log)[0], 'the first picture may be from any time')
    short = picture(draw(rows[:2]))
    check(not console.check_console(short, last, log)[0], 'a screen that is not full yet is good')

    # syslogd's own line can be above the first line of the log, and nowhere else.
    dropped = ('[syslogd] 110 messages were dropped before they were shown', console.LEVEL_COLORS['warn'])
    check(not console.check_console(picture(draw([dropped] + rows[:3])), last, log)[0], 'dropped messages are fine')
    refused(picture(draw([dropped])), last, log, 'the screen shows no text')
    refused(picture(draw(rows[:2] + [dropped] + rows[2:3])), last, log, 'not in the serial log one after the other')

    # Pictures that are no console, or not this one.
    black = bytes(WIDTH * HEIGHT * 3)
    refused(first, picture(black), log, 'the screen shows no text')
    refused(first, picture(b'\x2e\xcc\x71' * (WIDTH * HEIGHT)), log, 'not black')
    refused(first, picture(draw(rows[-ROWS:], shift=1)), log, 'no character of the font')
    refused(first, picture(draw(rows[-ROWS:], exchange=True)), log, 'another color than its level')
    noise = bytearray(draw(rows[-ROWS:]))
    noise[(40 * WIDTH + 100) * 3] ^= 0xFF
    refused(first, picture(bytes(noise)), log, 'no character of the font')
    margin = bytearray(draw(rows[-ROWS:]))
    margin[(40 * WIDTH + 1) * 3] = 1
    refused(first, picture(bytes(margin)), log, 'in the margin')

    # The rows of a draw that never reached the screen: one old row, and an old lower half.
    stale = rows[-ROWS:]
    stale[2] = rows[-ROWS - 1]
    refused(first, picture(draw(stale)), log, 'not in the serial log one after the other')
    half = rows[-ROWS:-ROWS // 2] + rows[:ROWS // 2]
    refused(first, picture(draw(half)), log, 'not in the serial log one after the other')

    # The screen stopped: at the first picture, and a line before the end.
    refused(first, first, log, 'no line came on the screen after the first picture')
    refused(first, picture(draw(rows[-ROWS - 1:-1])), log, 'the last lines of the log are not on the screen')

    # Without the module, without its console image, without a first picture, another size.
    refused(first, last, log.replace('serving the', 'has the'), 'does not serve')
    refused(first, last, log.replace('is on the screen', 'is made'), 'never came on the screen')
    refused(None, last, log, 'no picture after')
    refused(first, last, log.replace('640x100', '640x101'), 'another size')
    for data in (b'P5\n1 1\n255\n\0', b'P6\n2 2\n255\n\0\0\0'):
        try:
            console.Picture(data)
        except ValueError:
            continue
        check(False, 'a file that is no whole picture is read')
    print('Console pictures: good ones, wrong places, colors, rows, old rows and missing lines passed')


if __name__ == '__main__':
    main()
