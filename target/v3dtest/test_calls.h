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
 * V3D board test: one function for each call to the driver.
 *
 * The calls go through the generated bindings of the graphics contracts
 * (protocols/contracts/graphics.gr, graphics_v3d.gr), on the Gracht client
 * and the transport of the run. On Vali that is the process client and the
 * IPC handle of the driver (v3dtest.c). The host tests in testing/graphics
 * give a client of the host transport instead, and run the driver's own
 * sources behind it.
 *
 * Each call has the same shape: prepare the message context, send the
 * request through the generated function, wait for the reply, read the reply
 * through the generated result function. A failed send, wait or read is a
 * transport failure. It is logged and gives OS_EPROTOCOL or the transport's
 * error. A call that went through returns the status the driver answered.
 * The calls record nothing in the result of the run, the steps do that.
 */

#ifndef __V3D_TEST_CALLS_H__
#define __V3D_TEST_CALLS_H__

#include "test_run.h"

// The version of the V3D extension the program speaks.
#define V3D_TEST_EXTENSION_VERSION 1U

/**
 * @brief get_device: describes device 0 of the driver.
 *
 * @param run The run. Its transport reaches the driver.
 * @param infoOut Receives the description.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallGetDevice(
    _In_  struct V3dTestRun*             run,
    _Out_ struct ctt_graphicsdeviceinfo* infoOut);

// The version of the graphics contract the program speaks. Version 2 adds the
// token of the session handle to the reply of open.
#define V3D_TEST_COMMON_VERSION 2U

/**
 * @brief open: opens a session on the device in run->Device. The session
 * goes to run->Session.
 *
 * @param run The run.
 * @param features The feature bits the session needs.
 * @param tokenOut Receives the token of the session handle in its wire form.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallOpen(
    _InOut_ struct V3dTestRun*      run,
    _In_    uint64_t                features,
    _Out_   struct sys_grant_token* tokenOut);

/**
 * @brief close: closes run->Session, which releases what is left in it. The
 * session handle stays with the run (V3dTestReleaseAll closes it).
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallClose(
    _In_ struct V3dTestRun* run);

/**
 * @brief describe_gpu: reads the identity registers and the service
 * features. The answer goes to run->Gpu.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallDescribeGpu(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief get_resource_limits: the limits of each session of the driver:
 * buffers, job slots and bytes.
 *
 * @param run The run. Its session must be open.
 * @param limitsOut Receives the limits.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallGetResourceLimits(
    _In_  struct V3dTestRun*                 run,
    _Out_ struct ctt_graphicsresourcelimits* limitsOut);

/**
 * @brief get_job_limits: the most accesses and dependencies one job may
 * name.
 *
 * @param run The run. Its session must be open.
 * @param limitsOut Receives the limits.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallGetJobLimits(
    _In_  struct V3dTestRun*            run,
    _Out_ struct ctt_graphicsjoblimits* limitsOut);

/**
 * @brief create_context: creates the context of the run, which goes to
 * run->Context.
 *
 * @param run The run.
 * @param creationId The creation ID, from 1 in each session.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallCreateContext(
    _InOut_ struct V3dTestRun* run,
    _In_    uint64_t           creationId);

/**
 * @brief create_buffer: creates a buffer of zeroed storage.
 *
 * @param run The run.
 * @param creationId The creation ID, from 1 in each session.
 * @param size Size of the buffer in bytes.
 * @param bufferOut Receives the buffer's reference.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallCreateBuffer(
    _In_  struct V3dTestRun*            run,
    _In_  uint64_t                      creationId,
    _In_  uint64_t                      size,
    _Out_ struct ctt_graphicsobjectref* bufferOut);

/**
 * @brief import_buffer: attaches the storage of another process, shared
 * through a grant token, as a buffer of the session (feature bit 5).
 *
 * @param run The run.
 * @param creationId The creation ID, from the sequence of create_buffer.
 * @param token The token, in its wire form.
 * @param bufferOut Receives the buffer's reference.
 * @param sizeOut Receives the size of the buffer, the token length.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallImportBuffer(
    _In_  struct V3dTestRun*            run,
    _In_  uint64_t                      creationId,
    _In_  const struct sys_grant_token* token,
    _Out_ struct ctt_graphicsobjectref* bufferOut,
    _Out_ uint64_t*                     sizeOut);

/**
 * @brief create_mapping: maps a buffer for the GPU.
 *
 * @param run The run.
 * @param creationId The creation ID, from 1 in each session.
 * @param buffer The buffer.
 * @param mappingOut Receives the mapping's reference.
 * @param infoOut Receives the mapping's GPU address.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallCreateMapping(
    _In_  struct V3dTestRun*                  run,
    _In_  uint64_t                            creationId,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _Out_ struct ctt_graphicsobjectref*       mappingOut,
    _Out_ struct ctt_graphicsmappinginfo*     infoOut);

/**
 * @brief export_buffer_view: exports the client view of a buffer. A buffer
 * has one view with one access, see test_views.h.
 *
 * @param run The run.
 * @param buffer The buffer.
 * @param access READ, or READ_WRITE.
 * @param tokenOut Receives the token to attach.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallExportView(
    _In_  struct V3dTestRun*                  run,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _In_  enum ctt_graphicsviewaccess         access,
    _Out_ struct sys_grant_token*             tokenOut);

/**
 * @brief submit_cl: submits a command list job in run->Context. Makes a
 * store barrier first, so what the program wrote is in memory before the GPU
 * can start (see test_calls.c).
 *
 * @param run The run.
 * @param requestId The request ID. A new job needs the next one, a repeated
 *                  ID is a retry.
 * @param commands The job.
 * @param completionOut Receives the job's completion.
 * @return The driver's answer, or a transport error.
 */
