/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Imported buffers of the V3D device layer of Mesa against the real service:
 * v3d_vali_buffer_import_token, GET_BO_OFFSET, the CPU view through the
 * imported token, the render point (v3d_vali_buffer_render_point) and the
 * device ID (v3d_vali_device_id). Rules 12 to 18 of v3d_vali_buffer.c.
 *
 * The sharer is a process of its own security group, as the display module
 * is with share_image. It makes SHM storage, fills it and shares it with a
 * grant token for any receiver. The service attaches the token as the
 * service group, and the layer attaches it again for its CPU view as the
 * client group.
 *
 * With the full service kind:
 * - An import gives a buffer with the token length as size, a GPU address
 *   that GET_BO_OFFSET returns and query_mapping confirms, and the sharer's
 *   bytes, not zeroed. MMAP_BO asks the service nothing and exports no view.
 *   A write through the layer's mapping reaches the sharer's mapping and the
 *   service, and a write of the sharer reaches the layer. A fill job of the
 *   service writes bytes that the sharer reads. Creates before and after the
 *   import share one sequence of creation IDs. GEM_CLOSE lets go of both
 *   attachments and leaves the sharer's storage alone.
 * - One live import per token: a second import on the same device and on a
 *   second device fails with EBUSY, until GEM_CLOSE or the device close of
 *   the first.
 * - Refusals: a token that can be attached only once and a token whose
 *   fields the wire conversion refuses (refused by the layer with one log
 *   line, nothing sent, and the next import works), a good token with no
 *   room for the handle or the size (nothing sent), and from the service
 *   a token that is not whole pages, a read-only token, a token longer than
 *   MaxBufferBytes and a revoked token.
 * - Each step that fails: the service's attach, the GPU bind, a GPU address
 *   past 4 GiB or at 0, a mapping shorter than the buffer and an import size
 *   that is not the token length. Each is given back, and the token can be
 *   imported again. For the CPU view: a revoked token, a failed map and a
 *   token only the service may attach. The buffer stays usable on the GPU.
 * - Lost replies of import_buffer and create_mapping, a call that fails
 *   before it is sent, a wait that reports success too early, and both
 *   replies lost, which leaves the import in the service until the device
 *   closes.
 * - The device ID is the DeviceId of get_device.
 *
 * A service without the Import callback leaves feature bit 5 clear, and the
 * layer refuses the import with EOPNOTSUPP without a call.
 *
 * With the V3D double, in both job forms (session jobs, and list jobs with
 * feature bit 9 hidden), the imported buffer is the render target of the
 * scene job. The list job names its mapping, and the double receives its GPU
 * address. The session job names only the lists and the tile memory, and
 * still counts as a writer of the imported buffer for WAIT_BO. The double
 * touches no bytes, so the pixels are checked with the fill job above. The
 * render point is 0 before a job, the ID of the job after one and after
 * several, stays with the last job that named the buffer, follows a
 * submission whose replies were both lost and one that never reached the
 * service, and stays 0 for a buffer no job named. A buffer closed while a
 * job uses it keeps its token busy until the job has ended.
 */
#include "v3d_vali_fixture.h"
#include "shm_host.h"
#include <drm-uapi/v3d_drm.h>
#include <os/grants.h>
#include <os/memory.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// Security group of the sharer. Far from the client group (the PID) and from
// GRAPHICS_SHM_HOST_SERVICE_GROUP.
#define TEST_SHARER_GROUP 0x4400U
#define TEST_SHARED_BYTE  0x5aU
#define TEST_FILL_BYTE    0x7eU
#define TEST_CREATE_BYTES 1000U
#define TEST_NSEC_PER_MSEC UINT64_C(1000000)
// A timeout long enough for any job of the double to end.
#define TEST_LONG_TIMEOUT  (10000U * TEST_NSEC_PER_MSEC)

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

/** Whether the sharer's token still works. */
enum __TokenState {
    __TokenShared,
    __TokenRevoked
};

/**
 * Storage of the sharer and the token it shares.
 * Handle: The sharer's own attachment, mapped from the start.
 * Size: Size of the storage in bytes.
 * Token: The shared token. Valid while State is Shared.
 */
struct __Share {
    OSHandle_t        Handle;
    size_t            Size;
    GrantToken_t      Token;
    enum __TokenState State;
};

/** Which job form a case runs with. */
enum __Form {
    __FormSession,
    __FormList
};

