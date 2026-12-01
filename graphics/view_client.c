/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "view_client.h"
#include <assert.h>
#include <string.h>

oserr_t
GraphicsTestViewAttach(
    _Out_   struct GraphicsTestView* view,
    _In_    uuid_t                   group,
    _In_    const GrantToken_t*      token)
{
    uuid_t  previous;
    oserr_t status;

    memset(view, 0, sizeof(*view));
    view->Group = group;
    previous = GraphicsShmHostSwitchGroup(group);
    status = SHMAttachToken(token, &view->Attachment);
    GraphicsShmHostSwitchGroup(previous);
    if (status == OS_EOK) {
        view->Length = token->Options.Data.SHM.Length;
    }
    return status;
}

oserr_t
GraphicsTestViewMap(
    _InOut_ struct GraphicsTestView* view,
    _In_    unsigned int             access)
{
    uuid_t  previous;
    oserr_t status;

    previous = GraphicsShmHostSwitchGroup(view->Group);
    status = SHMMap(&view->Attachment, 0, view->Length, access);
    if (status == OS_EOK) {
        // A token attachment may get a new address on every map.
        view->Bytes = SHMBuffer(&view->Attachment);
    }
    GraphicsShmHostSwitchGroup(previous);
    return status;
}

oserr_t
GraphicsTestViewOpen(
    _InOut_ struct GraphicsTestView* view)
{
    uuid_t  previous;
    oserr_t status;

    previous = GraphicsShmHostSwitchGroup(view->Group);
    status = SHMAccessOpen(&view->Attachment, 0, view->Length, &view->Access);
    GraphicsShmHostSwitchGroup(previous);
    return status;
}

void
GraphicsTestViewSetup(
    _Out_   struct GraphicsTestView* view,
    _In_    uuid_t                   group,
    _In_    const GrantToken_t*      token,
    _In_    unsigned int             access)
{
    assert(GraphicsTestViewAttach(view, group, token) == OS_EOK);
    assert(GraphicsTestViewMap(view, access) == OS_EOK);
    assert(GraphicsTestViewOpen(view) == OS_EOK);
}

oserr_t
GraphicsTestViewBegin(
    _InOut_ struct GraphicsTestView* view,
    _In_    enum SHMCpuAccess        access)
{
    uuid_t  previous;
    oserr_t status;

    // A real client may wait here. The host model runs on one thread, so the
    // tests ask without waiting and act on OS_EBUSY themselves.
    previous = GraphicsShmHostSwitchGroup(view->Group);
    status = SHMAccessBeginCpu(&view->Access, access, SHMWaitNonBlocking, NULL);
    GraphicsShmHostSwitchGroup(previous);
    return status;
}

void
GraphicsTestViewEnd(
    _InOut_ struct GraphicsTestView* view)
{
    uuid_t  previous;
    oserr_t status;

    previous = GraphicsShmHostSwitchGroup(view->Group);
    status = SHMAccessEndCpu(&view->Access);
    GraphicsShmHostSwitchGroup(previous);
    assert(status == OS_EOK);
}

void
GraphicsTestViewRelease(
    _InOut_ struct GraphicsTestView* view)
{
    uuid_t  previous;
    oserr_t status;

    // A failure aborts the test, so the group needs no restore on that path.
    previous = GraphicsShmHostSwitchGroup(view->Group);
    status = SHMAccessClose(&view->Access);
    assert(status == OS_EOK);
    status = SHMRelease(&view->Attachment);
    assert(status == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    view->Bytes = NULL;
}

void
GraphicsTestViewExpect(
    _In_    const struct GraphicsTestView* view,
    _In_    size_t                         length,
    _In_    uint8_t                        value)
{
    size_t i;

    assert(view->Bytes != NULL && length <= view->Length);
    for (i = 0; i < length; i++) {
        assert(view->Bytes[i] == value);
    }
}
