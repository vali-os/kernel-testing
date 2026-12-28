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
 * How a client gets its session and loses it again, for testing/vioarr/session_test.py. The sessions, the
 * handle service with its cleanup job and everything behind the requests are the real files of the
 * server. session_host.h stands in for the kernel and requests_host.h for the rest.
 *
 * The cleanup job is a thread. A case waits until the job has nothing more to do, and never for a time.
 */

#include <stddef.h>
#include <stdint.h>

#include <gracht/server.h>
#include <os/grants.h>
#include <os/usched/job.h>

// The kernel names a process with 32 bits.
#define PRINCIPAL(client) (1000U + (unsigned int)(client))

// The gracht server of the runtime. The server never looks into it.
static char g_runtime;

static struct gracht_security_context SenderOf(int client);
static int                            IsRegistered(int client);
static void                           NoteLine(const char* line);

#define MESSAGE_OF(sender) { .server = (gracht_server_t*)&g_runtime, .client = (sender), .security = SenderOf(sender) }
#define REAL_SESSIONS
#include "requests_host.h"

#define HOST_LOCKS_HELD g_locksHeld
#include "session_host.h"

#include "../vioarr_session_handles.h"
#include "../vioarr_sessions.h"
#include "vioarr_uploads.h"

#define CAROL         70003
#define FIRST         80001 // the clients of the case with many of them
#define SERVER_HANDLE 4242U
#define CLEANUP_JOB   31U
#define PROTOCOLS     8
#define MOST_CLIENTS  64
#define ROUNDS        150
#define MEBIBYTE      (1024U * 1024U)
#define OTHER         50 // the first ID of the objects that only fill the table

// What a client needs more of than the shared cases have.
enum {
    SECOND_BUFFER = 20,
    CHILD_BUFFER
};

struct Answer {
    int                    Client;
    oserr_t                Status;
    uuid_t                 Server;
    struct sys_grant_token Token;
};

gracht_protocol_t wm_core_server_protocol        = { .name = "wm_core" };
gracht_protocol_t wm_screen_server_protocol      = { .name = "wm_screen" };
gracht_protocol_t wm_memory_server_protocol      = { .name = "wm_memory" };
gracht_protocol_t wm_memory_pool_server_protocol = { .name = "wm_memory_pool" };
gracht_protocol_t wm_surface_server_protocol     = { .name = "wm_surface" };
gracht_protocol_t wm_buffer_server_protocol      = { .name = "wm_buffer" };
gracht_protocol_t wm_pointer_server_protocol     = { .name = "wm_pointer" };
gracht_protocol_t wm_keyboard_server_protocol    = { .name = "wm_keyboard" };

static struct gracht_security_context g_sender;      // of the next messages, if it is not the real one
static int                            g_otherSender;
static struct Answer                  g_answer;
static int                            g_answers;
static int                            g_answerFails;
static int                            g_registerFails;
static int                            g_tokenFails;
static int                            g_jobFails;
static int                            g_protocolFails; // the number of the call that fails
static gracht_protocol_t*             g_registered[PROTOCOLS];
static int                            g_protocols;
static int                            g_clients[MOST_CLIENTS];
static int                            g_clientCount;
static int                            g_jobs;
static int                            g_sleeps;
static pthread_t                      g_cleanupThread;
static usched_task_fn                 g_cleanupEntry;
static int                            g_cleanupEnded;
static int                            g_readyLines;  // the lines about clients that can come
static int                            g_closedLines; // the lines about handles that the kernel closed
static int                            g_closedClient;

// ---------------------------------------------------------------------------------------------
// gracht and the kernel

/** The boot test reads these two lines of the server (testing/vioarr_client_boot.py). */
static void
NoteLine(const char* line)
{
    int client;

    if (strcmp(line, "[vioarr_session] clients can come\n") == 0) {
        CHECK(g_protocols == PROTOCOLS);
        g_readyLines++;
    }
    else if (sscanf(line, "[vioarr_session] the kernel closed the handle of client %i", &client) == 1) {
        // the session is still there, and no other thread changes these with the lock held
        CHECK(g_locksHeld == 1 && vioarr_session_find(client, PRINCIPAL(client)) != NULL);
        g_closedLines++;
        g_closedClient = client;
    }
}

static struct gracht_security_context
SenderOf(int client)
{
    if (g_otherSender) {
        return g_sender;
    }
    return (struct gracht_security_context) { .source = GRACHT_SECURITY_KERNEL, .principal = PRINCIPAL(client) };
}

/** As in librt/libgracht/runtime/server.c for Vali. */
const struct gracht_security_context*
gracht_server_get_security_context(const struct gracht_message* message)
{
    if (message->security.source == GRACHT_SECURITY_NONE || message->security.principal == 0) {
        return NULL;
    }
    return &message->security;
}

/** gracht sends no event to a client that was not registered. The lock of the server is held. */
static int
IsRegistered(int client)
{
    for (int i = 0; i < g_clientCount; i++) {
        if (g_clients[i] == client) {
            return 1;
        }
    }
    return 0;
}

int
gracht_server_register_client(const struct gracht_message* message)
{
    CHECK(message->server == (gracht_server_t*)&g_runtime && g_locksHeld == 1);
    if (g_registerFails) {
        errno = ENOMEM;
        return -1;
    }
    if (!IsRegistered(message->client)) {
        CHECK(g_clientCount < MOST_CLIENTS);
        g_clients[g_clientCount++] = message->client;
    }
    return 0;
}

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    CHECK(server == (gracht_server_t*)&g_runtime);

    // a client could come at once
    CHECK(g_jobs == 1 && g_locksHeld == 0);
    if (g_protocolFails && --g_protocolFails == 0) {
        errno = ENOMEM;
        return -1;
    }
    for (int i = 0; i < g_protocols; i++) {
        CHECK(g_registered[i] != protocol);
    }
    CHECK(g_protocols < PROTOCOLS);
    g_registered[g_protocols++] = protocol;
    return 0;
}

void
gracht_server_unregister_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    CHECK(server == (gracht_server_t*)&g_runtime);
    for (int i = 0; i < g_protocols; i++) {
        if (g_registered[i] == protocol) {
            g_registered[i] = g_registered[--g_protocols];
            return;
        }
    }
}

int
wm_core_open_response(struct gracht_message* message, oserr_t status, uuid_t server, struct sys_grant_token* token)
{
    g_answer = (struct Answer) { message->client, status, server, *token };
    g_answers++;
    if (g_answerFails) {
        errno = EPIPE;
        return -1;
    }
    return 0;
}

/** Only the server makes tokens here. A client uses CreateToken. */
oserr_t
OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    CHECK(g_locksHeld == 1);
    return g_tokenFails ? OS_EOOM : HostHandleTokenCreate(id, options, tokenOut);
}