/** What the service and the kernel model hold. Compared before and after a request. */
struct __Counts {
    uint32_t Buffers;
    uint32_t Mappings;
    uint32_t Exports;
    uint32_t Attachments;
};

static struct __Counts
__CountsNow(void)
{
    struct __Counts counts = {
        .Buffers = g_graphicsShmHost.LiveBuffers,
        .Mappings = V3DTestBackend()->Gpu.LiveMappings,
        .Exports = g_graphicsShmHost.LiveExports,
        .Attachments = g_graphicsShmHost.LiveTokenAttachments
    };
    return counts;
}

static void
__ExpectCounts(
    _In_    struct __Counts expected)
{
    struct __Counts now = __CountsNow();

    assert(now.Buffers == expected.Buffers && now.Mappings == expected.Mappings);
    assert(now.Exports == expected.Exports && now.Attachments == expected.Attachments);
}

static size_t
__Page(void)
{
    return MemoryPageSize();
}

/** Options of a token for the first length bytes of the storage. */
static GrantTokenOptions_t
__Options(
    _In_    enum GrantTokenTargetType target,
    _In_    uuid_t                    receiver,
    _In_    unsigned int              scope,
    _In_    uint32_t                  length)
{
    GrantTokenOptions_t options = { 0 };

    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = target;
    options.TargetGlobalHandleID = receiver;
    options.Scope = (GrantTokenScope_t)scope;
    options.Data.SHM.Offset = 0;
    options.Data.SHM.Length = length;
    return options;
}

/** Share storage of size bytes, filled with value, with a token of the given options. */
static void
__ShareWith(
    _In_    size_t                     size,
    _In_    const GrantTokenOptions_t* options,
    _In_    uint8_t                    value,
    _Out_   struct __Share*            shareOut)
{
    SHM_t  parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = size
    };
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_SHARER_GROUP);

    memset(shareOut, 0, sizeof(*shareOut));
    assert(SHMCreate(&parameters, &shareOut->Handle) == OS_EOK);
    memset(SHMBuffer(&shareOut->Handle), value, size);
    assert(OSGrantTokenCreate(shareOut->Handle.ID, options, &shareOut->Token) == OS_EOK);
    shareOut->Size = size;
    shareOut->State = __TokenShared;
    GraphicsShmHostSwitchGroup(previous);
}

/** Share pages whole pages for reading and writing by any receiver, as share_image does. */
static void
__SharePages(
    _In_    uint32_t        pages,
    _Out_   struct __Share* shareOut)
{
    uint32_t            length = pages * (uint32_t)__Page();
    GrantTokenOptions_t options = __Options(GrantTokenTargetTypeAny, UUID_INVALID,
        GrantTokenScopeRead | GrantTokenScopeWrite, length);

    __ShareWith(length, &options, TEST_SHARED_BYTE, shareOut);
}

/** Revoke the sharer's token, as release_image does. */
static void
__Revoke(
    _InOut_ struct __Share* share)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_SHARER_GROUP);

    assert(OSGrantTokenRevoke(share->Token.ControlHandleID) == OS_EOK);
    share->State = __TokenRevoked;
    GraphicsShmHostSwitchGroup(previous);
}

/** Revoke the token if needed and release the sharer's storage. */
static void
__DropShare(
    _InOut_ struct __Share* share)
{
    uuid_t previous;

    if (share->State == __TokenShared) {
        __Revoke(share);
    }
    previous = GraphicsShmHostSwitchGroup(TEST_SHARER_GROUP);
    assert(SHMRelease(&share->Handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

static int
__Import(
    _In_    int                 fd,
    _In_    const GrantToken_t* token,
    _Out_   uint32_t*           handleOut,
    _Out_   uint32_t*           sizeOut)
{
    return v3d_vali_buffer_import_token(fd, token, handleOut, sizeOut);
}

/** Import a token and abort the test on failure. */
static uint32_t
__ImportOrAbort(
    _In_    int                   fd,
    _In_    const struct __Share* share)
{
    uint32_t handle = 0;
    uint32_t size = 0;

    assert(__Import(fd, &share->Token, &handle, &size) == 0);
    assert(handle != 0 && size == share->Token.Options.Data.SHM.Length);
    return handle;
}

static uint32_t
__Offset(
    _In_    int      fd,
    _In_    uint32_t handle)
{
    struct drm_v3d_get_bo_offset get = { .handle = handle };

    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_BO_OFFSET, &get) == 0);
    return get.offset;
}

static uint64_t
__RenderPoint(
    _In_    int      fd,
    _In_    uint32_t handle)
{
    uint64_t requestId = UINT64_MAX;

    assert(v3d_vali_buffer_render_point(fd, handle, &requestId) == 0);
    return requestId;
}

/** MMAP_BO and v3d_vali_mmap, without aborting. Returns NULL with errno set. */
static uint8_t*
__TryMap(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint32_t size)
{
    struct drm_v3d_mmap_bo map = { .handle = handle };

    if (v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map) != 0) {
        return NULL;
    }
    assert(map.offset == handle);
    return v3d_vali_mmap(fd, map.offset, size);
}

