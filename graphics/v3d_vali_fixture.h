/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_VALI_FIXTURE_H__
#define __GRAPHICS_V3D_VALI_FIXTURE_H__

/**
 * Host fixture for the V3D device layer of Mesa (librt/mesa/src/broadcom/vali).
 *
 * The test process runs the real service core with the test backend, the
 * native SHM storage over the host kernel model, GPU mappings and client
 * views, and listens on a Linux abstract socket. Each device that the layer
 * opens gets its own real connection through a transport this fixture
 * supplies (v3d_vali_device_open_transport).
 *
 * The V3D kinds of the service run a core of the V3D backend kind instead,
 * with the V3D extension attached and the V3D hardware double
 * (v3d_double.h) as its device. Storage, client views and the fixture's
 * clock stay the same. These kinds serve GET_PARAM and SUBMIT_CL. Their jobs
 * are the double's, so the test fill of the test protocol must not be used
 * with them.
 *
 * Everything runs on one thread. When the layer waits for a reply, the
 * fixture's transport runs the server: it handles the requests that arrived,
 * and when the reply is still missing it makes one progress call of the
 * service. Device ticks and the service clock move only then. The clock is
 * the host's monotonic clock, the one the layer reads, so deadlines that the
 * layer computes mean the same to the service.
 *
 * Kernel calls run as the client's security group (its PID, the principal the
 * host transport reports), so the layer attaches view tokens as the client.
 * The fixture switches to the service group while it runs the server.
 */
#include "backend.h"
#include "v3d_double.h"
#include "v3d_model.h"
#include <graphics/v3d_backend.h>
#include <ddk/graphics/protocol.h>
#include <gracht/client.h>
#include <gracht/server.h>
#include <ctt_graphics_v3d_service.h>
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali_private.h>

/** Whether the test device moves forward while a call waits for its reply. */
enum V3DTestDeviceMode {
    V3DTestDeviceStopped,
    V3DTestDeviceRunning
};

/** What the service core of the fixture offers. */
enum V3DTestServiceKind {
    // GPU mappings and client views, everything the layer needs.
    V3DTestServiceFull,
    // A backend without memory callbacks: no GPU mappings (feature bit 1).
    V3DTestServiceNoMappings,
    // Storage without client view callbacks: no client views (feature bit 2).
    V3DTestServiceNoClientViews,
    // Storage without the Import callback: no import_buffer (feature bit 5).
    // The service answers OS_ENOTSUPPORTED to an import and leaves the bit
    // clear in get_device.
    V3DTestServiceNoImport,
    // The V3D backend kind with the V3D extension and the double of a V3D
    // 4.2 (Raspberry Pi 4). Limits: see V3D_TEST_V3D_MAX_BUFFERS.
    V3DTestServiceV3d42,
    // The same with the double of a V3D 7.1 (Raspberry Pi 5).
    V3DTestServiceV3d71,
    // The V3D backend kind with the V3D extension on the real hardware
    // library (graphics-v3d-hardware), which runs on the register model of a
    // V3D 4.2 and the host DMA model. Limits as for V3DTestServiceV3d42.
    V3DTestServiceHardware42
};

/** GPU addresses the fixture's memory callbacks hand to the core. */
enum V3DTestAddressFault {
    V3DTestAddressCorrect,
    // The address of the test allocator moved past 4 GiB.
    V3DTestAddressAbove4GiB,
    // Address 0, which the contract says never names a mapping.
    V3DTestAddressZero
};

/**
 * Wrong answers of the service, written into the reply on its way to the
 * client. The service itself works as it should. These check that the layer
 * refuses answers that break the contract.
 */
enum V3DTestReplyFault {
    V3DTestReplyCorrect,
    // create_mapping reports a length one byte shorter than the buffer.
    V3DTestReplyShortMapping,
    // export_buffer_view reports a size one byte larger than the buffer.
    V3DTestReplyWrongViewSize,
    // export_buffer_view sends a token one byte shorter than the buffer.
    V3DTestReplyShortView,
    // describe_gpu reports a service that cannot run command lists: feature
    // bit 0 is clear.
    V3DTestReplyNoCommandLists,
    // describe_gpu reports every feature bit set, also those the layer does
    // not serve.
    V3DTestReplyAllFeatures,
    // describe_gpu reports no session jobs: feature bit 9 is clear, so the
    // layer sends list jobs.
    V3DTestReplyNoSessionJobs,
    // import_buffer reports a size one page larger than the token.
    V3DTestReplyWrongImportSize,
    // open sends a session token with a version no client knows.
    V3DTestReplyBadSessionToken
};

