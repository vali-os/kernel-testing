// The client side of libgracht for the libos result test, over a link that answers
// each request while it is sent. The client source is included, so the test can
// read the client's table of requests.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../librt/libgracht/runtime/client.c"
#include "libos_result.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "host line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define MAX_ANSWERS 8

struct Answer {
    enum AnswerKind Kind;
    const void*     Payload;
    size_t          Length;
};

static gracht_client_t*   g_client;
static struct gracht_link g_link;
static struct Answer      g_answers[MAX_ANSWERS];
static int                g_answerCount;
static int                g_sends;
static unsigned int       g_flags;
static uint8_t            g_message[GRACHT_DEFAULT_MESSAGE_SIZE];
static uint32_t           g_messageLength;

// control.c also holds the server side of the control protocol. The client never
// calls these.
void
gracht_control_subscribe_invocation(const struct gracht_message* message, const uint16_t protocol)
{
    (void)message;
    (void)protocol;
    CHECK(!"gracht_control_subscribe_invocation called");
}

void
gracht_control_unsubscribe_invocation(const struct gracht_message* message, const uint16_t protocol)
{
    (void)message;
    (void)protocol;
    CHECK(!"gracht_control_unsubscribe_invocation called");
}

static int
__LinkReceive(struct gracht_link* link, struct gracht_buffer* message, unsigned int flags,
              const struct timespec* deadline)
{
    (void)link;
    (void)flags;
    (void)deadline;

    CHECK(g_messageLength != 0 && g_messageLength <= message->index);
    memcpy(message->data, g_message, g_messageLength);
    message->index  = 0;
    message->limit  = g_messageLength;
    g_messageLength = 0;
    return 0;
}

// The client has stored the request when this runs, so the answer can arrive before
// the send has returned.
static int
__LinkSend(struct gracht_link* link, struct gracht_buffer* message, void* messageContext)
{
    struct gracht_message_context* context = messageContext;
    const struct Answer*           answer;
    size_t                         length;
    (void)link;

    CHECK(context != NULL && g_sends < g_answerCount);
    answer = &g_answers[g_sends++];
    switch (answer->Kind) {
        case ANSWER_SEND_FAILS:
            errno = EPIPE;
            return -1;
        case ANSWER_WAIT_FAILS:
            return 0;
        case ANSWER_CALL_FAILS:
            gracht_control_error_invocation(g_client, context->message_id, EIO);
            return 0;
        default:
            break;
    }

    length = answer->Kind == ANSWER_SHORT ? 0 : answer->Length;
    CHECK(length <= sizeof(g_message) - GRACHT_MESSAGE_HEADER_SIZE);
    memcpy(g_message, message->data, GRACHT_MESSAGE_HEADER_SIZE);
    if (length != 0) {
        memcpy(g_message + GRACHT_MESSAGE_HEADER_SIZE, answer->Payload, length);
    }
    g_message[MSG_INDEX_FLG] = MESSAGE_FLAG_RESPONSE;
    g_messageLength = (uint32_t)(GRACHT_MESSAGE_HEADER_SIZE + length);
    __gracht_write_u32((char*)&g_message[MSG_INDEX_LEN], g_messageLength);
    CHECK(gracht_client_wait_message(g_client, NULL, 0) == 0);
    return 0;
}

int __real_gracht_client_await(gracht_client_t*, struct gracht_message_context*, unsigned int);

int
__wrap_gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    g_flags = flags;
    if (g_sends > 0 && g_answers[g_sends - 1].Kind == ANSWER_WAIT_FAILS) {
        errno = ENOMEM;
        return -1;
    }
    return __real_gracht_client_await(client, context, flags);
}

int __real_gracht_client_await_timeout(gracht_client_t*, struct gracht_message_context*, unsigned int, uint32_t);

// The same for a wait with a time limit.
int
__wrap_gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context,
                                   unsigned int flags, uint32_t timeoutMs)
{
    g_flags = flags;
    if (g_sends > 0 && g_answers[g_sends - 1].Kind == ANSWER_WAIT_FAILS) {
        errno = ENOMEM;
        return -1;
    }
    return __real_gracht_client_await_timeout(client, context, flags, timeoutMs);
}

struct gracht_client*
ResultHostStart(void)
{
    gracht_client_configuration_t config;

    g_link.type            = gracht_link_packet_based;
    g_link.ops.client.send = __LinkSend;
    g_link.ops.client.recv = __LinkReceive;
    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, &g_link);
    CHECK(gracht_client_create(&config, &g_client) == 0);
    return g_client;
}

void
ResultHostReset(void)
{
    g_answerCount = 0;
    g_sends       = 0;
    g_flags       = 0;
}

void
ResultHostAdd(enum AnswerKind kind, const void* payload, size_t length)
{
    CHECK(g_answerCount < MAX_ANSWERS);
    g_answers[g_answerCount++] = (struct Answer) { kind, payload, length };
}

int
ResultHostSends(void)
{
    return g_sends;
}

size_t
ResultHostStored(void)
{
    return g_client->messages.element_count;
}

unsigned int
ResultHostFlags(void)
{
    return g_flags;
}
