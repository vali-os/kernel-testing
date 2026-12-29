// The HID core alone, as a transport other than USB uses it: a report
// descriptor in, reports with and without IDs in, events out through the
// transport's functions. The runner (hid_core_test.py) builds the core
// sources without any USB include path.
#include <os/keycodes.h>
#include <os/types/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/hid/hid.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

// Lines above trace level, and the event lines at trace level.
static char         g_lines[32][256];
static int          g_lineLevels[32];
static unsigned int g_lineCount;

static unsigned int g_buttons;
static uint8_t      g_keys[16];
static uint16_t     g_modifiers[16];
static unsigned int g_cursors;
static int16_t      g_cursor[16][3];
static int          g_context;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    CHECK(g_lineCount < 32);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_TRACE && strncmp(g_lines[g_lineCount], "HID ", 4) != 0) {
        return;
    }
    g_lineLevels[g_lineCount++] = (int)level;
}

static void
__Button(
    _In_ void*    context,
    _In_ uint8_t  keyCode,
    _In_ uint16_t modifiers)
{
    CHECK(context == &g_context && g_buttons < 16);
    g_keys[g_buttons] = keyCode;
    g_modifiers[g_buttons++] = modifiers;
}

static void
__Cursor(
    _In_ void*    context,
    _In_ uint16_t flags,
    _In_ int16_t  x,
    _In_ int16_t  y,
    _In_ int16_t  z)
{
    CHECK(context == &g_context && flags == 0 && g_cursors < 16);
    g_cursor[g_cursors][0] = x;
    g_cursor[g_cursors][1] = y;
    g_cursor[g_cursors++][2] = z;
}

static const HIDEvents_t g_events = { __Button, __Cursor, &g_context };

static unsigned int
__CountLines(
    _In_ int level)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += g_lineLevels[i] == level;
    }
    return count;
}

static unsigned int
__CountLine(
    _In_ int         level,
    _In_ const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += g_lineLevels[i] == level && strcmp(g_lines[i], text) == 0;
    }
    return count;
}

static void
__Reset(void)
{
    g_lineCount = 0;
    g_buttons = 0;
    g_cursors = 0;
}

// A vendor collection as report 3 (two bytes), a keyboard as report 1
// (modifiers, a reserved byte and six key slots) and a mouse as report 2
// (three buttons, X and Y). Built-in keyboards on I2C look like this:
// several top-level collections, each with its report ID.
static const uint8_t g_keyboardMouse[] = {
    0x06, 0x00, 0xFF, 0x09, 0x10, 0xA1, 0x01, 0x85, 0x03,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xC0,
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02,
    0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0
};

static void
__TestDescription(void)
{
    HIDState_t         core;
    char              text[128];
    enum HIDInputType types[4];

    __Reset();
    HIDStateInitialize(&core, 42, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_keyboardMouse, sizeof(g_keyboardMouse)) == OS_EOK);
    CHECK(core.ReportLength == 9 && core.InputReportCount == 3);
    HIDStateDescribe(&core, text, sizeof(text));
    CHECK(strcmp(text, "other (0xff00:0x10) + keyboard + pointer, 3 reports, up to 9 bytes") == 0);

    // A short buffer cuts the text and still ends it.
    HIDStateDescribe(&core, text, 12);
    CHECK(strcmp(text, "other (0xff") == 0);

    CHECK(HIDStateInputTypes(&core, types, 4) == 2);
    CHECK(types[0] == HID_INPUT_TYPE_KEYBOARD && types[1] == HID_INPUT_TYPE_MOUSE);
    CHECK(HIDStateInputTypes(&core, types, 1) == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 0 && __CountLines(OSSYSLOGLEVEL_WARNING) == 0);
    HIDStateDestroy(&core);
    CHECK(core.Collection == NULL && core.Report == NULL && core.PreviousReport == NULL);
}

