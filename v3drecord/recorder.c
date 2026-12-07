/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D recorder: a device for Mesa's drm-shim (src/drm-shim in Mesa) that
 * stands in for the Linux V3D driver and writes down the one job Mesa sends.
 * It takes the place of Mesa's own V3D shim device
 * (src/broadcom/drm-shim/v3d_noop.c), which answers every request and
 * throws the jobs away. record.py builds it out of tree against the shim
 * core of a native Mesa build and loads it with LD_PRELOAD into the GLES
 * program (triangle_gles.c). See README.md next to this file.
 *
 * What it does differently from v3d_noop.c:
 * - The GPU parameters answer as the Vali graphics service does
 *   (librt/mesa/src/broadcom/vali/v3d_vali_param.c): every SUPPORTS_*
 *   question answers 0, MAX_PERF_COUNTERS answers 0, the reset counters and
 *   unknown parameters fail with EINVAL. The identity registers are those of
 *   the GPU chosen with V3D_RECORD_GPU.
 * - Buffers get GPU addresses from one of two layouts (V3D_RECORD_LAYOUT),
 *   so record.py can tell addresses from other bytes by recording twice.
 * - The texture formatting, compute, CPU and performance counter requests
 *   fail with ENOSYS, as on Vali, and so does GET_BO_OFFSET.
 * - SUBMIT_CL keeps a copy of the job: the submit parameters, and every
 *   buffer the job names with its GPU address, size and bytes. When the
 *   process ends, the copy is written to V3D_RECORD_OUTPUT, but only when
 *   exactly one job was sent. Otherwise nothing is written, an error is
 *   printed, and record.py fails on the missing file.
 *
 * Settings, from the environment:
 *   V3D_RECORD_GPU     42 or 71.
 *   V3D_RECORD_LAYOUT  first or second.
 *   V3D_RECORD_OUTPUT  The file to write. It is removed at the start, so a
 *                      file from an earlier run never stays behind.
 *
 * The recording file, all numbers 32 bit little-endian (the byte order of
 * the host, which record.py checks):
 *   8 bytes  "V3DREC01"
 *   gpu (42 or 71), layout (1 first, 2 second)
 *   bcl_start, bcl_end, rcl_start, rcl_end, qma, qms, qts, flags,
 *   in_sync_bcl, in_sync_rcl, out_sync, perfmon_id, extensions (low and
 *   high half), bo_handle_count
 *   then for each buffer, in the order of creation:
 *     creation index, GPU address, size, then size bytes
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "drm-uapi/v3d_drm.h"
#include "drm-shim/drm_shim.h"

// The first GPU address of the first layout. Each buffer follows the one
// created before it, at the next multiple of the page size.
#define RECORD_FIRST_BASE   0x00100000U
#define RECORD_PAGE_SIZE    0x1000U

// The first layout must stay below this address, so the second layout can
// add RECORD_SECOND_STEP times the creation index plus one to every address
// of it without a carry into the high byte of the step.
#define RECORD_FIRST_LIMIT  0x00F00000U

// In the second layout, buffer i lies RECORD_SECOND_STEP * (i + 1) bytes
// above its place in the first layout. The step changes bits 12 to 15 and
// bits 24 to 31 of every address, by a different amount for each buffer, and
// leaves bits 0 to 11 alone. So every address word differs between the two
// layouts in its second and its fourth byte, never in its first, and the
// difference names the buffer. record.py relies on all three facts.
#define RECORD_SECOND_STEP  0x01001000U

// The difference stays unique and keeps bits 12 to 15 changing for at most
// 15 buffers.
#define RECORD_MAX_BUFFERS  15U

// Jobs the recorder keeps. A run must send exactly one.
#define RECORD_JOBS_WANTED  1U

static const char g_magic[8] = { 'V', '3', 'D', 'R', 'E', 'C', '0', '1' };

/** The layout of GPU addresses for this run. */
enum __Layout {
    __LayoutFirst  = 1,
    __LayoutSecond = 2
};

