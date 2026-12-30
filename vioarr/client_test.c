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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * The two programs of the window client test (testing/target/vioarrclient) against the Vioarr server, for
 * testing/vioarr_client_test.py. The programs, the sessions, the requests, the surfaces, the renderer, and
 * gracht with its link for Vali are the real files. client_host.h stands in for the system, and this file
 * for the engine, the screen and the canvas.
 *
 * The screen is an array of pixels. When a program says that a scene is ok, every pixel must be the one that
 * ExpectedPixel calculates, so the programs can not say that for a wrong picture.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sanitizer/lsan_interface.h>

#define SCREEN_WIDTH  1280
#define SCREEN_HEIGHT 800
#define PRINCIPAL(client) (client)
#define REAL_CLIENTS

typedef struct vioarr_texture vioarr_texture_t;
typedef struct vioarr_rect    vioarr_rect_t;
static void ComposeTexture(vioarr_texture_t* texture, const vioarr_rect_t* target);

#include "requests_host.h"
#include "client_host.h"

#include <ddk/service/service.h>
#include <gracht/server.h>
#include <os/syslog.h>

#include "../vioarr_session_handles.h"
#include "../vioarr_sessions.h"

#define SERVER_PATH    "/service/vioarr"
#define SERVER_SET     99
#define CLEANUP_JOB    31U
#define CLIENT_JOB     32U
#define FRAME_TIME     16667U
#define FIRST_PROCESS  1001U
#define SECOND_PROCESS 1002U
#define OTHER_SESSIONS 16
#define NOT_ENDED      1000
#define ABORTED        1001
#define MOST_LINES     12
#define LINE_LENGTH    256

enum Program {
    FIRST,
    SECOND,
    PROGRAMS
};

enum Fault {
    FAULT_NONE,
    FAULT_FULL,         // the server has no room for one more session
    FAULT_SMALL_SCREEN,
    FAULT_IMPORT,       // the handle of the session can not be taken
    FAULT_NO_IMPORT,    // a program that does not take the handle and goes on
    FAULT_MEMORY        // no shared memory
};

/**
 * Starts: When each program starts, or NEVER, in milliseconds from the start of the engine.
 * PathAt, ReadyAt: When the server has its path, and when it takes the contract, or NEVER.
 * Ends: How each program ends: an exit code, ABORTED, or NOT_ENDED if it never starts.
 * Lines: The last line of each program.
 */
struct Case {
    const char* Name;
    uint64_t    Starts[PROGRAMS];
    uint64_t    PathAt;
    uint64_t    ReadyAt;
    enum Fault  Fault;
    int         Ends[PROGRAMS];
    const char* Lines[PROGRAMS];
};

struct Process {
    int       End;
    int       LineCount;
    char      Lines[MOST_LINES][LINE_LENGTH];
    pthread_t Job;
    int       HasJob;
};

// The entries of the two programs. The runner gives each one its own name.
void ServiceInitializeFirst(struct ServiceStartupOptions* options);
void ServiceInitializeSecond(struct ServiceStartupOptions* options);

static const struct Case* g_case;
static struct Process     g_processes[PROGRAMS] = { { .End = NOT_ENDED }, { .End = NOT_ENDED } };
static gracht_server_t*   g_server;
static int                g_serverRing = -1;
static pthread_t          g_cleanupThread;
static usched_task_fn     g_cleanupEntry;

// The draw thread and the thread of the message loop. The lock of the kernel guards these.
enum LoopState {
    LOOP_RUNNING,
    LOOP_STOPPING
};
static enum LoopState g_loop;
static int            g_redrawWanted;

// The frame that is drawn, which only the draw thread uses, and the one that is on the screen.
static uint32_t g_composed[SCREEN_HEIGHT][SCREEN_WIDTH];
static uint32_t g_shown[SCREEN_HEIGHT][SCREEN_WIDTH];
static int      g_shownTextures;

// ---------------------------------------------------------------------------------------------
// The engine and the screen

gracht_server_t* vioarr_get_server_handle(void) { return g_server; }