oserr_t
OSGrantTokenRevoke(uuid_t control)
{
    oserr_t status = HostHandleTokenRevoke(control);

    // the server ends each token once
    CHECK(g_locksHeld == 1 && status == OS_EOK);
    return status;
}

oserr_t
OSHandleRelease(struct OSHandle* handle)
{
    return HostRelease(handle);
}

static void*
CleanupThread(void* argument)
{
    g_cleanupEntry(argument, NULL);
    CHECK(g_locksHeld == 0);
    pthread_mutex_lock(&g_host.Lock);
    g_cleanupEnded = 1;
    pthread_cond_broadcast(&g_host.Changed);
    pthread_mutex_unlock(&g_host.Lock);
    return NULL;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    if (g_jobFails) {
        return UUID_INVALID;
    }
    CHECK(g_jobs == 0);
    g_jobs++;
    g_cleanupEntry = entry;
    CHECK(pthread_create(&g_cleanupThread, NULL, CleanupThread, argument) == 0);
    return CLEANUP_JOB;
}

int
usched_job_join(uuid_t job, int* exitCode)
{
    CHECK(job == CLEANUP_JOB && exitCode == NULL && g_locksHeld == 0 && g_jobs == 1);

    // this would wait for ever
    pthread_mutex_lock(&g_host.Lock);
    while (!g_cleanupEnded) {
        CHECK(!g_host.Waiting || g_host.Posted);
        pthread_cond_wait(&g_host.Changed, &g_host.Lock);
    }
    pthread_mutex_unlock(&g_host.Lock);
    CHECK(pthread_join(g_cleanupThread, NULL) == 0);
    g_jobs--;
    return 0;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    CHECK(microseconds != 0 && g_locksHeld == 0);
    __atomic_fetch_add(&g_sleeps, 1, __ATOMIC_SEQ_CST);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// What a client and its process do

static void
StartSessions(void)
{
    StartServer();
    CHECK(vioarr_sessions_start((gracht_server_t*)&g_runtime, SERVER_HANDLE) == 0);
    CHECK(g_protocols == PROTOCOLS && g_registered[PROTOCOLS - 1] == &wm_core_server_protocol);
    CHECK(g_readyLines == 1);
}

/** How many resources and tokens of the server the kernel still has. */
static int
CountResources(void)
{
    int count = 0;

    pthread_mutex_lock(&g_host.Lock);
    for (uint32_t i = 0; i < g_host.HandleCount; i++) {
        count += g_host.Handles[i].State == HOST_RESOURCE_LIVE || g_host.Handles[i].State == HOST_RESOURCE_QUEUED;
    }
    pthread_mutex_unlock(&g_host.Lock);
    return count;
}

static int
CountTokens(void)
{
    int count = 0;

    for (int i = 0; i < HOST_TOKENS; i++) {
        count += g_hostTokens[i].Token.Options.ResourceType == GrantTokenResourceTypeProvider &&
            (g_hostTokens[i].State == HOST_TOKEN_ACTIVE || g_hostTokens[i].State == HOST_TOKEN_USED);
    }
    return count;
}

/** The server ends in a normal way. Nothing is left in the kernel then. */
static void
StopSessions(void)
{
    vioarr_sessions_stop();
    vioarr_state_lock();
    CHECK(vioarr_session_first() == NULL);
    vioarr_state_unlock();
    CHECK(g_protocols == 0 && g_jobs == 0 && CountTokens() == 0);
    CHECK(g_host.Queue == HOST_OBJECT_CLOSED && g_host.Registration == HOST_OBJECT_CLOSED);
    StopServer();
}

/** Asks for a session and returns the status of the answer. */
static oserr_t
RequestSession(int client)
{
    int answers = g_answers;

    memset(&g_answer, 0xEE, sizeof(g_answer));
    REQUEST(client, wm_core_open_invocation);
    CHECK(g_answers == answers + 1 && g_answer.Client == client && g_eventCount == 0);
    return g_answer.Status;
}

/** What OSHandleImport does in the process of a client. */
static oserr_t
ImportToken(uuid_t group, const struct sys_grant_token* wireToken, uuid_t* handleOut)
{
    GrantToken_t token;
    uuid_t       resource;
    oserr_t      status;

    CHECK(__FromSysGrantToken(wireToken, &token) == OS_EOK);
    pthread_mutex_lock(&g_host.Lock);
    status = HostTokenImportAs(&token, GrantTokenResourceTypeProvider, group, &resource);
    if (status == OS_EOK) {
        *handleOut = HostAddHandle(resource, group);
        HostDropReference(resource); // the one of the token
    }
    pthread_mutex_unlock(&g_host.Lock);
    return status;
}

/** Opens a session and takes its handle, as a client does at its start. */
static uuid_t
Connect(int client)
{
    uuid_t handle;

    CHECK(RequestSession(client) == OS_EOK);
    CHECK(g_answer.Server == SERVER_HANDLE);
    CHECK(ImportToken(PRINCIPAL(client), &g_answer.Token, &handle) == OS_EOK);
    return handle;
}

/** The process of a client ends, and the kernel closes its handles. */
static void
EndProcess(int client)
{
    pthread_mutex_lock(&g_host.Lock);
    for (uint32_t i = 0; i < g_host.HandleCount; i++) {
        (void)HostCloseHandle(HOST_RESOURCES + i, PRINCIPAL(client));
    }
    pthread_mutex_unlock(&g_host.Lock);
}

/** Keeps the cleanup job asleep, or lets it go on. */
static void
HoldCleanup(int held)
{
    pthread_mutex_lock(&g_host.Lock);
    g_host.Held = held;
    pthread_cond_broadcast(&g_host.Changed);
    pthread_mutex_unlock(&g_host.Lock);
}

/** Waits until the cleanup job has done everything and waits again. */
static void
WaitForCleanup(void)
{
    pthread_mutex_lock(&g_host.Lock);
    while (!g_host.Waiting || g_host.Posted || g_host.PendingCount != 0) {
        pthread_cond_wait(&g_host.Changed, &g_host.Lock);
    }
    pthread_mutex_unlock(&g_host.Lock);
}

static int
HasSession(int client)
{
    int found;

    vioarr_state_lock();
    found = vioarr_session_find(client, PRINCIPAL(client)) != NULL;
    vioarr_state_unlock();
    return found;
}

/**
 * Only these sessions, pools and textures may be left, and no work for a frame. A session that had no call
 * yet still has its token.
 */
static void
ExpectLeft(int line, int sessions, int pools, int textures)
{
    int done;

    vioarr_state_lock();
    done = vioarr_uploads_are_done();
    vioarr_state_unlock();
    if (!done || g_attachments != pools || g_textures != textures || CountResources() != sessions ||
        CountTokens() > sessions) {
        Fail("line %i: %i pools, %i textures, %i handles and %i tokens are left, uploads %s", line, g_attachments,
            g_textures, CountResources(), CountTokens(), done ? "done" : "waiting");
    }
}
#define EXPECT_LEFT(sessions, pools, textures) ExpectLeft(__LINE__, sessions, pools, textures)

// ---------------------------------------------------------------------------------------------
// The start of a session

static void
TestOpen(void)
{
    struct Answer first;
    uuid_t        handle;

    StartSessions();
    CHECK(RequestSession(ALICE) == OS_EOK);
    CHECK(g_answer.Server == SERVER_HANDLE);
    first = g_answer;
    EXPECT_LEFT(1, 0, 0);

    // the token is for this process alone, and no other field can be changed
    CHECK(ImportToken(PRINCIPAL(BOB), &first.Token, &handle) == OS_EPERMISSIONS);
    first.Token.target_id = PRINCIPAL(BOB);
    CHECK(ImportToken(PRINCIPAL(BOB), &first.Token, &handle) == OS_EINVALPARAMS);
    first = g_answer;

    // a second call gives the same answer, before the token was used and after it
    CHECK(RequestSession(ALICE) == OS_EOK);
    CHECK(memcmp(&g_answer, &first, sizeof(first)) == 0);
    CHECK(ImportToken(PRINCIPAL(ALICE), &first.Token, &handle) == OS_EOK);
    CHECK(RequestSession(ALICE) == OS_EOK);
    CHECK(memcmp(&g_answer, &first, sizeof(first)) == 0);
    CHECK(ImportToken(PRINCIPAL(ALICE), &first.Token, &handle) == OS_ECANCELLED);
    EXPECT_LEFT(1, 0, 0);

    // the session works, and its events arrive
    REQUEST(ALICE, wm_core_get_objects_invocation);
    EXPECT_OBJECT(ALICE, g_screenID, WM_OBJECT_TYPE_SCREEN);

    // another client gets another token
    CHECK(RequestSession(BOB) == OS_EOK);
    CHECK(g_answer.Token.export_id != first.Token.export_id && g_answer.Token.target_id == PRINCIPAL(BOB));
    EXPECT_LEFT(2, 0, 0);
    StopSessions();
}

/** The sender of these messages is not known, so nothing may happen but a refusal. */
static void
ExpectRefusedSender(int line, int client)
{
    if (RequestSession(client) != OS_EPERMISSIONS || g_answer.Server != UUID_INVALID || g_answer.Token.export_id != 0) {
        Fail("line %i: the sender got the status %u", line, g_answer.Status);
    }

    // a request without a session has no answer
    REQUEST(client, wm_core_get_objects_invocation);
    if (g_eventCount != 0) {
        Fail("line %i: the sender got an event", line);
    }
    REQUEST(client, wm_surface_destroy_invocation, WINDOW);
    CHECK(g_eventCount == 0);
}

static void
TestSenders(void)
{
    StartSessions();
    (void)Connect(ALICE);
    CreateWindow(ALICE);
    DrawFrame();

    // no sender at all, one that the kernel did not set, and one without a process
    g_otherSender = 1;
    g_sender = (struct gracht_security_context) { .source = GRACHT_SECURITY_NONE, .principal = PRINCIPAL(ALICE) };
    ExpectRefusedSender(__LINE__, ALICE);
    ExpectRefusedSender(__LINE__, BOB);
    g_sender = (struct gracht_security_context) {
        .source = (enum gracht_security_source)(GRACHT_SECURITY_KERNEL + 1), .principal = PRINCIPAL(ALICE)
    };
    ExpectRefusedSender(__LINE__, ALICE);
    ExpectRefusedSender(__LINE__, BOB);
    g_sender = (struct gracht_security_context) { .source = GRACHT_SECURITY_KERNEL, .principal = 0 };
    ExpectRefusedSender(__LINE__, ALICE);
    ExpectRefusedSender(__LINE__, BOB);

    // the number of a client with a session, from another process
    g_sender.principal = PRINCIPAL(BOB);
    ExpectRefusedSender(__LINE__, ALICE);

    // A token has 32 bits for the process, and these would be the number of Bob.
    g_sender.principal = 0x100000000ULL + PRINCIPAL(BOB);
    ExpectRefusedSender(__LINE__, BOB);
    g_otherSender = 0;

    // the session of the real client is as it was
    EXPECT_LEFT(1, 1, 1);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 1);
    (void)Connect(BOB);
    EXPECT_LEFT(2, 1, 1);
    StopSessions();
}

