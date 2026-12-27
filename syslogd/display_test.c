/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * The log of syslogd on an image of a display driver, on a host (machine.h):
 * - A driver that comes before syslogd asks, after it asked, and never.
 * - The session, the image, and what is drawn between presented and released.
 * - A client that takes the screen, and a list of modes that changes.
 * - The mode of the console.
 * - A console that starts without a framebuffer of the firmware.
 * - Every call that fails or has no answer, and a driver that comes back.
 * - The order of the locks, and the callers of inhibit.
 * - A display that shows a copy of the image, and the rows that syslogd names for it.
 */

#include <stddef.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "machine.h"
#include "reader.h"
#include "screen.h"
#include "screen_session.h"

extern const uint32_t g_fontHeight;

#define MODE(width, height, hertz) { .Width = (width), .Height = (height), .RefreshRate = (hertz) * 1000U }
#define PREFERRED(width, height, hertz) \
    { .Width = (width), .Height = (height), .RefreshRate = (hertz) * 1000U, .Flags = DISPLAY_MODE_PREFERRED }

// Ends a case that hangs, in seconds of the host. A case takes less than one.
#define CASE_SECONDS 30

// Runs a case in a process of its own, as syslogd starts once in a process and keeps its
// state in static variables. A leak or a failed check fails the case.
#define RUN(statement) do { \
    int   __status; \
    pid_t __child; \
    fflush(NULL); \
    __child = fork(); \
    CHECK(__child >= 0); \
    if (__child == 0) { \
        alarm(CASE_SECONDS); \
        statement; \
        exit(0); \
    } \
    CHECK(waitpid(__child, &__status, 0) == __child); \
    if (!WIFEXITED(__status) || WEXITSTATUS(__status) != 0) { \
        fprintf(stderr, "the case failed: %s\n", #statement); \
        exit(1); \
    } \
} while (0)

// The console of most cases. Small, so a full redraw is quick.
#define WIDTH  640U
#define HEIGHT 160U

// The framebuffer of the firmware. A line has the multiple of bytes that images have.
#define BOOT_WIDTH  720U
#define BOOT_HEIGHT 120U

static const struct DisplayMode g_modes[] = { PREFERRED(WIDTH, HEIGHT, 60), MODE(800, 200, 60) };

static const struct MachineOptions g_noFramebuffer = { .KernelSerial = true };
static const struct MachineOptions g_firmware = {
    .BootWidth = BOOT_WIDTH, .BootHeight = BOOT_HEIGHT, .KernelSerial = true
};

// The calls of syslogd at a start with g_modes: subscribe, get_device, open, get_output,
// two get_mode, create_image and apply_state.
#define START_CALLS       8U
#define GET_OUTPUT_CALL   4U
#define GET_MODE_CALL     5U
#define CREATE_IMAGE_CALL 7U
// The calls of one more try when the image is there: get_output, two get_mode and
// apply_state.
#define CALLS_OF_APPLY    4U

/** A client that controls the display, next to syslogd. */
struct Client {
    struct DisplayTestPeer       Peer;
    struct ctt_displaysessionref Session;
    struct ctt_displayobjectref  Image;
};

static void
__OpenClient(
    _Out_ struct Client* client)
{
    DisplayTestConnect(&g_machine.Display, &client->Peer);
    CHECK(DisplayTestOpen(&g_machine.Display, &client->Peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL,
                          &client->Session) == OS_EOK);
    CHECK(DisplayTestImportSessionToken(&g_machine.Display, &client->Peer) == OS_EOK);
}

// Applies a picture of the client in a mode of the list. The scaler has not taken it yet.
static void
__ClientApplies(
    _InOut_ struct Client* client,
    _In_    uint32_t       mode,
    _In_    uint64_t       creationId)
{
    const struct DisplayMode*          chosen = &g_machine.Display.Backend.Modes[0][mode];
    struct ctt_displayimagedescription description = DisplayTestDescription(chosen->Width, chosen->Height);
    struct ctt_displaystate            state;
    struct sys_grant_token             token;
    uint64_t                           size;

    CHECK(DisplayTestCreateImage(&g_machine.Display, &client->Peer, &client->Session, creationId, &description,
                                 &client->Image, &token, &size) == OS_EOK);
    state = DisplayTestShowState(mode, &client->Image);
    state.ListNumber = g_machine.Display.Backend.Outputs[0].ListNumber;
    CHECK(DisplayTestApplyState(&g_machine.Display, &client->Peer, &client->Session, 0, &state) == OS_EOK);
}

// Shows a picture of the client in a mode of the list.
static void
__ClientShows(
    _InOut_ struct Client* client,
    _In_    uint32_t       mode,
    _In_    uint64_t       creationId)
{
    __ClientApplies(client, mode, creationId);
    MachineFrame();
    CHECK(MachineScreen() == NULL);
}

static void
__DropClient(
    _In_ struct Client* client)
{
    gracht_client_shutdown(client->Peer.Client);
    client->Peer.Client = NULL;
}

static bool
__ScreenShows(
    _In_ uint32_t    width,
    _In_ uint32_t    height,
    _In_ const char* text)
{
    const uint8_t* pixels = MachineScreen();

    return pixels != NULL && MachineFindLine(pixels, width, height, text) >= 0;
}

// Starts syslogd and a display, and lets the console come on the screen.
static void
__StartShown(
    _In_ const struct MachineOptions* options)
{
    MachineStart(options);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(100);
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
}

/** A copy of memory, and whether the memory changed since. */
struct Snapshot {
    const uint8_t* Memory;
    uint8_t*       Copy;
    size_t         Size;
};

static struct Snapshot
__TakeSnapshot(
    _In_ const uint8_t* memory,
    _In_ size_t         size)
{
    struct Snapshot snapshot = { .Memory = memory, .Copy = malloc(size), .Size = size };

    CHECK(memory != NULL && snapshot.Copy != NULL);
    memcpy(snapshot.Copy, memory, size);
    return snapshot;
}

static bool
__IsUnchanged(
    _InOut_ struct Snapshot* snapshot)
{
    bool same = memcmp(snapshot->Copy, snapshot->Memory, snapshot->Size) == 0;

    free(snapshot->Copy);
    snapshot->Copy = NULL;
    return same;
}

/**
 * The driver registered before syslogd asked. syslogd opens one session, makes one image
 * and applies it. Nothing is drawn before presented. Then every row is, also the lines
 * from before the display.
 */
