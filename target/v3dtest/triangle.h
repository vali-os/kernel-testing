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
 * V3D board test, the triangle test: one triangle, drawn by a job that Mesa
 * made on the host and that the program sends as it is, with the GPU
 * addresses of the board filled in. Every line it logs starts with the
 * prefix the caller gives: "v3d-triangle:" for the first run,
 * "v3d-triangle-after-reset:" for the run after the reset test, and
 * "v3d-session-triangle:" for the run that sends the job as a session job.
 *
 * The job comes from the tables in triangle_job.h. The program loads them
 * (triangle_load.h), and checks the drawn target and logs its picture
 * (triangle_image.h). The parts every test shares are in test_run.h.
 */

#ifndef __V3D_TRIANGLE_H__
#define __V3D_TRIANGLE_H__

#include "test_run.h"
#include "triangle_image.h"
#include "triangle_load.h"

/**
 * @brief One run of the triangle test.
 * Run: The run: the transport, the session, what it holds and the result.
 * Job: The recorded job for the GPU version. NULL until the version step.
 * BufferCount, MappingCount: Buffers created and mapped so far, in the
 *          order of the job's buffers.
 * Buffers, Mappings: The references, by buffer of the job.
 * Addresses: The GPU address of each mapping, by buffer of the job.
 * FieldsSet: Address fields the loader set, over all buffers.
 * Outcome: The check of the target.
 */
struct V3dTriangle {
    struct V3dTestRun            Run;
    const struct V3dTriangleJob* Job;
    uint32_t                     BufferCount;
    uint32_t                     MappingCount;
    struct ctt_graphicsobjectref Buffers[V3D_TRIANGLE_MAX_BUFFERS];
    struct ctt_graphicsobjectref Mappings[V3D_TRIANGLE_MAX_BUFFERS];
    uint32_t                     Addresses[V3D_TRIANGLE_MAX_BUFFERS];
    uint32_t                     FieldsSet;
    struct V3dTriangleOutcome    Outcome;
};

/**
 * @brief Runs every step after the driver was found, and then releases what
 * the steps created, in reverse order, also after a failure. Every step logs
 * its result. triangle->Run.Result holds the outcome afterwards.
 *
 * @param triangle The run. Zeroed by the call.
 * @param prefix The start of every line of the run, for example
 *               "v3d-triangle". Must stay valid.
 * @param form The form of the job. A list job names every buffer of the
 *             job. A session job names none, and the run checks feature
 *             bit 9 first (V3dTestOpen).
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the job, in nanoseconds.
 */
__EXTERN void
V3dTriangleRun(
    _Out_ struct V3dTriangle*            triangle,
    _In_  const char*                    prefix,
    _In_  enum V3dTestJobForm            form,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs);

#endif //!__V3D_TRIANGLE_H__