/** An open that fails somewhere leaves nothing, and the next one works. */
static void
ExpectFailedOpen(int line, oserr_t expected)
{
    oserr_t status = RequestSession(ALICE);

    if (status != expected || HasSession(ALICE)) {
        Fail("line %i: the status is %u, expected %u", line, status, expected);
    }
    if (expected != OS_EOK && (g_answer.Server != UUID_INVALID || g_answer.Token.export_id != 0)) {
        Fail("line %i: a refused client got a handle", line);
    }
    WaitForCleanup();
    ExpectLeft(line, 0, 0, 0);
}

static void
TestOpenFails(void)
{
    StartSessions();
    g_allocations = 0;
    ExpectFailedOpen(__LINE__, OS_EOOM);
    g_allocations = 1;
    ExpectFailedOpen(__LINE__, OS_EOOM);
    g_allocations = -1;
    g_registerFails = 1;
    ExpectFailedOpen(__LINE__, OS_EOOM);
    g_registerFails = 0;
    g_host.FailCreate = 1;
    ExpectFailedOpen(__LINE__, OS_EOOM);
    g_tokenFails = 1;
    ExpectFailedOpen(__LINE__, OS_EOOM);
    g_tokenFails = 0;

    // nobody has the token of an answer that was not sent
    g_answerFails = 1;
    ExpectFailedOpen(__LINE__, OS_EOK);
    g_answerFails = 0;
    CHECK(g_closedLines == 0);

    (void)Connect(ALICE);

    // a session that works stays when a later answer is not sent
    g_answerFails = 1;
    CHECK(RequestSession(ALICE) == OS_EOK);
    g_answerFails = 0;
    WaitForCleanup();
    CHECK(HasSession(ALICE));
    EXPECT_LEFT(1, 0, 0);
    StopSessions();
}

/** The handle of the server can not be closed. The kernel keeps it, but no session comes of it. */
static void
TestHandleStays(void)
{
    StartSessions();
    g_host.FailRelease = 1;
    CHECK(RequestSession(ALICE) == OS_EBUSY && !HasSession(ALICE));
    CHECK(CountTokens() == 0 && CountResources() == 1);
    (void)Connect(ALICE);
    StopSessions();
}

