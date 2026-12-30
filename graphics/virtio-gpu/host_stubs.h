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
 * VirtIO-GPU host test state
 * - Simulated modern VirtIO-GPU PCI device, DMA segments, grant tokens and
 *   display-common hooks for host regression and mutation tests.
 */

#ifndef __VIRTIO_GPU_HOST_STUBS_H__
#define __VIRTIO_GPU_HOST_STUBS_H__

#include <ddk/display/service.h>
#include <stdint.h>

#include "../../../modules/virtio/gpu/device.h"

#define TEST_MAX_RESOURCES 16U
#define TEST_MAX_TOKENS    32U
#define TEST_MAX_REPORTS   16U
#define TEST_MAX_CHANGES   16U

struct TestResource {
    uint32_t Id;
    uint32_t Format;
    uint32_t Width;
    uint32_t Height;
    int      Live;
    int      Attached;
    uint32_t SegmentCount;
    uint64_t LastTransferOffset;
    uint32_t LastTransferX;
    uint32_t LastTransferY;
    uint32_t LastTransferW;
    uint32_t LastTransferH;
    uint32_t TransferCount;
    uint32_t FlushCount;
    uint32_t LastFlushY;
    uint32_t LastFlushH;
    uint8_t* Backing;
    uint64_t BackingSize;
    uint8_t* HostPixels;
};

struct TestScanoutState {
    uint32_t ResourceId;
    uint32_t Width;
    uint32_t Height;
    uint32_t SetCalls;
};

struct TestCursorState {
    uint32_t UpdateCalls;
    uint32_t MoveCalls;
    uint32_t ResourceId;
    uint32_t X;
    uint32_t Y;
    uint32_t HotX;
    uint32_t HotY;
};

struct TestTakenReport {
    uint32_t Output;
    uint64_t Sequence;
    uint64_t Time;
};

struct TestOutputChange {
    uint32_t                Output;
    enum DisplayOutputState State;
};

struct TestSimState {
    uint64_t                     ClockNs;
    uint64_t                     OfferedFeatures;
    uint64_t                     NegotiatedFeatures;
    uint32_t                     EventsRead;
    uint32_t                     EventsClearLog;
    uint32_t                     DisplayInfoCalls;
    uint32_t                     EdidCalls;
    uint32_t                     NumScanouts;
    uint32_t                     NumCapsets;
    uint32_t                     DeviceStatus;
    uint32_t                     ResetCalls;
    uint32_t                     WakeCalls;
    VirtioGpuDisplayOne_t        Pmodes[VIRTIO_GPU_MAX_SCANOUTS];
    const uint8_t*               EdidData;
    uint32_t                     EdidSize;
    struct TestResource          Resources[TEST_MAX_RESOURCES];
    struct TestScanoutState      Scanouts[DISPLAY_MAX_OUTPUTS];
    struct TestCursorState       Cursors[DISPLAY_MAX_OUTPUTS];
    struct TestTakenReport       Reports[TEST_MAX_REPORTS];
    uint32_t                     ReportCount;
    struct TestOutputChange      Changes[TEST_MAX_CHANGES];
    uint32_t                     ChangeCount;
    struct DisplayBackend        RegisteredBackend;
    int                          HasRegisteredBackend;
    struct DisplayDeviceInfo     RegisteredInfo;
    uint32_t                     ActiveTokens;
    uint32_t                     ActiveMappings;
    uint32_t                     ActiveBuffers;
    uint32_t                     ActiveShms;
    uint32_t                     BeginUseCount;
    uint32_t                     EndUseCount;
    uint32_t                     SimulateSegments;
    uint32_t                     FailNextCommand;
    uint32_t                     FailNextToken;
    uint32_t                     FailNextRevoke;
    uint32_t                     EventClearedBeforeInfo;
    uint32_t                     ErrorLogs;
    uint32_t                     NoticeLogs;
};

extern struct TestSimState g_sim;

void TestSimReset(void);

#endif //!__VIRTIO_GPU_HOST_STUBS_H__