int
vioarr_screen_publish_modes(vioarr_screen_t* screen, int client)
{
    int small = g_case->Fault == FAULT_SMALL_SCREEN;

    CHECK(screen == &g_screen && g_locksHeld == 1);
    // a mode that the screen does not have now comes first
    CHECK(wm_screen_event_mode_single(g_server, client, g_screenID, WM_MODE_ATTRIBUTES_PREFERRED, 3840, 2160, 30) == 0);
    return wm_screen_event_mode_single(g_server, client, g_screenID, WM_MODE_ATTRIBUTES_CURRENT,
        small ? 1000 : SCREEN_WIDTH, SCREEN_HEIGHT, 60);
}

void
vioarr_engine_request_redraw(void)
{
    LockKernel();
    g_redrawWanted = 1;
    pthread_cond_broadcast(&g_kernel.Changed);
    UnlockKernel();
}

int
vioarr_engine_queue_cleanup(vioarr_surface_t* surface)
{
    if (g_engineEnded) {
        return -1;
    }
    vioarr_renderer_queue_cleanup(g_renderer, surface);
    vioarr_engine_request_redraw();
    return 0;
}

static void
ComposeTexture(vioarr_texture_t* texture, const vioarr_rect_t* target)
{
    CHECK(target->width == texture->Width && target->height == texture->Height);
    for (int y = 0; y < texture->Height; y++) {
        for (int x = 0; x < texture->Width; x++) {
            int screenX = target->x + x;
            int screenY = target->y + y;
            if (screenX >= 0 && screenX < SCREEN_WIDTH && screenY >= 0 && screenY < SCREEN_HEIGHT) {
                g_composed[screenY][screenX] = texture->Pixels[y * texture->Width + x] | 0xFF000000U;
            }
        }
    }
}

static int
HasDrawWork(void* argument)
{
    (void)argument;
    return g_redrawWanted || g_loop == LOOP_STOPPING;
}

/** Draws frames as the draw job does. A show waits for the display. */
static void
DrawLoop(void* argument)
{
    (void)argument;
    for (;;) {
        LockKernel();
        WaitUntil(HasDrawWork, NULL, NEVER);
        if (!g_redrawWanted) {
            UnlockKernel();
            return;
        }
        g_redrawWanted = 0;
        UnlockKernel();

        memset(g_composed, 0, sizeof(g_composed));
        vioarr_renderer_render(g_renderer);
        Sleep(FRAME_TIME);
        LockKernel();
        memcpy(g_shown, g_composed, sizeof(g_shown));
        g_shownTextures = g_textures;
        UnlockKernel();
        vioarr_renderer_end_frame(g_renderer, VIOARR_SHOW_OK);
    }
}

static int
HasServerWork(void* argument)
{
    return HasMessage(argument) || g_loop == LOOP_STOPPING;
}

/** The message loop of the runtime. */
static void
ServerLoop(void* argument)
{
    for (;;) {
        int work;

        LockKernel();
        WaitUntil(HasServerWork, argument, NEVER);
        work = HasMessage(argument);
        UnlockKernel();
        if (!work) {
            return;
        }
        CHECK(gracht_server_handle_event(g_server, g_serverRing, 1) == 0);
        CHECK(g_locksHeld == 0);
    }
}

// ---------------------------------------------------------------------------------------------
// The processes

static void
CleanupJob(void* argument)
{
    g_cleanupEntry(argument, NULL);
}

static enum Program
CurrentProgram(void)
{
    CHECK(g_group == FIRST_PROCESS || g_group == SECOND_PROCESS);
    return g_group == FIRST_PROCESS ? FIRST : SECOND;
}

struct Job {
    usched_task_fn Entry;
    void*          Argument;
};

static void
ClientMain(void* argument)
{
    struct Job job = *(struct Job*)argument;

    free(argument);
#if __has_feature(address_sanitizer)
    // The memory of a process that aborts goes with it. The leak check would name it.
    if (g_case->Ends[CurrentProgram()] == ABORTED) {
        __lsan_disable();
    }
#endif
    job.Entry(job.Argument, NULL);
    Fail("the job of a program returned");
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct Job*     job;
    struct Process* process;

    if (g_group == HOST_SERVER) {
        g_cleanupEntry = entry;
        g_cleanupThread = StartThread(HOST_SERVER, CleanupJob, argument);
        return CLEANUP_JOB;
    }

    process = &g_processes[CurrentProgram()];
    CHECK(!process->HasJob);
    process->HasJob = 1;
    job = malloc(sizeof(*job));
    CHECK(job != NULL);
    *job = (struct Job) { entry, argument };
    process->Job = StartThread(g_group, ClientMain, job);
    return CLIENT_JOB;
}

