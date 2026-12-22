/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The graphics-end mode of the display board test
 * (testing/target/displaytest/graphics_end.c) against the V3D module on the
 * register model (v3d_program_fixture.h).
 *
 * The program and its child run in this process, each with its own
 * connection and so its own graphics session. The stand-in of the spawn runs
 * the child to its end. The child's session handle is closed only some
 * pauses of the program later, as processd closes the handles after it sent
 * child_exited. Until then the program's import must be refused, so a pass
 * shows that the session of the child ended through its handle.
 *
 * - The pass on V3D 4.2 and 7.1, with nothing left in the driver.
 * - A kernel that never closes the handle: the program gives up at its limit.
 * - A child that fails before its import, or ends another way than its case
 *   asks: the program imports nothing.
 * - A spawn or a wait that fails, and an image whose token was revoked.
 * - The command line of the child, written and read back, and the ones that
 *   must be refused.
 *
 * What the host cannot show: that processd starts the child without
 * capabilities and reports its end, and that the kernel closes the handles of
 * a process that ended. The board run shows them.
 */
#include "v3d_program_fixture.h"
#include "handle_host.h"
#include "shm_host.h"
#include "transport.h"
#include <graphics_end.h>
#include <os/convert/grants.h>
#include <os/grants.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Security group of the display module, which exports the image.
#define TEST_EXPORTER_GROUP 0x4400U
#define TEST_IMAGE_BYTES    65536U

// The process handle of the first child.
#define TEST_FIRST_CHILD 500U

// Pauses of the program before the child's handles are closed.
#define TEST_PAUSES 3U
#define TEST_NEVER  UINT32_MAX

/**
 * One case.
 * Image, Token, Wire: The exporter's attachment and its token.
 * Transport: What the program was given. The child gets a copy of it.
 * Program, Child: The runs of the two processes.
 * ChildClient: The child's connection.
 * Children: Children started. Spawned: The case each was started for.
 * EndHow, EndCode: How the last child ended.
 * Pauses: Pauses of the program since the last child ended.
 * PausesUntilClose: When the child's handle is closed, or TEST_NEVER.
 * SpawnAnswer, WaitAnswer: What the two calls answer.
 * EndOverride: The way processd reports the end, when OverrideEnd is set.
 */
static struct {
    OSHandle_t                     Image;
    GrantToken_t                   Token;
    struct sys_grant_token         Wire;
    const struct V3dTestTransport* Transport;
    struct V3dTestRun              Program;
    struct V3dTestRun              Child;
    gracht_client_t*               ChildClient;
    uint32_t                       Children;
    enum DisplaySessionEndCase     Spawned[DisplaySessionEndCases];
    enum DisplaySessionEndEnding   EndHow;
    int                            EndCode;
    uint32_t                       Pauses;
    uint32_t                       PausesUntilClose;
    uint64_t                       LastDeadline;
    uint64_t                       Clock;
    oserr_t                        SpawnAnswer;
    oserr_t                        WaitAnswer;
    bool                           OverrideEnd;
    enum DisplaySessionEndEnding   EndOverride;
    oserr_t                        Result;
} g_test;

/////////////////////////////////////////////////////////////////////////////
// The stand-ins of processd, the child's process and the clock.

/** The kernel closes the session handle of the last child. */
static void
__CloseChildHandles(void)
{
    if (g_test.Child.SessionHandle.ID != UUID_INVALID) {
        assert(GraphicsHandleHostClose((uuid_t)getpid(), g_test.Child.SessionHandle.ID) == OS_EOK);
        memset(&g_test.Child.SessionHandle, 0, sizeof(g_test.Child.SessionHandle));
    }
}

/**
 * The time of one pause of the program passes for the driver: two periods of
 * the module's worker, and its cleanup job when an ID waits.
 */
static void
__RunDriver(void)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);

    V3dModuleSteps(&g_v3dProgram.Module, 2);
    GraphicsShmHostSwitchGroup(previous);
}

