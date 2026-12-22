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
 * Small pieces of Mesa's util library that EGL calls, for the EGL platform
 * tests. Mesa's own files need much more of Mesa. The options of the host's
 * environment do not count, because a desktop sets EGL_PLATFORM. Only
 * EGL_LOG_LEVEL is passed on.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "loader.h"
#include "util/os_misc.h"
#include "util/u_debug.h"

const char*
os_get_option(
    const char* name)
{
    return strcmp(name, "EGL_LOG_LEVEL") == 0 ? getenv(name) : NULL;
}

bool
debug_get_bool_option(
    const char* name,
    bool        defaultValue)
{
    (void)name;
    return defaultValue;
}

void
loader_set_logger(
    loader_logger* logger)
{
    (void)logger;
}
