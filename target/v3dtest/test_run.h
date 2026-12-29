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
 * V3D board test: what every test of the program shares.
 *
 * A test is one run against the V3D driver: it opens a session, creates
 * objects, sends jobs and checks what the GPU did, and then lets go of
 * everything in reverse order. This file holds the parts that do not depend
 * on the test:
 * - the transport that reaches the driver (struct V3dTestTransport),
 * - the result of a test and its summary line (struct V3dTestResult),
 * - the record of a run (struct V3dTestRun): the session, the objects the
 *   run holds in the driver in the order it created them, and the job,
 * - the first steps every test takes (describe the device, open a session,
 *   describe the GPU, create a context), the creation of buffers and
 *   mappings, the submit, the wait, the time measurement and the release.
 * The calls to the driver are in test_calls.c, the client views in
 * test_views.c. clear.c and triangle.c are the tests.
 *
 * Every line a test logs starts with its prefix, for example "v3d-clear:".
 */

#ifndef __V3D_TEST_RUN_H__
#define __V3D_TEST_RUN_H__

#include <gracht/client.h>
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_v3d_service_client.h>
#include <os/types/handle.h>

// Room for the message context of one call. Gracht reads the context through
// its first member. The Vali link keeps the address of the receiver right
// behind it (struct vali_link_message), so the transport gets this much room
// to fill in.
#define V3D_TEST_MESSAGE_BYTES 64U

/** The message context of one call. See V3D_TEST_MESSAGE_BYTES. */
union V3dTestMessage {
    struct gracht_message_context Base;
    uint64_t                      Alignment;
    uint8_t                       Bytes[V3D_TEST_MESSAGE_BYTES];
};

/**
 * @brief How a test reaches the driver.
 * Client: The Gracht client every call is sent on.
 * Context: Passed to each function below.
 * Prepare: Fills the message context of one call so the call reaches the
 *          driver. The context is zero when this is called.
 * Await: Waits until the reply of a sent call has arrived. Returns OS_EOK, or
 *        an error when the reply cannot arrive. The test checks the message
 *        status afterwards.
 * Now: The monotonic time in nanoseconds, the clock the driver's deadlines
 *      use.
 */
struct V3dTestTransport {
    gracht_client_t* Client;
    void*            Context;
    void             (*Prepare)(void* context, union V3dTestMessage* message);
    oserr_t          (*Await)(void* context, struct gracht_message_context* message);
    uint64_t         (*Now)(void* context);
};

/**
 * The steps of the tests. Each has a name in the output. A test runs the
 * steps it needs, in this order. Only the write-while-busy test (session.h)
 * goes back: it writes a list and submits twice, with the busy step in
 * between.
 */
enum V3dTestStep {
    V3dTestStepFindDevice,
    V3dTestStepDescribeDevice,
    V3dTestStepOpenSession,
    V3dTestStepDescribeGpu,
    V3dTestStepVersion,
    V3dTestStepLimits,
    V3dTestStepCreateContext,
    V3dTestStepFill,
    V3dTestStepCreateBuffers,
    V3dTestStepMapBuffers,
    V3dTestStepWriteList,
    V3dTestStepWriteBuffers,
    V3dTestStepHang,
    V3dTestStepBusy,
    V3dTestStepSubmit,
    V3dTestStepWait,
    V3dTestStepJob,
    V3dTestStepEvict,
    V3dTestStepViewCache,
    V3dTestStepReadBack,
    V3dTestStepCompare,
    V3dTestStepRelease,
    V3dTestStepCount
};

/** The outcome of a test. None until a step decides it. */
enum V3dTestVerdict {
    V3dTestVerdictNone,
    V3dTestPassed,
    V3dTestFailed
};

// Longest reason the summary line carries.
#define V3D_TEST_REASON_BYTES 160U

/**
 * @brief The outcome of a test.
 * Prefix: The start of every line of the test, for example "v3d-clear".
 * Verdict: Passed, or Failed with the first step that failed.
 * Step: The step that failed. Only valid when Verdict is Failed.
 * Status: The error of that step. Zero when the step failed without one,
 *         for example the comparison.
 * Reason: What went wrong, in words, for the summary line.
 */