/**
 * One buffer. Base is the shim core's record and must come first.
 * Index: The creation index, from 0.
 * Address: The GPU address in this run's layout.
 */
struct __Buffer {
    struct shim_bo Base;
    uint32_t       Index;
    uint32_t       Address;
};

/**
 * The identity registers of one GPU, indexed by DRM_V3D_PARAM_V3D_*.
 * Version: 42 or 71, as V3D_RECORD_GPU names it.
 */
struct __Gpu {
    uint32_t Version;
    uint32_t Registers[DRM_V3D_PARAM_V3D_CORE0_IDENT2 + 1];
};

// V3D 7.1: CORE0_IDENT0, CORE0_IDENT1, HUB_IDENT1 and HUB_IDENT3 as the
// Compute Module 5 reported them on 2026-12-07
// (docs/graphics-v3d-module-design.md, section 8.3). Mesa reads only
// CORE0_IDENT0, CORE0_IDENT1 and HUB_IDENT3. The board run did not log the
// other three, so they come from Mesa's v3d_noop.c.
// V3D 4.2: no board has answered yet. All values come from v3d_noop.c, as
// in the register model of the host harness (testing/graphics/v3d_model.c).
static const struct __Gpu g_gpus[] = {
    {
        .Version = 71,
        .Registers = {
            [DRM_V3D_PARAM_V3D_UIFCFG]       = 0x00000045,
            [DRM_V3D_PARAM_V3D_HUB_IDENT1]   = 0x00081117,
            [DRM_V3D_PARAM_V3D_HUB_IDENT2]   = 0x00001900,
            [DRM_V3D_PARAM_V3D_HUB_IDENT3]   = 0x00020a10,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT0] = 0x07443356,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT1] = 0x81001431,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT2] = 0xc0078101,
        }
    },
    {
        .Version = 42,
        .Registers = {
            [DRM_V3D_PARAM_V3D_UIFCFG]       = 0x00000045,
            [DRM_V3D_PARAM_V3D_HUB_IDENT1]   = 0x000e1124,
            [DRM_V3D_PARAM_V3D_HUB_IDENT2]   = 0x00000100,
            [DRM_V3D_PARAM_V3D_HUB_IDENT3]   = 0x00000e00,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT0] = 0x04443356,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT1] = 0x81001422,
            [DRM_V3D_PARAM_V3D_CORE0_IDENT2] = 0x40078121,
        }
    },
};

/**
 * One kept buffer of the job.
 * Index, Address, Size: As the buffer had them at the submit.
 * Bytes: A copy of its contents at the submit.
 */
struct __KeptBuffer {
    uint32_t Index;
    uint32_t Address;
    uint32_t Size;
    uint8_t* Bytes;
};

/**
 * The state of the recorder.
 * Gpu, Layout, Output: The settings.
 * Created: Buffers created so far, which is the next creation index.
 * NextFirstAddress: Where the next buffer goes in the first layout.
 * Jobs: Jobs Mesa sent, of every kind.
 * Submit: The parameters of the first command list job.
 * Kept, KeptCount: Its buffers, in the order of creation.
 */
static struct {
    const struct __Gpu*      Gpu;
    enum __Layout            Layout;
    const char*              Output;
    uint32_t                 Created;
    uint32_t                 NextFirstAddress;
    uint32_t                 Jobs;
    struct drm_v3d_submit_cl Submit;
    struct __KeptBuffer      Kept[RECORD_MAX_BUFFERS];
    uint32_t                 KeptCount;
} g_record = {
    .NextFirstAddress = RECORD_FIRST_BASE
};

static int
__Fail(int error)
{
    errno = error;
    return -1;
}

/** The shim core's record of an open device file. NULL after a message, for a file the core does not know. */
static struct shim_fd*
__LookupFile(int fd)
{
    struct shim_fd* shimFd = drm_shim_fd_lookup(fd);

    if (shimFd == NULL) {
        fprintf(stderr, "v3d-record: file %i is no device file of the shim\n", fd);
    }
    return shimFd;
}