static void
__TestDisplayBeforeAsking(void)
{
    struct MachineOptions options = g_noFramebuffer;

    options.DevicedAfter = 500;
    MachineStart(&options);
    JobsRun(100);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "early line");
    MachineStartDisplay(g_modes, 2);
    JobsRun(300);
    CHECK(g_machine.Calls == 0);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING);
    JobsRun(300);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);

    CHECK(g_machine.Calls == START_CALLS);
    CHECK(g_machine.Display.Control.ConsoleCalls == 1 && g_machine.Display.Control.Calls == 0);
    CHECK(g_machine.Display.Backend.CreateCalls == 1 && g_machine.Display.Backend.ApplyCalls == 1);
    CHECK(MachineMappings() == 1);

    // The scaler has not taken the list. The new image is still as the driver made it.
    for (uint32_t i = 0; i < g_displayOsHost.Attachments[0].Length; i++) {
        CHECK(g_displayOsHost.Attachments[0].Bytes[i] == 0);
    }
    CHECK(MachineScreen() == NULL);
    MachineFrame();
    CHECK(MachineScreenMode() == 0);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "early line"));
    CHECK(MachineLogged("console image 1 is on the screen"));

    // A new line is drawn without any call or event.
    MachineLog(OSSYSLOGLEVEL_DEBUG, "a later line");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "a later line"));
    CHECK(g_machine.Calls == START_CALLS);
    CHECK(g_machine.RefusedEvents == 0 && g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
}

/** The driver registers after syslogd asked, which deviced only tells a subscriber. */
static void
__TestDisplayAfterAsking(void)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "first line");
    JobsRun(5000);
    CHECK(g_machine.Calls == 0);
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "first line"));

    // The same driver again, and another display, change nothing.
    MachineAnnounceDisplay();
    JobsRun(100);
    CHECK(g_machine.Calls == START_CALLS);
    ScreenOutputDriverFound(MACHINE_DISPLAY_DEVICE + 1, 99, SERVICE_CTT_DISPLAY_ID);
    ScreenOutputDeviceRemoved(MACHINE_DISPLAY_DEVICE + 1);
    JobsRun(2000);
    CHECK(g_machine.Calls == START_CALLS && ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(MachineLogged("display 8 is not used"));
    MachineStop();
}

/**
 * A machine without a display driver draws into the framebuffer of the firmware as it
 * always did. A device of another contract is not taken for a display.
 */
static void
__TestNoDisplay(void)
{
    MachineStart(&g_firmware);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "on the firmware");
    MachineAnnounceSerial();
    JobsRun(3000);
    ScreenOutputDriverFound(MACHINE_DISPLAY_DEVICE, 99, (uint16_t)(SERVICE_CTT_DISPLAY_ID ^ 0x0100));
    MachineLog(OSSYSLOGLEVEL_DEBUG, "and a second one");
    JobsRun(3000);
    CHECK(MachineFindLine(g_machine.BootPixels, BOOT_WIDTH, BOOT_HEIGHT, "on the firmware") == 0);
    CHECK(MachineFindLine(g_machine.BootPixels, BOOT_WIDTH, BOOT_HEIGHT, "and a second one") > 0);
    CHECK(g_machine.Calls == 0 && ScreenOutputGetState() == SCREEN_OUTPUT_WAITING);
    CHECK(g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_STOPPED);
}

/**
 * Without a framebuffer and without a display nothing reads the log for the screen. The
 * event loop, the start of the service, the serial output and the screen output are the
 * only jobs.
 */
static void
__TestNothingToDrawOn(void)
{
    MachineStart(&g_noFramebuffer);
    JobsRun(3000);
    CHECK(JobsQueued() == 4);
    CHECK(MachineLogged("no 16 or 32 bit boot framebuffer"));
    MachineStop();
}

/**
 * The start of a board. The console draws into the framebuffer of the firmware until the
 * display module stops it, and never again after that.
 */
static void
__TestHandover(void)
{
    struct Snapshot firmware;

    MachineStart(&g_firmware);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "on the firmware");
    JobsRun(100);
    CHECK(MachineFindLine(g_machine.BootPixels, BOOT_WIDTH, BOOT_HEIGHT, "on the firmware") == 0);

    CHECK(MachineInhibit(MachineCallerDisplayModule) == OS_EOK);
    firmware = __TakeSnapshot(g_machine.BootPixels, BOOT_WIDTH * 4 * BOOT_HEIGHT);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "while the screen is dark");
    JobsRun(100);

    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "on the firmware"));
    CHECK(__ScreenShows(WIDTH, HEIGHT, "while the screen is dark"));

    // Neither the end of the image nor an uninhibit brings the firmware's framebuffer
    // back.
    MachineRemoveDevice(MACHINE_DISPLAY_DEVICE);
    JobsRun(100);
    CHECK(MachineMappings() == 0);
    MachineUninhibit(MachineCallerDisplayModule);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "nowhere to draw");
    JobsRun(1000);
    CHECK(__IsUnchanged(&firmware));
    CHECK(g_machine.Errors == 0);
    MachineStop();
}

enum EndKind {
    EndClose,
    EndDied
};

/**
 * A client takes the screen. syslogd stops drawing with released, keeps the lines that
 * come, and draws them when the client has ended or died. It makes no call for it.
 */
static void
__TestClient(
    _In_ uint32_t     mode,
    _In_ enum EndKind end)
{
    struct Client   client = { 0 };
    struct Snapshot console;
    const uint8_t*  pixels;

    __StartShown(&g_firmware);
    pixels = MachineScreen();
    __OpenClient(&client);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "a client is open");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "a client is open"));

    __ClientShows(&client, mode, 1);
    CHECK(MachineLogged("console image 1 is off the screen"));
    console = __TakeSnapshot(pixels, WIDTH * 4 * HEIGHT);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "behind the client");
    JobsRun(2000);
    CHECK(__IsUnchanged(&console));

    if (end == EndClose) {
        CHECK(DisplayTestClose(&g_machine.Display, &client.Peer, &client.Session) == OS_EOK);
        DisplayTestHandleRelease(&g_machine.Display.Handles, client.Peer.SessionHandle);
    } else {
        CHECK(DisplayTestCloseSessionHandle(&g_machine.Display, &client.Peer) == OS_EOK);
    }
    JobsRun(100);
    MachineFrame();
    CHECK(MachineScreen() == pixels && MachineScreenMode() == 0);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "behind the client"));
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
    CHECK(g_machine.Calls == START_CALLS && g_machine.Display.Backend.CreateCalls == 1 + 1);
    __DropClient(&client);
    MachineStop();
}

