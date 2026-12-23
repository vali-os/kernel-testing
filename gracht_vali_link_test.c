/**
 * Tests the send timeout of the Vali link of gracht. The link code is the
 * production code. ipsend and the clock below it are replaced, and the test
 * looks at the deadline each send passes on.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "private.h"
#include <ioset.h>
#include <ipcontext.h>

#define CONNECTION  5
#define RECEIVER_ID 42
#define NOW_SECONDS 1000
#define NOW_NSEC    999500000L

static bool            g_clockFails;
static bool            g_sendFails;
static unsigned int    g_clockReads;
static unsigned int    g_sends;
static bool            g_hasDeadline;
static struct timespec g_deadline;

int
TestTimespecGet(
    struct timespec* time,
    int              base)
{
    assert(base == TIME_MONOTONIC);
    g_clockReads++;
    if (g_clockFails) {
        return 0;
    }
    time->tv_sec = NOW_SECONDS;
    time->tv_nsec = NOW_NSEC;
    return base;
}

int
ipsend(int iod, IPCAddress_t* address, const void* data, unsigned int length, const struct timespec* deadline)
{
    assert(iod == CONNECTION && address->Type == IPC_ADDRESS_HANDLE);
    assert(address->Data.GlobalHandleID == RECEIVER_ID);
    assert(length == 4 && memcmp(data, "ping", 4) == 0);
    g_sends++;
    g_hasDeadline = deadline != NULL;
    if (deadline != NULL) {
        g_deadline = *deadline;
    }
    if (g_sendFails) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int
ipcontext(unsigned int length, IPCAddress_t* address)
{
    (void)length;
    (void)address;
    return CONNECTION;
}

int
iprecv(int iod, void* buffer, unsigned int length, int flags, const struct timespec* deadline,
       IPCMessageContext_t* context)
{
    (void)iod;
    (void)buffer;
    (void)length;
    (void)flags;
    (void)deadline;
    (void)context;
    assert(!"The test only sends");
    return -1;
}

int
close(int iod)
{
    assert(iod == CONNECTION);
    return 0;
}

int
ioset_ctrl(int set, int operation, int iod, struct ioset_event* event)
{
    (void)set;
    (void)operation;
    (void)event;
    assert(iod == CONNECTION);
    return 0;
}

// The three ways a message leaves through the link.
enum Sender {
    SENDER_CLIENT,        // A client sends a request.
    SENDER_SERVER,        // A server answers a client it has no record of.
    SENDER_SERVER_CLIENT, // A server sends to one of its clients.
    SENDER_COUNT
};

static int
__Send(
    enum Sender sender,
    uint32_t    timeoutMs)
{
    struct gracht_link_vali*     link;
    struct gracht_server_client* client;
    struct vali_link_message     context = VALI_MSG_INIT_HANDLE(RECEIVER_ID);
    struct gracht_message        message = {.client = RECEIVER_ID};
    struct gracht_buffer         buffer = {.data = (char*)"ping", .index = 4};
    int                          status;

    g_clockReads = 0;
    g_sends = 0;
    g_hasDeadline = false;
    assert(gracht_link_vali_create(&link) == 0);
    gracht_link_vali_set_send_timeout(link, timeoutMs);

    if (sender == SENDER_CLIENT) {
        assert(link->base.ops.client.connect(&link->base) == CONNECTION);
        status = link->base.ops.client.send(&link->base, &buffer, &context);
        link->base.ops.client.destroy(&link->base);
        return status;
    }

    gracht_link_vali_set_listen(link, 1);
    assert(link->base.ops.server.setup(&link->base, 1) == CONNECTION);
    if (sender == SENDER_SERVER) {
        status = link->base.ops.server.send(&link->base, &message, &buffer);
    } else {
        assert(link->base.ops.server.create_client(&link->base, &message, &client) == 0);
        status = link->base.ops.server.send_client(client, &buffer, 0);
        assert(link->base.ops.server.destroy_client(client, 1) == 0);
    }
    link->base.ops.server.destroy(&link->base, 1);
    return status;
}

int
main(void)
{
    for (enum Sender sender = SENDER_CLIENT; sender < SENDER_COUNT; sender++) {
        // Without a timeout a send has no deadline.
        assert(__Send(sender, 0) == 0);
        assert(g_sends == 1 && !g_hasDeadline && g_clockReads == 0);

        // A timeout is added to the monotonic clock.
        assert(__Send(sender, 1) == 0);
        assert(g_sends == 1 && g_hasDeadline && g_clockReads == 1);
        assert(g_deadline.tv_sec == NOW_SECONDS + 1 && g_deadline.tv_nsec == 500000L);
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_NO_WAIT - 1) == 0);
        assert(g_deadline.tv_sec > NOW_SECONDS);

        // A send that never waits passes a time right after boot. The clock is
        // not read. Zero would mean no deadline to the scheduler.
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_NO_WAIT) == 0);
        assert(g_sends == 1 && g_hasDeadline && g_clockReads == 0);
        assert(g_deadline.tv_sec == 0 && g_deadline.tv_nsec == 1);

        // The caller hears about a message that was refused.
        g_sendFails = true;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_NO_WAIT) == -1);
        assert(errno == (sender == SENDER_CLIENT ? EPIPE : EIO));
        g_sendFails = false;

        // Nothing is sent when the clock cannot be read.
        g_clockFails = true;
        assert(__Send(sender, 1) == -1);
        assert(g_sends == 0);
        g_clockFails = false;
    }
    puts("Gracht Vali link: no timeout, a timeout and sends that never wait passed");
    return 0;
}