static void
__TestReports(void)
{
    HIDState_t     core;
    const uint8_t press[]   = { 1, 0x00, 0x00, 0x04 };
    const uint8_t release[] = { 1, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0xAA, 0xBB };
    const uint8_t move[]    = { 2, 0x01, 5, 0xFB };
    char          line[256];

    __Reset();
    HIDStateInitialize(&core, 42, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_keyboardMouse, sizeof(g_keyboardMouse)) == OS_EOK);

    // A report of 4 bytes, shorter than the longest (9): the rest reads as 0.
    CHECK(HIDStateHandleReport(&core, press, sizeof(press)) == OS_EOK);
    CHECK(g_buttons == 1 && g_keys[0] == VK_A && g_modifiers[0] == 0);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 42: first input report, 4 bytes, key usage 0x4") == 1);
    snprintf(line, sizeof(line), "HID 42: key 0x%x down, usage 0x4, modifiers 0x0", VK_A);
    CHECK(__CountLine(OSSYSLOGLEVEL_TRACE, line) == 1);

    // A report longer than the longest is read up to ReportLength bytes.
    CHECK(HIDStateHandleReport(&core, release, sizeof(release)) == OS_EOK);
    CHECK(g_buttons == 2 && g_keys[1] == VK_A && g_modifiers[1] == VK_MODIFIER_RELEASED);

    // Report 2 is the mouse. The keyboard items skip it by its ID.
    CHECK(HIDStateHandleReport(&core, move, sizeof(move)) == OS_EOK);
    CHECK(g_cursors == 1 && g_cursor[0][0] == 5 && g_cursor[0][1] == -5 && g_cursor[0][2] == 0);
    CHECK(g_buttons == 3 && g_keys[2] == VK_LBUTTON);

    // Only the first report logs a line above trace level.
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_WARNING) == 0 && __CountLines(OSSYSLOGLEVEL_ERROR) == 0);

    CHECK(HIDStateHandleReport(&core, press, 0) == OS_EINVALPARAMS);
    HIDStateDestroy(&core);
    CHECK(HIDStateHandleReport(&core, press, sizeof(press)) == OS_ENOENT);
}

// The core keeps two report buffers and swaps them after each report, so the
// third report lands in the buffer of the first. A short third report must
// not see the keys that the first report held past its end.
static void
__TestShortReportAfterLonger(void)
{
    HIDState_t    core;
    const uint8_t first[]  = { 1, 0x00, 0x00, 0x04, 0x05 };
    const uint8_t second[] = { 1, 0x00, 0x00, 0x04, 0x05, 0x06, 0, 0, 0 };
    const uint8_t third[]  = { 1, 0x00, 0x00, 0x04 };

    __Reset();
    HIDStateInitialize(&core, 44, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_keyboardMouse, sizeof(g_keyboardMouse)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, first, sizeof(first)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, second, sizeof(second)) == OS_EOK);
    CHECK(g_buttons == 3 && g_keys[2] == VK_C);

    // B and C are released. A stays pressed and gives no event.
    CHECK(HIDStateHandleReport(&core, third, sizeof(third)) == OS_EOK);
    CHECK(g_buttons == 5);
    CHECK(g_keys[3] == VK_B && g_modifiers[3] == VK_MODIFIER_RELEASED);
    CHECK(g_keys[4] == VK_C && g_modifiers[4] == VK_MODIFIER_RELEASED);
    HIDStateDestroy(&core);
}

// A mouse with three buttons, and X, Y and the wheel as three fields of 8 bits in
// one input item. QEMU's usb-mouse has the same layout with five buttons.
static const uint8_t g_wheelInOneItem[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x03, 0x81, 0x06, 0xC0, 0xC0
};

// A mouse with X and Y in 16 bits and the wheel in 8 bits in an item of its own.
static const uint8_t g_wheelInOwnItem[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xC0, 0xC0
};

// A pointer with the usages X, Y, Z and wheel in one item.
static const uint8_t g_wheelAndZ[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x38,
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x04, 0x81, 0x06, 0xC0
};