/**
 * Feature bit 3 of get_device (graphics.gr: client views at any time), as the
 * layer sees it. The service itself is not changed, so this only steers the
 * layer's rule for its views (rules 10 and 11 of v3d_vali_buffer.c).
 */
enum V3DTestViewsBit {
    // The bit as the service reports it: clear for the SHM storage of the
    // test and double kinds, set for the hardware kind's device storage.
    V3DTestViewsBitOfService,
    // get_device reports the bit set.
    V3DTestViewsBitSet,
    // get_device reports the bit clear.
    V3DTestViewsBitClear
};

// Entries of each list that V3DTestSubmitRecord keeps.
#define V3D_TEST_RECORDED_ENTRIES 8U

/**
 * What the layer sent in its graphics_v3d.submit_cl calls, copied by the
 * fixture on the client side, before the call reaches the wire.
 * Sent: Number of submit_cl calls sent, also those the service refused.
 * RequestId, PreviousRequestId: The request IDs of the last two calls.
 * Commands: The command list of the last call. Its arrays point into
 *           Accesses and the two dependency arrays, which hold at most
 *           V3D_TEST_RECORDED_ENTRIES entries each.
 * Completion: The completion of the last reply that had status OS_EOK.
 */
struct V3DTestSubmitRecord {
    uint32_t                          Sent;
    uint64_t                          RequestId;
    uint64_t                          PreviousRequestId;
    struct ctt_graphicsv3dcommandlist Commands;
    struct ctt_graphicsv3daccess      Accesses[V3D_TEST_RECORDED_ENTRIES];
    struct ctt_graphicsobjectref      BinningDependencies[V3D_TEST_RECORDED_ENTRIES];
    struct ctt_graphicsobjectref      RenderingDependencies[V3D_TEST_RECORDED_ENTRIES];
    struct ctt_graphicsobjectref      Completion;
};

/** Lifecycle of one device connection of the fixture. */
enum V3DTestConnectionState {
    V3DTestConnectionNone,
    V3DTestConnectionOpen,
    V3DTestConnectionClosed
};

/**
 * One device opened through the layer.
 * Fd: Device handle from the layer, or -1.
 * Client, Endpoint: The client of the connection and its server side.
 * Session, Context: The layer's service references, read through the
 *                   private surface after the open.
 * LastJobId: Last request ID of a test job on this session.
 * State: Whether the layer has closed the transport.
 */
struct V3DTestDevice {
    int                          Fd;
    gracht_client_t*             Client;
    gracht_conn_t                Endpoint;
    struct ctt_graphicssessionref Session;
    struct ctt_graphicsobjectref Context;
    uint64_t                     LastJobId;
    enum V3DTestConnectionState  State;
};

