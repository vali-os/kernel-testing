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
 * VirtIO-GPU host tests
 * - Exercises feature negotiation, EDID mode parsing, multi-segment 2D image
 *   lifecycle, scanout/present/dirty-row transfers, hotplug events and cursor
 *   plane commands against the simulated VirtIO-GPU device.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../edid/builder.h"
#include "host_stubs.h"

static void
__WakeNoop(void)
{
    g_sim.WakeCalls++;
}

static oserr_t
__WaitNoop(struct VirtioGpuDevice* device, uint64_t deadlineNs)
{
    (void)device;
    (void)deadlineNs;
    return OS_ETIMEOUT;
}

static void
__InitDevice(struct VirtioGpuDevice* device, BusDevice_t* busDevice)
{
    memset(device, 0, sizeof(*device));
    memset(busDevice, 0, sizeof(*busDevice));
    busDevice->Base.Id = 42U;
    device->DeviceId = 42U;
    device->ReadClock = VirtioGpuReadClock;
    device->WakeWorker = __WakeNoop;
    device->WaitQueue = __WaitNoop;
}

static void
__TestInitModesAndEdid(void)
{
    struct VirtioGpuDevice   device;
    BusDevice_t              busDevice;
    struct DisplayOutputInfo outInfo;
    struct DisplayMode       mode;
    uint32_t                 preferredCount = 0U;

    TestSimReset();
    g_sim.OfferedFeatures |= VIRTIO_GPU_F_VIRGL;
    g_sim.NumCapsets = 2U;
    g_sim.EdidData = g_testHdmiToUsb;
    g_sim.EdidSize = sizeof(g_testHdmiToUsb);
    __InitDevice(&device, &busDevice);

    assert(VirtioGpuHardwareStart(&device, &busDevice) == OS_EOK);
    assert((device.Features & VIRTIO_GPU_F_EDID) != 0ULL);
    assert((device.Features & VIRTIO_GPU_F_VIRGL) == 0ULL);
    assert(g_sim.EdidCalls == 1U);
    assert(g_sim.NoticeLogs >= 2U);

    assert(VirtioGpuServiceStart(&device) == OS_EOK);
    assert(g_sim.RegisteredInfo.Backend == DisplayBackendVirtioGpu);
    assert(g_sim.RegisteredBackend.Ops->SetCursor != NULL);
    assert(g_sim.RegisteredBackend.Ops->MoveCursor != NULL);
    assert(g_sim.RegisteredBackend.Ops->UpdateRows != NULL);

    assert(g_sim.RegisteredBackend.Ops->DescribeOutput(&device, 0U, &outInfo) == OS_EOK);
    assert(outInfo.State == DisplayOutputConnected);
    assert(outInfo.ModeCount > 1U);
    assert(outInfo.ListNumber != 0U);

    assert(g_sim.RegisteredBackend.Ops->DescribeMode(&device, 0U, 0U, &mode) == OS_EOK);
    assert(mode.Width == 1024U && mode.Height == 768U && mode.RefreshRate == 60000U);
    for (uint32_t i = 0; i < outInfo.ModeCount; i++) {
        assert(g_sim.RegisteredBackend.Ops->DescribeMode(&device, 0U, i, &mode) == OS_EOK);
        if ((mode.Flags & DISPLAY_MODE_PREFERRED) != 0U) {
            preferredCount++;
        }
    }
    assert(preferredCount == 1U);

    assert(VirtioGpuServiceStop(&device) == OS_EOK);
    assert(VirtioGpuHardwareStop(&device) == OS_EOK);
    assert(g_sim.ResetCalls == 1U);
    assert(g_sim.ActiveBuffers == 0U && g_sim.ActiveMappings == 0U && g_sim.ActiveShms == 0U);
}

