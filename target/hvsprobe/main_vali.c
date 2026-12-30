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
 * Read-only board check of the display hardware (hvsprobe): the module.
 *
 * hvsprobe is a driver module that deviced binds to the nodes its manifest
 * (hvsprobe.yaml) names: the scaler, the pixel valves that feed HDMI, and on
 * the BCM2712 the IOMMU units and their cache unit. One process serves every
 * node: deviced starts it for the first node and hands it the others through
 * the same driver contract.
 *
 * For each node:
 * 1. Ask deviced for the node's register windows (DeviceGetResources). That
 *    only reads the device tree. The probe never asks for DevicePrepare, so
 *    deviced switches on no clock, power domain or reset for the node.
 * 2. Map the first window (DeviceIoAcquire). This maps the registers into
 *    the probe's memory and touches no register.
 * 3. Read and log the registers through the functions of iommu.c,
 *    pixelvalve.c and scaler.c, which read only registers Linux names.
 * 4. Unmap the window (DeviceIoRelease).
 * Nothing in these steps writes a device register.
 *
 * Once no node has arrived for __QUIET_SECONDS, a job writes the closing
 * line with the counts. The module then stays idle until the machine is
 * turned off.
 */

#include <ctt_driver_service_server.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <ddk/system/video.h>
#include <ioset.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <stdlib.h>

#include "hvsprobe.h"

extern gracht_server_t* __crt_get_module_server(void);

// The closing line comes once no node has arrived for this long. deviced
// hands over the nodes of one bus right after each other, but the scaler
// waits for the firmware's clock driver first, which can take seconds.
#define __QUIET_SECONDS 10U
// How often the closing job looks at the time.
#define __CHECK_PERIOD_US 1000000U

/** @brief Where the closing line stands. */
enum __SummaryState {
    // No node has arrived yet, or one arrived less than __QUIET_SECONDS ago.
    __SummaryWaiting,
    // The closing line was written. Nodes that arrive later are still read
    // and logged, but no second closing line comes.
    __SummaryWritten
};

/** @brief The numbers the closing line reports. */
struct __Totals {
    uint32_t Nodes;
    uint32_t IommuUnits;
    uint32_t CacheUnits;
    uint32_t Scalers;
    uint32_t PixelValves;
    uint32_t Planes;
    uint32_t ModeMatches;
    uint32_t Failures;
};

/**
 * @brief The state of the closing line and its numbers, all under Lock.
 * LastArrival is the monotonic time in seconds when the last node arrived.
 */
struct __Counts {
    struct usched_mtx   Lock;
    enum __SummaryState State;
    uint64_t            LastArrival;
    struct __Totals     Totals;
};

static struct __Counts g_counts;

static void
__WriteLine(
    _In_ void*       context,
    _In_ const char* line)
{
    (void)context;
    NOTICE("%s", line);
}

static const struct HvsProbeLog g_log = { .Write = __WriteLine, .Context = NULL };

// Reads one register of a mapped window. HvsProbeWindowRead has checked
// that the register lies inside the window.
static uint32_t
__ReadRegister(
    _In_ void*    context,
    _In_ uint32_t offset)
{
    const DeviceIo_t* io = context;

    return *(volatile uint32_t*)(io->Access.Memory.VirtualBase + offset);
}

static oserr_t
__Seconds(
    _Out_ uint64_t* secondsOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *secondsOut = (uint64_t)time.Seconds;
    return OS_EOK;
}

static void
__CountFailure(void)
{
    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.Failures++;
    usched_mtx_unlock(&g_counts.Lock);
}

