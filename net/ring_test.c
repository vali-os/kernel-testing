/**
 * Host tests for the ring buffer, with a threaded producer and consumer.
 * Run under ThreadSanitizer too (core_test.py --tsan) to check the ordering.
 */

#include "net_test.h"
#include "base/util/ring.h"
#include <pthread.h>

static void
TestBasics(void)
{
    NetRing_t ring;
    uint32_t  value;
    uint32_t  i;

    CHECK_STATUS(OS_EINVALPARAMS, NetRingInit(&ring, 0));
    CHECK_STATUS(OS_EINVALPARAMS, NetRingInit(&ring, 3));
    CHECK_STATUS(OS_EINVALPARAMS, NetRingInit(&ring, NET_RING_MAX_CAPACITY * 2));
    CHECK_OK(NetRingInit(&ring, 4));

    CHECK(!NetRingPop(&ring, &value));
    CHECK(!NetRingPeek(&ring, &value));
    for (i = 0; i < 4; i++) {
        CHECK(NetRingPush(&ring, 10 + i));
    }
    // A full queue refuses without changing anything.
    CHECK(!NetRingPush(&ring, 99));
    CHECK(NetRingGetCount(&ring) == 4);
    CHECK(NetRingPeek(&ring, &value) && value == 10);
    for (i = 0; i < 4; i++) {
        CHECK(NetRingPop(&ring, &value) && value == 10 + i);
    }
    CHECK(!NetRingPop(&ring, &value));
    NetRingDestroy(&ring);
}

// The indices wrap at 2^32. The distance and the slot must stay correct.
static void
TestWrapAround(void)
{
    static const uint32_t starts[] = { 0xFFFFFFFFu - 3, 0xFFFFFFF0u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u };
    uint32_t              s;

    for (s = 0; s < sizeof(starts) / sizeof(starts[0]); s++) {
        NetRing_t ring;
        uint32_t  value;
        uint32_t  next = 0;
        uint32_t  expected = 0;
        uint32_t  round;
        uint32_t  i;

        CHECK_OK(NetRingInit(&ring, 8));
        atomic_store(&ring.Head, starts[s]);
        atomic_store(&ring.Tail, starts[s]);

        for (round = 0; round < 200; round++) {
            // Fill to the brim, then check that one more is refused.
            uint32_t fill = 1 + round % 8;
            for (i = 0; i < fill; i++) {
                CHECK(NetRingPush(&ring, next++));
            }
            CHECK(NetRingGetCount(&ring) == fill);
            if (fill == 8) {
                CHECK(!NetRingPush(&ring, 0xDEAD));
            }
            for (i = 0; i < fill; i++) {
                CHECK(NetRingPop(&ring, &value) && value == expected++);
            }
            CHECK(NetRingGetCount(&ring) == 0);
        }
        NetRingDestroy(&ring);
    }
}

typedef struct Shared {
    NetRing_t Ring;
    uint32_t  Count;
    // Data that the producer writes before pushing the index, and the
    // consumer reads after popping it.
    uint64_t* Records;
} Shared_t;

static void*
Producer(
    void* argument)
{
    Shared_t* shared = argument;
    uint32_t  i;

    for (i = 0; i < shared->Count; i++) {
        shared->Records[i % 64] = (uint64_t)i * 3 + 1;
        while (!NetRingPush(&shared->Ring, i % 64)) {
        }
    }
    return NULL;
}

// A record is reused after it is popped, so the producer must not rewrite it
// before the consumer is done. The queue holds 32 entries of 64 records, which
// guarantees that. The consumer checks every value in order.
static void
TestThreaded(void)
{
    Shared_t  shared = { .Count = 200000 };
    pthread_t producer;
    uint32_t  received = 0;
    uint32_t  index;

    shared.Records = calloc(64, sizeof(uint64_t));
    CHECK(shared.Records != NULL);
    CHECK_OK(NetRingInit(&shared.Ring, 32));
    CHECK(pthread_create(&producer, NULL, Producer, &shared) == 0);

    while (received < shared.Count) {
        if (NetRingPop(&shared.Ring, &index)) {
            CHECK(index == received % 64);
            CHECK(shared.Records[index] == (uint64_t)received * 3 + 1);
            received++;
        }
    }
    CHECK(pthread_join(producer, NULL) == 0);
    CHECK(NetRingGetCount(&shared.Ring) == 0);
    NetRingDestroy(&shared.Ring);
    free(shared.Records);
}

int
main(void)
{
    TestBasics();
    TestWrapAround();
    TestThreaded();
    printf("ring_test: ok\n");
    return 0;
}
