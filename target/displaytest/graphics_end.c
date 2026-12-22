/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * displaytest graphics-end mode. See graphics_end.h.
 */

#include <ddk/utils.h>
#include <stdio.h>
#include <string.h>

#include "graphics_end.h"
#include "../v3dtest/test_calls.h"

// How long a wait of the V3D board test code may take. This mode sends no
// job, so it is never used.
#define __JOB_WAIT_NS UINT64_C(1000000000)

// The token on the command line: its words, and the digits of one word.
#define __TOKEN_WORDS (sizeof(struct sys_grant_token) / sizeof(uint32_t))
#define __WORD_DIGITS 8U

// The buffer ID of the program's one import in each of its sessions.
#define __IMPORT_ID 1U

/////////////////////////////////////////////////////////////////////////////
// The command line of the child.

/** Copies the fields of a token into words, in the order of types.gr. */
static void
__TokenToWords(
    _In_  const struct sys_grant_token* token,
    _Out_ uint32_t*                     words)
{
    memcpy(words, token, __TOKEN_WORDS * sizeof(uint32_t));
}

oserr_t
DisplayGraphicsEndChildArguments(
    _In_  enum DisplaySessionEndCase    which,
    _In_  const struct sys_grant_token* image,
    _Out_ char*                         buffer,
    _In_  size_t                        length)
{
    const char* name = DisplaySessionEndCaseName(which);
    uint32_t    words[__TOKEN_WORDS];
    size_t      used;
    int         written;

    written = snprintf(buffer, length, "--api-path %s%s %s %s %s ", DISPLAY_GRAPHICS_END_CHILD_API_PATH, name,
                       DISPLAY_GRAPHICS_END_CHILD_OPTION, name, DISPLAY_GRAPHICS_END_TOKEN_OPTION);
    if (written < 0 || (size_t)written >= length) {
        return OS_EBUFFER;
    }
    used = (size_t)written;
    if (length - used <= __TOKEN_WORDS * __WORD_DIGITS) {
        return OS_EBUFFER;
    }
    __TokenToWords(image, words);
    for (uint32_t i = 0; i < __TOKEN_WORDS; i++) {
        snprintf(&buffer[used], length - used, "%08x", words[i]);
        used += __WORD_DIGITS;
    }
    return OS_EOK;
}

/**
 * @brief Finds an option on the command line and its value, which runs to
 * the next space or the end of the line.
 * @return The value, or NULL when the option is not there.
 */
static const char*
__FindOption(
    _In_  const char* commandLine,
    _In_  const char* option,
    _Out_ size_t*     lengthOut)
{
    const char* found = strstr(commandLine, option);
    const char* value;

    if (found == NULL || found[strlen(option)] != ' ') {
        return NULL;
    }
    value = &found[strlen(option) + 1U];
    *lengthOut = strcspn(value, " ");
    return value;
}

/** Reads the 8 hexadecimal digits of one word. */
static oserr_t
__ReadWord(
    _In_  const char* digits,
    _Out_ uint32_t*   wordOut)
{
    uint32_t word = 0;

    for (uint32_t i = 0; i < __WORD_DIGITS; i++) {
        word <<= 4;
        if (digits[i] >= '0' && digits[i] <= '9') {
            word |= (uint32_t)(digits[i] - '0');
        } else if (digits[i] >= 'a' && digits[i] <= 'f') {
            word |= (uint32_t)(digits[i] - 'a') + 10U;
        } else {
            return OS_EINVALPARAMS;
        }
    }
    *wordOut = word;
    return OS_EOK;
}

