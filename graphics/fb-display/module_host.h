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
 * Framebuffer display tests: the system around the module
 * - The kernel's handle service (testing/graphics/handle_host.c), the clock and the jobs
 *   (testing/syslogd/jobs.c), deviced and syslogd as the module sees them, and the part
 *   of display-common that needs a Gracht server (protocol.c).
 * - syslogd draws on the framebuffer until it handles an inhibit, also when its answer
 *   gets lost, and again after an uninhibit.
 * - The clock is that of the jobs. It moves on when every job waits, and during a copy
 *   to the framebuffer by CopyUs.
 */

#ifndef __FB_DISPLAY_MODULE_HOST_H__
#define __FB_DISPLAY_MODULE_HOST_H__

#include "device.h"
#include "handle_host.h"
#include "jobs.h"
#include "memory_host.h"

#define MODULE_HOST_WRITES 4096U
#define MODULE_HOST_SYSLOG 71U

/** One write to the framebuffer. Time is in microseconds, before the write. */
struct ModuleHostWrite {
    uint32_t FirstRow;
    uint32_t RowCount;
    uint64_t Time;
};

/** What goes wrong when the module calls inhibit. */
enum ModuleHostInhibit {
    ModuleHostInhibitWorks,
    ModuleHostInhibitNoService,
    ModuleHostInhibitNotSent,
    ModuleHostInhibitNoAnswer,
    ModuleHostInhibitBadAnswer,
    ModuleHostInhibitRefused
};

/**
 * Order: One letter for each step of the start, in the order they came: Q for the query
 *        of the mode, M for the mapping, H for the handle service, A for the attach of
 *        the contract, I for inhibit, P for the announcement and U for uninhibit.
 * SysLogDraws: Whether syslogd draws on the framebuffer.
 * Inhibit, FailAttach, FailQueue, FailRegister, FailAnnounce, FailJobAt: What fails.
 *        FailJobAt is the number of the job that cannot be queued, 1 for the first.
 * FailClock: How many readings of the clock fail, after ClockWorks more that work.
 * ClockReads: Every reading of the clock.
 * CopyUs: How long each write to the framebuffer takes.
 * Writes: Every write to the framebuffer.
 * Answers: How often the module told a client of its protocol.
 * Attached: Whether requests of the contract can reach the module.
 */
struct ModuleHost {
    char                   Order[32];
    bool                   SysLogDraws;
    enum ModuleHostInhibit Inhibit;
    oserr_t                FailAttach;
    oserr_t                FailQueue;
    oserr_t                FailRegister;
    bool                   FailAnnounce;
    uint32_t               FailJobAt;
    uint32_t               ClockWorks;
    uint32_t               FailClock;
    uint32_t               ClockReads;
    uint64_t               CopyUs;
    struct ModuleHostWrite Writes[MODULE_HOST_WRITES];
    uint32_t               WriteCount;
    uint32_t               Answers;
    bool                   Attached;
};

extern struct ModuleHost g_moduleHost;

/** @brief Starts the system without the module, with this framebuffer. */
void
ModuleHostStart(
    _In_ const OSBootVideoDescriptor_t* video);

/** @brief Checks that the module left nothing behind. Every job must have ended. */
void
ModuleHostStop(void);

#endif //!__FB_DISPLAY_MODULE_HOST_H__