// Checks the oldest cursor event that was not checked yet.
static void
__ExpectCursor(
    _In_ unsigned int* checked,
    _In_ int           x,
    _In_ int           y,
    _In_ int           z)
{
    CHECK(*checked < g_cursors);
    if (g_cursor[*checked][0] != x || g_cursor[*checked][1] != y || g_cursor[*checked][2] != z) {
        printf("event %u: x %d, y %d, z %d, expected x %d, y %d, z %d\n", *checked, g_cursor[*checked][0],
               g_cursor[*checked][1], g_cursor[*checked][2], x, y, z);
        exit(1);
    }
    (*checked)++;
}

static void
__TestWheelInOneItem(void)
{
    HIDState_t    core;
    const uint8_t up[]       = { 0, 0, 0, 1 };
    const uint8_t down[]     = { 0, 0, 0, 0xFE };
    const uint8_t turnMove[] = { 0, 5, 0xFD, 0xFF };
    const uint8_t move[]     = { 0, 5, 0xFD, 0 };
    const uint8_t still[]    = { 0, 0, 0, 0 };
    unsigned int  checked    = 0;

    __Reset();
    HIDStateInitialize(&core, 45, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_wheelInOneItem, sizeof(g_wheelInOneItem)) == OS_EOK);
    CHECK(core.ReportLength == 4 && core.InputReportCount == 1);

    // A move without the wheel has z 0 and logs no wheel line.
    CHECK(HIDStateHandleReport(&core, move, sizeof(move)) == OS_EOK);
    __ExpectCursor(&checked, 5, -3, 0);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 1);

    // The same step twice in a row gives two events.
    CHECK(HIDStateHandleReport(&core, up, sizeof(up)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, up, sizeof(up)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 1);
    __ExpectCursor(&checked, 0, 0, 1);

    CHECK(HIDStateHandleReport(&core, down, sizeof(down)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, -2);
    CHECK(HIDStateHandleReport(&core, turnMove, sizeof(turnMove)) == OS_EOK);
    __ExpectCursor(&checked, 5, -3, -1);
    CHECK(HIDStateHandleReport(&core, move, sizeof(move)) == OS_EOK);
    __ExpectCursor(&checked, 5, -3, 0);

    // A report without any movement gives no event.
    CHECK(HIDStateHandleReport(&core, still, sizeof(still)) == OS_EOK);
    CHECK(checked == g_cursors);

    // A step after a move without the wheel gives an event and no second line.
    CHECK(HIDStateHandleReport(&core, up, sizeof(up)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 1);
    CHECK(checked == g_cursors && g_buttons == 0);

    // Only the first wheel event logs its line, with its value.
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 45: first wheel event, z 1") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    HIDStateDestroy(&core);
    CHECK(core.FirstWheelValue == 0);
}

// The first wheel event comes together with a move. Its line has the value of the
// wheel and not that of X or Y.
static void
__TestFirstWheelWithMove(void)
{
    HIDState_t    core;
    const uint8_t turnMove[] = { 0, 5, 0xFD, 0xFF };
    unsigned int  checked    = 0;

    __Reset();
    HIDStateInitialize(&core, 48, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_wheelInOneItem, sizeof(g_wheelInOneItem)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, turnMove, sizeof(turnMove)) == OS_EOK);
    __ExpectCursor(&checked, 5, -3, -1);
    CHECK(checked == g_cursors);
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 48: first wheel event, z -1") == 1);
    HIDStateDestroy(&core);
}

// The wheel has another size than X and Y, and gives an event of its own.
static void
__TestWheelInOwnItem(void)
{
    HIDState_t    core;
    const uint8_t down[]     = { 0, 0, 0, 0, 0, 0xFF };
    const uint8_t up[]       = { 0, 0, 0, 0, 0, 1 };
    const uint8_t turnMove[] = { 0, 0x2C, 0x01, 0xD4, 0xFE, 2 };
    const uint8_t move[]     = { 0, 0x2C, 0x01, 0xD4, 0xFE, 0 };
    const uint8_t highest[]  = { 0, 0, 0, 0, 0, 0x7F };
    const uint8_t lowest[]   = { 0, 0, 0, 0, 0, 0x81 };
    const uint8_t bitSix[]   = { 0, 0, 0, 0, 0, 0x40 };
    unsigned int  checked    = 0;

    __Reset();
    HIDStateInitialize(&core, 46, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_wheelInOwnItem, sizeof(g_wheelInOwnItem)) == OS_EOK);
    CHECK(core.ReportLength == 6 && core.InputReportCount == 1);

    CHECK(HIDStateHandleReport(&core, down, sizeof(down)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, down, sizeof(down)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, -1);
    __ExpectCursor(&checked, 0, 0, -1);
    CHECK(HIDStateHandleReport(&core, up, sizeof(up)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 1);

    // Each input item sends its own event, so the move comes first.
    CHECK(HIDStateHandleReport(&core, turnMove, sizeof(turnMove)) == OS_EOK);
    __ExpectCursor(&checked, 300, -300, 0);
    __ExpectCursor(&checked, 0, 0, 2);
    CHECK(HIDStateHandleReport(&core, move, sizeof(move)) == OS_EOK);
    __ExpectCursor(&checked, 300, -300, 0);

    // The limits of the 8 bits, 127 and -127, and a value with bit 6 alone. Only bit 7
    // is the sign.
    CHECK(HIDStateHandleReport(&core, highest, sizeof(highest)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 127);
    CHECK(HIDStateHandleReport(&core, lowest, sizeof(lowest)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, -127);
    CHECK(HIDStateHandleReport(&core, bitSix, sizeof(bitSix)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 64);
    CHECK(checked == g_cursors);

    // The first-report line and one wheel line, also after the moves in between.
    CHECK(__CountLine(OSSYSLOGLEVEL_DEBUG, "HID 46: first wheel event, z -1") == 1);
    CHECK(__CountLines(OSSYSLOGLEVEL_DEBUG) == 2);
    HIDStateDestroy(&core);
}

// Z and the wheel share the z value of the event. The last one that is not 0 counts.
static void
__TestWheelAndZ(void)
{
    HIDState_t    core;
    const uint8_t both[]  = { 0, 0, 3, 0xFF };
    const uint8_t onlyZ[] = { 0, 0, 3, 0 };
    unsigned int  checked = 0;

    __Reset();
    HIDStateInitialize(&core, 47, &g_events);
    CHECK(HIDStateParseDescriptor(&core, g_wheelAndZ, sizeof(g_wheelAndZ)) == OS_EOK);
    CHECK(HIDStateHandleReport(&core, both, sizeof(both)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, -1);
    CHECK(HIDStateHandleReport(&core, onlyZ, sizeof(onlyZ)) == OS_EOK);
    __ExpectCursor(&checked, 0, 0, 3);
    CHECK(checked == g_cursors);
    HIDStateDestroy(&core);
}

static void
__TestRefusals(void)
{
    HIDState_t     core;
    const uint8_t truncated[] = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x75 };
    const uint8_t noInputs[]  = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0 };
    const uint8_t report[]    = { 1 };

    __Reset();
    HIDStateInitialize(&core, 43, &g_events);
    CHECK(HIDStateParseDescriptor(&core, truncated, sizeof(truncated)) == OS_EINVALPARAMS);
    CHECK(core.Collection == NULL && core.ReportLength == 0);

    // A descriptor without input reports parses, but has no report to handle.
    CHECK(HIDStateParseDescriptor(&core, noInputs, sizeof(noInputs)) == OS_EOK);
    CHECK(core.ReportLength == 0 && core.InputReportCount == 0);
    CHECK(HIDStateHandleReport(&core, report, sizeof(report)) == OS_ENOENT);
    HIDStateDestroy(&core);
}

int
main(void)
{
    __TestDescription();
    __TestReports();
    __TestShortReportAfterLonger();
    __TestWheelInOneItem();
    __TestFirstWheelWithMove();
    __TestWheelInOwnItem();
    __TestWheelAndZ();
    __TestRefusals();
    puts("HID core: description, input types, short and long reports with IDs, events, the wheel, lines and refusals "
         "passed");
    return 0;
}
