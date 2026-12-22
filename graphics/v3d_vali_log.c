/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The Mesa logging functions the V3D device layer calls, for the host test.
 * Mesa's own util/log.c needs much of Mesa's util library, which the test does
 * not build. Errors and warnings go to stderr. Debug and info messages are
 * shown only when V3D_VALI_TEST_LOG is set in the environment. Error lines
 * are counted in g_v3dValiLogErrors, so a test can check that a failure is
 * logged once.
 */
#include <os/osdefs.h>
#include <util/log.h>
#include <stdlib.h>

unsigned int g_v3dValiLogErrors;

void
mesa_log_v(
    _In_    enum mesa_log_level level,
    _In_    const char*         tag,
    _In_    const char*         format,
    _In_    va_list             arguments)
{
    if (level == MESA_LOG_ERROR) {
        g_v3dValiLogErrors++;
    }
    if (level > MESA_LOG_WARN && getenv("V3D_VALI_TEST_LOG") == NULL) {
        return;
    }
    fprintf(stderr, "%s: ", tag);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
}

void
mesa_log(
    _In_    enum mesa_log_level level,
    _In_    const char*         tag,
    _In_    const char*         format,
    ...)
{
    va_list arguments;

    va_start(arguments, format);
    mesa_log_v(level, tag, format, arguments);
    va_end(arguments);
}
