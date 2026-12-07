// Check how the ACPICA OS layer (osvalikxf.c) turns AcpiOsPrintf calls into
// log lines: pieces are joined until a newline, empty lines are dropped, a
// line longer than the line buffer is logged in parts without losing text,
// one printf longer than the format buffer is cut and marked, and ACPICA
// error reports are logged as warnings. The production file is included as
// it is. Its other functions are dropped by the linker, as nothing calls them.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../../librt/libacpi/source/os_specific/service_layers/osvalikxf.c"

#define TEST_MAX_LINES 16

struct __LoggedLine {
    enum OSSysLogLevel Level;
    char               Text[1024];
};

static struct __LoggedLine g_lines[TEST_MAX_LINES];
static unsigned int        g_lineCount;

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    assert(g_lineCount < TEST_MAX_LINES);
    g_lines[g_lineCount].Level = level;
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount].Text, sizeof(g_lines[0].Text), format, arguments);
    va_end(arguments);
    g_lineCount++;
}

static void
__Reset(void)
{
    memset(g_lines, 0, sizeof(g_lines));
    g_lineCount = 0;
}

int
main(void)
{
    char         longText[700];
    char         joined[1024];
    unsigned int i;

    // Pieces of one message become one line, logged at the newline only.
    __Reset();
    AcpiOsPrintf("No Local Variables are initialized ");
    AcpiOsPrintf("for Method [%4.4s]", "_STA");
    assert(g_lineCount == 0);
    AcpiOsPrintf("\n");
    assert(g_lineCount == 1 && g_lines[0].Level == OSSYSLOGLEVEL_DEBUG);
    assert(!strcmp(g_lines[0].Text, "No Local Variables are initialized for Method [_STA]"));

    // Empty lines are dropped. A line of spaces is text and is kept.
    __Reset();
    AcpiOsPrintf("\n\n");
    AcpiOsPrintf("a\n\nb\n");
    AcpiOsPrintf("  \n");
    assert(g_lineCount == 3);
    assert(!strcmp(g_lines[0].Text, "a") && !strcmp(g_lines[1].Text, "b") && !strcmp(g_lines[2].Text, "  "));

    // A percent sign in the text is not read as a format directive.
    __Reset();
    AcpiOsPrintf("%s\n", "100% %s %n");
    assert(g_lineCount == 1 && !strcmp(g_lines[0].Text, "100% %s %n"));

    // ACPICA error reports become warnings. Only the line start counts.
    __Reset();
    AcpiOsPrintf("Firmware Error (ACPI): Could not resolve symbol [\\_SB.PCI6], AE_NOT_FOUND\n");
    AcpiOsPrintf("ACPI Error: Aborting method \\_SB.WMI1._STA due to previous error\n");
    AcpiOsPrintf("ACPI Exception: AE_NOT_FOUND, while evaluating\n");
    AcpiOsPrintf("Note: no ACPI Error here\n");
    AcpiOsPrintf("ACPI Warning: kept at debug level\n");
    assert(g_lineCount == 5);
    assert(g_lines[0].Level == OSSYSLOGLEVEL_WARNING && g_lines[1].Level == OSSYSLOGLEVEL_WARNING);
    assert(g_lines[2].Level == OSSYSLOGLEVEL_WARNING);
    assert(g_lines[3].Level == OSSYSLOGLEVEL_DEBUG && g_lines[4].Level == OSSYSLOGLEVEL_DEBUG);

    // A line longer than the line buffer is logged in parts of 511 bytes, and
    // the parts together hold every byte.
    __Reset();
    for (i = 0; i < 300; i++) {
        AcpiOsPrintf("%c", 'a' + (i % 26));
    }
    for (i = 300; i < 600; i++) {
        AcpiOsPrintf("%c", 'a' + (i % 26));
    }
    AcpiOsPrintf("\n");
    assert(g_lineCount == 2 && strlen(g_lines[0].Text) == 511 && strlen(g_lines[1].Text) == 89);
    snprintf(joined, sizeof(joined), "%s%s", g_lines[0].Text, g_lines[1].Text);
    for (i = 0; i < 600; i++) {
        assert(joined[i] == 'a' + (i % 26));
    }

    // One printf longer than the format buffer is cut and marked with "...".
    __Reset();
    memset(longText, 'x', sizeof(longText) - 1);
    longText[sizeof(longText) - 1] = '\0';
    AcpiOsPrintf("%s\n", longText);
    assert(g_lineCount == 1 && strlen(g_lines[0].Text) == 511);
    assert(!strcmp(&g_lines[0].Text[508], "..."));

    puts("ACPICA OS output: line joining, empty lines, long lines and error levels: PASS");
    return 0;
}