static struct DisplayGraphicsEndCalls
__Calls(
    _In_ const struct V3dTestTransport* transport);

static oserr_t
__Spawn(
    void*                         context,
    enum DisplaySessionEndCase    which,
    const struct sys_grant_token* image,
    uuid_t*                       childOut)
{
    struct V3dTestTransport        transport = *g_test.Transport;
    struct DisplayGraphicsEndCalls calls = __Calls(&transport);
    struct sys_grant_token         received;
    enum DisplaySessionEndCase     receivedCase;
    char                           arguments[256];
    gracht_client_t*               program = g_v3dProgram.Client;

    (void)context;
    if (g_test.SpawnAnswer != OS_EOK) {
        return g_test.SpawnAnswer;
    }

    // The child gets its case and the token only through its command line.
    assert(DisplayGraphicsEndChildArguments(which, image, arguments, sizeof(arguments)) == OS_EOK);
    assert(DisplayGraphicsEndChildOptions(arguments, &receivedCase, &received) == OS_EOK);
    g_test.Spawned[g_test.Children] = receivedCase;

    // The fixture waits for replies on its one client, so that is the
    // child's while the child runs.
    g_test.ChildClient = GraphicsHostConnect(g_v3dProgram.Module.Name);
    assert(gracht_server_handle_event(g_v3dProgram.Module.Server, g_v3dProgram.Module.Listener, 0) == 0);
    g_v3dProgram.Client = g_test.ChildClient;
    transport.Client = g_test.ChildClient;
    DisplayGraphicsEndChildRun(&calls, &g_test.Child, receivedCase, &received);
    g_v3dProgram.Client = program;
    gracht_client_shutdown(g_test.ChildClient);
    g_test.Pauses = 0;
    if (g_test.PausesUntilClose == 0) {
        __CloseChildHandles();
        __RunDriver();
    }
    *childOut = TEST_FIRST_CHILD + g_test.Children++;
    return OS_EOK;
}

static oserr_t
__WaitExit(
    void*                           context,
    uuid_t                          child,
    uint64_t                        deadline,
    struct DisplaySessionEndReport* reportOut)
{
    (void)context;
    assert(child == TEST_FIRST_CHILD + g_test.Children - 1U);
    g_test.LastDeadline = deadline;
    if (g_test.WaitAnswer != OS_EOK) {
        return g_test.WaitAnswer;
    }
    reportOut->Ending = g_test.OverrideEnd ? g_test.EndOverride : g_test.EndHow;
    reportOut->ExitCode = g_test.EndCode;
    return OS_EOK;
}

static void
__End(void* context, enum DisplaySessionEndEnding how, int exitCode)
{
    (void)context;
    g_test.EndHow = how;
    g_test.EndCode = how == DisplaySessionEndCrashed ? -1 : exitCode;
}

static uint64_t
__Now(void* context)
{
    (void)context;
    return g_test.Clock;
}

static void
__Sleep(void* context, uint64_t nanoseconds)
{
    (void)context;
    assert(nanoseconds == DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS);
    g_test.Clock += nanoseconds;
    if (++g_test.Pauses == g_test.PausesUntilClose) {
        __CloseChildHandles();
    }
    __RunDriver();
}

