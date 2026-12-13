/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The cache tests of the V3D board test (testing/target/v3dtest): the view
 * cache test (view_cache.c) and the two stale data tests (stale.c), against
 * the real driver on the host. The tests' steps and the shared test_run.c,
 * test_calls.c, test_views.c and clear.c run unchanged, as a client of the
 * V3D module's graphics service over the host transport, on the register
 * model (see v3d_program_fixture.h). Their memory calls come from
 * memory_host.c, which answers memory queries from the SHM model.
 *
 * The host has no cache to evict, so a stale line is put in by hand: the DMA
 * model can write lines of 0xA5 into new device storage (StaleLines), as
 * storage would hold whose handover left dirty lines, and the GPU stand-in
 * can leave bytes of the target unwritten.
 *
 * Cases:
 * - View cache: uncached device storage gives "uncached" for both views and
 *   a PASS, and cached storage, as a coherent device gets, "cached" and a
 *   PASS too. A view whose last page reports the other policy, a memory
 *   query that fails, and ordinary memory that reads as uncached each fail
 *   at view-cache.
 * - Handover: eight buffers of 1 MiB that read zero give a PASS, with
 *   uncached and with cached storage, and the memory of the test is given
 *   back. Three stale lines in the first buffer fail at compare with 192
 *   wrong bytes in three whole lines, the first at offset 0 of buffer 0 with
 *   0xa5. A fill memory that cannot be set aside fails at fill before any
 *   buffer is made.
 * - GPU write: a target the GPU cleared gives a PASS. A line of 64 zero
 *   bytes fails at compare with one whole line. Four wrong bytes fail with
 *   one line that is only partly wrong. A target the GPU left alone fails
 *   with all 256 lines wrong.
 * Every case ends with nothing of the program left in the driver, and no
 * memory of the program's own left set aside.
 */
#include "v3d_program_fixture.h"
#include "shm_host.h"
#include <stale.h>
#include <view_cache.h>
#include <os/memory.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The wait of the cases. The clear job ends after a few worker steps.
#define TEST_WAIT_NS (UINT64_C(5) * 1000000000U)

/** What the GPU stand-in writes into the target of the GPU write test. */
enum __GpuWrites {
    __GpuWritesNothing,
    __GpuWritesClearColor,
    __GpuWritesZeroLine,
    __GpuWritesFourWrongBytes
};

/**
 * The test.
 * ViewCache, Handover, GpuWrite: The program's runs.
 * Gpu: What the GPU stand-in writes.
 * RenderStarts: Render starts the stand-in has seen.
 */
static struct {
    struct V3dViewCache     ViewCache;
    struct V3dStaleHandover Handover;
    struct V3dStaleGpuWrite GpuWrite;
    enum __GpuWrites        Gpu;
    uint32_t                RenderStarts;
} g_test;

/** Writes one byte of the target through the GPU's page table. */
static void
__GpuWriteByte(
    _In_ uint32_t offset,
    _In_ uint8_t  value)
{
    uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, g_test.GpuWrite.Clear.TargetAddress + offset);

    assert(byte != NULL);
    *byte = value;
}

/** Called after every worker step. On a new render start it writes the target as chosen. */
static void
__GpuStandIn(void)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    uint32_t               offset;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    g_test.RenderStarts = model->Render.Starts;
    if (g_test.Gpu == __GpuWritesNothing) {
        return;
    }
    for (offset = 0; offset < V3D_CLEAR_TARGET_BYTES; offset++) {
        __GpuWriteByte(offset, (uint8_t)(V3D_CLEAR_COLOR >> (8U * (offset % 4U))));
    }
    // A dirty line of zeros, written back over the pixels after the GPU.
    if (g_test.Gpu == __GpuWritesZeroLine) {
        for (offset = 0; offset < V3D_STALE_LINE_BYTES; offset++) {
            __GpuWriteByte(128U + offset, 0);
        }
    }
    // One wrong pixel, which no cache line would write.
    if (g_test.Gpu == __GpuWritesFourWrongBytes) {
        for (offset = 0; offset < 4U; offset++) {
            __GpuWriteByte(4096U + offset, 0x11);
        }
    }
}

/** Bring the module up and connect the program's client. */
static void
__Start(
    _In_ enum V3dModelGpu             gpu,
    _In_ enum GraphicsShmHostCpuCache cache)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, NULL };

    V3dProgramStart(gpu, &hooks);
    // The module opened its DMA context, which set the model's policy to
    // uncached. A case may ask for the policy of a coherent device.
    g_graphicsDmaHost.DeviceCache = cache;
    g_test.Gpu = __GpuWritesNothing;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
}

