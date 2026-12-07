/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <ddk/utils.h>
#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>

atomic_uint g_fenceLogCalls;
// The length of the longest message formatted since a test last set this to
// zero, in bytes and before any cut. On Vali, OSSysLogWrite cuts a message at
// OSKERNELLOG_MESSAGE_MAX bytes, so a test can check its lines against that.
atomic_uint g_fenceLogLongest;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list      arguments;
    char         message[512];
    int          length;
    unsigned int longest;

    // Exercise diagnostic formatting without entering the Vali debug syscall.
    (void)level;
    va_start(arguments, format);
    length = vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    assert(length >= 0);
    longest = atomic_load(&g_fenceLogLongest);
    while ((unsigned int)length > longest &&
           !atomic_compare_exchange_weak(&g_fenceLogLongest, &longest, (unsigned int)length)) {
    }
    atomic_fetch_add(&g_fenceLogCalls, 1);
}