static void
__ExpectBytes(
    _In_    const uint8_t* bytes,
    _In_    size_t         length,
    _In_    uint8_t        value)
{
    size_t i;

    for (i = 0; i < length; i++) {
        assert(bytes[i] == value);
    }
}

/** Import a token, check that it works, and close it again. */
static void
__ExpectImportable(
    _In_    int                   fd,
    _In_    const struct __Share* share)
{
    uint32_t handle = __ImportOrAbort(fd, share);

    assert(__Offset(fd, handle) != 0);
    V3DTestCloseBuffer(fd, handle);
}

/**
 * The usual import: size, GPU address, the sharer's bytes through the
 * layer's mapping, writes in both directions, a fill job, the creation ID
 * sequence, and the release.
 */
static void
__ImportMapWriteRead(
    _In_    struct V3DTestDevice* device)
{
    struct ctt_graphicsobjectref completion;
    struct __Share               share;
    struct __Counts              before;
    uint32_t                     length = 2 * (uint32_t)__Page();
    uint32_t                     created[2];
    uint32_t                     handle = 0;
    uint32_t                     again;
    uint32_t                     size = 0;
    uint32_t                     attaches;
    uint32_t                     exports;
    uint8_t*                     sharer;
    uint8_t*                     view;
    uint8_t                      read[64];
    uint32_t                     i;

    __SharePages(2, &share);
    sharer = SHMBuffer(&share.Handle);

    // A created buffer before and after the import: the import takes its
    // creation ID from the same sequence, so neither create is a replay.
    created[0] = V3DTestCreateBuffer(device->Fd, TEST_CREATE_BYTES, NULL);
    before = __CountsNow();
    attaches = g_graphicsShmHost.AttachCalls;
    V3DTestResetCounts();
    assert(__Import(device->Fd, &share.Token, &handle, &size) == 0);
    assert(handle != 0 && handle != created[0] && size == length);
    // import_buffer and create_mapping.
    assert(g_v3dTest.Calls == 2);
    assert(g_graphicsShmHost.AttachCalls == attaches + 1);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    assert(V3DTestBackend()->Gpu.LiveMappings == before.Mappings + 1);
    created[1] = V3DTestCreateBuffer(device->Fd, TEST_CREATE_BYTES, NULL);

    // GET_BO_OFFSET answers from the layer, with the address of the mapping.
    V3DTestResetCounts();
    assert(__Offset(device->Fd, handle) != 0);
    assert(g_v3dTest.Calls == 0);
    assert(__Offset(device->Fd, handle) == V3DTestQueryAddress(device, handle));
    assert(__Offset(device->Fd, created[1]) == V3DTestQueryAddress(device, created[1]));

    // The CPU view is the token itself. No view is exported, and nothing is
    // asked of the service. The bytes are the sharer's, not zeroes.
    exports = g_graphicsShmHost.ExportCalls;
    V3DTestResetCounts();
    view = __TryMap(device->Fd, handle, length);
    assert(view != NULL && view != sharer);
    assert(g_v3dTest.Calls == 0 && g_graphicsShmHost.ExportCalls == exports);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 2);
    __ExpectBytes(view, length, TEST_SHARED_BYTE);
    assert(__TryMap(device->Fd, handle, 16) == view);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 2);
    assert(v3d_vali_buffer_begin_cpu(device->Fd, handle) == 0);

    // Writes of the layer reach the sharer and the service, and writes of the
    // sharer reach the layer.
    for (i = 0; i < length; i++) {
        view[i] = (uint8_t)(i * 7U);
    }
    for (i = 0; i < length; i++) {
        assert(sharer[i] == (uint8_t)(i * 7U));
    }
    assert(V3DTestRead(device, handle, sizeof(read), read) == OS_EOK);
    for (i = 0; i < sizeof(read); i++) {
        assert(read[i] == (uint8_t)(i * 7U));
    }
    sharer[length - 1] = 0xc3;
    assert(view[length - 1] == 0xc3);

    // A job of the service writes the imported storage. The sharer reads it.
    completion = V3DTestFill(device, handle, length, TEST_FILL_BYTE, 2);
    V3DTestSettle();
    V3DTestReleaseCompletion(device, &completion);
    __ExpectBytes(sharer, length, TEST_FILL_BYTE);
    __ExpectBytes(view, length, TEST_FILL_BYTE);
    // The fill was sent behind the layer, so no job of the layer named it.
    assert(__RenderPoint(device->Fd, handle) == 0);

    // GEM_CLOSE lets go of both attachments and of the mapping. The sharer's
    // storage keeps its bytes.
    V3DTestCloseBuffer(device->Fd, handle);
    V3DTestCloseBuffer(device->Fd, created[1]);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments);
    assert(V3DTestBackend()->Gpu.LiveMappings == before.Mappings);
    __ExpectBytes(sharer, length - 1, TEST_FILL_BYTE);

    // The same token imports again, as a new handle.
    again = __ImportOrAbort(device->Fd, &share);
    assert(again != handle);
    V3DTestCloseBuffer(device->Fd, again);
    V3DTestCloseBuffer(device->Fd, created[0]);
    __DropShare(&share);
}