int
usched_job_join(uuid_t job, int* exitCode)
{
    CHECK(job == CLEANUP_JOB && exitCode == NULL && g_locksHeld == 0);
    CHECK(pthread_join(g_cleanupThread, NULL) == 0);
    return 0;
}

static _Noreturn void
EndProgram(int end)
{
    struct Process* process = &g_processes[CurrentProgram()];

    EndProcess();
    LockKernel();
    CHECK(process->End == NOT_ENDED);
    process->End = end;
    pthread_cond_broadcast(&g_kernel.Changed);
    UnlockKernel();
    LeaveThreads();
    pthread_exit(NULL);
}

// The runner renames these two in the files of the programs.
_Noreturn void client_exit(int code) { EndProgram(code); }
_Noreturn void client_abort(void) { EndProgram(ABORTED); }

static void
StartProgram(void* argument)
{
    enum Program                 program = (enum Program)(uintptr_t)argument;
    struct ServiceStartupOptions options = { 0 };

    Sleep(g_case->Starts[program] * MILLISECONDS + 1);
    (program == FIRST ? ServiceInitializeFirst : ServiceInitializeSecond)(&options);
}

// ---------------------------------------------------------------------------------------------
// The pictures. The numbers are those of scenes.c and steady.c.

static int
IsInside(int x, int y, int left, int top, int width, int height)
{
    return x >= left && x < left + width && y >= top && y < top + height;
}

/** The window of the second program, from its own corner. The block has one of two colours. */
static uint32_t
SteadyPixel(int x, int y)
{
    if (IsInside(x, y, 144, 84, 32, 32)) {
        return 0xFFFFD000U;
    }
    return IsInside(x, y, 8, 8, 304, 184) ? 0xFF2050A0U : 0xFFFFFFFFU;
}

/** The window of the first program in a scene, from its own corner. Returns 0 outside of it. */
static uint32_t
ScenePixel(const char* scene, int x, int y)
{
    if (strcmp(scene, "hello") == 0) {
        return IsInside(x, y, 0, 0, 160, 100) ? 0xFF808080U : 0;
    }
    if (strcmp(scene, "small") == 0) {
        // 60 frames, 8 pixels from one to the next
        if (IsInside(x, y, 472, 0, 64, 400)) {
            return 0xFFE0A000U;
        }
        return IsInside(x, y, 0, 0, 600, 400) ? 0xFF203040U : 0;
    }
    if (strcmp(scene, "stride") == 0) {
        if (IsInside(x, y, 130, 85, 40, 30)) {
            return 0xFFF0F0F0U;
        }
        return IsInside(x, y, 0, 0, 300, 200) ? 0xFF106020U : 0;
    }
    if (strcmp(scene, "replace") == 0) {
        return IsInside(x, y, 0, 0, 240, 160) ? 0xFF0000C0U : 0;
    }
    if (strcmp(scene, "refused") == 0) {
        return IsInside(x, y, 0, 0, 200, 150) ? 0xFF602060U : 0;
    }
    CHECK(strcmp(scene, "after") == 0 || strcmp(scene, "window") == 0);
    return 0;
}

static uint32_t
ExpectedPixel(const char* scene, int x, int y)
{
    uint32_t pixel;

    if (strcmp(scene, "full") == 0) {
        return 0xFF303030U + 29U * 0x00040201U;
    }
    pixel = ScenePixel(scene, x - 40, y - 40);
    if (pixel == 0 && IsInside(x, y, 920, 560, 320, 200)) {
        pixel = SteadyPixel(x - 920, y - 560);
    }
    return pixel != 0 ? pixel : 0xFF000000U;
}