// ---------------------------------------------------------------------------------------------
// The end of a client

static void
SetAndCommit(int client, uint32_t surface, uint32_t buffer)
{
    REQUEST(client, wm_surface_set_buffer_invocation, surface, buffer);
    REQUEST(client, wm_surface_commit_invocation, surface);
    EXPECT_NO_ERROR();
}

/** The client has a session and nothing else. */
static void
HasNothing(int client)
{
    (void)client;
}

/** The picture is in the texture, and the client waits for its answers. */
static void
IsShown(int client)
{
    CreateWindow(client);
    DrawFrame();
    REQUEST(client, wm_surface_request_frame_invocation, WINDOW);
    REQUEST(client, wm_surface_commit_invocation, WINDOW);
    EXPECT_NO_ERROR();
}

/** Two sync requests wait for the frame that uploads the picture. */
static void
WaitsForSync(int client)
{
    CreateWindow(client);
    REQUEST(client, wm_core_sync_invocation, 1);
    REQUEST(client, wm_core_sync_invocation, 2);
    CHECK(g_eventCount == 0);
}

/** One buffer is committed and another one is set after it, on a surface that has a picture. */
static void
HasPendingAndApplied(int client)
{
    CreateWindow(client);
    DrawFrame();
    CreateBuffer(client, POOL, SECOND_BUFFER);
    SetAndCommit(client, WINDOW, BUFFER);
    REQUEST(client, wm_surface_set_buffer_invocation, WINDOW, SECOND_BUFFER);
    REQUEST(client, wm_surface_request_frame_invocation, WINDOW);
    EXPECT_NO_ERROR();
}

/** The parent is older than the child, so it is destroyed first. Another child waits for a commit. */
static void
HasChild(int client)
{
    CreateWindow(client);
    CreateBuffer(client, POOL, CHILD_BUFFER);
    CreateSurface(client, CHILD);
    SetAndCommit(client, CHILD, CHILD_BUFFER);
    REQUEST(client, wm_surface_add_subsurface_invocation, WINDOW, CHILD, 5, 5);
    REQUEST(client, wm_surface_commit_invocation, WINDOW);
    CreateSurface(client, OTHER);
    REQUEST(client, wm_surface_add_subsurface_invocation, CHILD, OTHER, 1, 1);
    EXPECT_NO_ERROR();
}

/** The child is older than its parent, so it is destroyed first. */
static void
HasOlderChild(int client)
{
    CreatePool(client, POOL);
    CreateBuffer(client, POOL, CHILD_BUFFER);
    CreateSurface(client, CHILD);
    SetAndCommit(client, CHILD, CHILD_BUFFER);
    CreateBuffer(client, POOL, BUFFER);
    CreateSurface(client, WINDOW);
    REQUEST(client, wm_surface_add_subsurface_invocation, WINDOW, CHILD, 5, 5);
    SetAndCommit(client, WINDOW, BUFFER);
}

/** The client has destroyed what the server still uses. */
static void
HasDestroyedObjects(int client)
{
    CreateWindow(client);
    REQUEST(client, wm_buffer_destroy_invocation, BUFFER);
    REQUEST(client, wm_memory_pool_destroy_invocation, POOL);
    EXPECT_NO_ERROR();
}

static const struct {
    const char* Name;
    void      (*Prepare)(int client);
} g_moments[] = {
    { "nothing", HasNothing },
    { "shown", IsShown },
    { "sync", WaitsForSync },
    { "pending and applied", HasPendingAndApplied },
    { "child", HasChild },
    { "older child", HasOlderChild },
    { "destroyed objects", HasDestroyedObjects }
};

/** Bob has a window of his own, which nothing of the others may change. */
static void
ConnectBystander(void)
{
    (void)Connect(BOB);
    memset(g_memory, 0x5A, MEMORY_SIZE);
    CreateWindow(BOB);
    DrawFrame();
    CHECK(g_draws == 1);
    EXPECT_LEFT(1, 1, 1);
}

/** The others have ended. Bob is all that is left, with the picture that he had. */
static void
CheckBystander(const char* moment)
{
    DrawFrame();
    if (g_eventCount != 0) {
        Fail("%s: %i events after the end", moment, g_eventCount);
    }
    if (g_draws != 1 || g_drawn->Pixels[0] != 0x5A5A5A5AU || g_drawn->Pixels[255] != 0x5A5A5A5AU) {
        Fail("%s: %i surfaces are drawn", moment, g_draws);
    }
    if (g_attachments != 1 || g_textures != 1 || CountResources() != 1 || CountTokens() != 0) {
        Fail("%s: %i pools, %i textures, %i handles and %i tokens are left", moment, g_attachments, g_textures,
            CountResources(), CountTokens());
    }
    EXPECT_LEFT(1, 1, 1);
    REQUEST(BOB, wm_core_sync_invocation, 7);
    ExpectOne(__LINE__, EVENT_SYNC, BOB, 7, 0);
}

static void
TestEnds(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    for (size_t i = 0; i < COUNT_OF(g_moments); i++) {
        for (int closes = 0; closes < 2; closes++) {
            uuid_t handle = Connect(ALICE);
            int    lines = g_closedLines;

            g_moments[i].Prepare(ALICE);
            if (closes) {
                pthread_mutex_lock(&g_host.Lock);
                CHECK(HostCloseHandle(handle, PRINCIPAL(ALICE)) == 0);
                pthread_mutex_unlock(&g_host.Lock);
            }
            else {
                EndProcess(ALICE);
            }
            WaitForCleanup();
            if (HasSession(ALICE)) {
                Fail("%s: the session is left", g_moments[i].Name);
            }
            CHECK(g_closedLines == lines + 1 && g_closedClient == ALICE);
            CheckBystander(g_moments[i].Name);
        }
    }
    StopSessions();
}

static int g_eventsAtEnd; // the events of the frame when the clients had ended

/**
 * No event goes to a client that is gone. While its session ends it can still get the release of a
 * buffer that no frame has read.
 */
static void
ExpectNoLateEvents(const char* moment)
{
    for (int i = g_eventsAtEnd; i < g_eventCount; i++) {
        if (g_events[i].Client != BOB) {
            Fail("%s: client %i gets an event of kind %i", moment, g_events[i].Client, (int)g_events[i].Kind);
        }
    }
}

/** Runs while the draw job reads the pixels of the first upload. */
static void
EndInUpload(void)
{
    EndProcess(ALICE);
    EndProcess(CAROL);
    WaitForCleanup();
    CHECK(!HasSession(ALICE) && !HasSession(CAROL));
    g_eventsAtEnd = g_eventCount;

    // the draw job still reads this memory
    CHECK(g_attachments >= 2);
}