static struct DisplayGraphicsEndCalls
__Calls(
    _In_ const struct V3dTestTransport* transport)
{
    struct DisplayGraphicsEndCalls calls = {
        .Context = NULL,
        .Transport = transport,
        .SpawnChild = __Spawn,
        .WaitChildExit = __WaitExit,
        .EndProcess = __End,
        .Now = __Now,
        .Sleep = __Sleep
    };
    return calls;
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

/** Starts the module and exports an image, as share_image does. */
static void
__Start(
    _In_ enum V3dModelGpu gpu)
{
    struct V3dProgramHooks hooks = { NULL, NULL };
    SHM_t                  parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = TEST_IMAGE_BYTES
    };
    GrantTokenOptions_t    options = { 0 };
    uuid_t                 previous;

    memset(&g_test, 0, sizeof(g_test));
    g_test.Clock = UINT64_C(1000000000);
    g_test.PausesUntilClose = TEST_PAUSES;
    V3dProgramStart(gpu, &hooks);
    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    assert(SHMCreate(&parameters, &g_test.Image) == OS_EOK);
    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeAny;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Length = TEST_IMAGE_BYTES;
    assert(OSGrantTokenCreate(g_test.Image.ID, &options, &g_test.Token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    assert(__ToSysGrantToken(&g_test.Token, &g_test.Wire) == OS_EOK);
}

static void
__RunMode(
    _In_ const struct V3dTestTransport* transport)
{
    struct DisplayGraphicsEndCalls calls = __Calls(transport);

    g_test.Transport = transport;
    g_test.Result = DisplayGraphicsEndRun(&calls, &g_test.Program, &g_test.Wire);
}

/**
 * Ends the child's process, if it did not end yet, and drops the image. Then
 * nothing of either process is left.
 */
static void
__Finish(
    _In_ bool revoked)
{
    uuid_t previous;

    __CloseChildHandles();
    __RunDriver();
    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    if (!revoked) {
        assert(OSGrantTokenRevoke(g_test.Token.ControlHandleID) == OS_EOK);
    }
    assert(SHMRelease(&g_test.Image) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    V3dProgramExpectNothingLeft(&g_test.Program);
    V3dProgramFinish();
}

static void
__Pass(
    _In_ enum V3dModelGpu gpu)
{
    __Start(gpu);
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EOK && g_test.Children == 2);
    assert(g_test.Spawned[0] == DisplaySessionEndExit && g_test.Spawned[1] == DisplaySessionEndCrash);
    assert(g_test.EndHow == DisplaySessionEndCrashed);

    // The program tried until the child's handle was closed, in both cases,
    // and once more: the driver allows no second import before.
    assert(g_test.Pauses == TEST_PAUSES);
    assert(g_test.Clock == UINT64_C(1000000000) + 2U * TEST_PAUSES * DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS);
    assert(g_test.LastDeadline == UINT64_C(1000000000) + TEST_PAUSES * DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS +
           DISPLAY_SESSION_END_CHILD_WAIT_NS);

    // The children closed nothing: every close came from the program.
    for (uint32_t i = 0; i < g_v3dProgram.ReleaseCount; i++) {
        assert(g_v3dProgram.Releases[i].Kind == V3dProgramReleasedSession && g_v3dProgram.Releases[i].Status == OS_EOK);
    }
    assert(g_v3dProgram.ReleaseCount == 2);
    __Finish(false);

    // The handle is closed before the program's first try.
    __Start(gpu);
    g_test.PausesUntilClose = 0;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EOK && g_test.Pauses == 0);
    __Finish(false);
}

static void
__Failures(void)
{
    // The session of the child never ends.
    __Start(V3dModelV42);
    g_test.PausesUntilClose = TEST_NEVER;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_ETIMEOUT && g_test.Children == 1);
    assert(g_test.Pauses == DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS / DISPLAY_GRAPHICS_END_IMPORT_PAUSE_NS);
    __Finish(false);

    // The child cannot import the image: it ends with exit(1), and the
    // program imports nothing.
    __Start(V3dModelV42);
    {
        uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

        assert(OSGrantTokenRevoke(g_test.Token.ControlHandleID) == OS_EOK);
        GraphicsShmHostSwitchGroup(previous);
    }
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EUNKNOWN && g_test.Children == 1);
    assert(g_test.EndHow == DisplaySessionEndExited && g_test.EndCode == 1);
    assert(g_v3dProgram.ReleaseCount == 0 && g_test.Pauses == 0);
    __Finish(true);

    // The child of the exit case crashed.
    __Start(V3dModelV42);
    g_test.OverrideEnd = true;
    g_test.EndOverride = DisplaySessionEndCrashed;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EUNKNOWN && g_v3dProgram.ReleaseCount == 0);
    __Finish(false);

    // No child, or no report of its end.
    __Start(V3dModelV42);
    g_test.SpawnAnswer = OS_EPERMISSIONS;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EPERMISSIONS && g_test.LastDeadline == 0);
    __Finish(false);
    __Start(V3dModelV42);
    g_test.WaitAnswer = OS_ETIMEOUT;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_ETIMEOUT && g_v3dProgram.ReleaseCount == 0);
    __Finish(false);

    // The program's own session cannot be closed.
    __Start(V3dModelV42);
    g_v3dProgram.RefusedRelease = V3dProgramReleasedSession;
    V3dProgramRun(__RunMode);
    assert(g_test.Result == OS_EUNKNOWN && g_test.Children == 1);
    __Finish(false);
}

