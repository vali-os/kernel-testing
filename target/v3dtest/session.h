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
 * V3D board test, the session job tests. A session job (graphics_v3d.gr,
 * submit_cl Flags bit 0) names no buffers and may use every mapped buffer of
 * its session. The driver takes session jobs only when describe_gpu sets
 * feature bit 9. Each test checks the bit first and fails at describe-gpu,
 * saying that the driver offers list jobs only, when it is clear.
 *
 * The driver does no cache work for the buffers a session job does not
 * name. It offers session jobs because every CPU mapping of its buffers is
 * uncached where the GPU does not see the CPU cache, as on the Raspberry Pi.
 * So these tests pass only when a CPU write through a client view reaches
 * memory without help, and a GPU write is seen through a view without help.
 *
 * The clear tests here use the clear test's target layout and render list
 * (render_list.h), with a clear colour for each target.
 *
 * The session clear test ("v3d-session-clear"):
 * 1. The first steps of every test, with the check of feature bit 9.
 * 2. version and create-context as in the clear test.
 * 3. create-buffers and map-buffers: a 16 KiB target and an 8 KiB list
 *    buffer.
 * 4. write-list: the clear lists through a client view.
 * 5. submit: the clear job as a session job, with no access list.
 * 6. wait, job, read-back and compare, as in the clear test.
 * The job names only the list buffer, through its render list start and end.
 * The GPU writes the target through a mapping the job never named.
 *
 * The session triangle test ("v3d-session-triangle") is the triangle test
 * (triangle.h) with V3dTestJobFormSession.
 *
 * The write-while-busy test ("v3d-session-write-while-busy"):
 * 1. The first steps, version and create-context.
 * 2. create-buffers and map-buffers: two targets and two list buffers.
 * 3. write-list: the first list, which clears the first target to
 *    V3D_CLEAR_COLOR. Its render list runs the supertile
 *    V3D_SESSION_BUSY_SUPERTILE_RUNS times, so each first job stores and
 *    clears the one tile that many times and stays on the GPU much longer
 *    than a submit call takes.
 * 4. submit: the first list V3D_SESSION_BUSY_JOBS times as session jobs, one
 *    after the other, without waiting. The driver runs one session job of
 *    the session at a time, so the GPU is busy with them for a while.
 * 5. write-list: the second list, which clears the second target to
 *    V3D_SESSION_SECOND_COLOR, written through its client view while the
 *    first jobs may still run. Each of them may use every mapped buffer of
 *    the session, the second list buffer included.
 * 6. busy: a wait for the last first job with a deadline that has passed
 *    already. It must still be pending, so the write of step 5 happened
 *    while the GPU was busy. When it has ended, the run shows nothing and
 *    fails here. Both lines give the time since the first submit was sent.
 * Steps 4 to 6 log nothing until the driver has answered the wait of step 6
 * (the quiet window). Then the lines of steps 4, 5 and 6 follow, in that
 * order. A log line can take longer than the first jobs run: on a Raspberry
 * Pi 4 on 2026-12-13 the two lines of steps 4 and 5 took 28.8 ms, and the
 * first jobs had ended before step 6. A failure inside the window is logged
 * at once.
 * 7. submit: the second list as a session job, without waiting for the first
 *    jobs.
 * 8. wait and job for the second job, a line with the time from the first
 *    submit to the end of the second job, then the result of every first
 *    job.
 * 9. read-back and compare: the first target must hold V3D_CLEAR_COLOR and
 *    the second V3D_SESSION_SECOND_COLOR.
 * What the test shows: the CPU may write a buffer of the session while a
 * session job may run, without waiting and without telling the driver, and
 * the next job reads the bytes it wrote. That is legal only because the
 * buffers are uncached. The colours differ, so a second target that shows the
 * first colour means the GPU read the wrong list, and one that shows zero
 * means the second job read a list buffer that did not hold the list yet.
 *
 * The many-buffers test ("v3d-session-many-buffers"):
 * 1. The first steps and version.
 * 2. limits: get_job_limits and get_resource_limits. The test maps one
 *    buffer more than a job may name (MaxAccesses + 1). It fails here when
 *    the session limits do not allow that many buffers of one page, or when
 *    that is more than V3D_TEST_MAX_BUFFERS.
 * 3. create-context, then create-buffers and map-buffers: MaxAccesses - 1
 *    buffers of one page, then the target and the list buffer, all mapped.
 * 4. write-list, submit as a session job, wait, job, read-back and compare,
 *    as in the session clear test.
 * A list job that used all of these buffers would have to name more than
 * MaxAccesses of them, which the driver refuses. The session job is taken.
 * The GPU itself only touches the target and the list buffer, the last two
 * buffers mapped.
 */

#ifndef __V3D_SESSION_H__
#define __V3D_SESSION_H__

#include "clear.h"

// The clear colour of the second target of the write-while-busy test, in the
// layout of V3D_CLEAR_COLOR. Its four bytes differ from each other and from
// every byte of V3D_CLEAR_COLOR, so a mix of the two targets shows.
#define V3D_SESSION_SECOND_COLOR 0x30D01090U