__EXTERN oserr_t
V3dCallSubmit(
    _In_  struct V3dTestRun*                       run,
    _In_  uint64_t                                 requestId,
    _In_  const struct ctt_graphicsv3dcommandlist* commands,
    _Out_ struct ctt_graphicsobjectref*            completionOut);

/**
 * @brief wait_jobs: waits until no job of the session with a request ID up
 * to requestId is pending, or the deadline passed. When the answer says the
 * jobs ended, it makes a read barrier before it returns, as V3dCallWait does.
 *
 * @param run The run.
 * @param requestId The highest request ID the wait covers. Not zero, and
 *                  not above the newest accepted request ID.
 * @param deadline The monotonic time in nanoseconds to wait until.
 * @return The driver's answer: OS_EOK when the jobs ended, OS_ETIMEOUT, or
 *         another error, or a transport error.
 */
__EXTERN oserr_t
V3dCallWaitJobs(
    _In_ struct V3dTestRun* run,
    _In_ uint64_t           requestId,
    _In_ uint64_t           deadline);

/**
 * @brief wait_completion: waits until a job ended or the deadline passed.
 * When the answer says the job ended, it makes a read barrier before it
 * returns, so later reads see what the job wrote (see test_calls.c).
 *
 * @param run The run.
 * @param completion The job's completion.
 * @param deadline The monotonic time in nanoseconds to wait until.
 * @param resultOut Receives the result of the job when it ended.
 * @return The driver's answer to the wait (OS_ETIMEOUT when the deadline
 *         passed), or a transport error.
 */
__EXTERN oserr_t
V3dCallWait(
    _In_  struct V3dTestRun*                  run,
    _In_  const struct ctt_graphicsobjectref* completion,
    _In_  uint64_t                            deadline,
    _Out_ oserr_t*                            resultOut);

/**
 * @brief The release operation of a held object: release_context,
 * release_buffer, release_mapping or release_completion, or close for the
 * session.
 *
 * @param run The run.
 * @param object The object.
 * @return The driver's answer, a transport error, or OS_EINVALPARAMS for an
 *         object of an unknown kind.
 */
__EXTERN oserr_t
V3dCallRelease(
    _In_ struct V3dTestRun*          run,
    _In_ const struct V3dTestObject* object);

#endif //!__V3D_TEST_CALLS_H__