static void
__CommandLine(void)
{
    static const char          option[] = "--image-token ";
    struct sys_grant_token     token;
    struct sys_grant_token     read;
    enum DisplaySessionEndCase which = DisplaySessionEndCases;
    char                       line[256];
    char                       full[256];
    char*                      digits;

    memset(&token, 0, sizeof(token));
    token.version = GRANT_TOKEN_VERSION;
    token.export_id = 0xfedcba98U;
    token.secret3 = 0x01234567U;
    assert(DisplayGraphicsEndChildArguments(DisplaySessionEndCrash, &token, line, sizeof(line)) == OS_EOK);
    assert(strstr(line, "--api-path /service/displaytest-graphics-child-crash --graphics-end-child crash ") == line);
    assert(DisplayGraphicsEndChildOptions(line, &which, &read) == OS_EOK);
    assert(which == DisplaySessionEndCrash && memcmp(&read, &token, sizeof(token)) == 0);

    // The whole line, with the path processd puts before it, fits the 255
    // characters that displaytest.c reads, and is no line of the other mode.
    assert(snprintf(full, sizeof(full), "/initfs/services/displaytest.dll %s", line) < (int)sizeof(full));
    assert(DisplayGraphicsEndChildOptions(full, &which, &read) == OS_EOK);
    assert(DisplaySessionEndChildCase(full, &which) == OS_ENOENT);
    assert(DisplayGraphicsEndChildOptions("--api-path /service/displaytest", &which, &read) == OS_ENOENT);
    assert(DisplayGraphicsEndChildOptions("--session-end-child crash", &which, &read) == OS_ENOENT);

    // An unknown case, no token, a cut one, one digit too many, and a digit
    // that is none.
    assert(DisplayGraphicsEndChildOptions("--graphics-end-child crashed", &which, &read) == OS_EINVALPARAMS);
    assert(DisplayGraphicsEndChildOptions("--graphics-end-child crash", &which, &read) == OS_EINVALPARAMS);
    digits = strstr(line, option) + strlen(option);
    digits[strlen(digits) - 1U] = '\0';
    assert(DisplayGraphicsEndChildOptions(line, &which, &read) == OS_EINVALPARAMS);
    strcat(line, "00");
    assert(DisplayGraphicsEndChildOptions(line, &which, &read) == OS_EINVALPARAMS);
    digits[strlen(digits) - 1U] = '\0';
    digits[3] = 'g';
    assert(DisplayGraphicsEndChildOptions(line, &which, &read) == OS_EINVALPARAMS);

    // Every buffer that is too small is refused.
    assert(DisplayGraphicsEndChildArguments(DisplaySessionEndExit, &token, full, 16) == OS_EBUFFER);
    assert(DisplayGraphicsEndChildArguments(DisplaySessionEndExit, &token, full, 160) == OS_EBUFFER);
}

int
main(void)
{
    __Pass(V3dModelV42);
    __Pass(V3dModelV71);
    __Failures();
    __CommandLine();
    puts("displaytest graphics-end: both cases, a session that never ends, failed children, failed calls and the "
         "command line passed");
    return 0;
}