/** The same for a cleanup job that has work already. */
static void
LetCleanupGoOn(void)
{
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(!HasSession(ALICE));
    g_eventsAtEnd = g_eventCount;
    CHECK(g_attachments >= 2);
}

static void
TestEndsInUpload(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    for (size_t i = 0; i < COUNT_OF(g_moments); i++) {
        (void)Connect(ALICE);
        g_moments[i].Prepare(ALICE);
        CreatePool(ALICE, 30);
        CreateBuffer(ALICE, 30, 31);
        CreateSurface(ALICE, 32);
        SetAndCommit(ALICE, 32, 31);
        REQUEST(ALICE, wm_surface_request_frame_invocation, 32);
        REQUEST(ALICE, wm_surface_commit_invocation, 32);
        REQUEST(ALICE, wm_core_sync_invocation, 3);
        CHECK(g_eventCount == 0);

        g_onUpload = EndInUpload;
        DrawFrame();
        CHECK(g_onUpload == NULL && g_uploads != 0);
        ExpectNoLateEvents(g_moments[i].Name);
        CheckBystander(g_moments[i].Name);
    }
    StopSessions();
}

static void
TestTwoEnd(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    for (size_t i = 0; i < COUNT_OF(g_moments); i++) {
        for (size_t j = 0; j < COUNT_OF(g_moments); j++) {
            int reads;

            (void)Connect(ALICE);
            (void)Connect(CAROL);
            g_moments[i].Prepare(ALICE);
            g_moments[j].Prepare(CAROL);

            // the job wakes once and finds both
            HoldCleanup(1);
            reads = g_host.Reads;
            EndProcess(ALICE);
            EndProcess(CAROL);
            CHECK(HasSession(ALICE) && HasSession(CAROL));
            HoldCleanup(0);
            WaitForCleanup();
            CHECK(!HasSession(ALICE) && !HasSession(CAROL) && g_host.Reads == reads + 1);
            CheckBystander(g_moments[i].Name);
        }
    }
    StopSessions();
}

/** Two clients end while the draw job reads the pixels of one of them, with work of both in the frame. */
static void
TestTwoEndInUpload(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    (void)Connect(CAROL);
    (void)Connect(ALICE);
    HasPendingAndApplied(CAROL);
    HasChild(ALICE);
    REQUEST(CAROL, wm_core_sync_invocation, 1);
    REQUEST(ALICE, wm_core_sync_invocation, 1);
    CHECK(g_eventCount == 0);

    g_onUpload = EndInUpload;
    DrawFrame();
    CHECK(g_onUpload == NULL && g_uploads == 3);
    ExpectNoLateEvents("two in an upload");
    CheckBystander("two in an upload");
    StopSessions();
}

/** The screen is lost and the server ends. Each surface is freed at once then, with others that name it. */
static void
TestEndsWithoutScreen(void)
{
    StartSessions();
    (void)Connect(ALICE);
    (void)Connect(CAROL);
    HasChild(ALICE);
    HasOlderChild(CAROL);
    EndEngine();
    StopSessions();
}

/**
 * The process ends after the answer, without another call and without its handle. The kernel tells nobody,
 * as the token still holds the handle. The session has nothing in it. It stays until the server stops.
 */
static void
TestEndsBeforeCall(void)
{
    uuid_t handle;

    StartSessions();
    ConnectBystander();
    CHECK(RequestSession(ALICE) == OS_EOK);
    EndProcess(ALICE);
    WaitForCleanup();

    CHECK(HasSession(ALICE));
    EXPECT_LEFT(2, 1, 1);
    DrawFrame();
    CHECK(g_draws == 1 && g_eventCount == 0);

    // nobody else can use what is left of it
    CHECK(ImportToken(PRINCIPAL(BOB), &g_answer.Token, &handle) == OS_EPERMISSIONS);
    StopSessions();
}

/** Opens a session, does not take its handle, and makes the first call. */
static void
CallWithoutHandle(int client)
{
    CHECK(RequestSession(client) == OS_EOK && g_answer.Token.export_id != 0);
    REQUEST(client, wm_core_get_objects_invocation);
}

/**
 * The first call ends the token of a client that has not taken its handle. The kernel reports that later, so
 * this call and the next ones are carried out. Nothing of them is left when the session has ended.
 */
static void
TestCallsWithoutImport(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    for (size_t i = 0; i < COUNT_OF(g_moments); i++) {
        struct Answer first;
        uuid_t        handle;

        HoldCleanup(1);
        CallWithoutHandle(ALICE);
        EXPECT_OBJECT(ALICE, g_screenID, WM_OBJECT_TYPE_SCREEN);
        CHECK(CountTokens() == 0 && HasSession(ALICE));
        first = g_answer;
        g_moments[i].Prepare(ALICE);

        // the same answer, with a token that is of no use any more
        CHECK(RequestSession(ALICE) == OS_EOK && memcmp(&g_answer, &first, sizeof(first)) == 0);
        CHECK(ImportToken(PRINCIPAL(ALICE), &g_answer.Token, &handle) == OS_EINVALPARAMS);
        HoldCleanup(0);
        WaitForCleanup();
        if (HasSession(ALICE)) {
            Fail("%s: the session is left", g_moments[i].Name);
        }
        CheckBystander(g_moments[i].Name);
        REQUEST(ALICE, wm_core_get_objects_invocation);
        CHECK(g_eventCount == 0);
    }

    // it can come back and do it right
    (void)Connect(ALICE);
    CreateWindow(ALICE);
    WaitForCleanup();
    CHECK(HasSession(ALICE));
    DrawFrame();
    EXPECT_LEFT(2, 2, 2);
    StopSessions();
}

/** The session of a client without its handle ends while the draw job reads its pixels. */
static void
TestCallsWithoutImportInUpload(void)
{
    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    HoldCleanup(1);
    CallWithoutHandle(ALICE);
    HasChild(ALICE);
    g_onUpload = LetCleanupGoOn;
    DrawFrame();
    CHECK(g_onUpload == NULL && g_uploads != 0);
    ExpectNoLateEvents("a call without the handle");
    CheckBystander("a call without the handle");
    StopSessions();
}