static int
__NotOnVali(int fd, unsigned long request, void* argument)
{
    (void)fd;
    (void)argument;
    fprintf(stderr, "v3d-record: request 0x%lx is not served on Vali, it fails with ENOSYS\n", request);
    return __Fail(ENOSYS);
}

static int
__JobNotOnVali(int fd, unsigned long request, void* argument)
{
    g_record.Jobs++;
    return __NotOnVali(fd, request, argument);
}

static int
__Nothing(int fd, unsigned long request, void* argument)
{
    (void)fd;
    (void)request;
    (void)argument;
    return 0;
}

/**
 * The GPU address of the next buffer in this run's layout. Fails when the
 * first layout would pass RECORD_FIRST_LIMIT or there are too many buffers,
 * because the second layout would then no longer name each buffer apart.
 */
static int
__NextAddress(uint32_t size, uint32_t* addressOut)
{
    uint32_t first = g_record.NextFirstAddress;
    uint32_t pages = (size + RECORD_PAGE_SIZE - 1U) / RECORD_PAGE_SIZE;

    if (g_record.Created >= RECORD_MAX_BUFFERS) {
        fprintf(stderr, "v3d-record: more than %u buffers, the layouts cannot tell them apart\n",
                RECORD_MAX_BUFFERS);
        return __Fail(ENOMEM);
    }
    if (size == 0 || pages > (RECORD_FIRST_LIMIT - first) / RECORD_PAGE_SIZE) {
        fprintf(stderr, "v3d-record: a buffer of %u bytes does not fit below 0x%08x\n", size, RECORD_FIRST_LIMIT);
        return __Fail(ENOMEM);
    }
    g_record.NextFirstAddress = first + pages * RECORD_PAGE_SIZE;
    if (g_record.Layout == __LayoutSecond) {
        *addressOut = first + RECORD_SECOND_STEP * (g_record.Created + 1U);
    } else {
        *addressOut = first;
    }
    return 0;
}

static int
__CreateBuffer(int fd, unsigned long request, void* argument)
{
    struct shim_fd*           shimFd = __LookupFile(fd);
    struct drm_v3d_create_bo* create = argument;
    struct __Buffer*          buffer;
    uint32_t                  address;
    (void)request;

    if (shimFd == NULL) {
        return __Fail(EBADF);
    }
    if (__NextAddress(create->size, &address) != 0) {
        return -1;
    }
    buffer = calloc(1, sizeof(*buffer));
    if (buffer == NULL) {
        fprintf(stderr, "v3d-record: no memory for a buffer record\n");
        return __Fail(ENOMEM);
    }
    if (drm_shim_bo_init(&buffer->Base, create->size) != 0) {
        fprintf(stderr, "v3d-record: the shim has no room for a buffer of %u bytes\n", create->size);
        free(buffer);
        return __Fail(ENOMEM);
    }
    buffer->Index = g_record.Created++;
    buffer->Address = address;

    // The shim core keeps a reference for the handle, so the one of the
    // creation is given back. A handle is never 0.
    create->offset = address;
    create->handle = drm_shim_bo_get_handle(shimFd, &buffer->Base);
    if (create->handle == 0) {
        fprintf(stderr, "v3d-record: the shim gave no handle for buffer %u\n", buffer->Index);
    }
    drm_shim_bo_put(&buffer->Base);
    return create->handle == 0 ? __Fail(ENOMEM) : 0;
}

static int
__MapBuffer(int fd, unsigned long request, void* argument)
{
    struct shim_fd*         shimFd = __LookupFile(fd);
    struct drm_v3d_mmap_bo* map = argument;
    struct shim_bo*         buffer;
    (void)request;

    if (shimFd == NULL) {
        return __Fail(EBADF);
    }
    buffer = drm_shim_bo_lookup(shimFd, map->handle);
    if (buffer == NULL) {
        fprintf(stderr, "v3d-record: MMAP_BO of handle %u, which does not exist\n", map->handle);
        return __Fail(ENOENT);
    }
    map->offset = drm_shim_bo_get_mmap_offset(shimFd, buffer);
    drm_shim_bo_put(buffer);
    return 0;
}