static void
__ProbeIommuUnit(
    _In_ const struct HvsProbeWindow* window)
{
    struct HvsProbeIommuRegisters registers;

    if (!HvsProbeIommuRead(window, &registers)) {
        ERROR(HVSPROBE_PREFIX "IOMMU unit at 0x%llx has a window of %llu bytes, %u needed",
            (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length,
            HVSPROBE_IOMMU_WINDOW_BYTES);
        __CountFailure();
        return;
    }
    HvsProbeIommuDescribe(&g_log, HvsProbeIommuName(window->PhysicalBase), window->PhysicalBase, &registers);

    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.IommuUnits++;
    usched_mtx_unlock(&g_counts.Lock);
}

static void
__ProbeCacheUnit(
    _In_ const struct HvsProbeWindow* window)
{
    if (!HvsProbeCacheDescribe(&g_log, window)) {
        ERROR(HVSPROBE_PREFIX "cache unit at 0x%llx has a window of %llu bytes, too small for its register",
            (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length);
        __CountFailure();
        return;
    }

    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.CacheUnits++;
    usched_mtx_unlock(&g_counts.Lock);
}

static void
__ProbePixelValve(
    _In_ const struct HvsProbeWindow* window)
{
    struct HvsProbePixelValveRegisters registers;

    if (!HvsProbePixelValveRead(window, &registers)) {
        ERROR(HVSPROBE_PREFIX "pixel valve at 0x%llx has a window of %llu bytes, %u needed",
            (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length,
            HVSPROBE_PV_LAST_REGISTER + 4U);
        __CountFailure();
        return;
    }
    HvsProbePixelValveDescribe(&g_log, window->PhysicalBase, &registers);

    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.PixelValves++;
    usched_mtx_unlock(&g_counts.Lock);
}

// Reads the boot framebuffer's mode from the kernel. Returns false when
// there is none, so planes are not compared.
static bool
__QueryFramebufferMode(
    _Out_ struct HvsProbeFramebufferMode* mode)
{
    OSBootVideoDescriptor_t descriptor;
    oserr_t                 status;

    status = BootVideoQuery(&descriptor);
    if (status != OS_EOK) {
        HvsProbeWrite(&g_log, "the boot framebuffer mode is not known (%u), planes are not compared with it",
            status);
        return false;
    }
    if (descriptor.Type != OSBOOTVIDEO_FRAMEBUFFER) {
        HvsProbeWrite(&g_log, "the loader gave no boot framebuffer (type %u), planes are not compared with it",
            (unsigned int)descriptor.Type);
        return false;
    }

    mode->Width = (uint32_t)descriptor.Width;
    mode->Height = (uint32_t)descriptor.Height;
    mode->Pitch = (uint32_t)descriptor.BytesPerScanline;
    mode->BitsPerPixel = (uint32_t)descriptor.DepthBits;
    HvsProbeWrite(&g_log, "boot framebuffer mode %ux%u, pitch %u, %u bits",
        mode->Width, mode->Height, mode->Pitch, mode->BitsPerPixel);
    return true;
}

// Walks and logs the list of one channel and compares each plane with the
// boot framebuffer's mode. walk is the caller's storage for the result.
static void
__ProbeChannel(
    _In_ const struct HvsProbeWindow*          window,
    _In_ const struct HvsProbeScaler*          scaler,
    _In_ uint32_t                              channel,
    _In_ const struct HvsProbeFramebufferMode* mode,
    _In_ struct HvsProbeWalk*                  walk)
{
    enum HvsProbeModeMatch match;
    uint32_t               planes = 0;
    uint32_t               matches = 0;

    // As Linux's own list dump: a channel that is off or has ended its
    // frame shows no list.
    if (scaler->Channels[channel].Mode == HvsProbeChannelDisabled ||
        scaler->Channels[channel].Mode == HvsProbeChannelEndOfFrame) {
        HvsProbeWrite(&g_log, "channel %u list not walked, the channel is not running", channel);
        return;
    }

    HvsProbeScalerWalk(window, scaler, channel, walk);
    HvsProbeWalkDescribe(&g_log, scaler->Generation, channel, walk);

    for (uint32_t i = 0; i < walk->EntryCount; i++) {
        if (walk->Entries[i].Decode == HvsProbePlaneNotValid) {
            continue;
        }
        planes++;
        if (mode == NULL) {
            continue;
        }
        match = HvsProbeModeCompare(&walk->Entries[i], mode);
        HvsProbeModeDescribe(&g_log, channel, i, &walk->Entries[i], mode, match);
        if (match == HvsProbeModeMatches) {
            matches++;
        }
    }

    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.Planes += planes;
    g_counts.Totals.ModeMatches += matches;
    usched_mtx_unlock(&g_counts.Lock);
}

static void
__ProbeScaler(
    _In_ const struct HvsProbeWindow* window,
    _In_ enum HvsProbeNodeKind        kind)
{
    struct HvsProbeScaler          scaler;
    struct HvsProbeFramebufferMode mode;
    struct HvsProbeWalk*           walk;
    enum HvsProbeScalerAnswer      answer;
    bool                           haveMode;

    answer = HvsProbeScalerRead(window, kind, &scaler);
    if (answer == HvsProbeScalerWindowTooSmall) {
        ERROR(HVSPROBE_PREFIX "scaler at 0x%llx has a window of %llu bytes, too small for its list memory",
            (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length);
        __CountFailure();
        return;
    }
    if (answer == HvsProbeScalerSilent) {
        HvsProbeWrite(&g_log, "no scaler answers at 0x%llx (first word 0x%08x), it is not read further",
            (unsigned long long)window->PhysicalBase, scaler.Identity);
        return;
    }

    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.Scalers++;
    usched_mtx_unlock(&g_counts.Lock);

    HvsProbeScalerDescribe(&g_log, window->PhysicalBase, &scaler);
    haveMode = __QueryFramebufferMode(&mode);

    // One walk result holds up to HVSPROBE_MAX_ENTRIES planes, too large
    // for the stack of a job. The channels are walked one after the other
    // and share it.
    walk = malloc(sizeof(struct HvsProbeWalk));
    if (walk == NULL) {
        ERROR(HVSPROBE_PREFIX "scaler at 0x%llx: allocating the walk of %u bytes failed, no list is walked",
            (unsigned long long)window->PhysicalBase, (unsigned int)sizeof(struct HvsProbeWalk));
        __CountFailure();
        return;
    }
    for (uint32_t i = 0; i < HVSPROBE_SCALER_CHANNELS; i++) {
        __ProbeChannel(window, &scaler, i, haveMode ? &mode : NULL, walk);
    }
    free(walk);
}

// Steps 1, 2 and 4 of the file comment around the reads of step 3.
static void
__ProbeNode(
    _In_ uuid_t                deviceId,
    _In_ enum HvsProbeNodeKind kind)
{
    struct DeviceResources resources;
    struct HvsProbeWindow  window;
    DeviceIo_t             io;
    oserr_t                status;

    status = DeviceGetResources(deviceId, &resources);
    if (status != OS_EOK) {
        ERROR(HVSPROBE_PREFIX "device %u: reading the resources failed: %u", deviceId, status);
        __CountFailure();
        return;
    }
    if (resources.Count < 1 || resources.Registers[0].Type != DeviceIoMemoryBased) {
        ERROR(HVSPROBE_PREFIX "device %u: no memory register window (%u windows)", deviceId, resources.Count);
        __CountFailure();
        return;
    }

    io = resources.Registers[0];
    status = DeviceIoAcquire(&io);
    if (status != OS_EOK) {
        ERROR(HVSPROBE_PREFIX "device %u: mapping the window at 0x%llx failed: %u",
            deviceId, (unsigned long long)io.Access.Memory.PhysicalBase, status);
        __CountFailure();
        return;
    }

    window = (struct HvsProbeWindow) {
        .Read = __ReadRegister,
        .Context = &io,
        .Length = io.Access.Memory.Length,
        .PhysicalBase = io.Access.Memory.PhysicalBase
    };
    switch (kind) {
        case HvsProbeNodeIommuUnit:
            __ProbeIommuUnit(&window);
            break;
        case HvsProbeNodeIommuCache:
            __ProbeCacheUnit(&window);
            break;
        case HvsProbeNodePixelValve:
            __ProbePixelValve(&window);
            break;
        case HvsProbeNodeScaler5:
        case HvsProbeNodeScaler6:
            __ProbeScaler(&window, kind);
            break;
        default:
            break;
    }

    status = DeviceIoRelease(&io);
    if (status != OS_EOK) {
        ERROR(HVSPROBE_PREFIX "device %u: unmapping the window failed: %u", deviceId, status);
        __CountFailure();
    }
}

// Writes the closing lines from a copy of the totals, so no lock is held
// while the lines go to the system log.
static void
__WriteSummary(
    _In_ const struct __Totals* totals)
{
    HvsProbeWrite(&g_log, "the probe gets no boot framebuffer address, compare the plane pointers "
        "with the kernel's Video.FrameBuffer line at the start of the log");
    HvsProbeWrite(&g_log, "done, %u nodes, %u IOMMU units, %u cache units, %u scalers, %u pixel valves, "
        "%u planes, %u planes match the boot framebuffer mode, %u failures",
        totals->Nodes, totals->IommuUnits, totals->CacheUnits, totals->Scalers, totals->PixelValves,
        totals->Planes, totals->ModeMatches, totals->Failures);
}

// Writes the closing line once a node has arrived and no other followed
// for __QUIET_SECONDS.
static void
__SummaryJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __Totals copy = { 0 };
    bool            writeSummary;
    uint64_t        now;
    oserr_t         status;

    (void)argument;
    while (!usched_is_cancelled(cancellationToken)) {
        if (usched_job_sleep_us(__CHECK_PERIOD_US) != 0) {
            ERROR(HVSPROBE_PREFIX "the closing job could not sleep, no closing line follows");
            return;
        }

        status = __Seconds(&now);
        if (status != OS_EOK) {
            ERROR(HVSPROBE_PREFIX "the closing job could not read the clock: %u, no closing line follows", status);
            return;
        }

        // The counts are copied and the state set under the lock. The
        // lines are written after it is released.
        usched_mtx_lock(&g_counts.Lock);
        writeSummary = g_counts.State == __SummaryWaiting && g_counts.Totals.Nodes != 0 &&
            now - g_counts.LastArrival >= __QUIET_SECONDS;
        if (writeSummary) {
            copy = g_counts.Totals;
            g_counts.State = __SummaryWritten;
        }
        usched_mtx_unlock(&g_counts.Lock);

        if (writeSummary) {
            __WriteSummary(&copy);
            return;
        }
    }
}

oserr_t
OnLoad(void)
{
    uuid_t job;
    int    result;

    usched_mtx_init(&g_counts.Lock, USCHED_MUTEX_PLAIN);
    g_counts.State = __SummaryWaiting;

    // deviced hands over the nodes through the driver protocol.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR(HVSPROBE_PREFIX "registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    job = usched_job_queue(__SummaryJob, NULL);
    if (job == UUID_INVALID) {
        ERROR(HVSPROBE_PREFIX "queueing the closing job failed, no closing line follows");
        return OS_EOOM;
    }
    HvsProbeWrite(&g_log, "started, reads registers and writes none");
    return OS_EOK;
}

void
OnUnload(void)
{
    // Every window is unmapped right after its node was read, so nothing is
    // left to release.
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The probe installs no interrupt, so every event belongs to gracht.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    const struct sys_device_platform* platform;
    enum HvsProbeNodeKind             kind;
    uint64_t                          now;
    oserr_t                           status;

    (void)message;

    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR(HVSPROBE_PREFIX "device of content type %u is not a platform device",
            (unsigned int)description->content_type);
        __CountFailure();
        return;
    }
    platform = &description->content.platform;

    kind = HvsProbeNodeKindFind((const char*)platform->compatibles, platform->compatibles_count);
    if (kind == HvsProbeNodeUnknown) {
        ERROR(HVSPROBE_PREFIX "device %u: no compatible the probe knows", platform->id);
        __CountFailure();
        return;
    }

    status = __Seconds(&now);
    if (status != OS_EOK) {
        ERROR(HVSPROBE_PREFIX "device %u: reading the clock failed: %u", platform->id, status);
        now = 0;
    }
    usched_mtx_lock(&g_counts.Lock);
    g_counts.Totals.Nodes++;
    g_counts.LastArrival = now;
    usched_mtx_unlock(&g_counts.Lock);

    __ProbeNode(platform->id, kind);

    // The closing job measures the quiet time from the end of the last read.
    status = __Seconds(&now);
    if (status != OS_EOK) {
        ERROR(HVSPROBE_PREFIX "device %u: reading the clock failed: %u", platform->id, status);
        return;
    }
    usched_mtx_lock(&g_counts.Lock);
    g_counts.LastArrival = now;
    usched_mtx_unlock(&g_counts.Lock);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // The probe serves no protocol, so there is nothing to announce.
    (void)message;
    (void)deviceId;
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;

    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR(HVSPROBE_PREFIX "device %u: sending the ioctl answer failed: %i", deviceId, result);
    }
}