/**
 * One live import per token in the whole service. The second import fails
 * with EBUSY on the same device and on another one. GEM_CLOSE, and the device
 * close, end the first import.
 */
static void
__SecondImport(
    _In_    struct V3DTestDevice* first)
{
    struct V3DTestDevice second;
    struct __Share       share;
    struct __Counts      before;
    uint32_t             handle;
    uint32_t             other = 0;
    uint32_t             size = 0;

    __SharePages(1, &share);
    V3DTestOpenOrAbort(&second);
    handle = __ImportOrAbort(first->Fd, &share);

    before = __CountsNow();
    V3DTestResetCounts();
    EXPECT_FAILURE(__Import(first->Fd, &share.Token, &other, &size), EBUSY);
    assert(g_v3dTest.Calls == 1);
    EXPECT_FAILURE(__Import(second.Fd, &share.Token, &other, &size), EBUSY);
    assert(other == 0 && size == 0);
    __ExpectCounts(before);

    // GEM_CLOSE ends the first import. The second device then imports.
    V3DTestCloseBuffer(first->Fd, handle);
    other = __ImportOrAbort(second.Fd, &share);
    EXPECT_FAILURE(__Import(first->Fd, &share.Token, &handle, &size), EBUSY);

    // The device close ends the import of the second device.
    assert(other != 0);
    V3DTestClose(&second);
    __ExpectImportable(first->Fd, &share);
    __DropShare(&share);
}

/**
 * Tokens that are refused. The layer refuses a token that can be attached
 * only once and sends nothing. The service refuses the rest. Each leaves
 * nothing behind, and a good token imports afterwards.
 */