/** The list changed and the console keeps its mode size. The image is used again. */
static void
__TestSameConsoleMode(void)
{
    static const struct DisplayMode changed[] = { MODE(800, 200, 60), PREFERRED(WIDTH, HEIGHT, 50) };
    const uint8_t*                  pixels;

    __StartShown(&g_firmware);
    pixels = MachineScreen();
    MachineChangeModes(changed, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(MachineScreen() == pixels && MachineScreenMode() == 1);
    CHECK(MachineMappings() == 1 && g_machine.Display.Backend.CreateCalls == 1);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "in the new mode");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "in the new mode"));
    MachineStop();
}

/**
 * The list changed and the console gets another size. The old image is given back only
 * after its released event. The text is read again from the start of the log.
 */
static void
__TestOtherConsoleMode(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };
    char                            line[32];
    const uint8_t*                  old;

    __StartShown(&g_firmware);
    old = MachineScreen();

    // More lines than the old size has rows, and less than the new one has. The old
    // screen has lost the first of them.
    for (int i = 0; i < 12; i++) {
        snprintf(&line[0], sizeof(line), "line %d", i);
        MachineLog(OSSYSLOGLEVEL_DEBUG, &line[0]);
    }
    JobsRun(50);
    CHECK(!__ScreenShows(WIDTH, HEIGHT, "line 0"));
    CHECK(__ScreenShows(WIDTH, HEIGHT, "line 11"));

    MachineChangeModes(changed, 1);
    JobsRun(1000);
    CHECK(MachineMappings() == 2);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 2);

    // The old image is on the screen until the scaler took the new one, so the console
    // still draws on it.
    MachineLog(OSSYSLOGLEVEL_DEBUG, "last on the old one");
    JobsRun(50);
    CHECK(MachineScreen() == old && __ScreenShows(WIDTH, HEIGHT, "last on the old one"));

    MachineFrame();
    CHECK(MachineScreen() != NULL && MachineScreen() != old);
    CHECK(__ScreenShows(800, 200, "line 1"));
    CHECK(__ScreenShows(800, 200, "last on the old one"));
    CHECK(MachineMappings() == 1);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 1);
    CHECK(MachineLogged("console image 1 is released"));
    MachineLog(OSSYSLOGLEVEL_DEBUG, "on the new one");
    JobsRun(50);
    CHECK(__ScreenShows(800, 200, "on the new one"));
    CHECK(g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
}

/**
 * The list changes twice before the scaler takes anything. The image of the second list was
 * never on the screen and is given back, but the scaler has its list. So the driver has no
 * room for a third image. The console waits for an event and applies the last list then.
 */
static void
__TestTwoChanges(void)
{
    static const struct DisplayMode second[] = { PREFERRED(800, 200, 60) };
    static const struct DisplayMode third[] = { PREFERRED(700, 180, 60) };

    __StartShown(&g_firmware);
    MachineChangeModes(second, 1);
    JobsRun(100);
    MachineChangeModes(third, 1);
    JobsRun(5000);
    CHECK(MachineMappings() == 1);
    CHECK(MachineLogged("both console images are in use"));
    MachineFrame();
    MachineFrame();
    CHECK(MachineMappings() == 1);
    CHECK(__ScreenShows(700, 180, "before the display"));
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 1);
    CHECK(g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
}

/** Only the width or only the height of the console mode changes. */
static void
__TestOneSideChanges(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    struct DisplayMode changed[] = { PREFERRED(width, height, 60) };

    __StartShown(&g_firmware);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(width, height, "before the display"));
    CHECK(MachineMappings() == 1 && g_machine.Errors == 0);
    MachineStop();
}

/**
 * The list goes to another size and back before the scaler takes anything. The image of
 * the other size is given back, but the scaler still has its list, so the driver has no
 * room for a third one. The event that ends this comes before syslogd sees that answer. No
 * other event follows, so syslogd must try again without one.
 */
static void
__TestEventsDuringCreate(void)
{
    static const struct DisplayMode second[] = { PREFERRED(800, 200, 60) };
    static const struct DisplayMode third[] = { PREFERRED(700, 180, 60) };

    __StartShown(&g_firmware);
    MachineChangeModes(second, 1);
    JobsRun(100);
    MachineChangeModes(g_modes, 2);
    JobsRun(100);
    CHECK(MachineMappings() == 1);

    // get_output, one get_mode and create_image.
    g_machine.AnswerHookAt = g_machine.Calls + 3;
    g_machine.AnswerHook   = MachineTakeList;
    MachineChangeModes(third, 1);
    JobsRun(100);
    CHECK(MachineLogged("both console images are in use"));
    MachineFrame();
    CHECK(__ScreenShows(700, 180, "before the display"));
    CHECK(MachineMappings() == 1 && g_machine.Errors == 0);
    MachineStop();
}

/** A client has the screen while the list changes. The console comes back in its new mode. */
static void
__TestChangeBehindClient(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };
    struct Client                   client = { 0 };

    __StartShown(&g_firmware);
    __OpenClient(&client);
    __ClientShows(&client, 0, 1);
    MachineChangeModes(changed, 1);
    JobsRun(100);

    // The old image was not on the screen, so no event will come for it.
    CHECK(MachineMappings() == 1);
    CHECK(MachineScreen() == NULL);
    CHECK(DisplayTestClose(&g_machine.Display, &client.Peer, &client.Session) == OS_EOK);
    DisplayTestHandleRelease(&g_machine.Display.Handles, client.Peer.SessionHandle);
    MachineFrame();
    CHECK(__ScreenShows(800, 200, "before the display"));
    __DropClient(&client);
    MachineStop();
}

static void
__ChangeOnce(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    MachineChangeModes(changed, 1);
}

/**
 * The driver has answered with an error. The session is open and nothing is mapped. A
 * minute without an event brings no call.
 */
static void
__CheckKept(
    _In_ uint32_t calls)
{
    uint32_t warnings = g_machine.Warnings;

    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(MachineLogged("the console could not be applied"));
    CHECK(warnings == 1);
    CHECK(MachineMappings() == 0);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 0);
    JobsRun(60 * 1000);
    CHECK(g_machine.Calls == calls && g_machine.Warnings == warnings);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(g_machine.Display.Handles.CreateCalls == 1 && g_machine.Display.Handles.ReportedCount == 0);
}