struct V3dTestResult {
    const char*         Prefix;
    enum V3dTestVerdict Verdict;
    enum V3dTestStep    Step;
    oserr_t             Status;
    char                Reason[V3D_TEST_REASON_BYTES];
};

/** The kinds of object a run holds in the driver. */
enum V3dTestObjectKind {
    V3dTestObjectSession,
    V3dTestObjectContext,
    V3dTestObjectBuffer,
    V3dTestObjectMapping,
    V3dTestObjectCompletion
};

// Longest name of a held object in the release lines.
#define V3D_TEST_NAME_BYTES 40U

/**
 * @brief One object a run holds in the driver.
 * Kind: What it is, which picks the release operation.
 * Reference: The driver's reference. Unused for the session, which the run
 *            keeps in struct V3dTestRun.
 * Name: How the release lines name it, for example "list mapping".
 */
struct V3dTestObject {
    enum V3dTestObjectKind       Kind;
    struct ctt_graphicsobjectref Reference;
    char                         Name[V3D_TEST_NAME_BYTES];
};

// Buffers one run can hold. The many-buffers test (session.h) maps one
// buffer more than a job may name in any graphics service: 64 accesses,
// GRAPHICS_MAX_JOB_ACCESSES in librt/libddk/graphics/include/ddk/graphics/types.h.
// The other tests need far fewer: a recorded triangle job has 15 buffers at
// most (V3D_TRIANGLE_MAX_BUFFERS in triangle_load.h). triangle.c checks at
// compile time that this is enough for it.
#define V3D_TEST_MAX_BUFFERS (64U + 1U)

// Objects one run can hold: the session, a context, a buffer and a mapping
// for each of up to V3D_TEST_MAX_BUFFERS buffers, and a completion. The
// write-while-busy test holds 4 buffers and 4 mappings, and more completions
// than one, which fits as well.
#define V3D_TEST_MAX_HELD (3U + 2U * V3D_TEST_MAX_BUFFERS)

/**
 * @brief The result of the job time measurement (V3dTestTimeJobs).
 * Count: Jobs that were timed. 0 when no measurement ran or it stopped.
 * ShortestNs, MedianNs, LongestNs: Their times from the submit to the reply
 *          that the job ended, in nanoseconds. The median of an even count
 *          is the mean of the two middle times.
 */
struct V3dTestTiming {
    uint32_t Count;
    uint64_t ShortestNs;
    uint64_t MedianNs;
    uint64_t LongestNs;
};

/**
 * The form of the jobs a run sends (graphics_v3d.gr, submit_cl). A list job
 * names every buffer it uses in its access list. A session job names none,
 * sets Flags bit 0, and may use every mapped buffer of the session. The
 * driver takes it only when describe_gpu sets feature bit 9. List is zero,
 * so a zeroed run sends list jobs.
 */
enum V3dTestJobForm {
    V3dTestJobFormList = 0,
    V3dTestJobFormSession
};

/**
 * How the run uses its client views (graphics.gr, feature bit 3 of
 * get_device). V3dTestOpen picks it.
 * WithAccessCalls: Bit 3 is clear. A view opens a CPU access session, and
 *          each write or read sits between SHMAccessBeginCpu and
 *          SHMAccessEndCpu, so a job that uses the buffer waits for it.
 * AnyTime: Bit 3 is set. A view is only mapped. The program makes no access
 *          calls, and keeps its writes and reads apart from its jobs itself:
 *          it writes before it submits, and reads after the wait.
 */
enum V3dTestViewRule {
    V3dTestViewsWithAccessCalls = 0,
    V3dTestViewsAnyTime
};

/** Where the run's job is. A pending job keeps its context and session busy. */
enum V3dTestJobState {
    V3dTestJobNotSubmitted,
    V3dTestJobPending,
    V3dTestJobEnded
};