static void
__TokenRefusals(
    _In_    struct V3DTestDevice* device)
{
    struct __Share      share;
    struct __Counts     before;
    GrantTokenOptions_t options;
    GrantToken_t        token;
    uint32_t            page = (uint32_t)__Page();
    uint32_t            handle = 0;
    uint32_t            size = 0;
    uint32_t            attaches;
    unsigned int        errors;

    before = __CountsNow();

    // Single use. The service would use it up, and the layer could not map
    // it. The host model makes no single-use tokens, so the flag is set on a
    // copy. The layer refuses it before anything reaches the kernel.
    __SharePages(1, &share);
    token = share.Token;
    token.Options.Flags = GrantTokenFlagsSingleUse;
    V3DTestResetCounts();
    errors = g_v3dValiLogErrors;
    EXPECT_FAILURE(__Import(device->Fd, &token, &handle, &size), EINVAL);
    assert(g_v3dTest.Calls == 0 && g_v3dValiLogErrors == errors + 1);

    // Fields that the conversion to the wire refuses (__GrantTokenFieldsValid
    // in os/convert/grants.h), here a token of another version. Nothing is
    // sent, and one line is logged. The import before skipped a creation ID,
    // which the service allows: the next import of the real token works.
    token = share.Token;
    token.Version = GRANT_TOKEN_VERSION + 1;
    attaches = g_graphicsShmHost.AttachCalls;
    V3DTestResetCounts();
    errors = g_v3dValiLogErrors;
    EXPECT_FAILURE(__Import(device->Fd, &token, &handle, &size), EINVAL);
    assert(g_v3dTest.Calls == 0 && g_v3dValiLogErrors == errors + 1);
    assert(g_graphicsShmHost.AttachCalls == attaches);
    __ExpectImportable(device->Fd, &share);

    // A good token without room for the handle or the size: EINVAL, and
    // nothing is sent.
    V3DTestResetCounts();
    EXPECT_FAILURE(__Import(device->Fd, &share.Token, NULL, &size), EINVAL);
    EXPECT_FAILURE(__Import(device->Fd, &share.Token, &handle, NULL), EINVAL);
    assert(g_v3dTest.Calls == 0);
    __DropShare(&share);

    // Not whole pages.
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, GrantTokenScopeRead | GrantTokenScopeWrite, 100);
    __ShareWith(page, &options, TEST_SHARED_BYTE, &share);
    EXPECT_FAILURE(__Import(device->Fd, &share.Token, &handle, &size), EINVAL);
    __DropShare(&share);

    // Read only.
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, GrantTokenScopeRead, page);
    __ShareWith(page, &options, TEST_SHARED_BYTE, &share);
    EXPECT_FAILURE(__Import(device->Fd, &share.Token, &handle, &size), EACCES);
    __DropShare(&share);

    // Longer than MaxBufferBytes.
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, GrantTokenScopeRead | GrantTokenScopeWrite,
        V3D_TEST_MAX_BUFFER_BYTES + page);
    __ShareWith(V3D_TEST_MAX_BUFFER_BYTES + page, &options, TEST_SHARED_BYTE, &share);
    EXPECT_FAILURE(__Import(device->Fd, &share.Token, &handle, &size), EINVAL);
    __DropShare(&share);

    // Revoked before the import. The kernel refuses the attach: the host
    // model with OS_EINVALPARAMS, the Vali kernel with OS_EINVALPARAMS or
    // OS_ECANCELLED (GrantTokenImport in kernel/handles/grants.c).
    __SharePages(1, &share);
    __Revoke(&share);
    errno = 0;
    assert(__Import(device->Fd, &share.Token, &handle, &size) == -1);
    assert(errno == EINVAL || errno == ECANCELED);
    __DropShare(&share);

    assert(handle == 0 && size == 0);
    __ExpectCounts(before);
    __SharePages(1, &share);
    __ExpectImportable(device->Fd, &share);
    __DropShare(&share);
}

/** Run one import that must fail with error, then check that nothing is left. */
static void
__ExpectImportFails(
    _In_    struct V3DTestDevice* device,
    _In_    const struct __Share* share,
    _In_    int                   error)
{
    struct __Counts before = __CountsNow();
    uint32_t        handle = 0;
    uint32_t        size = 0;

    EXPECT_FAILURE(__Import(device->Fd, &share->Token, &handle, &size), error);
    assert(handle == 0 && size == 0);
    __ExpectCounts(before);
}

/** After the fault is gone: the service let go of the token, so it imports again. */
static void
__ExpectRecovered(
    _In_    struct V3DTestDevice* device,
    _In_    const struct __Share* share)
{
    struct __Counts before = __CountsNow();

    __ExpectImportable(device->Fd, share);
    __ExpectCounts(before);
}

/**
 * Every step of an import that can fail: the service's attach, the GPU bind,
 * a GPU address the V3D cannot use, a mapping shorter than the buffer, and
 * an import size that is not the token length.
 */
static void
__FailingSteps(
    _In_    struct V3DTestDevice* device)
{
    struct __Share share;

    __SharePages(1, &share);

    // The service maps the token after the attach. The map fails once.
    g_graphicsShmHost.FailMap = true;
    __ExpectImportFails(device, &share, ENOMEM);
    assert(!g_graphicsShmHost.FailMap);
    __ExpectRecovered(device, &share);

    g_v3dTest.Backend.Gpu.FailBind = true;
    __ExpectImportFails(device, &share, ENOMEM);
    g_v3dTest.Backend.Gpu.FailBind = false;
    __ExpectRecovered(device, &share);

    g_v3dTest.AddressFault = V3DTestAddressAbove4GiB;
    __ExpectImportFails(device, &share, EOVERFLOW);
    g_v3dTest.AddressFault = V3DTestAddressZero;
    __ExpectImportFails(device, &share, EOVERFLOW);
    g_v3dTest.AddressFault = V3DTestAddressCorrect;
    __ExpectRecovered(device, &share);

    g_v3dTest.ReplyFault = V3DTestReplyShortMapping;
    __ExpectImportFails(device, &share, EOVERFLOW);
    g_v3dTest.ReplyFault = V3DTestReplyWrongImportSize;
    __ExpectImportFails(device, &share, EPROTO);
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;
    __ExpectRecovered(device, &share);
    __DropShare(&share);
}