// The next change of the output brings the console on the screen, in the same session.
static void
__CheckComesBack(void)
{
    MachineChangeModes(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
    CHECK(MachineMappings() == 1);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 1);
    CHECK(g_machine.Display.Control.ConsoleCalls == 1 && g_machine.Display.Handles.CreateCalls == 1);
}

/**
 * The list changes while the console applies: apply_state answers OS_ENOENT, and the
 * console reads the modes again. The image it made for the old list is given back.
 */
static void
__TestChangeDuringApply(void)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(100);

    g_machine.HookAt   = CREATE_IMAGE_CALL;
    g_machine.CallHook = __ChangeOnce;
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(MachineLogged("the modes of the display changed"));
    CHECK(__ScreenShows(800, 200, "before the display"));
    CHECK(MachineMappings() == 1);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 1);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    MachineStop();
}

// The driver answers OS_ENOENT to every apply_state and sends no event.
static void
__RefuseEveryApply(void)
{
    g_machine.Display.Backend.FailApply = OS_ENOENT;
    g_machine.HookAt = g_machine.Calls + CALLS_OF_APPLY;
}

/**
 * OS_ENOENT without a change of the output: three tries and no more. The session stays, and
 * the next change of the output tries again.
 */
static void
__TestThreeTries(void)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(100);
    g_machine.HookAt   = START_CALLS;
    g_machine.CallHook = __RefuseEveryApply;
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    CHECK(g_machine.Display.Backend.ApplyCalls == 3);
    __CheckKept(g_machine.Calls);
    g_machine.CallHook = NULL;
    __CheckComesBack();
    MachineStop();
}

/** One list of modes, and the mode the console takes from it. */
struct ModeCase {
    struct DisplayMode Modes[DISPLAY_TEST_MODES];
    uint32_t           Count;
    uint32_t           Expected;
};

// The lists of modes and the choice for each.
static const struct ModeCase g_modeCases[] = {
    // The preferred mode is small enough.
    { { PREFERRED(1280, 720, 60), MODE(1920, 1080, 60) }, 2, 0 },
    { { MODE(1024, 768, 60), PREFERRED(1920, 1080, 60) }, 2, 1 },
    { { MODE(1920, 1080, 60), PREFERRED(1920, 1080, 50) }, 2, 1 },
    // It is larger, and the list has 1920x1080 at 60 Hz, also as 59.94 Hz.
    { { PREFERRED(3840, 2160, 30), MODE(1920, 1080, 60) }, 2, 1 },
    { { MODE(1920, 1080, 60), PREFERRED(3840, 2160, 60) }, 2, 0 },
    { { PREFERRED(2560, 1440, 60), { .Width = 1920, .Height = 1080, .RefreshRate = 59940 } }, 2, 1 },
    // Only the width or only the height is larger.
    { { PREFERRED(2560, 1080, 60), MODE(1920, 1080, 60) }, 2, 1 },
    { { PREFERRED(1920, 1200, 60), MODE(1920, 1080, 60) }, 2, 1 },
    // It is larger, and the list has nothing to put in its place.
    { { MODE(1280, 720, 60), PREFERRED(3840, 2160, 30) }, 2, 1 },
    { { MODE(1920, 1080, 50), PREFERRED(3840, 2160, 30) }, 2, 1 },
    { { MODE(1080, 1920, 60), PREFERRED(3840, 2160, 30) }, 2, 1 },
    // No mode has the mark.
    { { MODE(1024, 768, 60), MODE(1920, 1080, 60) }, 2, 0 },
    { { MODE(3840, 2160, 30), MODE(1920, 1080, 60) }, 2, 1 },
    // The list of a monitor that gives none.
    { { PREFERRED(1024, 768, 60), MODE(640, 480, 60) }, 2, 0 }
};
#define MODE_CASES (sizeof(g_modeCases) / sizeof(g_modeCases[0]))

static void
__TestConsoleMode(
    _In_ const struct ModeCase* mode)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "in the right mode");
    JobsRun(50);
    MachineStartDisplay(mode->Modes, mode->Count);
    JobsRun(50);
    MachineFrame();
    CHECK(MachineScreen() != NULL && MachineScreenMode() == mode->Expected);
    CHECK(__ScreenShows(mode->Modes[mode->Expected].Width, mode->Modes[mode->Expected].Height,
                        "in the right mode"));
    MachineStop();
}

/**
 * An output without a mode, or with one that has no room for text. The console waits for
 * another list.
 */
static void
__TestUnusableMode(
    _In_ uint32_t count)
{
    static const struct DisplayMode tiny[] = { PREFERRED(16, 8, 60) };

    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(50);
    MachineStartDisplay(tiny, count);
    JobsRun(5000);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(g_machine.Display.Backend.CreateCalls == 0 && g_machine.Warnings == 1);
    MachineChangeModes(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
    MachineStop();
}

/**
 * The image cannot be made for lack of memory, in the driver or in syslogd. The session
 * stays, and the next change of the output tries again.
 */
static void
__TestNoMemory(
    _In_ int kind)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(50);
    MachineStartDisplay(g_modes, 2);
    if (kind == 0) {
        g_machine.Display.Backend.FailCreate = OS_EOOM;
    } else {
        g_displayOsHost.FailMap = OS_EOOM;
    }
    JobsRun(5000);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(MachineMappings() == 0 && g_machine.Display.Backend.ApplyCalls == 0);
    CHECK(DisplayTestLiveStorages(&g_machine.Display.Backend) == 0);
    CHECK(MachineLogged("the console could not be applied"));

    MachineChangeModes(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
    MachineStop();
}

/**
 * A console without a framebuffer of the firmware starts with the first image. It shows
 * the last lines of the log, also when the kernel has dropped older ones by then.
 */
static void
__TestLateConsole(void)
{
    char line[32];

    MachineStart(&g_noFramebuffer);
    for (int i = 0; i < 100; i++) {
        snprintf(&line[0], sizeof(line), "line %d", i);
        MachineLog(OSSYSLOGLEVEL_DEBUG, &line[0]);
    }
    JobsRun(1000);
    MachineTrimLog(20);
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "line 99"));
    CHECK(__ScreenShows(WIDTH, HEIGHT, "line 95"));
    CHECK(!__ScreenShows(WIDTH, HEIGHT, "line 50"));
    MachineStop();
}

