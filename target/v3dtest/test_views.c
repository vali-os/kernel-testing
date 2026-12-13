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
 * V3D board test: client views. See test_views.h.
 */

#include <ddk/utils.h>
#include <os/convert/grants.h>
#include <os/shm.h>
#include <string.h>

#include "test_calls.h"
#include "test_views.h"

/**
 * How far a view is set up. Each value includes the ones before it. A view of
 * a run that makes no access calls (V3dTestViewsAnyTime) stops at
 * __ViewMapped.
 */
enum __ViewState {
    __ViewDetached,
    __ViewAttached,
    __ViewMapped,
    __ViewAccessOpen
};

/**
 * One client view.
 * State: How far it is set up.
 * Attachment: The program's attachment of the token.
 * Access: The program's CPU access session on the attachment. Valid in
 *         __ViewAccessOpen only.
 * Bytes, Length: The mapping, valid from __ViewMapped on.
 */
struct __View {
    enum __ViewState        State;
    OSHandle_t              Attachment;
    struct SHMAccessSession Access;
    uint8_t*                Bytes;
    size_t                  Length;
};

/**
 * @brief Undoes a view in reverse order: closes the access session, then
 * releases the attachment, which also removes the mapping. Goes on after a
 * failure, so the attachment is not kept for a failed close.
 * @return OS_EOK, or the first error.
 */
static oserr_t
__ViewClose(
    _In_    struct V3dTestRun* run,
    _InOut_ struct __View*     view)
{
    oserr_t firstError = OS_EOK;
    oserr_t status;

    if (view->State == __ViewAccessOpen) {
        status = SHMAccessClose(&view->Access);
        if (status != OS_EOK) {
            ERROR("%s: closing the CPU access session of a view failed: %u", run->Result.Prefix, status);
            firstError = status;
        }
    }
    if (view->State >= __ViewAttached) {
        status = SHMRelease(&view->Attachment);
        if (status != OS_EOK) {
            ERROR("%s: releasing the attachment of a view failed: %u", run->Result.Prefix, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
    }
    view->State = __ViewDetached;
    view->Bytes = NULL;
    return firstError;
}

/**
 * @brief Exports a view of a buffer, attaches it and maps it. In a run with
 * access calls it also opens a CPU access session over all of it. Undoes what
 * it did on failure.
 *
 * @param run The run.
 * @param step The step the view belongs to, for the result.
 * @param buffer The buffer.
 * @param access READ, or READ_WRITE to write through the view.
 * @param viewOut Receives the view.
 * @return OS_EOK, or the error of the part that failed. The result of the
 *         run names the failure.
 */
static oserr_t
__ViewOpen(
    _In_  struct V3dTestRun*                  run,
    _In_  enum V3dTestStep                    step,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _In_  enum ctt_graphicsviewaccess         access,
    _Out_ struct __View*                      viewOut)
{
    struct sys_grant_token wireToken;
    GrantToken_t           token;
    unsigned int           mapAccess = SHM_ACCESS_READ;
    oserr_t                status;

    memset(viewOut, 0, sizeof(*viewOut));
    status = V3dCallExportView(run, buffer, access, &wireToken);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "export_buffer_view answered %u", status);
        return status;
    }
    status = __FromSysGrantToken(&wireToken, &token);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "the driver sent a token that is not valid");
        return status;
    }

    status = SHMAttachToken(&token, &viewOut->Attachment);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "attaching the view token failed: %u", status);
        return status;
    }
    viewOut->State = __ViewAttached;
    viewOut->Length = token.Options.Data.SHM.Length;

    if (access == CTT_GRAPHICSVIEWACCESS_READ_WRITE) {
        mapAccess |= SHM_ACCESS_WRITE;
    }
    status = SHMMap(&viewOut->Attachment, 0, viewOut->Length, mapAccess);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "mapping the view failed: %u", status);
        (void)__ViewClose(run, viewOut);
        return status;
    }
    viewOut->State = __ViewMapped;
    viewOut->Bytes = SHMBuffer(&viewOut->Attachment);
    if (viewOut->Bytes == NULL) {
        V3dTestFail(&run->Result, step, OS_EUNKNOWN, "the mapped view has no address");
        (void)__ViewClose(run, viewOut);
        return OS_EUNKNOWN;
    }

    // Feature bit 3: the view is used without access calls, so no session.
    if (run->Views == V3dTestViewsAnyTime) {
        return OS_EOK;
    }
    status = SHMAccessOpen(&viewOut->Attachment, 0, viewOut->Length, &viewOut->Access);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "opening CPU access on the view failed: %u", status);
        (void)__ViewClose(run, viewOut);
        return status;
    }
    viewOut->State = __ViewAccessOpen;
    return OS_EOK;
}

/**
 * @brief Closes a view at the end of a step. A failure here is recorded on
 * the step, after any earlier failure.
 */