static int
__GetParameter(int fd, unsigned long request, void* argument)
{
    struct drm_v3d_get_param* get = argument;
    (void)fd;
    (void)request;

    switch (get->param) {
        case DRM_V3D_PARAM_V3D_UIFCFG:
        case DRM_V3D_PARAM_V3D_HUB_IDENT1:
        case DRM_V3D_PARAM_V3D_HUB_IDENT2:
        case DRM_V3D_PARAM_V3D_HUB_IDENT3:
        case DRM_V3D_PARAM_V3D_CORE0_IDENT0:
        case DRM_V3D_PARAM_V3D_CORE0_IDENT1:
        case DRM_V3D_PARAM_V3D_CORE0_IDENT2:
            get->value = g_record.Gpu->Registers[get->param];
            return 0;
        case DRM_V3D_PARAM_SUPPORTS_TFU:
        case DRM_V3D_PARAM_SUPPORTS_CSD:
        case DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH:
        case DRM_V3D_PARAM_SUPPORTS_PERFMON:
        case DRM_V3D_PARAM_SUPPORTS_MULTISYNC_EXT:
        case DRM_V3D_PARAM_SUPPORTS_CPU_QUEUE:
        case DRM_V3D_PARAM_SUPPORTS_SUPER_PAGES:
        case DRM_V3D_PARAM_MAX_PERF_COUNTERS:
            get->value = 0;
            return 0;
        default:
            // The reset counters and every unknown parameter.
            return __Fail(EINVAL);
    }
}

/**
 * Copies one buffer of the job: its creation index, address, size and
 * bytes. The bytes live in the shim's memory file at the buffer's offset.
 */
static int
__KeepBuffer(struct shim_fd* shimFd, uint32_t handle, struct __KeptBuffer* keptOut)
{
    struct shim_bo*  shimBuffer = drm_shim_bo_lookup(shimFd, (int)handle);
    struct __Buffer* buffer;
    ssize_t          read;

    if (shimBuffer == NULL) {
        fprintf(stderr, "v3d-record: the job names handle %u, which does not exist\n", handle);
        return __Fail(ENOENT);
    }
    buffer = (struct __Buffer*)shimBuffer;
    keptOut->Index = buffer->Index;
    keptOut->Address = buffer->Address;
    keptOut->Size = shimBuffer->size;
    keptOut->Bytes = malloc(shimBuffer->size);
    if (keptOut->Bytes == NULL) {
        fprintf(stderr, "v3d-record: no memory for a copy of %u bytes\n", shimBuffer->size);
        drm_shim_bo_put(shimBuffer);
        return __Fail(ENOMEM);
    }
    read = pread(shim_device.mem_fd, keptOut->Bytes, shimBuffer->size, (off_t)shimBuffer->mem_addr);
    drm_shim_bo_put(shimBuffer);
    if (read != (ssize_t)keptOut->Size) {
        fprintf(stderr, "v3d-record: reading %u bytes of buffer %u failed: %zd, errno %i\n", keptOut->Size,
                keptOut->Index, read, errno);
        free(keptOut->Bytes);
        keptOut->Bytes = NULL;
        return __Fail(EIO);
    }
    return 0;
}

/** Sorts the kept buffers by creation index, so the file does not depend on Mesa's order of handles. */
static void
__SortKept(void)
{
    struct __KeptBuffer moved;
    uint32_t            i;
    uint32_t            j;

    for (i = 1; i < g_record.KeptCount; i++) {
        moved = g_record.Kept[i];
        for (j = i; j > 0 && g_record.Kept[j - 1].Index > moved.Index; j--) {
            g_record.Kept[j] = g_record.Kept[j - 1];
        }
        g_record.Kept[j] = moved;
    }
}