/** Compares the screen with the picture that the scene must leave. The lock is held. */
static void
CheckPicture(const char* scene)
{
    int isMoving = strcmp(scene, "after") != 0; // the block changes its colour while the first one runs

    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        for (int x = 0; x < SCREEN_WIDTH; x++) {
            uint32_t pixel = g_shown[y][x] | 0xFF000000U;

            // the second window is shown again while the first scene goes on
            if (strcmp(scene, "hello") == 0 && x >= 640) {
                continue;
            }
            if (isMoving && strcmp(scene, "full") != 0 && IsInside(x, y, 920 + 144, 560 + 84, 32, 32)) {
                CHECK(pixel == 0xFFFFD000U || pixel == 0xFF804000U);
                continue;
            }
            if (pixel != ExpectedPixel(scene, x, y)) {
                Fail("%s: the pixel %i, %i is %08x, expected %08x", scene, x, y, pixel, ExpectedPixel(scene, x, y));
            }
        }
    }
}

/** Writes the screen into the directory that the runner names, which compares it with client_picture.py. */
static void
WritePicture(const char* scene)
{
    const char* directory = getenv("VIOARR_CLIENT_PICTURES");
    char        path[512];
    FILE*       file;

    if (directory == NULL) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%s.ppm", directory, scene);
    file = fopen(path, "wb");
    CHECK(file != NULL);
    fprintf(file, "P6\n%i %i\n255\n", SCREEN_WIDTH, SCREEN_HEIGHT);
    for (int i = 0; i < SCREEN_WIDTH * SCREEN_HEIGHT; i++) {
        uint32_t pixel = g_shown[i / SCREEN_WIDTH][i % SCREEN_WIDTH];
        uint8_t  bytes[] = { (uint8_t)(pixel >> 16), (uint8_t)(pixel >> 8), (uint8_t)pixel };
        CHECK(fwrite(bytes, sizeof(bytes), 1, file) == 1);
    }
    CHECK(fclose(file) == 0);
}

/** How many sessions the kernel and the server have. The lock is held. */
static int
CountSessions(void)
{
    int count = 0;

    for (uint32_t i = 0; i < g_host.HandleCount; i++) {
        count += g_host.Handles[i].State == HOST_RESOURCE_LIVE || g_host.Handles[i].State == HOST_RESOURCE_QUEUED;
    }
    return count;
}

/** The log of the programs. Each line that says ok is checked. */
void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    struct Process* process = &g_processes[CurrentProgram()];
    const char*     name = CurrentProgram() == FIRST ? "vioarrclient: " : "vioarrclient2: ";
    char            scene[32];
    char*           line;
    va_list         arguments;

    // syslogd does not draw the trace level on the screen
    CHECK(level != OSSYSLOGLEVEL_TRACE);
    LockKernel();
    if (process->LineCount == MOST_LINES) {
        Fail("%shas more than %i lines", name, MOST_LINES);
    }
    line = &process->Lines[process->LineCount++][0];
    va_start(arguments, format);
    CHECK(vsnprintf(line, LINE_LENGTH, format, arguments) < LINE_LENGTH);
    va_end(arguments);
    printf("%7llu ms %s\n", (unsigned long long)(g_kernel.Now / MILLISECONDS), line);
    CHECK(strncmp(line, name, strlen(name)) == 0);
    if (sscanf(line + strlen(name), "%31[a-z]: ok", scene) == 1 && strstr(line, ": ok") != NULL &&
        strcmp(scene, "steady") != 0 && strcmp(scene, "window") != 0) {
        CheckPicture(scene);
        WritePicture(scene);
        if (strcmp(scene, "after") == 0 && (CountSessions() != 1 || g_serverPools != 1 || g_shownTextures != 1)) {
            Fail("the server has %i sessions, %i pools and %i textures after the end of the first client",
                CountSessions(), g_serverPools, g_shownTextures);
        }
    }
    UnlockKernel();
}

// ---------------------------------------------------------------------------------------------
// The server