// How many session jobs the write-while-busy test sends with the first list
// before it writes the second. The driver allows 16 pending jobs in a
// session. More jobs alone do not keep the GPU busy. On a Compute Module 5
// on 2026-12-13 eight clear jobs of one tile took about 2 ms to send, and
// each of them had ended before the next submit was answered. No job ever
// waited, and the test failed at busy. Each first job therefore repeats its
// tile (V3D_SESSION_BUSY_SUPERTILE_RUNS). With that the same board took
// 242 us for the eight submits and the write of the second list, and the
// GPU stayed busy for about 8 ms.
#define V3D_SESSION_BUSY_JOBS 8U

// How often the render list of each first job runs the supertile, which
// stores the one tile into the first target and clears it again. Each run
// adds a Supertile Coordinates packet of 3 bytes to the render list, and the
// render list must end before V3D_CLEAR_TILE_LIST_OFFSET (2048). With one
// run it is 106 bytes long on V3D 4.2 and 96 bytes on 7.1, so N runs take
// 103 + 3 N bytes on 4.2 and 93 + 3 N on 7.1. 600 runs give 1903 and 1893
// bytes. 648 is the most that fits on 4.2, and 600 is the largest round
// number below it. A job of 600 runs took about 1 ms on a Compute Module 5
// (V3D 7.1, 2026-12-13). The second list and every other test run it once
// (V3D_CLEAR_SUPERTILE_ONCE).
#define V3D_SESSION_BUSY_SUPERTILE_RUNS 600U

// Size of each extra buffer of the many-buffers test: one page.
#define V3D_SESSION_EXTRA_BUFFER_BYTES 4096U

/**
 * @brief One target of the session tests: a target buffer and a list buffer
 * that clears it, both mapped for the GPU.
 * Name: How the output names the pair, for example "first". Empty for the
 *       one pair of a test.
 * Color: The clear colour of the target.
 * SupertileRuns: How often the render list runs the supertile
 *                (V3dClearBuildLists).
 * Target, List, TargetMapping, ListMapping: The buffers and mappings.
 * TargetAddress, ListAddress: GPU addresses of the two mappings.
 * Lists: The lists as V3dClearBuildLists writes them for this pair.
 */
struct V3dSessionTarget {
    const char*                  Name;
    uint32_t                     Color;
    uint32_t                     SupertileRuns;
    struct ctt_graphicsobjectref Target;
    struct ctt_graphicsobjectref List;
    struct ctt_graphicsobjectref TargetMapping;
    struct ctt_graphicsobjectref ListMapping;
    uint32_t                     TargetAddress;
    uint32_t                     ListAddress;
    struct V3dClearLists         Lists;
};

/**
 * @brief One run of the session clear test.
 * Run: The run, with Form set to session jobs.
 * Version: The list encoding picked from the identity registers.
 * Target: The target and its list.
 */
struct V3dSessionClear {
    struct V3dTestRun       Run;
    enum V3dClearVersion    Version;
    struct V3dSessionTarget Target;
};

/**
 * @brief One run of the write-while-busy test.
 * Run: The run, with Form set to session jobs.
 * Version: The list encoding picked from the identity registers.
 * Targets: The first and the second target, with their lists.
 * FirstJobs, FirstJobCount: The completions of the session jobs sent with
 *          the first list, in the order they were sent.
 * FirstSubmitAt: When the first job was sent, on the transport's clock. The
 *          busy step and the end of the second job are logged from it.
 */
struct V3dSessionBusy {
    struct V3dTestRun            Run;
    enum V3dClearVersion         Version;
    struct V3dSessionTarget      Targets[2];
    struct ctt_graphicsobjectref FirstJobs[V3D_SESSION_BUSY_JOBS];
    uint32_t                     FirstJobCount;
    uint64_t                     FirstSubmitAt;
};

/**
 * @brief One run of the many-buffers test.
 * Run: The run, with Form set to session jobs.
 * Version: The list encoding picked from the identity registers.
 * JobLimits, ResourceLimits: What get_job_limits and get_resource_limits
 *          answered.
 * BufferCount: The buffers the test maps: MaxAccesses + 1, the target and the
 *              list buffer included.
 * Target: The target and its list, the last two buffers.
 */
struct V3dSessionMany {
    struct V3dTestRun                 Run;
    enum V3dClearVersion              Version;
    struct ctt_graphicsjoblimits      JobLimits;
    struct ctt_graphicsresourcelimits ResourceLimits;
    uint32_t                          BufferCount;
    struct V3dSessionTarget           Target;
};

/**
 * @brief Runs every step of the session clear test after the driver was
 * found, and then releases what the steps created, in reverse order, also
 * after a failure. clear->Run.Result holds the outcome afterwards.
 *
 * @param clear The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the job, in nanoseconds.
 */
__EXTERN void
V3dSessionClearRun(
    _Out_ struct V3dSessionClear*        clear,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

/**
 * @brief Runs every step of the write-while-busy test after the driver was
 * found, and then releases what the steps created, in reverse order, also
 * after a failure. busy->Run.Result holds the outcome afterwards.
 *
 * @param busy The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the second job, in nanoseconds. Every
 *               first job has ended once it has.
 */
__EXTERN void
V3dSessionBusyRun(
    _Out_ struct V3dSessionBusy*         busy,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

/**
 * @brief Runs every step of the many-buffers test after the driver was
 * found, and then releases what the steps created, in reverse order, also
 * after a failure. many->Run.Result holds the outcome afterwards.
 *
 * @param many The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the job, in nanoseconds.
 */
__EXTERN void
V3dSessionManyRun(
    _Out_ struct V3dSessionMany*         many,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

#endif //!__V3D_SESSION_H__
