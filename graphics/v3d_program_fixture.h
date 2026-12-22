/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_PROGRAM_FIXTURE_H__
#define __GRAPHICS_V3D_PROGRAM_FIXTURE_H__

/**
 * The V3D board test program (testing/target/v3dtest) against the V3D
 * module on the register model, on the host. The clear and the triangle
 * tests of the program run unchanged, as clients of the module's graphics
 * service over the host transport. Behind the service run the module's own
 * sources, the real core, the real V3D extension and the real hardware
 * library (see v3d_module_fixture.h).
 *
 * The fixture gives the program its transport and records what the program
 * and the driver did, for graphics-v3d-clear and graphics-v3d-triangle:
 * - every release the driver answered, in order, and one release of a kind
 *   that can be answered with a refusal after the driver carried it out,
 * - every submit_cl the program sent, with a copy of the last one, and what
 *   the register model showed when its answer arrived,
 * - when each job was sent and when the program read that it ended,
 * - every client view the program asked for,
 * - every device use of a program buffer that the hardware library began
 *   or ended, with the state of both executors at that moment,
 * - every CPU access call the program made on its client views,
 * - the SHM and DMA model counters before the run, so a test can check that
 *   nothing is left afterwards.
 * It can also make describe_gpu answer V3D 5.0 or clear feature bit 9, make
 * get_device clear feature bit 3 (client views without access calls), make
 * get_resource_limits answer fewer buffers, fail one create_buffer, answer
 * one create_mapping with another GPU address, refuse one release with a
 * chosen status, move the clock inside each submit_cl call, and run worker
 * steps before each export_buffer_view, as a slow program would.
 * Every run checks that no line logged during it is longer than Vali's
 * system log takes (OSKERNELLOG_MESSAGE_MAX bytes).
 *
 * The recording happens in wrappers of the generated Gracht functions, of
 * DMABeginUse and DMAEndUse, and of the four CPU access calls of libos
 * (--wrap at link time, see CMakeLists.txt), which find the fixture through
 * g_v3dProgram. The register model runs command
 * lists without rendering, so the test plays the GPU's part in the hook that
 * runs after every worker step.
 */
#include "v3d_module_fixture.h"
#include <test_run.h>

// Jobs one run sends at most: the clear job and the 16 the measurement times.
#define V3D_PROGRAM_MAX_JOBS 17U

// Records the fixture keeps. A run releases each object it holds once, and
// the job time measurement releases its completions as it goes.
#define V3D_PROGRAM_MAX_RELEASES (V3D_TEST_MAX_HELD + V3D_TEST_MAX_TIMED_JOBS)
#define V3D_PROGRAM_MAX_ACCESSES 16U
#define V3D_PROGRAM_MAX_VIEWS    20U
#define V3D_PROGRAM_MAX_USES     96U

/** Counters of the SHM and DMA models, taken before a run and compared after. */
struct V3dProgramCounts {
    uint32_t ShmBuffers;
    uint32_t ShmStorage;
    uint32_t ShmExports;
    uint32_t ShmTokenAttachments;
    uint32_t ShmSessions;
    uint32_t DmaBuffers;
    uint32_t DmaMappings;
    uint32_t DmaUses;
};

/** The objects a release names. None is no kind, for RefusedRelease. */
enum V3dProgramReleased {
    V3dProgramReleasedCompletion,
    V3dProgramReleasedMapping,
    V3dProgramReleasedBuffer,
    V3dProgramReleasedContext,
    V3dProgramReleasedSession,
    V3dProgramReleasedNone
};

/** One release the driver answered: what it released, and its answer. */
struct V3dProgramRelease {
    enum V3dProgramReleased Kind;
    oserr_t                 Status;
};

/**
 * One client view the program asked for.
 * Buffer, Access: The buffer and the access.
 * RenderStarts, RenderState: Starts of the render executor, and its state,
 *          when the request was sent.
 */
struct V3dProgramView {
    struct ctt_graphicsobjectref Buffer;
    enum ctt_graphicsviewaccess  Access;
    uint32_t                     RenderStarts;
    enum V3dModelThreadState     RenderState;
};

/** Whether a device use began or ended. */
enum V3dProgramUseEvent {
    V3dProgramUseBegan,
    V3dProgramUseEnded
};

/**
 * One device use of a program buffer, begun or ended by the hardware library.
 * Event, Buffer: What happened, and to which buffer, as the test numbers them.
 * Mapping: The DMA mapping of the use.
 * BinningStarts, RenderStarts: Starts of each executor at that moment.
 * RenderState: State of the render executor at that moment.
 */
struct V3dProgramUse {
    enum V3dProgramUseEvent  Event;
    uint32_t                 Buffer;
    const struct DMAMapping* Mapping;
    uint32_t                 BinningStarts;
    uint32_t                 RenderStarts;
    enum V3dModelThreadState RenderState;
};