/** What goes wrong with one call of syslogd. */
enum CallFault {
    CallFaultNotSent,
    CallFaultNoAnswer
};

/**
 * One call of the start cannot be sent, or gets no answer. The session is dropped, nothing
 * stays mapped and nothing is drawn. The serial port goes on. When the driver is announced
 * again, the console comes on the screen.
 */
static void
__TestFailedCall(
    _In_ enum CallFault fault,
    _In_ uint32_t       call)
{
    struct MachineOptions options = { 0 };
    uint64_t              start;

    MachineStart(&options);
    MachineAnnounceSerial();
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(100);
    if (fault == CallFaultNotSent) {
        g_machine.FailCallAt = call;
    } else {
        g_machine.LoseAnswerAt = call;
    }
    MachineStartDisplay(g_modes, 2);
    start = JobsNow();
    JobsRun(5000);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "serial goes on");
    JobsRun(100);
    CHECK(strstr(&g_machine.Wire[0], "serial goes on") != NULL);
    CHECK(ScreenOutputGetState() ==
          (fault == CallFaultNotSent ? SCREEN_OUTPUT_WAITING : SCREEN_OUTPUT_CONNECTED));

    // The wait for an answer ends after its limit and no later.
    JobsRun((uint32_t)(start + SCREEN_SESSION_ANSWER_MS + 300U - JobsNow()));
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING);
    CHECK(MachineMappings() == 0);
    CHECK(MachineLogged("waiting for a display driver"));
    CHECK(!MachineLogged("the console could not be applied"));

    MachineAnnounceDisplay();
    JobsRun(200);
    MachineFrame();
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display"));
    MachineStop();
}

/** The driver refuses the console session. */
static void
__TestRefusedOpen(void)
{
    MachineStart(&g_noFramebuffer);
    JobsRun(50);
    MachineStartDisplayQuietly(g_modes, 2);
    g_machine.Display.Control.RefusedEndpoint = (uint64_t)g_machine.Syslogd.Endpoint;
    g_machine.Display.Control.RefusedStatus   = OS_EPERMISSIONS;
    MachineAnnounceDisplay();
    JobsRun(100);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING && g_machine.Calls == 3);
    MachineStop();
}

/** The handle of the session cannot be imported. The session is closed again. */
static void
__TestNoSessionHandle(void)
{
    MachineStart(&g_noFramebuffer);
    JobsRun(50);
    MachineStartDisplayQuietly(g_modes, 2);
    g_displayOsHost.FailImport = OS_EOOM;
    MachineAnnounceDisplay();
    JobsRun(100);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING && g_machine.Calls == 4);
    MachineAnnounceDisplay();
    JobsRun(100);
    MachineFrame();
    CHECK(MachineScreen() != NULL);
    MachineStop();
}

/**
 * The answer of create_image names less memory than the image needs. The image is given
 * back, and the session stays.
 */
static void
__TestShortImage(void)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(50);
    MachineStartDisplay(g_modes, 2);
    g_machine.ShortImage = true;
    JobsRun(100);
    CHECK(g_machine.Display.Backend.ApplyCalls == 0);
    __CheckKept(g_machine.Calls);
    __CheckComesBack();
    MachineStop();
}

static oserr_t* g_failure;

// The service refuses the call that was just sent, as its backend fails.
static void
__FailBackend(void)
{
    *g_failure = OS_EUNKNOWN;
}

/** A call after the open, and what makes the driver answer it with an error. */
struct RefusedCall {
    uint32_t Call;
    size_t   Failure;
};

#define FAILURE(name) offsetof(struct DisplayTestBackend, name)

static const struct RefusedCall g_refusedCalls[] = {
    { GET_OUTPUT_CALL, FAILURE(FailDescribe) },
    { GET_MODE_CALL, FAILURE(FailDescribe) },
    { CREATE_IMAGE_CALL, FAILURE(FailCreate) },
    { START_CALLS, FAILURE(FailApply) },
    { START_CALLS, FAILURE(FailSwitch) }
};
#define REFUSED_CALLS (sizeof(g_refusedCalls) / sizeof(g_refusedCalls[0]))

/**
 * The driver answers one call with an error. syslogd keeps the session and sends no close.
 * An image that was made for the try is given back. The next change of the output tries
 * again, and nothing else does.
 */
static void
__TestRefusedCall(
    _In_ const struct RefusedCall* refused)
{
    MachineStart(&g_noFramebuffer);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(50);
    g_failure          = (oserr_t*)((uint8_t*)&g_machine.Display.Backend + refused->Failure);
    g_machine.HookAt   = refused->Call;
    g_machine.CallHook = __FailBackend;
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);

    // Only an image that was made is given back, with one more call.
    CHECK(g_machine.Calls == refused->Call + (refused->Call == START_CALLS ? 1U : 0U));
    __CheckKept(g_machine.Calls);
    __CheckComesBack();
    MachineStop();
}

/**
 * The driver refuses to apply the console again while it is on the screen. The picture and
 * its image stay, and the console draws on.
 */
static void
__TestRefusedWhileShown(void)
{
    const uint8_t* pixels;

    __StartShown(&g_firmware);
    pixels = MachineScreen();
    g_machine.Display.Backend.FailApply = OS_EUNKNOWN;
    MachineChangeModes(g_modes, 2);
    JobsRun(1000);
    CHECK(MachineLogged("the console could not be applied"));
    MachineLog(OSSYSLOGLEVEL_DEBUG, "still drawn");
    JobsRun(50);
    CHECK(MachineScreen() == pixels && __ScreenShows(WIDTH, HEIGHT, "still drawn"));
    CHECK(MachineMappings() == 1 && g_machine.Display.Backend.CreateCalls == 1);
    MachineChangeModes(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(MachineScreen() == pixels && __ScreenShows(WIDTH, HEIGHT, "still drawn"));
    MachineStop();
}

/** The driver refuses to take an image back. syslogd has let go of it and goes on. */
static void
__TestRefusedRelease(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    __StartShown(&g_firmware);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    g_machine.RefuseRelease = true;
    MachineFrame();
    CHECK(MachineLogged("releasing console image 1 failed"));
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);
    CHECK(MachineMappings() == 1 && __ScreenShows(800, 200, "before the display"));
    MachineStop();
}