static void
__TestStorageScanoutAndDirtyRows(void)
{
    struct VirtioGpuDevice         device;
    BusDevice_t                    busDevice;
    struct DisplayImageDescription desc = {
        .Format = DisplayFormatXrgb8888,
        .Layout = DisplayLayoutLinear,
        .Width = 64U,
        .Height = 32U,
        .Stride = 68U * 4U,
        .Offset = 0U
    };
    struct DisplayImageStorage     storage;
    struct DisplayImageStorage     badStorage;
    struct VirtioGpuImage*         image;
    struct DisplayScanout          scanout;
    uint32_t*                      pixels;
    uint32_t                       rowPixels = desc.Stride / 4U;

    TestSimReset();
    g_sim.Pmodes[0].Rect.Width = 64U;
    g_sim.Pmodes[0].Rect.Height = 32U;
    g_sim.SimulateSegments = 2U;
    __InitDevice(&device, &busDevice);
    assert(VirtioGpuHardwareStart(&device, &busDevice) == OS_EOK);
    assert(VirtioGpuServiceStart(&device) == OS_EOK);

    // Padded stride must allocate a host resource of width Stride / 4 and keep
    // multi-segment backing entries.
    assert(g_sim.RegisteredBackend.Ops->CreateImage(
        &device, &desc, (uint64_t)desc.Stride * desc.Height, 7U, &storage) == OS_EOK);
    image = storage.Storage;
    assert(image->ResourceWidth == rowPixels);
    assert(g_sim.Resources[0].SegmentCount == 2U);
    assert(g_sim.ActiveTokens == 1U);

    // Rollback check: grant token failure must detach, unref, unmap and free.
    g_sim.FailNextToken = 1U;
    assert(g_sim.RegisteredBackend.Ops->CreateImage(
        &device, &desc, (uint64_t)desc.Stride * desc.Height, 7U, &badStorage) == OS_EOOM);
    assert(g_sim.ActiveTokens == 1U && g_sim.ActiveMappings == 1U && g_sim.ActiveShms == 1U);

    // Paint image pixels and apply scanout.
    pixels = image->ShmHandle.Payload;
    for (uint32_t y = 0; y < desc.Height; y++) {
        for (uint32_t x = 0; x < desc.Width; x++) {
            pixels[y * rowPixels + x] = 0x00110000U | (y << 8) | x;
        }
    }
    scanout.ModeIndex = 0U;
    scanout.Storage = image;
    scanout.Description = &desc;
    assert(g_sim.RegisteredBackend.Ops->Apply(&device, 0U, &scanout, 1U) == OS_EOK);
    assert(g_sim.Scanouts[0].ResourceId == image->ResourceId);
    assert(g_sim.Scanouts[0].SetCalls == 1U);
    assert(g_sim.BeginUseCount == g_sim.EndUseCount);
    assert(((const uint32_t*)g_sim.Resources[0].HostPixels)[5 * rowPixels + 7] == 0x00110507U);

    // Worker reports list taken.
    VirtioGpuServiceStep(&device);
    assert(g_sim.ReportCount == 1U && g_sim.Reports[0].Sequence == 1U);

    // Present same resource again should skip redundant SET_SCANOUT.
    pixels[10 * rowPixels + 3] = 0x00ABCDEFU;
    assert(g_sim.RegisteredBackend.Ops->Present(&device, 0U, &scanout, 2U) == OS_EOK);
    assert(g_sim.Scanouts[0].SetCalls == 1U);
    assert(((const uint32_t*)g_sim.Resources[0].HostPixels)[10 * rowPixels + 3] == 0x00ABCDEFU);
    VirtioGpuServiceStep(&device);
    assert(g_sim.ReportCount == 2U && g_sim.Reports[1].Sequence == 2U);

    // Coalesce two dirty row updates into one partial transfer and flush.
    pixels[2 * rowPixels + 1] = 0x00223344U;
    pixels[4 * rowPixels + 2] = 0x00556677U;
    g_sim.RegisteredBackend.Ops->UpdateRows(&device, 0U, 2U, 1U);
    g_sim.RegisteredBackend.Ops->UpdateRows(&device, 0U, 4U, 1U);
    VirtioGpuServiceStep(&device);
    assert(g_sim.Resources[0].LastTransferY == 2U && g_sim.Resources[0].LastTransferH == 3U);
    assert(g_sim.Resources[0].LastFlushY == 2U && g_sim.Resources[0].LastFlushH == 3U);
    assert(((const uint32_t*)g_sim.Resources[0].HostPixels)[2 * rowPixels + 1] == 0x00223344U);
    assert(((const uint32_t*)g_sim.Resources[0].HostPixels)[4 * rowPixels + 2] == 0x00556677U);

    // Turn output OFF.
    assert(g_sim.RegisteredBackend.Ops->Apply(&device, 0U, NULL, 3U) == OS_EOK);
    assert(g_sim.Scanouts[0].ResourceId == 0U);
    VirtioGpuServiceStep(&device);
    assert(g_sim.ReportCount == 3U && g_sim.Reports[2].Sequence == 3U);

    // Staged destroy retry after failed revoke.
    g_sim.FailNextRevoke = 1U;
    assert(g_sim.RegisteredBackend.Ops->DestroyImage(&device, &storage) == OS_EBUSY);
    assert(g_sim.RegisteredBackend.Ops->DestroyImage(&device, &storage) == OS_EOK);
    assert(g_sim.ActiveTokens == 0U && g_sim.ActiveMappings == 0U && g_sim.ActiveShms == 0U);

    assert(VirtioGpuServiceStop(&device) == OS_EOK);
    assert(VirtioGpuHardwareStop(&device) == OS_EOK);
}