/**
 * The CPU view of an import fails, while the buffer stays usable on the GPU:
 * the sharer revoked the token, the map fails once, or the token names the
 * service's group, so only the service may attach it.
 */
static void
__ViewFailures(
    _In_    struct V3DTestDevice* device)
{
    struct __Share      share;
    struct __Counts     before;
    GrantTokenOptions_t options;
    uint32_t            page = (uint32_t)__Page();
    uint32_t            handle;
    uint8_t*            view;

    // Revoked after the import: the service keeps its attachment, and the
    // layer cannot attach the token any more.
    __SharePages(1, &share);
    before = __CountsNow();
    handle = __ImportOrAbort(device->Fd, &share);
    __Revoke(&share);
    before.Exports--;
    errno = 0;
    assert(__TryMap(device->Fd, handle, page) == NULL);
    assert(errno == EINVAL || errno == ECANCELED);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    assert(__Offset(device->Fd, handle) != 0);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);
    __DropShare(&share);

    // The map fails once. The attachment is let go of, and the next try works.
    __SharePages(1, &share);
    before = __CountsNow();
    handle = __ImportOrAbort(device->Fd, &share);
    g_graphicsShmHost.FailMap = true;
    errno = 0;
    assert(__TryMap(device->Fd, handle, page) == NULL && errno == ENOMEM);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    view = __TryMap(device->Fd, handle, page);
    assert(view != NULL);
    __ExpectBytes(view, page, TEST_SHARED_BYTE);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);
    __DropShare(&share);

    // A token for the service's group only. The import works, the view not.
    options = __Options(GrantTokenTargetTypeSpecific, GRAPHICS_SHM_HOST_SERVICE_GROUP,
        GrantTokenScopeRead | GrantTokenScopeWrite, page);
    __ShareWith(page, &options, TEST_SHARED_BYTE, &share);
    before = __CountsNow();
    handle = __ImportOrAbort(device->Fd, &share);
    errno = 0;
    assert(__TryMap(device->Fd, handle, page) == NULL && errno == EACCES);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);
    __DropShare(&share);
}

/**
 * Lost replies. A repeated import uses the same creation ID and token, and
 * the service answers with the same buffer without a second attach.
 */
static void
__LostReplies(
    _In_    struct V3DTestDevice* device)
{
    struct __Share  share;
    struct __Counts before;
    uint32_t        attaches;
    uint32_t        binds;
    uint32_t        handle;

    __SharePages(1, &share);
    before = __CountsNow();

    // The reply of import_buffer is lost once.
    attaches = g_graphicsShmHost.AttachCalls;
    V3DTestResetCounts();
    g_v3dTest.LoseReplies = 1;
    handle = __ImportOrAbort(device->Fd, &share);
    assert(g_v3dTest.LoseReplies == 0 && g_v3dTest.Calls == 3);
    assert(g_graphicsShmHost.AttachCalls == attaches + 1);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);

    // The reply of create_mapping is lost once.
    binds = g_v3dTest.Backend.Gpu.BindCalls;
    g_v3dTest.SkipReplies = 1;
    g_v3dTest.LoseReplies = 1;
    handle = __ImportOrAbort(device->Fd, &share);
    assert(g_v3dTest.LoseReplies == 0 && g_v3dTest.Backend.Gpu.BindCalls == binds + 1);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);

    // A call that fails before it is sent, and a wait that reports success
    // before the reply arrived, are sent again.
    g_v3dTest.FailPrepares = 1;
    handle = __ImportOrAbort(device->Fd, &share);
    assert(g_v3dTest.FailPrepares == 0);
    V3DTestCloseBuffer(device->Fd, handle);
    attaches = g_graphicsShmHost.AttachCalls;
    g_v3dTest.IncompleteReplies = 1;
    handle = __ImportOrAbort(device->Fd, &share);
    assert(g_v3dTest.IncompleteReplies == 0 && g_graphicsShmHost.AttachCalls == attaches + 1);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);
    __DropShare(&share);
}

/**
 * Both replies of import_buffer are lost. The import fails with EIO, and the
 * buffer the service made stays in the session until the device closes. The
 * token cannot be imported again until then.
 */