static int
__SubmitCommandList(int fd, unsigned long request, void* argument)
{
    struct shim_fd*           shimFd = __LookupFile(fd);
    struct drm_v3d_submit_cl* submit = argument;
    const uint32_t*           handles = (const uint32_t*)(uintptr_t)submit->bo_handles;
    uint32_t                  i;
    (void)request;

    if (shimFd == NULL) {
        return __Fail(EBADF);
    }
    g_record.Jobs++;
    if (g_record.Jobs != RECORD_JOBS_WANTED) {
        fprintf(stderr, "v3d-record: job %u was sent, a run must send exactly %u\n", g_record.Jobs,
                RECORD_JOBS_WANTED);
        return 0;
    }
    if (submit->bo_handle_count > RECORD_MAX_BUFFERS) {
        fprintf(stderr, "v3d-record: the job names %u buffers, the recorder keeps at most %u\n",
                submit->bo_handle_count, RECORD_MAX_BUFFERS);
        return __Fail(EINVAL);
    }

    g_record.Submit = *submit;
    for (i = 0; i < submit->bo_handle_count; i++) {
        if (__KeepBuffer(shimFd, handles[i], &g_record.Kept[i]) != 0) {
            return -1;
        }
        g_record.KeptCount++;
    }
    __SortKept();
    return 0;
}

/** Writes count 32 bit words. Returns 0, or -1 after a failed write. */
static int
__WriteWords(FILE* file, const uint32_t* words, size_t count)
{
    if (fwrite(words, sizeof(words[0]), count, file) != count) {
        fprintf(stderr, "v3d-record: writing the recording failed: errno %i\n", errno);
        return -1;
    }
    return 0;
}

static int
__WriteRecording(FILE* file)
{
    const struct drm_v3d_submit_cl* submit = &g_record.Submit;
    uint32_t                        header[2] = { g_record.Gpu->Version, (uint32_t)g_record.Layout };
    uint32_t                        parameters[15] = {
        submit->bcl_start, submit->bcl_end, submit->rcl_start, submit->rcl_end, submit->qma, submit->qms,
        submit->qts, submit->flags, submit->in_sync_bcl, submit->in_sync_rcl, submit->out_sync,
        submit->perfmon_id, (uint32_t)submit->extensions, (uint32_t)(submit->extensions >> 32),
        g_record.KeptCount
    };
    uint32_t                        i;

    if (fwrite(g_magic, 1, sizeof(g_magic), file) != sizeof(g_magic)) {
        fprintf(stderr, "v3d-record: writing the recording failed: errno %i\n", errno);
        return -1;
    }
    if (__WriteWords(file, header, 2) != 0 || __WriteWords(file, parameters, 15) != 0) {
        return -1;
    }
    for (i = 0; i < g_record.KeptCount; i++) {
        const struct __KeptBuffer* kept = &g_record.Kept[i];
        uint32_t                   buffer[3] = { kept->Index, kept->Address, kept->Size };

        if (__WriteWords(file, buffer, 3) != 0) {
            return -1;
        }
        if (fwrite(kept->Bytes, 1, kept->Size, file) != kept->Size) {
            fprintf(stderr, "v3d-record: writing buffer %u failed: errno %i\n", kept->Index, errno);
            return -1;
        }
    }
    return 0;
}

/**
 * Runs when the process ends. Writes the recording when exactly one job was
 * sent and every buffer of it was kept.
 */
