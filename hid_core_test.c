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
#include "hid.h"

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
    __TestRefusals();
    puts("HID core: description, input types, short and long reports with IDs, events, lines and refusals passed");
    return 0;
}