static void
__BothRepliesLost(void)
{
    struct V3DTestDevice device;
    struct V3DTestDevice other;
    struct __Share       share;
    struct __Counts      before;
    uint32_t             handle = 0;
    uint32_t             size = 0;

    V3DTestOpenOrAbort(&device);
    V3DTestOpenOrAbort(&other);
    __SharePages(1, &share);
    before = __CountsNow();
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Import(device.Fd, &share.Token, &handle, &size), EIO);
    assert(handle == 0 && size == 0);
    assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments + 1);
    assert(V3DTestBackend()->Gpu.LiveMappings == before.Mappings);
    EXPECT_FAILURE(__Import(other.Fd, &share.Token, &handle, &size), EBUSY);

    V3DTestClose(&device);
    __ExpectImportable(other.Fd, &share);
    V3DTestClose(&other);
    __DropShare(&share);
}

static void
__DeviceId(
    _In_    struct V3DTestDevice* device)
{
    uint32_t deviceId = 0;

    V3DTestResetCounts();
    assert(v3d_vali_device_id(device->Fd, &deviceId) == 0);
    assert(deviceId == V3D_TEST_DEVICE_ID && g_v3dTest.Calls == 0);
}

/** The full service kind: everything but the jobs of the V3D extension. */
static void
__FullService(void)
{
    struct V3DTestDevice device;

    V3DTestStart("import");
    V3DTestOpenOrAbort(&device);
    __DeviceId(&device);
    // The first import of a session makes its progress record, which stays
    // until the session closes. The later cases count from there on.
    __ImportMapWriteRead(&device);
    __SecondImport(&device);
    __TokenRefusals(&device);
    __FailingSteps(&device);
    __ViewFailures(&device);
    __LostReplies(&device);
    V3DTestClose(&device);
    __BothRepliesLost();
    V3DTestStop();
}

/** A service without the Import callback: feature bit 5 is clear. */
static void
__NoFeatureBit(void)
{
    struct V3DTestDevice device;
    struct __Share       share;
    uint32_t             handle = 0;
    uint32_t             size = 0;

    V3DTestStartService("import-no-bit", V3DTestServiceNoImport);
    V3DTestOpenOrAbort(&device);
    __SharePages(1, &share);
    V3DTestResetCounts();
    EXPECT_FAILURE(__Import(device.Fd, &share.Token, &handle, &size), EOPNOTSUPP);
    assert(g_v3dTest.Calls == 0 && g_graphicsShmHost.AttachCalls == 0);
    assert(handle == 0 && size == 0);
    __DropShare(&share);
    V3DTestClose(&device);
    V3DTestStop();
}

static int
__Submit(
    _In_    int                       fd,
    _InOut_ struct drm_v3d_submit_cl* submit)
{
    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, submit);
}

static int
__Wait(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint64_t timeout)
{
    struct drm_v3d_wait_bo wait = { .handle = handle, .timeout_ns = timeout };

    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait);
}

static bool
__SameReference(
    _In_    const struct ctt_graphicsobjectref* left,
    _In_    const struct ctt_graphicsobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation && left->Type == right->Type;
}

/** The first job renders into the imported target. Check what the service and the double got. */
static void
__RenderIntoImport(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene,
    _In_    enum __Form                form)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble*         gpu = &g_v3dTest.Gpu;
    struct ctt_graphicsobjectref      buffer;
    struct ctt_graphicsobjectref      mapping;
    struct drm_v3d_submit_cl          submit;

    V3DTestSceneJob(scene, &submit);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(__RenderPoint(device->Fd, scene->Target) == sent->RequestId);
    assert(__RenderPoint(device->Fd, scene->Lists) == sent->RequestId);
    if (form == __FormList) {
        assert(v3d_vali_buffer_references(device->Fd, scene->Target, &buffer, &mapping) == 0);
        assert(sent->Commands.Flags == 0 && sent->Commands.Accesses_count == 4);
        assert(__SameReference(&sent->Accesses[3].Mapping, &mapping));
        assert(gpu->Test.Execution.PreparedCount == 4);
        assert(gpu->Test.Execution.Prepared[3].GpuAddress == scene->Addresses[3]);
    } else {
        assert(sent->Commands.Flags == 1 && sent->Commands.Accesses_count == 0);
        assert(gpu->Test.Execution.PreparedCount == 3);
    }

    // The job counts as a writer of the imported buffer in both forms, so
    // WAIT_BO waits for it.
    EXPECT_FAILURE(__Wait(device->Fd, scene->Target, 0), ETIME);
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(__Wait(device->Fd, scene->Target, TEST_LONG_TIMEOUT) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
}