/** The token of a client that has its handle ends as well, once, and the client notices nothing. */
static void
TestImportsAndCalls(void)
{
    struct Answer first;
    uuid_t        handle;
    uuid_t        another;

    StartSessions();
    handle = Connect(ALICE);
    first = g_answer;
    CHECK(CountTokens() == 1);
    REQUEST(ALICE, wm_core_get_objects_invocation);
    CHECK(CountTokens() == 0 && CountResources() == 1);
    CreateWindow(ALICE);
    WaitForCleanup();
    CHECK(HasSession(ALICE) && g_host.Reads == 0);
    DrawFrame();
    CHECK(g_draws == 1);

    CHECK(RequestSession(ALICE) == OS_EOK && memcmp(&g_answer, &first, sizeof(first)) == 0);
    CHECK(ImportToken(PRINCIPAL(ALICE), &g_answer.Token, &another) == OS_EINVALPARAMS);
    WaitForCleanup();
    CHECK(HasSession(ALICE));

    // the handle still ends the session
    pthread_mutex_lock(&g_host.Lock);
    CHECK(HostCloseHandle(handle, PRINCIPAL(ALICE)) == 0);
    pthread_mutex_unlock(&g_host.Lock);
    WaitForCleanup();
    CHECK(!HasSession(ALICE));
    DrawFrame();
    EXPECT_LEFT(0, 0, 0);
    StopSessions();
}

/** Two clients without their handles make their first call before the cleanup job runs. */
static void
TestTwoCallWithoutImport(void)
{
    int reads;

    StartSessions();
    ConnectBystander();
    memset(g_memory, 0x11, MEMORY_SIZE);
    HoldCleanup(1);
    reads = g_host.Reads;
    CallWithoutHandle(ALICE);
    CallWithoutHandle(CAROL);
    HasPendingAndApplied(ALICE);
    HasOlderChild(CAROL);
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(!HasSession(ALICE) && !HasSession(CAROL) && g_host.Reads == reads + 1);
    CheckBystander("two calls without the handles");
    StopSessions();
}

/** A client closes its handle and asks for a session before the server has seen that. */
static void
TestOpensAgain(void)
{
    struct sys_grant_token token;
    uuid_t                 handle;

    StartSessions();
    (void)Connect(ALICE);
    token = g_answer.Token;
    CreateWindow(ALICE);
    HoldCleanup(1);
    EndProcess(ALICE);

    // this is still the old session, and its token has ended
    CHECK(RequestSession(ALICE) == OS_EOK);
    CHECK(ImportToken(PRINCIPAL(ALICE), &g_answer.Token, &handle) == OS_EINVALPARAMS);
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(!HasSession(ALICE));

    (void)Connect(ALICE);
    CHECK(g_answer.Token.export_id != token.export_id);
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    EXPECT_ERROR(ALICE, WINDOW, ENOENT);
    DrawFrame();
    EXPECT_LEFT(1, 0, 0);
    StopSessions();
}

/** The cleanup job reads IDs in batches, and an ID can have no session. */
static void
TestManyEnd(void)
{
    StartSessions();
    HoldCleanup(1);

    // the first one of the kernel has no session
    g_answerFails = 1;
    CHECK(RequestSession(FIRST) == OS_EOK && !HasSession(FIRST));
    g_answerFails = 0;
    for (int i = 0; i < VIOARR_LIMIT_SESSIONS; i++) {
        (void)Connect(FIRST + i);
        CreateSurface(FIRST + i, WINDOW);
    }
    for (int i = 0; i < VIOARR_LIMIT_SESSIONS; i++) {
        EndProcess(FIRST + i);
    }
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(g_host.Reads == 2);
    DrawFrame();
    EXPECT_LEFT(0, 0, 0);
    StopSessions();
}

/** The kernel refuses a wait or a read. No session is forgotten. */
static void
TestCleanupFails(void)
{
    StartSessions();
    (void)Connect(ALICE);
    (void)Connect(BOB);
    CreateWindow(ALICE);
    CreateWindow(BOB);

    HoldCleanup(1);
    g_host.FailReads = 2;
    EndProcess(ALICE);
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(!HasSession(ALICE) && HasSession(BOB) && g_host.FailReads == 0 && g_sleeps == 0);

    // the job must not use the processor alone when each wait fails
    HoldCleanup(1);
    g_host.FailWaits = 3;
    EndProcess(BOB);
    HoldCleanup(0);
    WaitForCleanup();
    CHECK(!HasSession(BOB) && g_host.FailWaits == 0 && g_sleeps == 3);
    DrawFrame();
    EXPECT_LEFT(0, 0, 0);
    StopSessions();
}

// ---------------------------------------------------------------------------------------------
// The limits

static void
TestSessionLimit(void)
{
    int last = FIRST + VIOARR_LIMIT_SESSIONS;

    StartSessions();
    CHECK(VIOARR_LIMIT_SESSIONS == 16);
    for (int client = FIRST; client < last; client++) {
        (void)Connect(client);
        CreateSurface(client, WINDOW);
    }

    for (int round = 0; round < 2; round++) {
        CHECK(RequestSession(last) == OS_EBUSY);
        CHECK(g_answer.Server == UUID_INVALID && g_answer.Token.export_id == 0 && !HasSession(last));
        REQUEST(last, wm_core_sync_invocation, 1);
        CHECK(g_eventCount == 0);
    }

    // the others keep what they have, and a call of open is no new session
    for (int client = FIRST; client < last; client++) {
        CHECK(RequestSession(client) == OS_EOK);
        REQUEST(client, wm_surface_commit_invocation, WINDOW);
        EXPECT_NO_ERROR();
        REQUEST(client, wm_core_sync_invocation, 1);
        CHECK(CountEvents(EVENT_SYNC) == 1);
    }

    EndProcess(FIRST);
    WaitForCleanup();
    (void)Connect(last);
    CHECK(RequestSession(last + 1) == OS_EBUSY);

    // The last place is taken by a client that ends without its handle and without a call, and it stays
    // taken. One that makes a call loses it.
    EndProcess(last);
    WaitForCleanup();
    CHECK(RequestSession(last + 1) == OS_EOK);
    EndProcess(last + 1);
    WaitForCleanup();
    CHECK(RequestSession(last + 2) == OS_EBUSY);
    REQUEST(last + 1, wm_core_get_objects_invocation);
    WaitForCleanup();
    CHECK(!HasSession(last + 1));
    (void)Connect(last + 2);
    StopSessions();
}

