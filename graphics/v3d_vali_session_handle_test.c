/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The session handle in the V3D device layer of Mesa for Vali: every open
 * imports the token of the reply, the layer holds the handle until after
 * close, and a process that ends without closing its device leaves no
 * session behind. The service hears nothing of a connection that ends, as on
 * the Vali link, so only the handle can end a session whose close was lost.
 */
#include "v3d_vali_fixture.h"
#include "handle_host_os.h"
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TEST_BUFFER_BYTES 4096U

/** Nothing of a session is left in the service. */
static void
__ExpectNoSession(void)
{
    assert(V3DTestBackend()->LiveContexts == 0);
    assert(V3DTestBackend()->Gpu.LiveMappings == 0);
}

/** An open holds one handle, and the close lets go of it after the session. */
static void
__OpenAndClose(void)
{
    struct V3DTestDevice               first;
    struct V3DTestDevice               second;
    struct GraphicsHandleHostResource* resource;

    V3DTestStart("handle");
    V3DTestOpenOrAbort(&first);
    resource = GraphicsHandleHostLast();
    assert(g_graphicsHandleHost.LiveReferences == 1 && resource->Token == GraphicsHandleHostTokenUsed);
    V3DTestOpenOrAbort(&second);
    assert(g_graphicsHandleHost.LiveReferences == 2 && g_graphicsHandleHost.Creates == 2);

    V3DTestClose(&first);
    assert(g_graphicsHandleHost.LiveReferences == 1 && resource->RevokeCalls == 1);
    assert(resource->State == GraphicsHandleHostResourceRead);
    V3DTestClose(&second);
    assert(g_graphicsHandleHost.LiveReferences == 0);

    // Both sessions had closed before their handles.
    assert(g_v3dTest.SessionsEndedByHandle == 0);
    __ExpectNoSession();
    V3DTestStop();
}

/**
 * The reply of open is lost: the second one names the same session and
 * token, and the import works.
 */
static void
__LostReply(void)
{
    struct V3DTestDevice device;

    V3DTestStart("handle-lost");
    g_v3dTest.SkipReplies = 1;
    g_v3dTest.LoseReplies = 1;
    V3DTestOpenOrAbort(&device);
    assert(g_graphicsHandleHost.Creates == 1 && g_graphicsHandleHost.LiveReferences == 1);
    V3DTestClose(&device);
    __ExpectNoSession();
    V3DTestStop();
}

/**
 * A token that is not valid or cannot be imported fails the open, and the
 * layer closes the session again. It got no handle, so it releases none. The
 * service has two session slots, so a third open shows that they are free.
 */
static void
__ImportFails(void)
{
    struct V3DTestDevice device;
    uint32_t             errors;
    uint32_t             i;

    V3DTestStart("handle-import");
    for (i = 0; i < 3; i++) {
        errors = g_v3dValiLogErrors;
        g_graphicsHandleHost.FailImport = OS_EOOM;
        errno = 0;
        assert(V3DTestOpen(&device) == -1 && errno == ENOMEM);
        assert(g_v3dValiLogErrors == errors + 1);
        assert(GraphicsHandleHostLast()->RevokeCalls == 1);
    }
    for (i = 0; i < 3; i++) {
        g_v3dTest.ReplyFault = V3DTestReplyBadSessionToken;
        errno = 0;
        assert(V3DTestOpen(&device) == -1 && errno == EPROTO);
        assert(GraphicsHandleHostLast()->RevokeCalls == 1);
    }
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;
    assert(g_graphicsHandleHost.LiveReferences == 0 && g_graphicsHandleHostOs.ReleaseCalls == 0);
    V3DTestOpenOrAbort(&device);
    V3DTestClose(&device);
    assert(g_graphicsHandleHostOs.ReleaseCalls == 1);
    __ExpectNoSession();
    V3DTestStop();
}

/**
 * The service refuses the context after the handle was imported. The open
 * fails, and the layer closes the session and then releases the handle. A
 * third open shows that both session slots are free.
 */
static void
__ContextRefused(void)
{
    struct V3DTestDevice               device;
    struct GraphicsHandleHostResource* resource;
    uint32_t                           i;

    V3DTestStart("handle-context");
    V3DTestBackend()->FailCreate = true;
    for (i = 0; i < 3; i++) {
        errno = 0;
        assert(V3DTestOpen(&device) == -1 && errno == ENOMEM);
        resource = GraphicsHandleHostLast();
        assert(g_graphicsHandleHost.Creates == i + 1);
        assert(resource->Token == GraphicsHandleHostTokenGone && resource->RevokeCalls == 1);
        assert(g_graphicsHandleHost.LiveReferences == 0 && g_graphicsHandleHostOs.ReleaseCalls == i + 1);
        assert(resource->State == GraphicsHandleHostResourceRead);
    }

    // Each session had closed before its handle.
    assert(g_v3dTest.SessionsEndedByHandle == 0);
    V3DTestBackend()->FailCreate = false;
    V3DTestOpenOrAbort(&device);
    V3DTestClose(&device);
    __ExpectNoSession();
    V3DTestStop();
}

/**
 * The service cannot be reached at close, so neither the release of the
 * context nor the close arrives. The layer still lets go of the handle, and
 * that ends the session.
 */
static void
__CloseIsLost(void)
{
    struct V3DTestDevice device;

    V3DTestStart("handle-close");
    V3DTestOpenOrAbort(&device);
    g_v3dTest.FailPrepares = 4;
    errno = 0;
    assert(v3d_vali_device_close(device.Fd) == -1 && errno == EIO);
    assert(g_v3dTest.FailPrepares == 0);
    assert(g_graphicsHandleHost.LiveReferences == 0 && g_v3dTest.SessionsEndedByHandle == 1);
    __ExpectNoSession();
    V3DTestStop();
}

/**
 * The process ends with its device open, a buffer mapped and a job running.
 * The kernel closes the handle, and the service frees everything once the
 * job has ended.
 */
static void
__ProcessEnds(void)
{
    struct V3DTestDevice               device;
    struct GraphicsHandleHostResource* resource;
    uint32_t                           buffer;

    V3DTestStart("handle-process");
    V3DTestOpenOrAbort(&device);
    resource = GraphicsHandleHostLast();
    buffer = V3DTestCreateBuffer(device.Fd, TEST_BUFFER_BYTES, NULL);
    (void)V3DTestFill(&device, buffer, 64, 0x5a, 4);
    assert(V3DTestBackend()->Gpu.LiveMappings == 1);

    assert(GraphicsHandleHostEndGroup((uuid_t)getpid()) == 1);
    V3DTestSettle();
    assert(g_v3dTest.SessionsEndedByHandle == 1 && resource->RevokeCalls == 1);
    __ExpectNoSession();

    // The test process goes on, so the layer closes its device. The service
    // knows nothing of it any more, and the kernel does not know the handle.
    assert(v3d_vali_device_close(device.Fd) == -1);
    V3DTestStop();
}

int
main(void)
{
    __OpenAndClose();
    __LostReply();
    __ImportFails();
    __ContextRefused();
    __CloseIsLost();
    __ProcessEnds();
    puts("v3d vali session handles: import, a lost reply, failed imports, a refused context, a lost "
         "close and the end of the process passed");
    return 0;
}