/**
 * What the register model showed when the answer to a submit_cl arrived.
 * Steps: Worker steps the call ran before its answer arrived.
 * BinningStarts, RenderStarts: Starts of each executor at that moment.
 */
struct V3dProgramSubmitAnswer {
    uint32_t Steps;
    uint32_t BinningStarts;
    uint32_t RenderStarts;
};

/**
 * Where the quiet window of a run stands. The window is the time in which
 * the write-while-busy test (session.h) must log nothing: from the run's
 * first submit_cl request until the program has read the answer to the first
 * wait_completion whose deadline had passed when it was sent, which is the
 * busy step.
 * NotOpened: No submit_cl was sent yet.
 * Open: The first submit_cl was sent. Lines are counted from here.
 * WaitSent: The wait of the busy step was sent. Its answer is not read yet.
 * Closed: The answer was read, and LinesInWindow holds the count.
 */
enum V3dProgramQuietWindow {
    V3dProgramWindowNotOpened,
    V3dProgramWindowOpen,
    V3dProgramWindowWaitSent,
    V3dProgramWindowClosed
};

/** What describe_gpu answers. */
enum V3dProgramIdentity {
    V3dProgramIdentityOfTheModel,
    V3dProgramIdentityVersion50
};

/** Which service features describe_gpu answers. */
enum V3dProgramFeatures {
    // The features the driver reports.
    V3dProgramFeaturesOfTheDriver,
    // The same with feature bit 9 clear, as a driver that offers list jobs
    // only reports them.
    V3dProgramFeaturesListJobsOnly
};

/** Which feature bit 3 get_device answers. */
/** Which feature bit 5 get_device answers. */
enum V3dProgramImportBit {
    // As the driver reports it. Its SHM storage imports tokens.
    V3dProgramImportBitOfTheDriver,
    // Clear, as a driver without imported buffers reports it.
    V3dProgramImportBitClear
};

enum V3dProgramViewsBit {
    // As the driver reports it. The hardware library's device storage sets it.
    V3dProgramViewsBitOfTheDriver,
    // Clear, as a driver whose views need CPU access calls reports it.
    V3dProgramViewsBitClear
};

/**
 * The CPU access calls the program made on its client views
 * (SHMAccessOpen, SHMAccessBeginCpu, SHMAccessEndCpu, SHMAccessClose). Calls
 * the service makes on its own storage are not counted.
 */
struct V3dProgramAccessCalls {
    uint32_t Opens;
    uint32_t Begins;
    uint32_t Ends;
    uint32_t Closes;
};

/**
 * What a test plugs into the fixture.
 * AfterStep: Runs after every worker step, as the GPU's stand-in. May be NULL.
 * BufferAt: Tells which buffer of the program the device page at address
 *           holds the first byte of, as the test numbers its buffers.
 *           Returns false for any other page. A use of another page is not
 *           recorded.
 */
struct V3dProgramHooks {
    void (*AfterStep)(void);
    bool (*BufferAt)(uint64_t address, uint32_t* bufferOut);
};

/**
 * The fixture.
 * Module: The module on the register model.
 * Client: The program's connection to the service.
 * Transport: What the program is given.
 * Hooks: What the test plugged in.
 * Identity: What describe_gpu answers.
 * Features: Which features describe_gpu answers.
 * ViewsBit: Which feature bit 3 get_device answers.
 * ImportBit: Which feature bit 5 get_device answers.
 * MaxBuffersAnswer: When not zero, get_resource_limits answers this many
 *          buffers for each session. The driver keeps its own limit.
 * StepsBeforeExport: Worker steps that run before each export_buffer_view
 *          request is sent, as if the program took that long to get there.
 * Before: The model counters before the run.
 * Releases, ReleaseCount: The releases the driver answered, in order.
 * RefusedRelease, RefusedStatus: The first release of this kind is
 *                 answered with RefusedStatus, after the driver carried it
 *                 out. V3dProgramStart sets RefusedStatus to OS_EUNKNOWN.
 * FailBufferCreate: The create_buffer request of this number, from 1, finds
 *                   no storage. 0 fails none.
 * BufferCreates: create_buffer requests the program sent.
 * ChangedMapping, ChangedAddress: The answer to the create_mapping request
 *          of this number, from 1, says the mapping lies at ChangedAddress.
 *          The driver made it where it made it. 0 changes none.
 * MappingReplies: create_mapping requests the driver answered.
 * SubmitClockStepNs: The clock moves this far inside each submit_cl call,
 *          after the program sent the request and before the driver sees
 *          it. A job time that starts before the call includes the step.
 * LongestLine: The longest line logged during the last run, in bytes.
 * ProgramLines: Lines the program logged since V3dProgramStart. A program
 *          line starts with "v3d-", which no line of the driver does.
 * Window, LinesAtWindowOpen, LinesInWindow: The quiet window (see enum
 *          V3dProgramQuietWindow), ProgramLines when it opened, and the
 *          program lines logged inside it once it has closed.
 * Submits, Commands, Accesses: submit_cl requests the program sent, and a
 *          copy of the last one. Commands.Accesses points into Accesses.
 *          Its dependency lists are not kept.
 * SubmitMessage: The message of the submit_cl whose answer has not arrived
 *          yet, or NULL.
 * Answers: What the model showed when the answer to each submit_cl arrived,
 *          in order. The first Submits entries are set.
 * SentAt, EndedAt, Ended: The clock when each job was sent, and when the
 *          program read the answer that a job ended, in order.
 * Views, ViewCount: The client views the program asked for, in order.
 * Uses, UseCount: The device uses of program buffers, in order.
 * AccessCalls: The CPU access calls the program made on its views.
 */
