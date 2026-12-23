// Shared by the two halves of the libos result test. libos_result_host.c runs the
// real libgracht client with the headers of the host. libos_result_test.c calls
// the functions of libos and libusb with the headers of Vali.
#ifndef __LIBOS_RESULT_H__
#define __LIBOS_RESULT_H__

#include <stddef.h>

struct gracht_client;

// What happens to one request.
enum AnswerKind {
    ANSWER_READ,        // The payload arrives.
    ANSWER_SEND_FAILS,  // The link cannot send the request.
    ANSWER_WAIT_FAILS,  // The wait fails, and the request stays in progress.
    ANSWER_CALL_FAILS,  // The control protocol reports an error for the request.
    ANSWER_SHORT,       // An answer without any payload arrives.
    ANSWER_KIND_COUNT
};

struct gracht_client* ResultHostStart(void);

// Forgets the answers that were added and sets the counters to zero.
void ResultHostReset(void);

// Adds the answer to the next request that has none. The payload must stay valid.
void ResultHostAdd(enum AnswerKind kind, const void* payload, size_t length);

// How many requests were sent, and how many are still stored in the client.
int    ResultHostSends(void);
size_t ResultHostStored(void);

// The flags of the last wait.
unsigned int ResultHostFlags(void);

#endif //!__LIBOS_RESULT_H__