static void
StartEngine(void)
{
    g_screen.Region = vioarr_region_create();
    CHECK(g_screen.Region != NULL);
    vioarr_region_add(g_screen.Region, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    CHECK(vioarr_state_initialize() == 0);
    vioarr_manager_initialize();
    g_renderer = vioarr_renderer_create(&g_screen, SCREEN_WIDTH, SCREEN_HEIGHT);
    CHECK(g_renderer != NULL);
}

/** The runtime makes the server and its ring before the program starts. */
static void
OpenPath(void)
{
    gracht_server_configuration_t configuration;
    struct gracht_link_vali*      link;
    IPCAddress_t                  address = { .Type = IPC_ADDRESS_PATH, .Data.Path = SERVER_PATH };

    gracht_server_configuration_init(&configuration);
    gracht_server_configuration_set_aio_descriptor(&configuration, SERVER_SET);
    CHECK(gracht_server_create(&configuration, &g_server) == 0);
    CHECK(gracht_link_vali_create(&link) == 0);
    gracht_link_vali_set_listen(link, 1);
    gracht_link_vali_set_address(link, &address);
    CHECK(gracht_server_add_link(g_server, (struct gracht_link*)link) == 0);
    g_serverRing = gracht_link_get_handle((struct gracht_link*)link);
}

static void
LetClientsIn(void)
{
    vioarr_state_lock();
    g_screenID = vioarr_objects_create_server_object(&g_screen, WM_OBJECT_TYPE_SCREEN);
    for (int i = 0; g_case->Fault == FAULT_FULL && i < OTHER_SESSIONS; i++) {
        vioarr_session_t* session;
        CHECK(vioarr_session_create(90001 + i, 90001U + (unsigned int)i, &session) == 0);
    }
    vioarr_state_unlock();
    CHECK(vioarr_sessions_start(g_server, RingToHandle(g_serverRing)) == 0);
}

static int
HaveEnded(void* argument)
{
    (void)argument;
    for (int i = 0; i < PROGRAMS; i++) {
        if (g_case->Starts[i] != NEVER && g_processes[i].End == NOT_ENDED) {
            return 0;
        }
    }
    return 1;
}

static void
StopLoops(pthread_t draw, pthread_t server)
{
    LockKernel();
    g_loop = LOOP_STOPPING;
    pthread_cond_broadcast(&g_kernel.Changed);
    UnlockKernel();
    LeaveThreads();
    CHECK(pthread_join(draw, NULL) == 0);
    if (g_server != NULL) {
        CHECK(pthread_join(server, NULL) == 0);
    }
}

static void
CheckEnd(enum Program program)
{
    struct Process* process = &g_processes[program];
    const char*     line = process->LineCount ? process->Lines[process->LineCount - 1] : "";

    if (process->End != g_case->Ends[program]) {
        Fail("the program %i ended with %i, expected %i", program + 1, process->End, g_case->Ends[program]);
    }
    if (process->End != NOT_ENDED && strcmp(line, g_case->Lines[program]) != 0) {
        Fail("the last line of the program %i is wrong", program + 1);
    }

    // one line for each scene, the session, the screen and the end
    if (process->End == 0 || process->End == ABORTED) {
        CHECK(process->LineCount == (program == FIRST ? 9 : 6));
        CHECK(g_case->ReadyAt == 0 || strstr(process->Lines[0], " on try 1 ") == NULL);
    }
    if (process->HasJob) {
        CHECK(pthread_join(process->Job, NULL) == 0);
    }
}

#define FIRST_PASS  "vioarrclient: PASS hello small stride replace full refused, and leave ends the process with abort now"
#define SECOND_PASS "vioarrclient2: PASS window steady after"
#define NO_ANSWER   "the server did not answer 72 times"

static const struct Case g_cases[] = {
    { "first-is-earlier", { 1000, 4000 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "second-is-earlier", { 4000, 1000 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "same-time", { 0, 0 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "first-10-ms-earlier", { 1000, 1010 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "first-25-ms-earlier", { 1000, 1025 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "first-45-ms-earlier", { 1000, 1045 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "second-10-ms-earlier", { 1010, 1000 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "second-25-ms-earlier", { 1025, 1000 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "second-45-ms-earlier", { 1045, 1000 }, 0, 0, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "late-server", { 0, 0 }, 3000, 7000, FAULT_NONE, { ABORTED, 0 }, { FIRST_PASS, SECOND_PASS } },
    { "no-server", { 0, NEVER }, NEVER, NEVER, FAULT_NONE, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL open: " NO_ANSWER, NULL } },
    { "silent-server", { NEVER, 0 }, 0, NEVER, FAULT_NONE, { NOT_ENDED, EXIT_FAILURE },
      { NULL, "vioarrclient2: FAIL open: " NO_ANSWER } },
    { "full-server", { 0, NEVER }, 0, 0, FAULT_FULL, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL open: the server has no room for one more client", NULL } },
    { "small-screen", { 0, NEVER }, 0, 0, FAULT_SMALL_SCREEN, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL open: the screen is smaller than 1024 x 720", NULL } },
    { "no-handle", { 0, NEVER }, 0, 0, FAULT_IMPORT, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL open: the handle of the session could not be taken: 12", NULL } },
    // its first call is get_objects, and its session is gone before the second one
    { "faulty-program", { 0, NEVER }, 0, 0, FAULT_NO_IMPORT, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL open: there is no mode of the screen", NULL } },
    { "no-memory", { 0, NEVER }, 0, 0, FAULT_MEMORY, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL hello: shared memory could not be made: 9", NULL } },
    { "first-alone", { 0, NEVER }, 0, 0, FAULT_NONE, { EXIT_FAILURE, NOT_ENDED },
      { "vioarrclient: FAIL hello: there is no second client", NULL } },
    { "second-alone", { NEVER, 0 }, 0, 0, FAULT_NONE, { NOT_ENDED, EXIT_FAILURE },
      { NULL, "vioarrclient2: FAIL steady: the first client did not come" } }
};

static void
RunCase(void)
{
    pthread_t draw;
    pthread_t server;

    g_group = HOST_SERVER;
    g_kernel.Threads = 1;
    g_importFails = g_case->Fault == FAULT_IMPORT;
    g_importSkipped = g_case->Fault == FAULT_NO_IMPORT;
    g_memoryFails = g_case->Fault == FAULT_MEMORY;
    StartEngine();
    draw = StartThread(HOST_SERVER, DrawLoop, NULL);
    for (int i = 0; i < PROGRAMS; i++) {
        if (g_case->Starts[i] != NEVER) {
            CHECK(pthread_detach(StartThread(i == FIRST ? FIRST_PROCESS : SECOND_PROCESS, StartProgram,
                (void*)(uintptr_t)i)) == 0);
        }
    }

    if (g_case->PathAt != NEVER) {
        Sleep(g_case->PathAt * MILLISECONDS + 1);
        OpenPath();
        server = StartThread(HOST_SERVER, ServerLoop, FindRing(g_serverRing));
    }
    if (g_case->ReadyAt != NEVER) {
        Sleep(g_case->ReadyAt * MILLISECONDS + 1);
        LetClientsIn();
    }
    LockKernel();
    WaitUntil(HaveEnded, NULL, NEVER);
    UnlockKernel();
    for (int i = 0; i < PROGRAMS; i++) {
        CheckEnd((enum Program)i);
    }

    // The handles were closed, so nothing waits for the stop. Only a session whose handle nobody has taken
    // stays until then.
    Sleep(100 * MILLISECONDS);
    LockKernel();
    if (CountSessions() != (g_case->Fault == FAULT_IMPORT) || g_serverPools != 0) {
        Fail("%i sessions and %i pools are left", CountSessions(), g_serverPools);
    }
    UnlockKernel();
    vioarr_sessions_stop();
    StopLoops(draw, server);
    if (g_screenID != 0) {
        vioarr_state_lock();
        vioarr_objects_remove_server_object(g_screenID);
        vioarr_state_unlock();
    }
    vioarr_renderer_render(g_renderer);
    vioarr_renderer_destroy(g_renderer);
    CHECK(g_textures == 0);
    if (g_server != NULL) {
        gracht_server_request_shutdown(g_server);
        CHECK(gracht_server_handle_event(g_server, g_serverRing, 0) == -1);
    }
    free(g_screen.Region);
}

int
main(int argc, char** argv)
{
    for (size_t i = 0; i < COUNT_OF(g_cases); i++) {
        if (argc < 2) {
            printf("%s\n", g_cases[i].Name);
        }
        else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_case = &g_cases[i];
            RunCase();
            return EXIT_SUCCESS;
        }
    }
    if (argc < 2) {
        return EXIT_SUCCESS;
    }
    Fail("there is no case %s", argv[1]);
}