/** The most objects of one type. Each one more fails, and one less makes room for it. */
static void
TestObjectLimits(void)
{
    struct sys_grant_token token;
    int                    i;

    StartSessions();
    CHECK(VIOARR_LIMIT_POOLS == 64 && VIOARR_LIMIT_BUFFERS == 256 && VIOARR_LIMIT_SURFACES == 256);
    (void)Connect(ALICE);
    (void)Connect(BOB);
    CreateWindow(ALICE);
    for (i = 1; i < 64; i++) {
        CreatePool(ALICE, (uint32_t)(1000 + i));
    }
    for (i = 1; i < 256; i++) {
        CreateBuffer(ALICE, POOL, (uint32_t)(2000 + i));
        CreateSurface(ALICE, (uint32_t)(3000 + i));
    }

    token = CreateToken();
    REQUEST(ALICE, wm_memory_create_pool_invocation, 1064, &token);
    EXPECT_ERROR(ALICE, 1064, ENOSPC);
    REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, 2256, 0, 1, 1, 4, WM_PIXEL_FORMAT_A8R8G8B8, 0);
    EXPECT_ERROR(ALICE, 2256, ENOSPC);
    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, 3256, 0, 0, 1, 1);
    EXPECT_ERROR(ALICE, 3256, ENOSPC);
    CHECK(g_attachments == 64);

    // an ID that is wrong is told first, and the limit is of each client
    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, WINDOW, 0, 0, 1, 1);
    EXPECT_ERROR(ALICE, WINDOW, EEXIST);
    CreateWindow(BOB);

    // what the client has still works
    REQUEST(ALICE, wm_surface_set_buffer_invocation, 3255, 2255);
    REQUEST(ALICE, wm_surface_commit_invocation, 3255);
    EXPECT_NO_ERROR();
    DrawFrame();
    CHECK(g_draws == 3);

    // the refused call has not used the token
    REQUEST(ALICE, wm_memory_pool_destroy_invocation, 1001);
    REQUEST(ALICE, wm_memory_create_pool_invocation, 1064, &token);
    EXPECT_OBJECT(ALICE, 1064, WM_OBJECT_TYPE_MEMORY_POOL);
    REQUEST(ALICE, wm_buffer_destroy_invocation, 2001);
    CreateBuffer(ALICE, POOL, 2256);
    REQUEST(ALICE, wm_surface_destroy_invocation, 3001);
    CreateSurface(ALICE, 3256);
    REQUEST(ALICE, wm_screen_create_surface_invocation, g_screenID, 3257, 0, 0, 1, 1);
    EXPECT_ERROR(ALICE, 3257, ENOSPC);

    EndProcess(ALICE);
    WaitForCleanup();
    DrawFrame();
    EXPECT_LEFT(1, 1, 1);
    StopSessions();
}

static void
CreateLargePool(uint32_t id, uint32_t size, int expected)
{
    struct sys_grant_token token = CreateTokenOfSize(size);

    REQUEST(ALICE, wm_memory_create_pool_invocation, id, &token);
    if (expected) {
        EXPECT_ERROR(ALICE, id, expected);
        CHECK(HostTokenFind(token.export_id)->State == HOST_TOKEN_ACTIVE);
    }
    else {
        EXPECT_OBJECT(ALICE, id, WM_OBJECT_TYPE_MEMORY_POOL);
    }
}

static void
TestMemoryLimit(void)
{
    struct sys_grant_token token;

    StartSessions();
    CHECK(VIOARR_LIMIT_POOL_MEMORY == 256 * MEBIBYTE);
    (void)Connect(ALICE);

    // one pool
    CreateLargePool(101, 256 * MEBIBYTE + 1, ENOSPC);
    CreateLargePool(101, 256 * MEBIBYTE + HOST_PAGE_SIZE, ENOSPC);
    CreateLargePool(101, 1024 * MEBIBYTE, ENOSPC);
    CreateLargePool(101, 256 * MEBIBYTE, 0);
    CreateLargePool(102, HOST_PAGE_SIZE, ENOSPC);
    REQUEST(ALICE, wm_memory_pool_destroy_invocation, 101);

    // several pools, and a failure takes nothing
    CreateLargePool(101, 128 * MEBIBYTE, 0);
    token = CreateTokenOfSize(128 * MEBIBYTE);
    token.secret0++;
    REQUEST(ALICE, wm_memory_create_pool_invocation, 102, &token);
    EXPECT_ERROR(ALICE, 102, EINVAL);
    CreateLargePool(102, 128 * MEBIBYTE, 0);
    CreateLargePool(103, HOST_PAGE_SIZE, ENOSPC);
    CHECK(g_attachments == 2);

    // the memory of a pool counts until its last buffer is gone
    CreateBuffer(ALICE, 102, 10);
    REQUEST(ALICE, wm_memory_pool_destroy_invocation, 102);
    CreateLargePool(103, HOST_PAGE_SIZE, ENOSPC);
    REQUEST(ALICE, wm_buffer_destroy_invocation, 10);
    CreateLargePool(103, 128 * MEBIBYTE, 0);

    // the pool stays for the frame when its session is gone, and so does what it counts in
    CreateBuffer(ALICE, 103, BUFFER);
    CreateSurface(ALICE, WINDOW);
    SetAndCommit(ALICE, WINDOW, BUFFER);
    g_onUpload = EndInUpload;
    (void)Connect(CAROL);
    CreatePool(CAROL, POOL);
    CreateBuffer(CAROL, POOL, BUFFER);
    CreateSurface(CAROL, WINDOW);
    SetAndCommit(CAROL, WINDOW, BUFFER);
    DrawFrame();
    DrawFrame();
    EXPECT_LEFT(0, 0, 0);
    StopSessions();
}

static void
TestLargestPicture(void)
{
    static const struct { int Width; int Height; int Stride; int Error; } pictures[] = {
        { LARGEST_PICTURE, 1, LARGEST_PICTURE * 4, 0 },
        { LARGEST_PICTURE + 1, 1, (LARGEST_PICTURE + 1) * 4, EINVAL },
        { 1, LARGEST_PICTURE, 4, 0 },
        { 1, LARGEST_PICTURE + 1, 4, EINVAL },
        { INT_MAX, INT_MAX, INT_MAX - 3, EINVAL }
    };

    StartSessions();
    (void)Connect(ALICE);
    CreateLargePool(POOL, MEBIBYTE, 0);
    CreateSurface(ALICE, WINDOW);
    for (uint32_t i = 0; i < COUNT_OF(pictures); i++) {
        REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, 100 + i, 0, pictures[i].Width, pictures[i].Height,
            pictures[i].Stride, WM_PIXEL_FORMAT_A8R8G8B8, 0);
        if (pictures[i].Error) {
            EXPECT_ERROR(ALICE, 100 + i, pictures[i].Error);
            continue;
        }
        EXPECT_OBJECT(ALICE, 100 + i, WM_OBJECT_TYPE_BUFFER);
        SetAndCommit(ALICE, WINDOW, 100 + i);
        DrawFrame();
        CHECK(g_uploads == 1 && g_drawn->Width == pictures[i].Width);
    }
    StopSessions();
}

// ---------------------------------------------------------------------------------------------
// The start and the end of the server

/** Each step of the start can fail. The entry then stops the sessions, and nothing is left. */
static void
ExpectFailedStart(int line)
{
    if (vioarr_sessions_start((gracht_server_t*)&g_runtime, SERVER_HANDLE) != -1) {
        Fail("line %i: the start did not fail", line);
    }
    vioarr_sessions_stop();
    if (g_protocols != 0 || g_jobs != 0 || g_host.Queue == HOST_OBJECT_LIVE ||
        g_host.Registration == HOST_OBJECT_LIVE) {
        Fail("line %i: something is left of the start", line);
    }
}