/**
 * @brief One run of a test.
 * Transport: How the driver is reached.
 * WaitNs: How long the run waits for a job, in nanoseconds.
 * Form: The form of the run's jobs. List unless the test sets Session after
 *       V3dTestRunInit. V3dTestOpen then also checks feature bit 9.
 * Device: The device description (get_device).
 * Views: How the run uses its client views. Set by V3dTestOpen from feature
 *        bit 3 of Device.
 * Gpu: The identity registers and the service features (describe_gpu).
 * Session: The session, valid while Held holds it.
 * SessionHandle: The session handle, imported from the token of open and
 *                valid while Held holds the session. The driver ends the
 *                session when it is closed, also by the end of the process
 *                (docs/display-session-end-design.md).
 * Context: The context, valid while Held holds it.
 * Held, HeldCount: The objects the run holds, in the order of creation. The
 *                  release lets go of them from the last one back.
 * NextBufferId, NextMappingId, NextRequestId: The creation and request IDs
 *          the next buffer, mapping and job get. Each kind has its own
 *          sequence in a session, starting at 1.
 * Job: Where the newest job is.
 * Completion: The completion of the newest job, valid while Held holds it.
 * SubmittedAt: When the newest job was sent, on the transport's clock.
 * JobNs: How long the newest job took from its submit to the reply that it
 *        ended, in nanoseconds. Valid once Job is Ended.
 * Timing: The result of the job time measurement.
 * ReleaseFailures: Releases the driver did not accept. A context or a
 *                  session that is busy with a job that has not ended is
 *                  not counted, see test_run.c.
 * Result: The outcome.
 */
struct V3dTestRun {
    const struct V3dTestTransport* Transport;
    uint64_t                       WaitNs;
    enum V3dTestJobForm            Form;
    struct ctt_graphicsdeviceinfo  Device;
    enum V3dTestViewRule           Views;
    struct ctt_graphicsv3dinfo     Gpu;
    struct ctt_graphicssessionref  Session;
    OSHandle_t                     SessionHandle;
    struct ctt_graphicsobjectref   Context;
    struct V3dTestObject           Held[V3D_TEST_MAX_HELD];
    uint32_t                       HeldCount;
    uint64_t                       NextBufferId;
    uint64_t                       NextMappingId;
    uint64_t                       NextRequestId;
    enum V3dTestJobState           Job;
    struct ctt_graphicsobjectref   Completion;
    uint64_t                       SubmittedAt;
    uint64_t                       JobNs;
    struct V3dTestTiming           Timing;
    uint32_t                       ReleaseFailures;
    struct V3dTestResult           Result;
};

/**
 * @brief Starts a result without a verdict.
 *
 * @param result The result to set up.
 * @param prefix The start of every line of the test. Must stay valid.
 */
__EXTERN void
V3dTestResultInit(
    _Out_ struct V3dTestResult* result,
    _In_  const char*           prefix);

/**
 * @brief Records a failed step, unless an earlier step failed already. The
 * first failure is the one the summary names. Every failure is logged.
 *
 * @param result The outcome to update.
 * @param step The step that failed.
 * @param status The error, or OS_EOK when the step failed without one.
 * @param format printf style reason.
 */
__EXTERN void
V3dTestFail(
    _InOut_ struct V3dTestResult* result,
    _In_    enum V3dTestStep      step,
    _In_    oserr_t               status,
    _In_    const char*           format,
    ...);

/**
 * @brief The name of a step, as the output lines show it.
 */
__EXTERN const char*
V3dTestStepName(
    _In_ enum V3dTestStep step);

/**
 * @brief Writes the summary line: "<prefix>: PASS", or
 * "<prefix>: FAIL at <step>: <reason>". A result without a verdict is
 * reported as a failure at the release step, because the run ended without
 * deciding.
 *
 * @param result The outcome.
 * @param buffer Receives the line, always terminated.
 * @param size Size of buffer in bytes. Must not be zero.
 */
__EXTERN void
V3dTestSummary(
    _In_  const struct V3dTestResult* result,
    _Out_ char*                       buffer,
    _In_  size_t                      size);