/** The release of the old image cannot be sent. The driver is gone, so the session ends. */
static void
__TestLostRelease(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    __StartShown(&g_firmware);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    g_machine.FailCallAt = g_machine.Calls + 1;
    MachineFrame();
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING);
    CHECK(MachineMappings() == 0);
    MachineStop();
}

/**
 * The size changes after the kernel has dropped old lines. The console starts with the
 * oldest line that is left, and does not say that lines were never shown.
 */
static void
__TestDroppedBeforeNewSize(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    __StartShown(&g_firmware);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "the oldest line left");
    MachineTrimLog(1);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    MachineFrame();
    CHECK(MachineScreen() != NULL && MachineFindLine(MachineScreen(), 800, 200, "the oldest line left") == 0);
    MachineStop();
}

/**
 * The display module ends and says nothing. syslogd goes on drawing into its memory, which
 * stays mapped. A new driver of the same device gets a new session, and the old image is
 * gone.
 */
static void
__TestDriverComesBack(void)
{
    __StartShown(&g_firmware);
    MachineEndDisplay();
    MachineLog(OSSYSLOGLEVEL_DEBUG, "nobody sees this");
    JobsRun(3000);
    CHECK(MachineMappings() == 1);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_CONNECTED);

    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    CHECK(MachineLogged("has a new driver"));
    CHECK(MachineMappings() == 1);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "nobody sees this"));
    MachineStop();
}

/** The driver hangs while the console is on the screen. The next call has no answer. */
static void
__TestDriverHangs(void)
{
    __StartShown(&g_firmware);
    g_machine.Driver = MachineDriverHanging;
    ScreenOutputChanged(0);
    JobsRun(SCREEN_SESSION_ANSWER_MS - 1000);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "still drawn");
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "still drawn"));
    JobsRun(2 * SCREEN_SESSION_ANSWER_MS);
    CHECK(ScreenOutputGetState() == SCREEN_OUTPUT_WAITING);
    CHECK(MachineMappings() == 0);
    g_machine.Driver = MachineDriverServing;
    JobsRun(100);
    MachineAnnounceDisplay();
    JobsRun(100);
    // The first list turns the picture of the old session off, the second is the console.
    MachineFrame();
    MachineFrame();
    CHECK(__ScreenShows(WIDTH, HEIGHT, "still drawn"));
    MachineStop();
}

static oserr_t  g_moduleAnswer;
static uint64_t g_moduleTook;

// A display module that starts stops the console with its own lock held
// (ctt_driver_register_device_invocation), and every request waits for that lock.
static void
__ModuleStartsAgain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uint64_t start;

    (void)argument;
    (void)cancellationToken;
    start          = JobsNow();
    g_moduleAnswer = MachineInhibitFromModule();
    g_moduleTook   = JobsNow() - start;
}

static void
__InhibitWhileCalling(void)
{
    g_moduleAnswer = OS_EUNKNOWN;
    CHECK(usched_job_queue(__ModuleStartsAgain, NULL) != UUID_INVALID);
}

/**
 * The display module calls inhibit while a call of syslogd waits for it. The answer comes
 * at once for every call of the start. The machine checks at each call that syslogd holds
 * no lock.
 */
static void
__TestInhibitDuringCall(
    _In_ uint32_t call)
{
    MachineStart(&g_firmware);
    JobsRun(100);
    g_machine.HookAt   = call;
    g_machine.CallHook = __InhibitWhileCalling;
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    CHECK(g_moduleAnswer == OS_EOK && g_moduleTook == 0);
    MachineFrame();
    CHECK(MachineScreen() != NULL);
    MachineStop();
}

/** inhibit and uninhibit with the console image, and a caller that may not. */
static void
__TestInhibitOnImage(void)
{
    struct Snapshot snapshot;

    __StartShown(&g_firmware);
    CHECK(MachineInhibit(MachineCallerOther) == OS_EPERMISSIONS);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "nobody may stop this");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "nobody may stop this"));

    CHECK(MachineInhibit(MachineCallerDisplayModule) == OS_EOK);
    snapshot = __TakeSnapshot(MachineScreen(), WIDTH * 4 * HEIGHT);
    MachineUninhibit(MachineCallerOther);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "held back");
    JobsRun(100);
    CHECK(__IsUnchanged(&snapshot));
    MachineUninhibit(MachineCallerDisplayModule);
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "held back"));
    MachineStop();
}

/** Events that are not for the console change nothing. */
static void
__TestForeignEvents(void)
{
    struct ctt_displayobjectref foreign = { .Slot = 1, .Generation = 9999, .Type = 1 };
    struct Snapshot             snapshot;

    __StartShown(&g_firmware);
    snapshot = __TakeSnapshot(MachineScreen(), WIDTH * 4 * HEIGHT);
    ScreenOutputPresented(0, &foreign);
    ScreenOutputReleased(&foreign);
    ScreenOutputChanged(1);
    JobsRun(100);
    CHECK(__IsUnchanged(&snapshot));
    CHECK(g_machine.Calls == START_CALLS);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "goes on");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "goes on"));
    MachineStop();
}

static const struct MachineOptions g_copying = { .KernelSerial = true, .Copies = true };

// The pixel row at which a text row of the console begins.
static uint32_t
__TextTop(
    _In_ uint32_t row)
{
    return FRAMEBUFFER_MARGIN + row * g_fontHeight;
}

// Tells whether the last call named these rows.
static bool
__LastRowsAre(
    _In_ uint32_t firstRow,
    _In_ uint32_t rowCount)
{
    return g_machine.Rows.FirstRow == firstRow && g_machine.Rows.RowCount == rowCount;
}

// Tells whether the screen has every pixel of the console image.
static bool
__ScreenHasImage(void)
{
    const uint8_t* image = MachineImage();

    return image != NULL && memcmp(MachineScreen(), image, WIDTH * 4U * HEIGHT) == 0;
}

/**
 * The first draw after presented names every row, a later one the rows it drew. Nothing is
 * sent while nothing is drawn.
 */