/**
 * The render point over several jobs: it stays with the newest job that
 * named the buffer, and follows submissions that failed in the transport.
 */
static void
__RenderPoints(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene,
    _In_    uint32_t                   unnamed)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct drm_v3d_submit_cl          submit;
    uint64_t                          targetJob;

    // A job that names only the lists and the tile memory.
    V3DTestSceneJob(scene, &submit);
    submit.bo_handle_count = 3;
    targetJob = __RenderPoint(device->Fd, scene->Target);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->RequestId == targetJob + 1);
    assert(__RenderPoint(device->Fd, scene->Lists) == sent->RequestId);
    assert(__RenderPoint(device->Fd, scene->Target) == targetJob);

    // The whole scene again, twice.
    V3DTestSceneJob(scene, &submit);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(__RenderPoint(device->Fd, scene->Target) == sent->RequestId);
    assert(sent->RequestId == targetJob + 3);
    V3DTestSettle();

    // Both replies lost: the service accepted the job, and the point names it.
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EIO);
    assert(__RenderPoint(device->Fd, scene->Target) == sent->RequestId);
    assert(sent->RequestId == targetJob + 4);

    // Never sent: the point names the ID anyway, as the layer cannot tell.
    g_v3dTest.FailPrepares = 2;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EIO);
    assert(__RenderPoint(device->Fd, scene->Target) == targetJob + 5);
    V3DTestSettle();

    // A buffer that no job named.
    assert(__RenderPoint(device->Fd, unnamed) == 0);
}

/**
 * A buffer closed while a job uses it: the job keeps the storage, so the
 * token stays busy until the job has ended.
 */
static void
__CloseWhileJobRuns(
    _In_    struct V3DTestDevice* device,
    _InOut_ struct V3DTestScene*  scene,
    _In_    struct __Share*       share)
{
    struct drm_v3d_submit_cl submit;
    uint32_t                 handle = 0;
    uint32_t                 size = 0;

    V3DTestSceneJob(scene, &submit);
    assert(__Submit(device->Fd, &submit) == 0);
    V3DTestCloseBuffer(device->Fd, scene->Target);
    EXPECT_FAILURE(__Import(device->Fd, &share->Token, &handle, &size), EBUSY);
    V3DTestSettle();
    scene->Target = __ImportOrAbort(device->Fd, share);
    scene->Handles[3] = scene->Target;
    scene->Addresses[3] = __Offset(device->Fd, scene->Target);
}

/** Jobs that render into an imported buffer, in one job form. */
static void
__Jobs(
    _In_    enum __Form form)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    struct __Share       share;
    uint32_t             unnamed;

    V3DTestStartService(form == __FormSession ? "import-session" : "import-list", V3DTestServiceV3d42);
    if (form == __FormList) {
        g_v3dTest.ReplyFault = V3DTestReplyNoSessionJobs;
    }
    V3DTestOpenOrAbort(&device);
    __DeviceId(&device);

    // The scene's render target is an imported page.
    V3DTestCreateScene(device.Fd, &scene);
    V3DTestCloseBuffer(device.Fd, scene.Target);
    __SharePages(1, &share);
    scene.Target = __ImportOrAbort(device.Fd, &share);
    scene.Handles[3] = scene.Target;
    scene.Addresses[3] = __Offset(device.Fd, scene.Target);
    unnamed = V3DTestCreateBuffer(device.Fd, (uint32_t)__Page(), NULL);
    assert(__RenderPoint(device.Fd, scene.Target) == 0);
    assert(__RenderPoint(device.Fd, scene.Lists) == 0);

    __RenderIntoImport(&device, &scene, form);
    __RenderPoints(&device, &scene, unnamed);
    __CloseWhileJobRuns(&device, &scene, &share);
    assert(__RenderPoint(device.Fd, scene.Target) == 0);

    V3DTestSettle();
    V3DTestCloseBuffer(device.Fd, unnamed);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    V3DTestSettle();
    __DropShare(&share);
    V3DTestStop();
}

int
main(void)
{
    __FullService();
    __NoFeatureBit();
    __Jobs(__FormSession);
    __Jobs(__FormList);
    puts("v3d vali import: import of a shared token, GET_BO_OFFSET, the CPU view through the token, one import "
         "per token, refused tokens, failing steps, lost replies, the device ID, and jobs and render points "
         "in both job forms passed");
    return 0;
}