oserr_t
DisplayGraphicsEndChildOptions(
    _In_  const char*                 commandLine,
    _Out_ enum DisplaySessionEndCase* whichOut,
    _Out_ struct sys_grant_token*     imageOut)
{
    enum DisplaySessionEndCase which = DisplaySessionEndCases;
    const char*                value;
    size_t                     length;
    uint32_t                   words[__TOKEN_WORDS];
    oserr_t                    status;

    value = __FindOption(commandLine, DISPLAY_GRAPHICS_END_CHILD_OPTION, &length);
    if (value == NULL) {
        return OS_ENOENT;
    }
    status = DisplaySessionEndCaseFromName(value, length, &which);
    if (status != OS_EOK) {
        return status;
    }

    value = __FindOption(commandLine, DISPLAY_GRAPHICS_END_TOKEN_OPTION, &length);
    if (value == NULL || length != __TOKEN_WORDS * __WORD_DIGITS) {
        return OS_EINVALPARAMS;
    }
    for (uint32_t i = 0; i < __TOKEN_WORDS; i++) {
        status = __ReadWord(&value[i * __WORD_DIGITS], &words[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    memcpy(imageOut, words, sizeof(*imageOut));
    *whichOut = which;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The program.

/**
 * @brief Tries to import the image until it succeeds, while the driver
 * answers OS_EBUSY, up to DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS from now. The
 * session close that follows releases the buffer.
 */
static oserr_t
__ImportAfterChild(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    const struct sys_grant_token*         image,
    _In_    enum DisplaySessionEndCase            which)
{
    struct ctt_graphicsobjectref buffer;
    const char*                  name = DisplaySessionEndCaseName(which);
    uint64_t                     start = calls->Now(calls->Context);
    uint64_t                     size;
    uint64_t                     now;
    uint32_t                     tries = 0;
    oserr_t                      status;

    for (;;) {
        status = V3dCallImportBuffer(run, __IMPORT_ID, image, &buffer, &size);
        tries++;
        now = calls->Now(calls->Context);
        if (status == OS_EOK) {
            NOTICE("displaytest: graphics-end case %s: image imported %llu ms after the child ended (%u tries), "
                   "the session of the child is gone", name, (unsigned long long)((now - start) / 1000000U), tries);
            return OS_EOK;
        }
        if (status != OS_EBUSY) {
            ERROR("displaytest: FAIL graphics-end case %s: import_buffer returned %u", name, status);
            return status;
        }
        if (now - start >= DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS) {
            ERROR("displaytest: FAIL graphics-end case %s: the import of the child still lived %llu ms after it "
                  "ended", name, (unsigned long long)((now - start) / 1000000U));
            return OS_ETIMEOUT;
        }
        calls->Sleep(calls->Context, DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS);
    }
}

/**
 * @brief Opens the program's graphics session, imports the image and closes
 * the session again, so the next child can import it.
 */
static oserr_t
__TakeImage(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    const struct sys_grant_token*         image,
    _In_    enum DisplaySessionEndCase            which)
{
    oserr_t status;

    V3dTestRunInit(run, DISPLAY_GRAPHICS_END_PREFIX, calls->Transport, __JOB_WAIT_NS);
    status = V3dTestOpen(run);
    if (status == OS_EOK) {
        status = __ImportAfterChild(calls, run, image, which);
    } else {
        ERROR("displaytest: FAIL graphics-end case %s: opening the program's graphics session returned %u",
              DisplaySessionEndCaseName(which), status);
    }

    // Releases the session also after a failed open or import.
    V3dTestReleaseAll(run);
    if (status == OS_EOK && run->ReleaseFailures != 0) {
        ERROR("displaytest: FAIL graphics-end case %s: closing the program's graphics session failed",
              DisplaySessionEndCaseName(which));
        return OS_EUNKNOWN;
    }
    return status;
}

/**
 * @brief One case: the child imports the image and ends, then the program
 * must be able to import it.
 */
static oserr_t
__RunCase(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    const struct sys_grant_token*         image,
    _In_    enum DisplaySessionEndCase            which)
{
    struct DisplaySessionEndReport report;
    const char*                    name = DisplaySessionEndCaseName(which);
    uint64_t                       deadline;
    uuid_t                         child = UUID_INVALID;
    oserr_t                        status;

    NOTICE("displaytest: graphics-end case %s: starting the child", name);
    status = calls->SpawnChild(calls->Context, which, image, &child);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL graphics-end case %s: starting the child returned %u", name, status);
        return status;
    }

    // The program does not import while the child runs: an import before the
    // child's would take the image from it.
    deadline = calls->Now(calls->Context) + DISPLAY_SESSION_END_CHILD_WAIT_NS;
    status = calls->WaitChildExit(calls->Context, child, deadline, &report);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL graphics-end case %s: no child_exited for process %u within %llu s: %u", name,
              child, (unsigned long long)(DISPLAY_SESSION_END_CHILD_WAIT_NS / 1000000000U), status);
        return status;
    }

    // Only a child that held the import ends the way its case asks. A child
    // that failed before that would make the program's import prove nothing.
    status = DisplaySessionEndCheckReport(DISPLAY_GRAPHICS_END_MODE, which, &report);
    if (status != OS_EOK) {
        return status;
    }
    return __TakeImage(calls, run, image, which);
}

oserr_t
DisplayGraphicsEndRun(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    const struct sys_grant_token*         image)
{
    oserr_t status;

    status = __RunCase(calls, run, image, DisplaySessionEndExit);
    if (status != OS_EOK) {
        return status;
    }
    status = __RunCase(calls, run, image, DisplaySessionEndCrash);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("displaytest: PASS graphics-end: the graphics session of a child that ended by exit and by a crash is "
           "gone");
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The child.

/**
 * @brief The steps of the child before its end. Each step logs its failure.
 */
static oserr_t
__TakeObjects(
    _InOut_ struct V3dTestRun*            run,
    _In_    const struct sys_grant_token* image)
{
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    uint64_t                     size;
    uint32_t                     address;
    oserr_t                      status;

    status = V3dTestOpen(run);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dTestImportBuffer(run, image, "image", &buffer, &size);
    if (status != OS_EOK) {
        return status;
    }

    // The mapping keeps the storage of the image too, so the image is free
    // only when the service also unmapped it.
    status = V3dTestCreateMapping(run, &buffer, size, "image", &mapping, &address);
    if (status != OS_EOK) {
        return status;
    }
    return V3dTestCreateBuffer(run, DISPLAY_GRAPHICS_END_BUFFER_BYTES, "own", &buffer);
}

void
DisplayGraphicsEndChildRun(
    _In_    const struct DisplayGraphicsEndCalls* calls,
    _InOut_ struct V3dTestRun*                    run,
    _In_    enum DisplaySessionEndCase            which,
    _In_    const struct sys_grant_token*         image)
{
    const char* name = DisplaySessionEndCaseName(which);
    oserr_t     status;

    NOTICE("displaytest-graphics-child: case %s: starting", name);
    V3dTestRunInit(run, DISPLAY_GRAPHICS_END_CHILD_PREFIX, calls->Transport, __JOB_WAIT_NS);
    status = __TakeObjects(run, image);
    if (status != OS_EOK) {
        ERROR("displaytest-graphics-child: FAIL case %s: taking the image and a buffer returned %u", name, status);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);
        return;
    }

    // No release and no close, and the handle stays open: the end of the
    // process is all the graphics module learns of.
    if (which == DisplaySessionEndCrash) {
        NOTICE("displaytest-graphics-child: case %s: image imported and mapped, ending with abort() and without "
               "close", name);
        calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);
    } else {
        NOTICE("displaytest-graphics-child: case %s: image imported and mapped, ending with exit(0) and without "
               "close", name);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 0);
    }
}
