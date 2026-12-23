/**
 * Tests the send mode of the Vali link of gracht. The link code is the production
 * code. ipsend below it and the send queues beside it are replaced, and the test
 * looks at which of them each send uses. gracht_send_queue_test.c tests the queues.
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
#define HANDLE_ID   77

static int          g_sendError;
static bool         g_hasQueue;
static unsigned int g_sends;
static unsigned int g_queueLookups;
static unsigned int g_queueSends;
static unsigned int g_queueCloses;
static unsigned int g_receives;

uuid_t
GetNativeHandle(int iod)
{
    assert(iod == CONNECTION);
    return HANDLE_ID;
}

int
gracht_vali_has_queue(struct gracht_link_vali* link, const IPCAddress_t* address)
{
    assert(link->handle_id == HANDLE_ID && address->Data.GlobalHandleID == RECEIVER_ID);
    g_queueLookups++;
    return g_hasQueue;
}

int
gracht_vali_queue_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length)
{
    assert(link->handle_id == HANDLE_ID && address->Data.GlobalHandleID == RECEIVER_ID);
    assert(length == 4 && memcmp(data, "ping", 4) == 0);
    g_queueSends++;
    return 0;
}

void
gracht_vali_queue_close(struct gracht_link_vali* link)
{
    // The ring must still be open here.
    assert(link->base.connection == CONNECTION);
    g_queueCloses++;
}

int
ipsend(int iod, IPCAddress_t* address, const void* data, unsigned int length, const struct timespec* deadline)
{
    assert(iod == CONNECTION && address->Type == IPC_ADDRESS_HANDLE);
    assert(address->Data.GlobalHandleID == RECEIVER_ID);
    assert(length == 4 && memcmp(data, "ping", 4) == 0);
    // A deadline in the future would let the send wait.
    assert(deadline == NULL);
    g_sends++;
    if (g_sendError != 0) {
        errno = g_sendError;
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

// The ring of a server is empty. Only a receive with IPC_DONTWAIT returns then.
int
iprecv(int iod, void* buffer, unsigned int length, int flags, const struct timespec* deadline,
       IPCMessageContext_t* context)
{
    assert(iod == CONNECTION && buffer != NULL && length != 0 && context != NULL);
    assert(flags == IPC_DONTWAIT && deadline == NULL);
    g_receives++;
    errno = ENODATA;
    return -1;
}

int
close(int iod)
{
    assert(iod == CONNECTION && g_queueCloses == 1);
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

// Sends one message on a new link. queuesInUse is the count of the link at that time.
static int
__Send(
    enum Sender                     sender,
    enum gracht_link_vali_send_mode mode,
    uint32_t                        queuesInUse)
{
    struct gracht_link_vali*     link;
    struct gracht_server_client* client;
    struct vali_link_message     context = VALI_MSG_INIT_HANDLE(RECEIVER_ID);
    struct gracht_message        message = {.client = RECEIVER_ID};
    struct gracht_buffer         buffer = {.data = (char*)"ping", .index = 4};
    int                          status;

    g_sends = 0;
    g_queueLookups = 0;
    g_queueSends = 0;
    g_queueCloses = 0;
    assert(gracht_link_vali_create(&link) == 0);
    assert(link->send_mode == GRACHT_LINK_VALI_SEND_QUEUE);
    gracht_link_vali_set_send_mode(link, mode);
    link->queues_in_use = queuesInUse;

    if (sender == SENDER_CLIENT) {
        assert(link->base.ops.client.connect(&link->base) == CONNECTION);
        status = link->base.ops.client.send(&link->base, &buffer, &context);
        link->base.ops.client.destroy(&link->base);
        assert(g_queueCloses == 1);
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
    assert(g_queueCloses == 1);
    return status;
}

// The server receives when its set reports the ring, and that ring can be empty.
// The receive must then fail with ENODATA, also when the server asks it to wait.
static void
__ReceiveFromEmptyRing(void)
{
    struct gracht_link_vali* link;
    struct gracht_message*   message = calloc(1, sizeof(*message) + 64);

    assert(message != NULL);
    g_queueCloses = 0;
    assert(gracht_link_vali_create(&link) == 0);
    gracht_link_vali_set_listen(link, 1);
    assert(link->base.ops.server.setup(&link->base, 1) == CONNECTION);

    message->index = 64;
    assert(link->base.ops.server.recv(&link->base, message, 0) == -1 && errno == ENODATA);
    assert(link->base.ops.server.recv(&link->base, message, GRACHT_MESSAGE_BLOCK) == -1 && errno == ENODATA);
    assert(g_receives == 2);

    link->base.ops.server.destroy(&link->base, 1);
    free(message);
}

int
main(void)
{
    for (enum Sender sender = SENDER_CLIENT; sender < SENDER_COUNT; sender++) {
        // With room at the receiver both modes send at once and look at no queue.
        g_sendError = 0;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_QUEUE, 0) == 0);
        assert(g_sends == 1 && g_queueLookups == 0 && g_queueSends == 0);
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_NO_WAIT, 0) == 0);
        assert(g_sends == 1 && g_queueLookups == 0 && g_queueSends == 0);

        // Another receiver has a queue. This one is still sent to at once.
        g_hasQueue = false;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_QUEUE, 1) == 0);
        assert(g_sends == 1 && g_queueLookups == 1 && g_queueSends == 0);

        // The receiver has a queue, so the message joins it.
        g_hasQueue = true;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_QUEUE, 1) == 0);
        assert(g_sends == 0 && g_queueSends == 1);

        // Without room the message is kept, or the send fails when the link never waits.
        g_sendError = EBUSY;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_QUEUE, 0) == 0);
        assert(g_sends == 1 && g_queueSends == 1);
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_NO_WAIT, 0) == -1);
        assert(errno == (sender == SENDER_CLIENT ? EPIPE : EBUSY));
        assert(g_sends == 1 && g_queueSends == 0);

        // Any other failure goes to the caller, as the receiver is gone.
        g_sendError = ECANCELED;
        assert(__Send(sender, GRACHT_LINK_VALI_SEND_QUEUE, 0) == -1);
        assert(errno == (sender == SENDER_CLIENT ? EPIPE : ECANCELED));
        assert(g_queueSends == 0);
    }
    __ReceiveFromEmptyRing();
    puts("Gracht Vali link: room, a queue in use, both modes without room, and an empty ring passed");
    return 0;
}