static void
__TestNamedRows(void)
{
    uint32_t sent;
    int      row;

    MachineStart(&g_copying);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "before the display");
    JobsRun(100);
    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    CHECK(g_machine.Rows.Sent == 0);

    // One round of the reader. The lines about presented can come in the next one.
    MachineTakeList();
    CHECK(!__ScreenShows(WIDTH, HEIGHT, "before the display"));
    g_machine.Rows.Sent = 0;
    JobsRun(25);
    CHECK(g_machine.Rows.Sent >= 1);
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "before the display") && __ScreenHasImage());

    sent = g_machine.Rows.Sent;
    JobsRun(5000);
    CHECK(g_machine.Rows.Sent == sent);

    MachineLog(OSSYSLOGLEVEL_DEBUG, "one more line");
    JobsRun(50);
    row = MachineFindLine(MachineScreen(), WIDTH, HEIGHT, "one more line");
    CHECK(row > 0 && g_machine.Rows.Sent == sent + 1);
    CHECK(__LastRowsAre(__TextTop((uint32_t)row), g_fontHeight));

    // The kernel's own trace lines are read and not drawn.
    MachineLog(OSSYSLOGLEVEL_TRACE, "never drawn");
    JobsRun(50);
    CHECK(g_machine.Rows.Sent == sent + 1 && __ScreenHasImage());
    CHECK(g_machine.Calls == START_CALLS && g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
}

/** The text scrolls: every text row is named. An uninhibit clears the margins as well. */
static void
__TestNamedRowsOfFullDraws(void)
{
    char     line[32];
    uint32_t rows = (HEIGHT - 2 * FRAMEBUFFER_MARGIN) / g_fontHeight;

    __StartShown(&g_copying);
    for (uint32_t i = 0; i < 2 * rows; i++) {
        snprintf(&line[0], sizeof(line), "line %u", i);
        MachineLog(OSSYSLOGLEVEL_DEBUG, &line[0]);
        JobsRun(50);
    }
    CHECK(__LastRowsAre(__TextTop(0), rows * g_fontHeight) && __ScreenHasImage());

    CHECK(MachineInhibit(MachineCallerDisplayModule) == OS_EOK);
    g_machine.Rows.Sent = 0;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "held back");
    JobsRun(100);
    CHECK(g_machine.Rows.Sent == 0);
    MachineUninhibit(MachineCallerDisplayModule);
    JobsRun(50);
    CHECK(g_machine.Rows.Sent == 1 && __LastRowsAre(0, HEIGHT) && __ScreenHasImage());
    MachineStop();
}

/** A display whose image is the screen hears of no rows, and neither does one before it. */
static void
__TestNoRowsWithoutTheBit(void)
{
    __StartShown(&g_firmware);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "drawn on the screen itself");
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "drawn on the screen itself"));
    CHECK(g_machine.Rows.Sent == 0 && g_machine.Rows.Failed == 0);
    MachineStop();
}

/**
 * A client has the screen. No rows are named until the console is back, and then all of
 * them are.
 */
static void
__TestNoRowsBehindClient(void)
{
    struct Client client = { 0 };

    __StartShown(&g_copying);
    __OpenClient(&client);
    __ClientShows(&client, 0, 1);
    JobsRun(100);
    g_machine.Rows.Sent = 0;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "behind the client");
    JobsRun(2000);
    CHECK(g_machine.Rows.Sent == 0 && g_machine.Rows.Failed == 0);

    CHECK(DisplayTestClose(&g_machine.Display, &client.Peer, &client.Session) == OS_EOK);
    DisplayTestHandleRelease(&g_machine.Display.Handles, client.Peer.SessionHandle);
    MachineTakeList();
    JobsRun(1);
    JobsRun(25);
    CHECK(g_machine.Rows.Sent >= 1);
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "behind the client") && __ScreenHasImage());
    __DropClient(&client);
    MachineStop();
}

/**
 * The link has no room for some draws. Their rows are sent as one range once there is room,
 * without another draw. The log gets one line, which is drawn as well.
 */
static void
__TestRowsWaitForRoom(void)
{
    uint32_t warnings;
    int      first;
    int      last;

    __StartShown(&g_copying);
    JobsRun(100);
    warnings            = g_machine.Warnings;
    g_machine.Rows.Sent = 0;
    g_machine.Rows.NoRoom = true;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "first of the burst");
    JobsRun(100);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "last of the burst");
    JobsRun(3000);
    CHECK(g_machine.Rows.Sent == 0 && g_machine.Rows.Failed > 2);
    CHECK(g_machine.Warnings == warnings + 1);
    CHECK(MachineLogged("the rows drawn on console image 1 could not be sent"));
    CHECK(!__ScreenShows(WIDTH, HEIGHT, "first of the burst"));

    // One wait of the reader is enough.
    g_machine.Rows.NoRoom = false;
    JobsRun(25);
    CHECK(g_machine.Rows.Sent == 1 && __ScreenHasImage());
    first = MachineFindLine(MachineScreen(), WIDTH, HEIGHT, "first of the burst");
    last  = MachineFindLine(MachineScreen(), WIDTH, HEIGHT, "last of the burst");

    // The warning of syslogd is between the two.
    CHECK(first > 0 && last > first + 1);
    CHECK(__LastRowsAre(__TextTop((uint32_t)first), (uint32_t)(last - first + 1) * g_fontHeight));
    JobsRun(3000);
    CHECK(g_machine.Rows.Sent == 1);

    // The next time without room is worth a line again.
    g_machine.Rows.NoRoom = true;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "another burst");
    JobsRun(1000);
    CHECK(g_machine.Warnings == warnings + 2);
    g_machine.Rows.NoRoom = false;
    JobsRun(100);
    CHECK(__ScreenHasImage());
    MachineStop();
}

/** Rows wait for room when a client takes the screen. They are not sent any more. */
static void
__TestWaitingRowsBehindClient(void)
{
    struct Client client = { 0 };

    __StartShown(&g_copying);
    __OpenClient(&client);
    JobsRun(100);
    g_machine.Rows.NoRoom = true;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "waits for room");
    JobsRun(100);
    CHECK(g_machine.Rows.Failed != 0);

    // The released event reaches syslogd before the reader runs again.
    __ClientApplies(&client, 0, 1);
    MachineTakeList();
    g_machine.Rows.Sent   = 0;
    g_machine.Rows.Failed = 0;
    g_machine.Rows.NoRoom = false;
    JobsRun(1000);
    CHECK(g_machine.Rows.Sent == 0 && g_machine.Rows.Failed == 0);

    CHECK(DisplayTestClose(&g_machine.Display, &client.Peer, &client.Session) == OS_EOK);
    DisplayTestHandleRelease(&g_machine.Display.Handles, client.Peer.SessionHandle);
    MachineFrame();
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "waits for room") && __ScreenHasImage());
    __DropClient(&client);
    MachineStop();
}