/**
 * Fixture state and fault controls.
 * Backend: The test backend of the core, for the kinds without V3D.
 * Kind: What the service offers.
 * Gpu, Extension: The double and the V3D extension, for the V3D kinds. The
 *                 test backend of these kinds is Gpu.Test.
 * Model, Dma, Hardware: The register model, the DMA context and the hardware
 *                 library, for V3DTestServiceHardware42. Each progress call
 *                 does what the module does: the interrupt handler's bits,
 *                 core progress and the timer entry point. The model moves
 *                 one tick on each progress call while Mode is
 *                 V3DTestDeviceRunning.
 * Mode: See enum V3DTestDeviceMode.
 * AddressFault, ReplyFault: See the enums. Each stays until the test resets it.
 * ViewsBit: See enum V3DTestViewsBit. It applies to devices opened after it
 *           was set, and stays until the test resets it.
 * SkipReplies, LoseReplies: After SkipReplies more replies, the transport
 *                  drops the next LoseReplies replies and reports a transport
 *                  failure, as if they were lost.
 * IncompleteReplies: The wait of the next IncompleteReplies calls reports
 *                  success while the reply has not arrived.
 * SilentCalls: After SkipReplies more replies, the next SilentCalls calls get
 *                  no answer: the server does not run while the transport
 *                  waits for the reply with Gracht, until the time limit of
 *                  the layer passes. The request stays on the connection, so
 *                  V3DTestServe lets the service answer it too late.
 * SilentWaitNs: When not 0, a silent call waits at most this long, so a test
 *                  need not wait for the layer's whole limit.
 * SilentMessage: The message context of the last silent call.
 * ReplyDeadline: The deadline the layer gave for the last reply.
 * ServiceAheadNs: The service clock runs this far ahead of the layer's clock,
 *                  so a deadline of the layer passes at the next progress
 *                  call and a test need not wait for it. The core takes no
 *                  time that goes back, so it only ever grows for a service.
 * EndJobsAtCall: When not 0, every job ends right before the call with this
 *                  number is sent (1 is the next call).
 * WaitError, WaitErrorAfter: When WaitError is not OS_EOK, every answer to
 *                  wait_jobs and wait_completion carries that status, after
 *                  WaitErrorAfter more answers that are left as they are.
 * MaxCalls: When not 0, the test is stopped once Calls passes this number. It
 *                  ends a layer that asks the same question for ever.
 * PassedState: The transport state that V3DTestOpen passes to the layer.
 * FailPrepares: The next FailPrepares calls fail before they are sent.
 * Calls: Calls the layer sent. ProgressSteps: Progress calls made while a
 *        call waited for its reply.
 * TransportsClosed: Transports the layer has closed.
 * Disconnects: Connections that ended. The service hears nothing of them, as
 *              on the Vali link.
 * SessionsEndedByHandle: Sessions the service still had when the kernel
 *              reported their closed handle.
 * Submits: What the layer sent with submit_cl.
 */
struct V3DTestFixture {
    struct GraphicsTestBackend Backend;
    enum V3DTestServiceKind    Kind;
    struct GraphicsV3dDouble   Gpu;
    struct GraphicsV3d*        Extension;
    struct V3dModel            Model;
    struct DMAContext*         Dma;
    struct GraphicsV3dBackend* Hardware;
    struct GraphicsService*    Service;
    gracht_server_t*           Server;
    int                        Listener;
    char                       Name[80];
    gracht_conn_t              Accepted;
    uint32_t                   Disconnects;
    uint32_t                   SessionsEndedByHandle;
    enum V3DTestDeviceMode     Mode;
    enum V3DTestAddressFault   AddressFault;
    enum V3DTestReplyFault     ReplyFault;
    enum V3DTestViewsBit       ViewsBit;
    uint32_t                   SkipReplies;
    uint32_t                   LoseReplies;
    uint32_t                   FailPrepares;
    uint32_t                   IncompleteReplies;
    uint32_t                   SilentCalls;
    uint64_t                   SilentWaitNs;
    struct gracht_message_context SilentMessage;
    uint64_t                   ReplyDeadline;
    uint64_t                   ServiceAheadNs;
    uint32_t                   EndJobsAtCall;
    oserr_t                    WaitError;
    uint32_t                   WaitErrorAfter;
    uint32_t                   MaxCalls;
    enum v3d_vali_transport_state PassedState;
    uint32_t                   Calls;
    uint32_t                   ProgressSteps;
    uint32_t                   TransportsClosed;
    struct V3DTestSubmitRecord Submits;
};

extern struct V3DTestFixture g_v3dTest;

// Error lines the layer logged (mesa_loge), counted by v3d_vali_log.c, and the
// text of the last one.
extern unsigned int g_v3dValiLogErrors;
extern char         g_v3dValiLastError[256];
// Lines the layer logged at any level. Mesa leaves debug lines out of a build
// without MESA_DEBUG, as this one is, so those are not counted.
extern unsigned int g_v3dValiLogLines;

// The device ID of every service kind (DeviceId of get_device). It differs
// from the device generation and the versions, which are 1.
#define V3D_TEST_DEVICE_ID 0x3d71U