static void
__TestHotplugAndCursor(void)
{
    struct VirtioGpuDevice         device;
    BusDevice_t                    busDevice;
    struct DisplayOutputInfo       before;
    struct DisplayOutputInfo       after;
    struct DisplayImageDescription cursorDesc = {
        .Format = DisplayFormatArgb8888,
        .Layout = DisplayLayoutLinear,
        .Width = DISPLAY_CURSOR_WIDTH,
        .Height = DISPLAY_CURSOR_HEIGHT,
        .Stride = DISPLAY_CURSOR_STRIDE,
        .Offset = 0U
    };
    struct DisplayImageStorage     cursorStorage;
    struct DisplayCursor           cursor;

    TestSimReset();
    __InitDevice(&device, &busDevice);
    assert(VirtioGpuHardwareStart(&device, &busDevice) == OS_EOK);
    assert(VirtioGpuServiceStart(&device) == OS_EOK);
    assert(g_sim.RegisteredBackend.Ops->DescribeOutput(&device, 0U, &before) == OS_EOK);

    // Trigger hotplug event with new resolution; EventsClear must happen before
    // GET_DISPLAY_INFO.
    g_sim.Pmodes[0].Rect.Width = 1280U;
    g_sim.Pmodes[0].Rect.Height = 720U;
    g_sim.EventsRead = VIRTIO_GPU_EVENT_DISPLAY;
    g_sim.EventsClearLog = 0U;
    g_sim.EventClearedBeforeInfo = 0U;
    atomic_store(&device.ConfigEvent, 1);
    VirtioGpuServiceStep(&device);

    assert(g_sim.EventsClearLog == VIRTIO_GPU_EVENT_DISPLAY);
    assert(g_sim.EventClearedBeforeInfo == 1U);
    assert(g_sim.ChangeCount == 1U && g_sim.Changes[0].State == DisplayOutputConnected);
    assert(g_sim.RegisteredBackend.Ops->DescribeOutput(&device, 0U, &after) == OS_EOK);
    assert(after.ListNumber != before.ListNumber);

    // Disconnect output 0.
    g_sim.Pmodes[0].Enabled = 0U;
    g_sim.EventsRead = VIRTIO_GPU_EVENT_DISPLAY;
    atomic_store(&device.ConfigEvent, 1);
    VirtioGpuServiceStep(&device);
    assert(g_sim.ChangeCount == 2U && g_sim.Changes[1].State == DisplayOutputDisconnected);

    // Cursor plane: show, move, and hide.
    assert(g_sim.RegisteredBackend.Ops->CreateImage(
        &device, &cursorDesc, (uint64_t)cursorDesc.Stride * cursorDesc.Height, 7U, &cursorStorage) == OS_EOK);
    cursor.Storage = cursorStorage.Storage;
    cursor.Description = &cursorDesc;
    cursor.X = 10;
    cursor.Y = 20;
    cursor.HotX = 3U;
    cursor.HotY = 4U;

    assert(g_sim.RegisteredBackend.Ops->SetCursor(&device, 0U, &cursor) == OS_EOK);
    assert(g_sim.Cursors[0].UpdateCalls == 1U);
    assert(g_sim.Cursors[0].X == 10U && g_sim.Cursors[0].Y == 20U);
    assert(g_sim.Cursors[0].HotX == 3U && g_sim.Cursors[0].HotY == 4U);

    assert(g_sim.RegisteredBackend.Ops->MoveCursor(&device, 0U, 55, 66) == OS_EOK);
    assert(g_sim.Cursors[0].MoveCalls == 1U);
    assert(g_sim.Cursors[0].X == 55U && g_sim.Cursors[0].Y == 66U);

    assert(g_sim.RegisteredBackend.Ops->SetCursor(&device, 0U, NULL) == OS_EOK);
    assert(g_sim.Cursors[0].UpdateCalls == 2U && g_sim.Cursors[0].ResourceId == 0U);
    assert(g_sim.RegisteredBackend.Ops->MoveCursor(&device, 0U, 1, 2) == OS_EINVALPARAMS);

    assert(g_sim.RegisteredBackend.Ops->DestroyImage(&device, &cursorStorage) == OS_EOK);
    assert(VirtioGpuServiceStop(&device) == OS_EOK);
    assert(VirtioGpuHardwareStop(&device) == OS_EOK);
}

int
main(void)
{
    __TestInitModesAndEdid();
    __TestStorageScanoutAndDirtyRows();
    __TestHotplugAndCursor();
    puts("VirtIO-GPU host tests: init, EDID, storage, scanout, dirty rows, hotplug and cursor passed");
    return 0;
}