/**
 * @brief Starts a run: zeroes it and sets what it gets from the caller.
 *
 * @param run The run.
 * @param prefix The start of every line of the test. Must stay valid.
 * @param transport How the driver is reached. Must stay valid during the run.
 * @param waitNs How long to wait for each job, in nanoseconds.
 */
__EXTERN void
V3dTestRunInit(
    _Out_ struct V3dTestRun*             run,
    _In_  const char*                    prefix,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

/**
 * @brief The first steps of every test: describe-device, open-session and
 * describe-gpu. It checks that the driver is a V3D service with buffers, GPU
 * mappings, client views and command list jobs, and for a run of session
 * jobs that describe_gpu sets feature bit 9. Without the bit the run fails
 * at describe-gpu with a reason that says the driver offers list jobs only.
 * Each step logs its result. It also picks how the run uses its views from
 * feature bit 3 of get_device, and logs one line that says which.
 *
 * @return OS_EOK, or the error of the step that failed, which the result
 *         names.
 */
__EXTERN oserr_t
V3dTestOpen(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief Picks the GPU version from the identity registers of describe_gpu.
 *
 * @param core0Ident0 CORE0_IDENT0. Bits 24 to 31 hold the major version.
 * @param core0Ident1 CORE0_IDENT1. Bits 0 to 3 hold the minor version.
 * @return 42 or 71, or 0 for any other version.
 */
__EXTERN uint32_t
V3dTestVersionFromIdentity(
    _In_ uint32_t core0Ident0,
    _In_ uint32_t core0Ident1);

/**
 * @brief The create-context step. Logs its result.
 * @return OS_EOK, or the error, which the result names.
 */
__EXTERN oserr_t
V3dTestCreateContext(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief Creates a buffer and holds it. A failure is recorded at the
 * create-buffers step.
 *
 * @param run The run.
 * @param size Size of the buffer in bytes.
 * @param name How the output names the buffer, for example "list buffer".
 * @param bufferOut Receives the buffer's reference.
 * @return OS_EOK, or the error.
 */
__EXTERN oserr_t
V3dTestCreateBuffer(
    _InOut_ struct V3dTestRun*            run,
    _In_    uint64_t                      size,
    _In_    const char*                   name,
    _Out_   struct ctt_graphicsobjectref* bufferOut);

/**
 * @brief Imports the storage of another process, shared through a grant
 * token, as a buffer and holds it. The release lets go of it like a created
 * buffer. A failure is recorded at the create-buffers step.
 * @param run The run.
 * @param token The token, in its wire form.
 * @param name How the output names the buffer, for example "image".
 * @param bufferOut Receives the buffer's reference.
 * @param sizeOut Receives the size of the buffer, the token length.
 * @return OS_EOK, or the error.
 */
__EXTERN oserr_t
V3dTestImportBuffer(
    _InOut_ struct V3dTestRun*            run,
    _In_    const struct sys_grant_token* token,
    _In_    const char*                   name,
    _Out_   struct ctt_graphicsobjectref* bufferOut,
    _Out_   uint64_t*                     sizeOut);

/**
 * @brief Maps a buffer for the GPU and holds the mapping. The lists and the
 * job take 32 bit GPU addresses, so the whole buffer must lie below 4 GiB.
 * A failure is recorded at the map-buffers step.
 *
 * @param run The run.
 * @param buffer The buffer.
 * @param size Size of the buffer in bytes.
 * @param name How the output names the mapping, for example "list mapping".
 * @param mappingOut Receives the mapping's reference.
 * @param addressOut Receives the GPU address of the buffer's first byte.
 * @return OS_EOK, or the error.
 */
__EXTERN oserr_t
V3dTestCreateMapping(
    _InOut_ struct V3dTestRun*                  run,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    uint64_t                            size,
    _In_    const char*                         name,
    _Out_   struct ctt_graphicsobjectref*       mappingOut,
    _Out_   uint32_t*                           addressOut);

/**
 * @brief Gives a job the form of the run. A session job gets Flags bit 0 and
 * an empty access list. A list job keeps its accesses and gets no flag.
 *
 * @param run The run.
 * @param commands The job, with its accesses filled in for the list form.
 */
__EXTERN void
V3dTestSetJobForm(
    _In_    const struct V3dTestRun*           run,
    _InOut_ struct ctt_graphicsv3dcommandlist* commands);

/**
 * @brief Submits a job with the next request ID and holds its
 * completion. The time of the submit is kept for the job time. A failure is
 * recorded at the submit step.
 *
 * @param run The run.
 * @param commands The job.
 * @return OS_EOK, or the error.
 */
__EXTERN oserr_t
V3dTestSubmit(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands);

/**
 * @brief Waits for the newest job with its own deadline, and records nothing
 * in the result, so a step can name the outcome itself. A job that ended
 * counts as ended, with its time in run->JobNs.
 *
 * @param run The run. Must hold the completion of the job.
 * @param waitNs How long to wait, in nanoseconds.
 * @param resultOut Receives the result of the job when it ended.
 * @return The answer to the wait: OS_EOK when the job ended, OS_ETIMEOUT
 *         when the deadline passed first and the job stays pending, or
 *         another error of the wait.
 */
__EXTERN oserr_t
V3dTestWaitJob(
    _InOut_ struct V3dTestRun* run,
    _In_    uint64_t           waitNs,
    _Out_   oserr_t*           resultOut);

/**
 * @brief The wait and job steps: waits for the job with a deadline and
 * checks its result. Logs both steps and the job time. A timeout leaves the
 * job pending: the driver keeps it and ends it later, a reset included.
 *
 * @return OS_EOK when the job ended without an error, or the error, which
 *         the result names.
 */
__EXTERN oserr_t
V3dTestWait(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief The wait step for every job the run sent: waits with wait_jobs for
 * the newest request ID, with run->WaitNs as the deadline. wait_jobs reports
 * no job results, so a failed job shows only in what it did not write.
 * Logs the step. Every held completion stays held for the release.
 * @return OS_EOK when every job ended, or the error, which the result names.
 */
__EXTERN oserr_t
V3dTestWaitJobs(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief Measures the job time: sends the same job count times in a row,
 * waits for each, lets go of each completion, and logs the shortest, the
 * median and the longest time. It is a measurement, not a check. A failure
 * stops the measurement with a warning and leaves the result alone. A job
 * that did not end in time is left pending for the release.
 *
 * @param run The run. The completions of earlier jobs may still be held.
 * @param commands The job.
 * @param count How many jobs to time. At most V3D_TEST_MAX_TIMED_JOBS.
 */
__EXTERN void
V3dTestTimeJobs(
    _InOut_ struct V3dTestRun*                       run,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _In_    uint32_t                                 count);

// The most jobs V3dTestTimeJobs takes.
#define V3D_TEST_MAX_TIMED_JOBS 16U

/**
 * @brief Lets go of everything the run holds, in reverse order of creation.
 * A failed release does not stop the ones after it: the session close at
 * the end releases what is left in the driver anyway. Only a failure that a
 * run without other failures would not have is recorded, at the release
 * step.
 */
__EXTERN void
V3dTestReleaseAll(
    _InOut_ struct V3dTestRun* run);

/**
 * @brief Writes the program's last line from the results of its tests:
 * "v3d-test: PASS" when every test passed, or "v3d-test: FAIL (<names>)"
 * with the names of the tests that did not pass, in the order given.
 *
 * @param results The result of each test.
 * @param names The name of each test, for the line.
 * @param count Number of tests.
 * @param buffer Receives the line, always terminated.
 * @param size Size of buffer in bytes. Must not be zero.
 * @return V3dTestPassed when every test passed, V3dTestFailed otherwise.
 */
__EXTERN enum V3dTestVerdict
V3dTestVerdictLine(
    _In_  const struct V3dTestResult* const* results,
    _In_  const char* const*                 names,
    _In_  uint32_t                           count,
    _Out_ char*                              buffer,
    _In_  size_t                             size);

#endif //!__V3D_TEST_RUN_H__