// Test service limits. Two sessions, each with these limits.
#define V3D_TEST_MAX_BUFFERS      4U
#define V3D_TEST_MAX_BUFFER_BYTES 8192U
// The V3D kinds allow more buffers than one job may name, so a test can name
// too many, and fewer jobs than a test can submit.
#define V3D_TEST_V3D_MAX_BUFFERS      6U
#define V3D_TEST_MAX_JOBS             8U
#define V3D_TEST_MAX_JOB_ACCESSES     4U
#define V3D_TEST_MAX_JOB_DEPENDENCIES 2U

/**
 * @brief The test backend of the running service: Backend, or Gpu.Test for
 *        the V3D kinds. Device ticks, live jobs and live mappings are kept there.
 */
struct GraphicsTestBackend*
V3DTestBackend(void);

/**
 * @brief Create the full service, listen and attach the common and test
 * protocols. Kernel calls run as the client group afterwards. Failures abort
 * the test.
 * @param name Part of the socket name, unique per test program.
 */
void
V3DTestStart(
    _In_    const char* name);

/**
 * @brief V3DTestStart with a service that offers less. A test program may
 *        stop the fixture and start it again.
 */
void
V3DTestStartService(
    _In_    const char*             name,
    _In_    enum V3DTestServiceKind kind);

/**
 * @brief V3DTestStartService for a V3D kind whose jobs may wait for fewer
 *        completions than V3D_TEST_MAX_JOB_DEPENDENCIES.
 * @param kind V3DTestServiceV3d42 or V3DTestServiceV3d71.
 * @param maxDependencies MaxJobDependencies of the core.
 */
void
V3DTestStartV3d(
    _In_    const char*             name,
    _In_    enum V3DTestServiceKind kind,
    _In_    uint32_t                maxDependencies);

/** @brief The limits of a V3D kind core when the test names none. */
struct GraphicsResourceLimits
V3DTestV3dLimits(void);

/**
 * @brief V3DTestStartService for a V3D kind with chosen limits.
 * @param kind V3DTestServiceV3d42 or V3DTestServiceV3d71.
 * @param limits Resource limits of each of the two sessions. Read during the
 *               start only.
 */
void
V3DTestStartV3dWithLimits(
    _In_    const char*                          name,
    _In_    enum V3DTestServiceKind              kind,
    _In_    const struct GraphicsResourceLimits* limits);

/**
 * @brief Detach, destroy the service and check that nothing is left alive.
 * Every device must be closed and every job must have ended.
 */
void
V3DTestStop(void);

/**
 * @brief Open a device through the layer over a new connection.
 * On success the session and context references are read into device.
 * @return The layer's result: a device handle, or -1 with errno set.
 */
int
V3DTestOpen(
    _Out_   struct V3DTestDevice* device);

/** @brief Open a device and abort the test on failure. */
void
V3DTestOpenOrAbort(
    _Out_   struct V3DTestDevice* device);

/** @brief Close a device through the layer and check that its transport closed. */
void
V3DTestClose(
    _InOut_ struct V3DTestDevice* device);

/** @brief The host monotonic clock in nanoseconds, the clock the layer reads. */
uint64_t
V3DTestNow(void);

/**
 * @brief Run progress calls of the service with the device running, until
 *        every job has ended. Aborts when that takes too long.
 */
void
V3DTestSettle(void);

/**
 * @brief Let the service handle the requests that wait on its connections.
 *        A call that was given up gets its reply this way, too late.
 */
void
V3DTestServe(void);

/** @brief Reset the counters of the last calls: Calls and ProgressSteps. */
void
V3DTestResetCounts(void);

/**
 * @brief Submit a test fill of a whole layer buffer on the layer's session.
 * The job ends after delay device ticks. Failures abort the test.
 * @param handle Buffer handle from DRM_IOCTL_V3D_CREATE_BO.
 * @return The completion of the job. The test holds it until it hands it to
 *         the layer with v3d_vali_syncobj_set_completion or releases it.
 */
struct ctt_graphicsobjectref
V3DTestFill(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle,
    _In_    uint32_t              size,
    _In_    uint8_t               value,
    _In_    uint32_t              delay);

/**
 * @brief Read a layer buffer through the service's test read.
 * @return The status of the read.
 */
oserr_t
V3DTestRead(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle,
    _In_    uint32_t              length,
    _Out_   uint8_t*              bytesOut);

