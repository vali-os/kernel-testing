/**
 * Host tests for the worker command queue, with several producer threads.
 * Run under ThreadSanitizer too (core_test.py --tsan) to check the ordering.
 */

#include "net_test.h"
#include "core/command-queue.h"
#include <pthread.h>
#include <sched.h>

#define PRODUCERS 4
#define PER_PRODUCER 50000

static NetCommand_t
Make(
    uint64_t cookie)
{
    NetCommand_t command = { .Type = NET_COMMAND_SET_ADMIN_STATE, .Device = 1, .Cookie = cookie };
    return command;
}

static void
TestBasics(void)
{
    NetCommandQueue_t queue;
    NetCommand_t      command;
    uint32_t          i;

    CHECK_STATUS(OS_EINVALPARAMS, NetCommandQueueInit(&queue, 0));
    // One cell cannot tell a published command from a free cell.
    CHECK_STATUS(OS_EINVALPARAMS, NetCommandQueueInit(&queue, 1));
    CHECK_STATUS(OS_EINVALPARAMS, NetCommandQueueInit(&queue, 6));
    CHECK_OK(NetCommandQueueInit(&queue, 4));

    CHECK(!NetCommandQueueHasPending(&queue));
    CHECK_STATUS(OS_ENOENT, NetCommandQueueTake(&queue, &command));
    for (i = 0; i < 4; i++) {
        command = Make(100 + i);
        CHECK_OK(NetCommandQueueSubmit(&queue, &command));
    }
    // A full queue refuses and keeps what it has.
    command = Make(999);
    CHECK_STATUS(OS_EBUSY, NetCommandQueueSubmit(&queue, &command));
    for (i = 0; i < 4; i++) {
        CHECK(NetCommandQueueHasPending(&queue));
        CHECK_OK(NetCommandQueueTake(&queue, &command));
        CHECK(command.Cookie == 100 + i);
    }
    CHECK(!NetCommandQueueHasPending(&queue));
    NetCommandQueueDestroy(&queue);
}

// The smallest queue holds two commands, and neither is lost or overwritten.
static void
TestSmallestQueue(void)
{
    NetCommandQueue_t queue;
    NetCommand_t      command;
    uint32_t          round;

    CHECK_OK(NetCommandQueueInit(&queue, 2));
    for (round = 0; round < 50; round++) {
        command = Make(round * 2);
        CHECK_OK(NetCommandQueueSubmit(&queue, &command));
        command = Make(round * 2 + 1);
        CHECK_OK(NetCommandQueueSubmit(&queue, &command));
        CHECK_STATUS(OS_EBUSY, NetCommandQueueSubmit(&queue, &command));
        CHECK_OK(NetCommandQueueTake(&queue, &command));
        CHECK(command.Cookie == round * 2);
        CHECK_OK(NetCommandQueueTake(&queue, &command));
        CHECK(command.Cookie == round * 2 + 1);
        CHECK_STATUS(OS_ENOENT, NetCommandQueueTake(&queue, &command));
    }
    NetCommandQueueDestroy(&queue);
}

// The positions wrap at 2^32. Start close to it and cycle through the wrap.
static void
TestWrapAround(void)
{
    NetCommandQueue_t queue;
    NetCommand_t      command;
    uint32_t          start = 0xFFFFFFFFu - 5;
    uint32_t          i;
    uint32_t          round;

    CHECK_OK(NetCommandQueueInit(&queue, 8));
    for (i = 0; i < 8; i++) {
        atomic_store(&queue.Cells[(start + i) & queue.Mask].Sequence, start + i);
    }
    atomic_store(&queue.SubmitPosition, start);
    queue.TakePosition = start;

    for (round = 0; round < 100; round++) {
        uint32_t fill = 1 + round % 8;
        for (i = 0; i < fill; i++) {
            command = Make(round * 10 + i);
            CHECK_OK(NetCommandQueueSubmit(&queue, &command));
        }
        if (fill == 8) {
            command = Make(0);
            CHECK_STATUS(OS_EBUSY, NetCommandQueueSubmit(&queue, &command));
        }
        for (i = 0; i < fill; i++) {
            CHECK_OK(NetCommandQueueTake(&queue, &command));
            CHECK(command.Cookie == round * 10 + i);
        }
        CHECK_STATUS(OS_ENOENT, NetCommandQueueTake(&queue, &command));
    }
    NetCommandQueueDestroy(&queue);
}

typedef struct Shared {
    NetCommandQueue_t Queue;
} Shared_t;

typedef struct ProducerArgument {
    Shared_t* Shared;
    uint64_t  Id;
} ProducerArgument_t;

static void*
Submit(
    void* argument)
{
    ProducerArgument_t* producer = argument;
    uint32_t            i;

    for (i = 0; i < PER_PRODUCER; i++) {
        NetCommand_t command = Make((producer->Id << 32) | i);
        // A full queue is not an error for the test, the producer just waits.
        while (NetCommandQueueSubmit(&producer->Shared->Queue, &command) != OS_EOK) {
            sched_yield();
        }
    }
    return NULL;
}

// Every command arrives once, whole, and in the order its producer sent it.
static void
TestProducers(void)
{
    Shared_t           shared;
    pthread_t          threads[PRODUCERS];
    ProducerArgument_t arguments[PRODUCERS];
    uint32_t           next[PRODUCERS] = { 0 };
    uint32_t           received = 0;
    uint32_t           i;

    CHECK_OK(NetCommandQueueInit(&shared.Queue, 64));
    for (i = 0; i < PRODUCERS; i++) {
        arguments[i] = (ProducerArgument_t) { &shared, i };
        CHECK(pthread_create(&threads[i], NULL, Submit, &arguments[i]) == 0);
    }

    while (received < PRODUCERS * PER_PRODUCER) {
        NetCommand_t command;
        if (NetCommandQueueTake(&shared.Queue, &command) == OS_EOK) {
            uint32_t producer = (uint32_t)(command.Cookie >> 32);
            CHECK(producer < PRODUCERS);
            CHECK(command.Type == NET_COMMAND_SET_ADMIN_STATE && command.Device == 1);
            CHECK((uint32_t)command.Cookie == next[producer]++);
            received++;
        }
    }
    for (i = 0; i < PRODUCERS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    CHECK(!NetCommandQueueHasPending(&shared.Queue));
    NetCommandQueueDestroy(&shared.Queue);
}

int
main(void)
{
    TestBasics();
    TestSmallestQueue();
    TestWrapAround();
    TestProducers();
    printf("command_test: ok\n");
    return 0;
}