/** Checks that nothing is left in the driver and no memory of the program is set aside. */
static void
__Finish(
    _In_ const struct V3dTestRun* run)
{
    V3dProgramExpectNothingLeft(run);
    assert(g_graphicsShmHost.LiveMemory == 0);
    g_graphicsShmHost.FailMemoryAllocate = false;
    g_graphicsShmHost.FailMemoryQuery = false;
    g_graphicsShmHost.FlipLastPage = false;
    g_graphicsShmHost.UncachedOrdinary = false;
    V3dProgramFinish();
}

static void
__RunViewCache(
    _In_ const struct V3dTestTransport* transport)
{
    V3dViewCacheRun(&g_test.ViewCache, transport, TEST_WAIT_NS);
}

static void
__RunHandover(
    _In_ const struct V3dTestTransport* transport)
{
    V3dStaleHandoverRun(&g_test.Handover, transport, TEST_WAIT_NS);
}

static void
__RunGpuWrite(
    _In_ const struct V3dTestTransport* transport)
{
    V3dStaleGpuWriteRun(&g_test.GpuWrite, transport, TEST_WAIT_NS);
}

/////////////////////////////////////////////////////////////////////////////
// The view cache test.

/** Both views report the policy of the storage, and the test passes. */
static void
__ViewCachePasses(
    _In_ enum GraphicsShmHostCpuCache cache)
{
    enum V3dViewCachePolicy expected = cache == GraphicsShmHostCpuCacheUncached ?
        V3dViewCacheUncached : V3dViewCacheCached;

    __Start(V3dModelV42, cache);
    V3dProgramRun(__RunViewCache);
    V3dProgramExpectSummary(&g_test.ViewCache.Run.Result, "v3d-view-cache: PASS");
    assert(g_test.ViewCache.Ordinary == V3dViewCacheCached);
    assert(g_test.ViewCache.Views[V3dViewCacheReadWrite] == expected);
    assert(g_test.ViewCache.Views[V3dViewCacheReadOnly] == expected);
    assert(g_test.ViewCache.Pages[V3dViewCacheReadWrite] == V3D_VIEW_CACHE_BUFFER_BYTES / MemoryPageSize());
    assert(g_test.ViewCache.Pages[V3dViewCacheReadOnly] == V3D_VIEW_CACHE_BUFFER_BYTES / MemoryPageSize());
    // A read and write view of the first buffer, then a read only view of
    // the second.
    assert(g_v3dProgram.ViewCount == 2);
    assert(g_v3dProgram.Views[0].Access == CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    assert(V3dProgramSameObject(&g_v3dProgram.Views[0].Buffer, &g_test.ViewCache.Buffers[0]));
    assert(g_v3dProgram.Views[1].Access == CTT_GRAPHICSVIEWACCESS_READ);
    assert(V3dProgramSameObject(&g_v3dProgram.Views[1].Buffer, &g_test.ViewCache.Buffers[1]));
    __Finish(&g_test.ViewCache.Run);
}

/** The last page of each view reports the other policy: the views are mixed. */
static void
__ViewCacheMixed(void)
{
    __Start(V3dModelV71, GraphicsShmHostCpuCacheUncached);
    g_graphicsShmHost.FlipLastPage = true;
    V3dProgramRun(__RunViewCache);
    V3dProgramExpectFailure(&g_test.ViewCache.Run.Result, V3dTestStepViewCache, OS_EOK);
    V3dProgramExpectSummary(&g_test.ViewCache.Run.Result, "v3d-view-cache: FAIL at view-cache: the pages of "
                            "one view differ, but all storage of the driver has one policy");
    assert(g_test.ViewCache.Views[V3dViewCacheReadWrite] == V3dViewCacheMixed);
    assert(g_test.ViewCache.FirstOther[V3dViewCacheReadWrite] == V3D_VIEW_CACHE_BUFFER_BYTES / MemoryPageSize() - 1U);
    __Finish(&g_test.ViewCache.Run);
}

/** The memory query fails: the check of ordinary memory fails first, and no view is opened. */
static void
__ViewCacheQueryFails(void)
{
    __Start(V3dModelV42, GraphicsShmHostCpuCacheUncached);
    g_graphicsShmHost.FailMemoryQuery = true;
    V3dProgramRun(__RunViewCache);
    V3dProgramExpectFailure(&g_test.ViewCache.Run.Result, V3dTestStepViewCache, OS_EINVALPARAMS);
    assert(g_v3dProgram.ViewCount == 0);
    __Finish(&g_test.ViewCache.Run);
}

/** Ordinary memory reads as uncached: the query cannot be trusted. */
static void
__ViewCacheOrdinaryUncached(void)
{
    __Start(V3dModelV42, GraphicsShmHostCpuCacheUncached);
    g_graphicsShmHost.UncachedOrdinary = true;
    V3dProgramRun(__RunViewCache);
    V3dProgramExpectFailure(&g_test.ViewCache.Run.Result, V3dTestStepViewCache, OS_EOK);
    V3dProgramExpectSummary(&g_test.ViewCache.Run.Result, "v3d-view-cache: FAIL at view-cache: the program's "
                            "own ordinary memory reads as uncached, so the memory query cannot be trusted");
    assert(g_v3dProgram.ViewCount == 0);
    __Finish(&g_test.ViewCache.Run);
}

/////////////////////////////////////////////////////////////////////////////
// The handover test.

/** Buffers that read zero pass, with either policy. */
static void
__HandoverPasses(
    _In_ enum GraphicsShmHostCpuCache cache)
{
    uint32_t i;

    __Start(V3dModelV42, cache);
    V3dProgramRun(__RunHandover);
    V3dProgramExpectSummary(&g_test.Handover.Run.Result, "v3d-stale-handover: PASS");
    assert(g_graphicsDmaHost.CreateStorageCalls == V3D_STALE_BUFFERS);
    assert(g_test.Handover.Scan.Bytes == (uint64_t)V3D_STALE_FILL_BYTES);
    assert(g_test.Handover.Scan.WrongBytes == 0);
    assert(g_test.Handover.Eviction.Bytes == NULL);
    // One read only view of each buffer, in the order of creation.
    assert(g_v3dProgram.ViewCount == V3D_STALE_BUFFERS);
    for (i = 0; i < V3D_STALE_BUFFERS; i++) {
        assert(g_v3dProgram.Views[i].Access == CTT_GRAPHICSVIEWACCESS_READ);
        assert(V3dProgramSameObject(&g_v3dProgram.Views[i].Buffer, &g_test.Handover.Buffers[i]));
    }
    __Finish(&g_test.Handover.Run);
}

/** Three stale lines in the first buffer fail the test with the right numbers. */
static void
__HandoverStaleLines(void)
{
    const struct V3dStaleScan* scan = &g_test.Handover.Scan;

    __Start(V3dModelV71, GraphicsShmHostCpuCacheUncached);
    g_graphicsDmaHost.StaleLines = 3;
    V3dProgramRun(__RunHandover);
    V3dProgramExpectFailure(&g_test.Handover.Run.Result, V3dTestStepCompare, OS_EOK);
    V3dProgramExpectSummary(&g_test.Handover.Run.Result, "v3d-stale-handover: FAIL at compare: 192 of 8388608 "
                            "bytes do not hold zero. Lines of 64 bytes with a wrong byte: 3, wrong in all 64: 3, "
                            "first wrong byte 0xa5");
    assert(scan->WrongBytes == 3U * V3D_STALE_LINE_BYTES && scan->WrongLines == 3 && scan->WholeLines == 3);
    assert(scan->OffsetCount == V3D_STALE_MAX_OFFSETS);
    assert(scan->Buffers[0] == 0 && scan->Offsets[0] == 0 && scan->Offsets[3] == 3);
    assert(scan->FirstValue == GRAPHICS_DMA_HOST_STALE_BYTE);
    __Finish(&g_test.Handover.Run);
}

/** The fill memory cannot be set aside: the test stops at fill and makes no buffer. */
static void
__HandoverFillFails(void)
{
    __Start(V3dModelV42, GraphicsShmHostCpuCacheUncached);
    g_graphicsShmHost.FailMemoryAllocate = true;
    V3dProgramRun(__RunHandover);
    V3dProgramExpectFailure(&g_test.Handover.Run.Result, V3dTestStepFill, OS_EOOM);
    assert(g_graphicsDmaHost.CreateStorageCalls == 0);
    __Finish(&g_test.Handover.Run);
}

/////////////////////////////////////////////////////////////////////////////
// The GPU write test.

/** Runs the GPU write test with what the stand-in writes. */
static void
__RunGpuWriteCase(
    _In_ enum V3dModelGpu gpu,
    _In_ enum __GpuWrites writes)
{
    __Start(gpu, GraphicsShmHostCpuCacheUncached);
    g_test.Gpu = writes;
    V3dProgramRun(__RunGpuWrite);
    // One clear job, and one read only view of the target after it.
    assert(g_v3dProgram.Submits == 1);
    assert(g_v3dProgram.Views[g_v3dProgram.ViewCount - 1U].Access == CTT_GRAPHICSVIEWACCESS_READ);
    assert(V3dProgramSameObject(&g_v3dProgram.Views[g_v3dProgram.ViewCount - 1U].Buffer,
                                &g_test.GpuWrite.Clear.Target));
}

static void
__GpuWritePasses(
    _In_ enum V3dModelGpu gpu)
{
    __RunGpuWriteCase(gpu, __GpuWritesClearColor);
    V3dProgramExpectSummary(&g_test.GpuWrite.Clear.Run.Result, "v3d-stale-gpu-write: PASS");
    assert(g_test.GpuWrite.Scan.Bytes == V3D_CLEAR_TARGET_BYTES);
    __Finish(&g_test.GpuWrite.Clear.Run);
}

static void
__GpuWriteZeroLine(void)
{
    const struct V3dStaleScan* scan = &g_test.GpuWrite.Scan;

    __RunGpuWriteCase(V3dModelV42, __GpuWritesZeroLine);
    V3dProgramExpectFailure(&g_test.GpuWrite.Clear.Run.Result, V3dTestStepCompare, OS_EOK);
    V3dProgramExpectSummary(&g_test.GpuWrite.Clear.Run.Result, "v3d-stale-gpu-write: FAIL at compare: 64 of "
                            "16384 bytes do not hold the clear colour 0x8040c020. Lines of 64 bytes with a wrong "
                            "byte: 1, wrong in all 64: 1, first wrong byte 0x00");
    assert(scan->WholeLines == 1 && scan->Offsets[0] == 128U);
    __Finish(&g_test.GpuWrite.Clear.Run);
}

static void
__GpuWriteFourWrongBytes(void)
{
    const struct V3dStaleScan* scan = &g_test.GpuWrite.Scan;

    __RunGpuWriteCase(V3dModelV71, __GpuWritesFourWrongBytes);
    V3dProgramExpectFailure(&g_test.GpuWrite.Clear.Run.Result, V3dTestStepCompare, OS_EOK);
    assert(scan->WrongBytes == 4 && scan->WrongLines == 1 && scan->WholeLines == 0);
    assert(scan->Offsets[0] == 4096U && scan->FirstValue == 0x11);
    __Finish(&g_test.GpuWrite.Clear.Run);
}

static void
__GpuWriteNothing(void)
{
    const struct V3dStaleScan* scan = &g_test.GpuWrite.Scan;

    __RunGpuWriteCase(V3dModelV42, __GpuWritesNothing);
    V3dProgramExpectFailure(&g_test.GpuWrite.Clear.Run.Result, V3dTestStepCompare, OS_EOK);
    assert(scan->WrongBytes == V3D_CLEAR_TARGET_BYTES);
    assert(scan->WholeLines == V3D_CLEAR_TARGET_BYTES / V3D_STALE_LINE_BYTES);
    __Finish(&g_test.GpuWrite.Clear.Run);
}

int
main(void)
{
    __ViewCachePasses(GraphicsShmHostCpuCacheUncached);
    __ViewCachePasses(GraphicsShmHostCpuCacheCached);
    __ViewCacheMixed();
    __ViewCacheQueryFails();
    __ViewCacheOrdinaryUncached();
    __HandoverPasses(GraphicsShmHostCpuCacheUncached);
    __HandoverPasses(GraphicsShmHostCpuCacheCached);
    __HandoverStaleLines();
    __HandoverFillFails();
    __GpuWritePasses(V3dModelV42);
    __GpuWritePasses(V3dModelV71);
    __GpuWriteZeroLine();
    __GpuWriteFourWrongBytes();
    __GpuWriteNothing();
    puts("graphics v3d cache: the view cache test reports the policy of the storage and fails on mixed pages, a "
         "failed query and uncached ordinary memory; the handover test passes on zeroed buffers and reports stale "
         "lines; the GPU write test passes on a cleared target and reports whole and partly wrong lines");
    return 0;
}