/**
 * @brief Ask the service about a completion without waiting.
 * @return OS_EINPROGRESS while the job runs, OS_EOK when it has ended, or
 *         OS_ENOENT when the completion was released.
 */
oserr_t
V3DTestPoll(
    _InOut_ struct V3DTestDevice*               device,
    _In_    const struct ctt_graphicsobjectref* completion);

/** @brief Release a completion the test holds. Failures abort the test. */
void
V3DTestReleaseCompletion(
    _InOut_ struct V3DTestDevice*               device,
    _In_    const struct ctt_graphicsobjectref* completion);

/**
 * @brief Create a buffer through DRM_IOCTL_V3D_CREATE_BO. Failures abort the test.
 * @param offsetOut Receives the GPU address. May be NULL.
 * @return The buffer handle.
 */
uint32_t
V3DTestCreateBuffer(
    _In_    int       fd,
    _In_    uint32_t  size,
    _Out_   uint32_t* offsetOut);

/** @brief Close a buffer through DRM_IOCTL_GEM_CLOSE. Failures abort the test. */
void
V3DTestCloseBuffer(
    _In_    int      fd,
    _In_    uint32_t handle);

/**
 * @brief Map a buffer as the driver does: DRM_IOCTL_V3D_MMAP_BO, then
 *        v3d_vali_mmap. Failures abort the test.
 * @return The address of the mapping.
 */
uint8_t*
V3DTestMap(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint32_t size);

/**
 * @brief Create a sync object that names the completion of a test fill of a
 *        layer buffer. Failures abort the test.
 * @param completionOut Receives the completion. May be NULL.
 * @return The sync object handle.
 */
uint32_t
V3DTestJobSyncobj(
    _InOut_ struct V3DTestDevice*         device,
    _In_    uint32_t                      buffer,
    _In_    uint32_t                      size,
    _In_    uint32_t                      delay,
    _Out_   struct ctt_graphicsobjectref* completionOut);

/**
 * @brief Release the GPU mapping and the buffer of a layer buffer in the
 *        service, behind the layer's back. Failures abort the test.
 */
void
V3DTestReleaseBehindLayer(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle);

/** @brief Read the GPU address of a layer buffer through query_mapping. */
uint64_t
V3DTestQueryAddress(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle);

// Sizes and offsets of a scene, see struct V3DTestScene.
#define V3D_TEST_SCENE_LIST_BYTES     4096U
#define V3D_TEST_SCENE_TILE_BYTES     8192U
#define V3D_TEST_SCENE_STATE_BYTES    4096U
#define V3D_TEST_SCENE_TARGET_BYTES   4096U
#define V3D_TEST_SCENE_BINNING_LENGTH 256U
#define V3D_TEST_SCENE_RENDERING      2048U
#define V3D_TEST_SCENE_RENDER_LENGTH  512U

/**
 * The buffers of a typical command list job, made through CREATE_BO in this
 * order:
 * Lists: The binning list at offset 0 and the rendering list at
 *        V3D_TEST_SCENE_RENDERING.
 * TileAllocation, TileState: The tile memory, a whole buffer each.
 * Target: A render target that the lists reach.
 * Handles: The four handles, in the order above. The job names them so.
 * Addresses: The GPU address of each buffer, from CREATE_BO.
 */
struct V3DTestScene {
    uint32_t Lists;
    uint32_t TileAllocation;
    uint32_t TileState;
    uint32_t Target;
    uint32_t Handles[4];
    uint32_t Addresses[4];
};

/** @brief Create the buffers of a scene. Failures abort the test. */
void
V3DTestCreateScene(
    _In_    int                  fd,
    _Out_   struct V3DTestScene* sceneOut);

/** @brief Close the buffers of a scene. Failures abort the test. */
void
V3DTestCloseScene(
    _In_    int                        fd,
    _In_    const struct V3DTestScene* scene);

/**
 * @brief Fill a SUBMIT_CL request for the typical job of a scene, as
 *        v3d_job_submit fills it: both lists, the tile memory, and the four
 *        handles. No input and no output sync object.
 */
void
V3DTestSceneJob(
    _In_    const struct V3DTestScene* scene,
    _Out_   struct drm_v3d_submit_cl*  submitOut);

#endif