static void
__ReleaseFirstImage(void)
{
    struct ctt_displayobjectref first = { .Slot = 1, .Generation = 1, .Type = CTT_DISPLAYOBJECTTYPE_IMAGE };

    ScreenOutputReleased(&first);
}

/** The image leaves the screen while its rows are on their way. They are not kept. */
static void
__TestImageLeavesDuringSend(void)
{
    uint32_t warnings;

    __StartShown(&g_copying);
    JobsRun(100);
    warnings              = g_machine.Warnings;
    g_machine.Rows.NoRoom = true;
    g_machine.Rows.Hook   = __ReleaseFirstImage;
    MachineLog(OSSYSLOGLEVEL_DEBUG, "too late");
    JobsRun(2000);
    CHECK(MachineLogged("console image 1 is off the screen"));
    CHECK(g_machine.Rows.Failed == 1 && g_machine.Warnings == warnings);
    MachineStop();
}

/** The console gets an image of another size. Its first draw names every row of it. */
static void
__TestRowsOfNewImage(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    __StartShown(&g_copying);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    MachineLog(OSSYSLOGLEVEL_DEBUG, "still on the old one");
    JobsRun(50);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "still on the old one"));
    MachineFrame();
    JobsRun(100);
    CHECK(__ScreenShows(800, 200, "still on the old one"));
    CHECK(memcmp(MachineScreen(), MachineImage(), 800U * 4U * 200U) == 0);
    CHECK(g_machine.Errors == 0 && g_machine.Warnings == 0);
    MachineStop();
}

/**
 * presented of a new image comes before released of the old one, so both count as shown
 * for a moment. Only the image that was drawn on gets its rows named. The rows of the
 * other size could lie outside the old one.
 */
static void
__TestRowsOfTwoShownImages(void)
{
    static const struct DisplayMode changed[] = { PREFERRED(800, 200, 60) };

    // display-common numbers the images of a service from 1 on.
    struct ctt_displayobjectref second = { .Slot = 2, .Generation = 2, .Type = CTT_DISPLAYOBJECTTYPE_IMAGE };

    __StartShown(&g_copying);
    MachineChangeModes(changed, 1);
    JobsRun(100);
    g_machine.Rows.Sent = 0;
    ScreenOutputPresented(0, &second);
    CHECK(MachineLogged("console image 2 is on the screen"));
    JobsRun(100);
    CHECK(g_machine.Rows.Sent == 1 && __LastRowsAre(0, 200));
    MachineFrame();
    JobsRun(100);
    CHECK(__ScreenShows(800, 200, "before the display") && g_machine.Warnings == 0);
    MachineStop();
}

/**
 * The driver ends and says nothing. The rows cannot be sent, which is one line in the log
 * and no more. The next driver gets every row.
 */
static void
__TestRowsWithoutDriver(void)
{
    uint32_t warnings;

    __StartShown(&g_copying);
    JobsRun(100);
    warnings = g_machine.Warnings;
    MachineEndDisplay();
    MachineLog(OSSYSLOGLEVEL_DEBUG, "nobody sees this");
    JobsRun(3000);
    CHECK(g_machine.Warnings == warnings + 1 && g_machine.Rows.Failed > 1);

    MachineStartDisplay(g_modes, 2);
    JobsRun(100);
    MachineFrame();
    JobsRun(100);
    CHECK(__ScreenShows(WIDTH, HEIGHT, "nobody sees this") && __ScreenHasImage());
    MachineStop();
}

int
main(void)
{
    RUN(__TestDisplayBeforeAsking());
    RUN(__TestDisplayAfterAsking());
    RUN(__TestNoDisplay());
    RUN(__TestNothingToDrawOn());
    RUN(__TestHandover());
    for (uint32_t mode = 0; mode < 2; mode++) {
        RUN(__TestClient(mode, EndClose));
        RUN(__TestClient(mode, EndDied));
    }
    RUN(__TestSameConsoleMode());
    RUN(__TestOtherConsoleMode());
    RUN(__TestOneSideChanges(800, HEIGHT));
    RUN(__TestOneSideChanges(WIDTH, 200));
    RUN(__TestTwoChanges());
    RUN(__TestEventsDuringCreate());
    RUN(__TestChangeBehindClient());
    RUN(__TestChangeDuringApply());
    RUN(__TestThreeTries());
    for (size_t i = 0; i < MODE_CASES; i++) {
        RUN(__TestConsoleMode(&g_modeCases[i]));
    }
    RUN(__TestUnusableMode(0));
    RUN(__TestUnusableMode(1));
    RUN(__TestNoMemory(0));
    RUN(__TestNoMemory(1));
    RUN(__TestLateConsole());
    for (uint32_t call = 1; call <= START_CALLS; call++) {
        RUN(__TestFailedCall(CallFaultNotSent, call));
        RUN(__TestInhibitDuringCall(call));
    }
    // The subscribe has no answer that could get lost.
    for (uint32_t call = 2; call <= START_CALLS; call++) {
        RUN(__TestFailedCall(CallFaultNoAnswer, call));
    }
    RUN(__TestRefusedOpen());
    RUN(__TestNoSessionHandle());
    RUN(__TestShortImage());
    for (size_t i = 0; i < REFUSED_CALLS; i++) {
        RUN(__TestRefusedCall(&g_refusedCalls[i]));
    }
    RUN(__TestRefusedWhileShown());
    RUN(__TestRefusedRelease());
    RUN(__TestLostRelease());
    RUN(__TestDroppedBeforeNewSize());
    RUN(__TestDriverComesBack());
    RUN(__TestDriverHangs());
    RUN(__TestInhibitOnImage());
    RUN(__TestForeignEvents());
    RUN(__TestNamedRows());
    RUN(__TestNamedRowsOfFullDraws());
    RUN(__TestNoRowsWithoutTheBit());
    RUN(__TestNoRowsBehindClient());
    RUN(__TestRowsWaitForRoom());
    RUN(__TestWaitingRowsBehindClient());
    RUN(__TestImageLeavesDuringSend());
    RUN(__TestRowsOfNewImage());
    RUN(__TestRowsOfTwoShownImages());
    RUN(__TestRowsWithoutDriver());
    printf("syslogd display tests passed\n");
    return 0;
}