static oserr_t
__ViewFinish(
    _In_    struct V3dTestRun* run,
    _In_    enum V3dTestStep   step,
    _InOut_ struct __View*     view)
{
    oserr_t status;

    status = __ViewClose(run, view);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "closing the view failed: %u", status);
    }
    return status;
}

/**
 * @brief Opens a view and checks that it holds at least length bytes.
 * Records a failure at step otherwise.
 */
static oserr_t
__ViewOpenFor(
    _In_  struct V3dTestRun*                  run,
    _In_  enum V3dTestStep                    step,
    _In_  const struct ctt_graphicsobjectref* buffer,
    _In_  enum ctt_graphicsviewaccess         access,
    _In_  const char*                         name,
    _In_  size_t                              length,
    _Out_ struct __View*                      viewOut)
{
    oserr_t status;

    status = __ViewOpen(run, step, buffer, access, viewOut);
    if (status != OS_EOK) {
        return status;
    }
    if (viewOut->Length < length) {
        V3dTestFail(&run->Result, step, OS_EBUFFER, "the view of the %s is %zu bytes, too short", name,
                    viewOut->Length);
        (void)__ViewFinish(run, step, viewOut);
        return OS_EBUFFER;
    }
    return OS_EOK;
}

/**
 * @brief Begins CPU access on a view, when the view has an access session.
 * A view of a run without access calls has none, and nothing happens.
 * @return OS_EOK, or the error of SHMAccessBeginCpu.
 */
static oserr_t
__ViewBeginCpu(
    _InOut_ struct __View*    view,
    _In_    enum SHMCpuAccess access)
{
    if (view->State != __ViewAccessOpen) {
        return OS_EOK;
    }
    return SHMAccessBeginCpu(&view->Access, access, SHMWaitNonBlocking, NULL);
}

/**
 * @brief Ends CPU access on a view, when the view has an access session.
 * @return OS_EOK, or the error of SHMAccessEndCpu.
 */
static oserr_t
__ViewEndCpu(
    _InOut_ struct __View* view)
{
    if (view->State != __ViewAccessOpen) {
        return OS_EOK;
    }
    return SHMAccessEndCpu(&view->Access);
}

oserr_t
V3dTestWriteBuffer(
    _InOut_ struct V3dTestRun*                  run,
    _In_    enum V3dTestStep                    step,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    const char*                         name,
    _In_    size_t                              length,
    _In_    V3dTestViewWork                     work,
    _In_    void*                               context)
{
    struct __View view;
    oserr_t       worked;
    oserr_t       status;

    status = __ViewOpenFor(run, step, buffer, CTT_GRAPHICSVIEWACCESS_READ_WRITE, name, length, &view);
    if (status != OS_EOK) {
        return status;
    }

    status = __ViewBeginCpu(&view, SHMCpuAccessWrite);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "beginning CPU access failed: %u", status);
        (void)__ViewFinish(run, step, &view);
        return status;
    }
    worked = work(context, view.Bytes, view.Length);
    status = __ViewEndCpu(&view);
    if (worked != OS_EOK) {
        // The work recorded its failure. CPU access still ends before the
        // view closes, and a failure of that is only logged.
        if (status != OS_EOK) {
            ERROR("%s: ending CPU access after a failed write failed: %u", run->Result.Prefix, status);
        }
        (void)__ViewFinish(run, step, &view);
        return worked;
    }
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, step, status, "ending CPU access failed: %u", status);
        (void)__ViewFinish(run, step, &view);
        return status;
    }
    return __ViewFinish(run, step, &view);
}

oserr_t
V3dTestReadBuffer(
    _InOut_ struct V3dTestRun*                  run,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    const char*                         name,
    _In_    size_t                              length,
    _In_    V3dTestViewWork                     work,
    _In_    void*                               context)
{
    struct __View view;
    oserr_t       worked;
    oserr_t       status;

    status = __ViewOpenFor(run, V3dTestStepReadBack, buffer, CTT_GRAPHICSVIEWACCESS_READ, name, length, &view);
    if (status != OS_EOK) {
        return status;
    }

    status = __ViewBeginCpu(&view, SHMCpuAccessRead);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepReadBack, status, "beginning CPU access failed: %u", status);
        (void)__ViewFinish(run, V3dTestStepReadBack, &view);
        return status;
    }
    NOTICE("%s: read-back: ok", run->Result.Prefix);
    worked = work(context, view.Bytes, view.Length);
    status = __ViewEndCpu(&view);
    if (status != OS_EOK) {
        V3dTestFail(&run->Result, V3dTestStepReadBack, status, "ending CPU access failed: %u", status);
        (void)__ViewFinish(run, V3dTestStepReadBack, &view);
        return status;
    }

    status = __ViewFinish(run, V3dTestStepReadBack, &view);
    if (status != OS_EOK) {
        return status;
    }
    return worked;
}