struct V3dProgramFixture {
    struct V3dModuleFixture           Module;
    gracht_client_t*                  Client;
    struct V3dTestTransport           Transport;
    struct V3dProgramHooks            Hooks;
    enum V3dProgramIdentity           Identity;
    enum V3dProgramFeatures           Features;
    enum V3dProgramViewsBit           ViewsBit;
    enum V3dProgramImportBit          ImportBit;
    uint32_t                          MaxBuffersAnswer;
    uint32_t                          StepsBeforeExport;
    struct V3dProgramCounts           Before;
    struct V3dProgramRelease          Releases[V3D_PROGRAM_MAX_RELEASES];
    uint32_t                          ReleaseCount;
    enum V3dProgramReleased           RefusedRelease;
    oserr_t                           RefusedStatus;
    uint32_t                          FailBufferCreate;
    uint32_t                          BufferCreates;
    uint32_t                          ChangedMapping;
    uint64_t                          ChangedAddress;
    uint32_t                          MappingReplies;
    uint64_t                          SubmitClockStepNs;
    uint32_t                          LongestLine;
    uint32_t                          ProgramLines;
    enum V3dProgramQuietWindow        Window;
    uint32_t                          LinesAtWindowOpen;
    uint32_t                          LinesInWindow;
    uint32_t                          Submits;
    struct ctt_graphicsv3dcommandlist Commands;
    struct ctt_graphicsv3daccess      Accesses[V3D_PROGRAM_MAX_ACCESSES];
    struct gracht_message_context*    SubmitMessage;
    struct V3dProgramSubmitAnswer     Answers[V3D_PROGRAM_MAX_JOBS];
    uint64_t                          SentAt[V3D_PROGRAM_MAX_JOBS];
    uint64_t                          EndedAt[V3D_PROGRAM_MAX_JOBS];
    uint32_t                          Ended;
    struct V3dProgramView             Views[V3D_PROGRAM_MAX_VIEWS];
    uint32_t                          ViewCount;
    struct V3dProgramUse              Uses[V3D_PROGRAM_MAX_USES];
    uint32_t                          UseCount;
    struct V3dProgramAccessCalls      AccessCalls;
};

// The one fixture, which the wrappers record into.
extern struct V3dProgramFixture g_v3dProgram;

/**
 * @brief Brings the module up on a GPU, connects the program's client and
 * takes the counters. Every record starts empty.
 */
void
V3dProgramStart(
    _In_ enum V3dModelGpu              gpu,
    _In_ const struct V3dProgramHooks* hooks);

/**
 * @brief Runs one test of the program as its own security group, as on
 * Vali, so its client views are its own. Fails when a line logged during
 * the run, by the program or the driver, is longer than
 * OSKERNELLOG_MESSAGE_MAX bytes, which Vali's system log would cut.
 *
 * @param test Runs the test on the fixture's transport.
 */
void
V3dProgramRun(
    _In_ void (*test)(const struct V3dTestTransport* transport));

/** @brief Disconnects the program and stops the module. */
void
V3dProgramFinish(void);

/** @brief The releases the driver answered are exactly these, in this order. */
void
V3dProgramExpectReleases(
    _In_ const struct V3dProgramRelease* expected,
    _In_ uint32_t                        count);

/**
 * @brief The program let go of everything: the run holds nothing, at most
 * the one refused release failed, every session slot is free once the driver
 * finished what was busy, and the SHM and DMA models hold what they held
 * before the run.
 */
void
V3dProgramExpectNothingLeft(
    _In_ const struct V3dTestRun* run);

/** @brief The summary line of a result is exactly this. */
void
V3dProgramExpectSummary(
    _In_ const struct V3dTestResult* result,
    _In_ const char*                 expected);

/** @brief The result is a failure at this step with this status. */
void
V3dProgramExpectFailure(
    _In_ const struct V3dTestResult* result,
    _In_ enum V3dTestStep            step,
    _In_ oserr_t                     status);

/** @brief Whether two references name the same object. */
bool
V3dProgramSameObject(
    _In_ const struct ctt_graphicsobjectref* left,
    _In_ const struct ctt_graphicsobjectref* right);

/**
 * @brief Makes the next job hang in rendering, so the driver's hang check
 * resets the GPU. Jobs before it in the model's script list run first.
 */
void
V3dProgramHangNextJob(void);

#endif
