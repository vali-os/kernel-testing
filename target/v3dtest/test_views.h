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
 * V3D board test: writing and reading buffers through client views.
 *
 * A view is the program's own mapping of a buffer's storage, made from a
 * token the driver exports (export_buffer_view). A write or a read opens a
 * view, begins CPU access, lets a function of the test write or read the
 * bytes, ends CPU access and closes the view again, all in one step.
 *
 * Why CPU access ends before a job is submitted: the cache work for the GPU
 * happens when the driver begins its device use of the buffer, and that
 * waits for CPU access to end. After the job has ended, the driver has ended
 * its device use, so a read sees what the GPU wrote.
 */

#ifndef __V3D_TEST_VIEWS_H__
#define __V3D_TEST_VIEWS_H__

#include "test_run.h"

/**
 * @brief Writes or reads the bytes of a view.
 *
 * @param context The context the test passed in.
 * @param bytes The mapped view, at least the length the test asked for.
 * @param length Length of the view in bytes.
 * @return OS_EOK, or an error after the function recorded the failure in the
 *         result of the run.
 */
typedef oserr_t (*V3dTestViewWork)(void* context, uint8_t* bytes, size_t length);

/**
 * @brief Writes a buffer through a read and write view.
 *
 * @param run The run.
 * @param step The step the write belongs to, for the result.
 * @param buffer The buffer.
 * @param name How a failure names the buffer, for example "list buffer".
 * @param length The bytes the work needs. A shorter view is a failure.
 * @param work Writes the bytes, inside CPU write access.
 * @param context Passed to work.
 * @return OS_EOK, or the error of the part that failed, which the result
 *         names.
 */
__EXTERN oserr_t
V3dTestWriteBuffer(
    _InOut_ struct V3dTestRun*                  run,
    _In_    enum V3dTestStep                    step,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    const char*                         name,
    _In_    size_t                              length,
    _In_    V3dTestViewWork                     work,
    _In_    void*                               context);

/**
 * @brief Reads a buffer through a read only view. Logs "read-back: ok" once
 * CPU access has begun, before the work runs. The work's answer is returned
 * after the view was closed without a failure.
 *
 * @param run The run.
 * @param buffer The buffer.
 * @param name How a failure names the buffer, for example "target".
 * @param length The bytes the work needs. A shorter view is a failure.
 * @param work Reads the bytes, inside CPU read access.
 * @param context Passed to work.
 * @return OS_EOK, the error of the part of the view that failed (recorded at
 *         the read-back step), or the work's error.
 */
__EXTERN oserr_t
V3dTestReadBuffer(
    _InOut_ struct V3dTestRun*                  run,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    const char*                         name,
    _In_    size_t                              length,
    _In_    V3dTestViewWork                     work,
    _In_    void*                               context);

#endif //!__V3D_TEST_VIEWS_H__