__attribute__((destructor)) static void
__Finish(void)
{
    FILE* file;
    int   status;

    if (g_record.Output == NULL) {
        return;
    }
    if (g_record.Jobs != RECORD_JOBS_WANTED || g_record.KeptCount != g_record.Submit.bo_handle_count) {
        fprintf(stderr, "v3d-record: %u jobs were sent, exactly %u is needed. Nothing was written.\n",
                g_record.Jobs, RECORD_JOBS_WANTED);
        return;
    }

    file = fopen(g_record.Output, "wb");
    if (file == NULL) {
        fprintf(stderr, "v3d-record: %s cannot be created: errno %i\n", g_record.Output, errno);
        return;
    }
    status = __WriteRecording(file);
    if (fclose(file) != 0 && status == 0) {
        fprintf(stderr, "v3d-record: closing %s failed: errno %i\n", g_record.Output, errno);
        status = -1;
    }
    if (status != 0 && unlink(g_record.Output) != 0) {
        fprintf(stderr, "v3d-record: removing the partial %s failed: errno %i\n", g_record.Output, errno);
    }
}

static ioctl_fn_t g_ioctls[] = {
    [DRM_V3D_SUBMIT_CL]           = __SubmitCommandList,
    [DRM_V3D_SUBMIT_TFU]          = __JobNotOnVali,
    [DRM_V3D_SUBMIT_CSD]          = __JobNotOnVali,
    [DRM_V3D_SUBMIT_CPU]          = __JobNotOnVali,
    [DRM_V3D_PERFMON_CREATE]      = __NotOnVali,
    [DRM_V3D_PERFMON_DESTROY]     = __NotOnVali,
    [DRM_V3D_PERFMON_GET_VALUES]  = __NotOnVali,
    [DRM_V3D_PERFMON_GET_COUNTER] = __NotOnVali,
    [DRM_V3D_PERFMON_SET_GLOBAL]  = __NotOnVali,
    [DRM_V3D_WAIT_BO]             = __Nothing,
    [DRM_V3D_CREATE_BO]           = __CreateBuffer,
    [DRM_V3D_GET_PARAM]           = __GetParameter,
    [DRM_V3D_GET_BO_OFFSET]       = __NotOnVali,
    [DRM_V3D_MMAP_BO]             = __MapBuffer,
};

/** Reads the settings. A missing or wrong setting stops the process, before Mesa sends anything. */
static void
__ReadSettings(void)
{
    const char* gpu = getenv("V3D_RECORD_GPU");
    const char* layout = getenv("V3D_RECORD_LAYOUT");
    uint32_t    i;

    g_record.Output = getenv("V3D_RECORD_OUTPUT");
    if (gpu == NULL || layout == NULL || g_record.Output == NULL) {
        fprintf(stderr, "v3d-record: set V3D_RECORD_GPU, V3D_RECORD_LAYOUT and V3D_RECORD_OUTPUT\n");
        abort();
    }
    for (i = 0; i < sizeof(g_gpus) / sizeof(g_gpus[0]); i++) {
        if (strtoul(gpu, NULL, 10) == g_gpus[i].Version) {
            g_record.Gpu = &g_gpus[i];
        }
    }
    if (g_record.Gpu == NULL) {
        fprintf(stderr, "v3d-record: V3D_RECORD_GPU=%s, it must be 42 or 71\n", gpu);
        abort();
    }
    if (strcmp(layout, "first") == 0) {
        g_record.Layout = __LayoutFirst;
    } else if (strcmp(layout, "second") == 0) {
        g_record.Layout = __LayoutSecond;
    } else {
        fprintf(stderr, "v3d-record: V3D_RECORD_LAYOUT=%s, it must be first or second\n", layout);
        abort();
    }
    if (unlink(g_record.Output) != 0 && errno != ENOENT) {
        fprintf(stderr, "v3d-record: the old %s cannot be removed: errno %i\n", g_record.Output, errno);
        abort();
    }
}

void
drm_shim_driver_init(void)
{
    __ReadSettings();
    shim_device.driver_ioctls = g_ioctls;
    shim_device.driver_ioctl_count = sizeof(g_ioctls) / sizeof(g_ioctls[0]);

    // The same platform device as v3d_noop.c, so Mesa's loader picks the V3D
    // driver for it.
    drm_shim_platform_device_setup("v3d", "/rdb/v3d", "brcm,2711-v3d");
}