static void
TestStartFails(void)
{
    StartServer();
    g_host.FailQueue = 1;
    ExpectFailedStart(__LINE__);
    g_host.FailLookup = 1;
    ExpectFailedStart(__LINE__);
    g_host.FailRegister = 1;
    ExpectFailedStart(__LINE__);
    g_jobFails = 1;
    ExpectFailedStart(__LINE__);
    g_jobFails = 0;

    // this one is the last, as the sessions can be started once
    g_protocolFails = 5;
    ExpectFailedStart(__LINE__);
    CHECK(g_protocolFails == 0);
    ExpectFailedStart(__LINE__);
    StopServer();
}

static void
TestStop(void)
{
    StartSessions();
    (void)Connect(ALICE);
    CHECK(RequestSession(BOB) == OS_EOK); // he makes no call, so his token is still there
    HasPendingAndApplied(ALICE);
    REQUEST(ALICE, wm_core_sync_invocation, 1);
    g_eventCount = 0;
    vioarr_sessions_stop();
    CHECK(CountEvents(EVENT_SYNC) == 0 && CountTokens() == 0 && g_jobs == 0 && g_protocols == 0);
    CHECK(g_closedLines == 0);

    // the handle of a client that is still there means nothing, and a late request changes nothing
    EndProcess(ALICE);
    CHECK(RequestSession(ALICE) == OS_EBUSY && !HasSession(ALICE));
    REQUEST(ALICE, wm_surface_commit_invocation, WINDOW);
    CHECK(g_eventCount == 0);
    DrawFrame();
    CHECK(g_draws == 0);
    EXPECT_LEFT(0, 0, 0);

    // a second stop finds nothing to do
    vioarr_sessions_stop();
    StopServer();
}

/** The job can not be woken. The stop must not wait for it, and leaves it what it uses. */
static void
TestStopFails(void)
{
    StartSessions();
    (void)Connect(ALICE);
    g_host.FailPost = 1;
    HoldCleanup(1);
    vioarr_sessions_stop();
    CHECK(g_jobs == 1 && !HasSession(ALICE) && g_protocols == 0 && CountTokens() == 0);
    CHECK(g_host.Queue == HOST_OBJECT_LIVE && g_host.Registration == HOST_OBJECT_LIVE);
    CHECK(RequestSession(ALICE) == OS_EBUSY);

    // the end of the client wakes the job, which ends then
    EndProcess(ALICE);
    HoldCleanup(0);
    CHECK(pthread_join(g_cleanupThread, NULL) == 0);
    StopServer();
}

// ---------------------------------------------------------------------------------------------
// Everything at the same time

/** A client that connects, shows a window and ends, over and over. */
static void*
ClientThread(void* argument)
{
    int client = *(int*)argument;

    for (int round = 0; round < ROUNDS; round++) {
        struct gracht_message        message = MESSAGE_OF(client);
        struct sys_grant_token       token;
        struct vioarr_session_handle handle;
        uuid_t                       id;

        wm_core_open_invocation(&message);

        // The tokens of the test are guarded by the lock of the server. The kernel has its own.
        vioarr_state_lock();
        handle = *vioarr_session_handle(vioarr_session_find(client, PRINCIPAL(client)));
        CHECK(ImportToken(PRINCIPAL(client), &handle.token, &id) == OS_EOK);
        token = CreateToken();
        vioarr_state_unlock();

        wm_memory_create_pool_invocation(&message, POOL, &token);
        wm_memory_pool_create_buffer_invocation(&message, POOL, BUFFER, 0, 16, 16, 64, WM_PIXEL_FORMAT_A8R8G8B8, 0);
        wm_screen_create_surface_invocation(&message, g_screenID, WINDOW, -1, -1, 100, 80);
        wm_surface_set_buffer_invocation(&message, WINDOW, BUFFER);
        wm_surface_request_frame_invocation(&message, WINDOW);
        wm_surface_commit_invocation(&message, WINDOW);
        wm_core_sync_invocation(&message, (uint32_t)round);
        EndProcess(client);
        while (HasSession(client)) {
            sched_yield();
        }
    }
    return NULL;
}

static void
TestThreads(void)
{
    int       clients[] = { ALICE, BOB, CAROL };
    pthread_t threads[COUNT_OF(clients)];

    StartSessions();
    g_dropEvents = 1;
    for (size_t i = 0; i < COUNT_OF(clients); i++) {
        CHECK(pthread_create(&threads[i], NULL, ClientThread, &clients[i]) == 0);
    }
    for (int round = 0; round < ROUNDS; round++) {
        vioarr_renderer_render(g_renderer);
        vioarr_renderer_end_frame(g_renderer, VIOARR_SHOW_OK);
    }
    for (size_t i = 0; i < COUNT_OF(clients); i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    WaitForCleanup();
    DrawFrame();
    g_dropEvents = 0;
    DrawFrame();
    CHECK(g_draws == 0);
    EXPECT_LEFT(0, 0, 0);
    StopSessions();
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "open", TestOpen },
    { "senders", TestSenders },
    { "open-fails", TestOpenFails },
    { "handle-stays", TestHandleStays },
    { "ends", TestEnds },
    { "ends-in-upload", TestEndsInUpload },
    { "two-end", TestTwoEnd },
    { "two-end-in-upload", TestTwoEndInUpload },
    { "ends-without-screen", TestEndsWithoutScreen },
    { "ends-before-a-call", TestEndsBeforeCall },
    { "calls-without-import", TestCallsWithoutImport },
    { "calls-without-import-in-upload", TestCallsWithoutImportInUpload },
    { "imports-and-calls", TestImportsAndCalls },
    { "two-call-without-import", TestTwoCallWithoutImport },
    { "opens-again", TestOpensAgain },
    { "many-end", TestManyEnd },
    { "cleanup-fails", TestCleanupFails },
    { "session-limit", TestSessionLimit },
    { "object-limits", TestObjectLimits },
    { "memory-limit", TestMemoryLimit },
    { "largest-picture", TestLargestPicture },
    { "start-fails", TestStartFails },
    { "stop", TestStop },
    { "stop-fails", TestStopFails },
    { "threads", TestThreads }
};

int
main(int argc, char** argv)
{
    for (size_t i = 0; i < COUNT_OF(g_cases); i++) {
        if (argc < 2) {
            printf("%s\n", g_cases[i].Name);
        }
        else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return EXIT_SUCCESS;
        }
    }
    if (argc < 2) {
        return EXIT_SUCCESS;
    }
    Fail("there is no case %s", argv[1]);
}
