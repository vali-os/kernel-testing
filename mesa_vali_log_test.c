/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of the Vali logger in Mesa's src/util/log.c (librt/mesa). The
 * file is compiled for the Linux host as if for Vali (__VALI__), with a
 * stand-in for OSSysLogWrite that records each message the way the kernel
 * log would get it. mesa_vali_log_test.py builds and runs it.
 *
 * The stand-in fails the test when a formatted message is longer than
 * OSKERNELLOG_MESSAGE_MAX, because the kernel would cut it there.
 *
 * Mesa's util functions that log.c calls (option parsing and ralloc) are
 * replaced by small stand-ins below. Only os_get_option matters: it answers
 * from the environment, so MESA_LOG and MESA_LOG_LEVEL keep their meaning.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LOG_SOURCE
#error "LOG_SOURCE must name Mesa's src/util/log.c"
#endif
#include LOG_SOURCE

#define __MAX_RECORDS 64

/** One message as the kernel log would hold it. */
struct __Record {
    enum OSSysLogLevel Level;
    char               Text[1024];
    size_t             Length;
};

static struct __Record g_records[__MAX_RECORDS];
static int             g_recordCount;

void
OSSysLogWrite(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    struct __Record* record;
    va_list          arguments;
    int              length;

    assert(g_recordCount < __MAX_RECORDS);
    record = &g_records[g_recordCount++];
    va_start(arguments, format);
    length = vsnprintf(record->Text, sizeof(record->Text), format, arguments);
    va_end(arguments);
    assert(length >= 0);
    record->Level = level;
    record->Length = (size_t)length;
    if (record->Length > OSKERNELLOG_MESSAGE_MAX) {
        fprintf(stderr, "a message of %zu bytes, the kernel log keeps %d: %s\n", record->Length,
                OSKERNELLOG_MESSAGE_MAX, record->Text);
        exit(1);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Stand-ins for Mesa's util functions that log.c calls.

const char*
os_get_option(const char* name)
{
    return getenv(name);
}

uint64_t
parse_debug_string(const char* debug, const struct debug_control* control)
{
    uint64_t flag = 0;

    for (; debug != NULL && control->string != NULL; control++) {
        if (strstr(debug, control->string) != NULL) {
            flag |= control->flag;
        }
    }
    return flag;
}

uint64_t
debug_get_flags_option(const char* name, const struct debug_named_value* flags, uint64_t defaultValue)
{
    (void)name;
    (void)flags;
    return defaultValue;
}

void*
ralloc_size(const void* context, size_t size)
{
    (void)context;
    return calloc(1, size);
}

char*
ralloc_strdup(const void* context, const char* text)
{
    (void)context;
    return strdup(text);
}

void
ralloc_free(void* pointer)
{
    free(pointer);
}

bool
ralloc_vasprintf_rewrite_tail(char** text, size_t* start, const char* format, va_list arguments)
{
    (void)text;
    (void)start;
    (void)format;
    (void)arguments;
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// The cases.

static void
__Reset(void)
{
    g_recordCount = 0;
    memset(g_records, 0, sizeof(g_records));
}

static void
__Expect(int index, enum OSSysLogLevel level, const char* text)
{
    if (index >= g_recordCount || g_records[index].Level != level || strcmp(g_records[index].Text, text) != 0) {
        fprintf(stderr, "record %d: expected level %d \"%s\", got %d records", index, level, text, g_recordCount);
        if (index < g_recordCount) {
            fprintf(stderr, ", level %d \"%s\"", g_records[index].Level, g_records[index].Text);
        }
        fprintf(stderr, "\n");
        exit(1);
    }
}

/** The text of a part after its prefix "<tag> (n/m): ". */
static const char*
__PartText(int index, const char* tag)
{
    char        prefix[64];
    const char* text = g_records[index].Text;

    snprintf(prefix, sizeof(prefix), "%s (%d/%d): ", tag, index + 1, g_recordCount);
    if (strncmp(text, prefix, strlen(prefix)) != 0) {
        fprintf(stderr, "part %d does not start with \"%s\": %s\n", index, prefix, text);
        exit(1);
    }
    return text + strlen(prefix);
}

static void
__TestLevels(void)
{
    __Reset();
    mesa_loge("an error %d", 1);
    mesa_logw("a warning");
    mesa_logi("information");
    // mesa_logd is compiled out without MESA_DEBUG, so the level is named.
    mesa_log(MESA_LOG_DEBUG, MESA_LOG_TAG, "debugging");
    __Expect(0, OSSYSLOGLEVEL_ERROR, "MESA: an error 1");
    __Expect(1, OSSYSLOGLEVEL_WARNING, "MESA: a warning");
    __Expect(2, OSSYSLOGLEVEL_TRACE, "MESA: information");
    __Expect(3, OSSYSLOGLEVEL_DEBUG, "MESA: debugging");
    assert(g_recordCount == 4);
    printf("levels: ok\n");
}

static void
__TestEmptyAndTag(void)
{
    char tag[64];

    __Reset();
    mesa_log(MESA_LOG_ERROR, "MESA-EGL", "%s", "");
    __Expect(0, OSSYSLOGLEVEL_ERROR, "MESA-EGL: ");

    // A tag longer than 32 bytes is cut to 32.
    memset(tag, 'T', 40);
    tag[40] = '\0';
    mesa_log(MESA_LOG_WARN, tag, "text");
    __Expect(1, OSSYSLOGLEVEL_WARNING, "TTTTTTTTTTTTTTTTTTTTTTTTTTTTTTTT: text");
    printf("empty message and long tag: ok\n");
}

static void
__TestFit(void)
{
    char text[400];

    // "MESA: " is 6 bytes, so 249 bytes of text fill a message exactly.
    __Reset();
    memset(text, 'a', 249);
    text[249] = '\0';
    mesa_loge("%s", text);
    assert(g_recordCount == 1 && g_records[0].Length == OSKERNELLOG_MESSAGE_MAX);

    // One more byte splits it in two, and no byte is lost.
    __Reset();
    memset(text, 'b', 250);
    text[250] = '\0';
    mesa_loge("%s", text);
    assert(g_recordCount == 2);
    assert(strlen(__PartText(0, "MESA")) + strlen(__PartText(1, "MESA")) == 250);
    printf("fit and split: ok\n");
}

static void
__TestLong(void)
{
    char        text[3001];
    char        joined[3001] = "";
    const char* note;
    int         i;

    // A message longer than 1024 bytes also takes Mesa's allocated buffer.
    for (i = 0; i < 3000; i++) {
        text[i] = (char)('a' + i % 26);
    }
    text[3000] = '\0';
    __Reset();
    mesa_logw("%s", text);
    assert(g_recordCount == VALI_LOG_MAX_PARTS);
    for (i = 0; i < g_recordCount; i++) {
        assert(g_records[i].Level == OSSYSLOGLEVEL_WARNING);
        strcat(joined, __PartText(i, "MESA"));
    }

    // The last part says how much was left out, and everything before the
    // note is the start of the message.
    note = strstr(joined, " [cut, ");
    assert(note != NULL);
    assert(strncmp(joined, text, (size_t)(note - joined)) == 0);
    assert(atoi(note + strlen(" [cut, ")) == (int)(3000 - (note - joined)));
    printf("long message cut after %d parts: ok, %s\n", VALI_LOG_MAX_PARTS, note + 1);
}

static void
__TestLineBreaks(void)
{
    __Reset();
    mesa_loge("first\n\nsecond\n");
    __Expect(0, OSSYSLOGLEVEL_ERROR, "MESA (1/2): first");
    __Expect(1, OSSYSLOGLEVEL_ERROR, "MESA (2/2): second");
    assert(g_recordCount == 2);

    __Reset();
    mesa_loge("one line\n");
    __Expect(0, OSSYSLOGLEVEL_ERROR, "MESA: one line");
    assert(g_recordCount == 1);
    printf("line breaks: ok\n");
}

/** Whether text holds whole UTF-8 characters only. */
static int
__WholeUtf8(const char* text)
{
    const unsigned char* byte = (const unsigned char*)text;

    while (*byte != 0) {
        int follow = *byte >= 0xF0 ? 3 : *byte >= 0xE0 ? 2 : *byte >= 0xC0 ? 1 : 0;

        if ((*byte & 0xC0) == 0x80) {
            return 0;
        }
        byte++;
        for (; follow > 0; follow--, byte++) {
            if ((*byte & 0xC0) != 0x80) {
                return 0;
            }
        }
    }
    return 1;
}

static void
__TestUtf8(void)
{
    char text[600] = "";
    int  i;

    // 'x' and then three byte characters (U+2500), so the width of a part
    // falls inside a character.
    strcat(text, "x");
    for (i = 0; i < 150; i++) {
        strcat(text, "\xE2\x94\x80");
    }
    __Reset();
    mesa_loge("%s", text);
    assert(g_recordCount == 2);
    for (i = 0; i < g_recordCount; i++) {
        assert(__WholeUtf8(__PartText(i, "MESA")));
    }
    printf("UTF-8 characters stay whole: ok\n");
}

int
main(void)
{
    // Debug messages are left out by default. Mesa reads the level once, at
    // its first message.
    setenv("MESA_LOG_LEVEL", "debug", 1);
    unsetenv("MESA_LOG");
    unsetenv("MESA_LOG_FILE");

    __TestLevels();
    __TestEmptyAndTag();
    __TestFit();
    __TestLong();
    __TestLineBreaks();
    __TestUtf8();
    printf("mesa_vali_log_test: PASS\n");
    return 0;
}
