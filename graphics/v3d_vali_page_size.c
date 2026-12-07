/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Mesa's os_get_page_size, for the host test of the V3D driver's own device
 * decoder (src/broadcom/common/v3d_device_info.c). Mesa defines it in
 * util/os_misc.c, which needs much of Mesa's util library, so the test does
 * not build that file. This is what os_misc.c does on Linux: it asks sysconf.
 */
#include <os/osdefs.h>
#include <util/os_misc.h>
#include <unistd.h>

bool
os_get_page_size(
    _Out_   uint64_t* size)
{
    long pageSize = sysconf(_SC_PAGESIZE);

    if (pageSize <= 0) {
        return false;
    }
    *size = (uint64_t)pageSize;
    return true;
}
