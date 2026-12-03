// Checks the NVMe queue pair (modules/storage/nvme/queue.c): doorbell
// offsets for two strides, ring indexes and the phase bit over several
// wraps, a full submission ring, and the free slots taken from the
// submission head that each completion entry reports.
//
// queue.c is compiled into this file and runs on plain host memory. The
// test plays the controller: it reads the submission entries and writes
// completion entries with the phase bit the controller would use.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifndef NVME_QUEUE_SOURCE
#define NVME_QUEUE_SOURCE "../modules/storage/nvme/queue.c"
#endif
#include NVME_QUEUE_SOURCE

#define TEST_DEPTH 8U

static NvmeCommand_t    g_submissions[TEST_DEPTH];
static NvmeCompletion_t g_completions[TEST_DEPTH];

// The controller's side of the completion ring: where it writes next, and
// the phase bit it writes with.
static uint16_t g_controllerTail;
static uint16_t g_controllerPhase;

static void
__Reset(
    _Out_ NvmeQueue_t* queue,
    _In_  uint32_t     stride)
{
    memset(g_submissions, 0, sizeof(g_submissions));
    memset(g_completions, 0, sizeof(g_completions));
    g_controllerTail = 0;
    g_controllerPhase = 1;
    NvmeQueueInitialize(queue, 1, TEST_DEPTH, stride, g_submissions, g_completions);
}

// Writes the next completion entry the way the controller does: the fields
// first, the status with the current phase bit last.
static void
__Complete(
    _In_ uint16_t commandId,
    _In_ uint16_t submissionHead)
{
    NvmeCompletion_t* entry = &g_completions[g_controllerTail];

    entry->Result = 0x1000U + commandId;
    entry->SubmissionHead = submissionHead;
    entry->SubmissionQueueId = 1;
    entry->CommandId = commandId;
    entry->Status = (uint16_t)g_controllerPhase;
    g_controllerTail++;
    if (g_controllerTail == TEST_DEPTH) {
        g_controllerTail = 0;
        g_controllerPhase ^= 1U;
    }
}

static void
__Submit(
    _In_ NvmeQueue_t* queue,
    _In_ uint16_t     commandId)
{
    NvmeCommand_t command;

    memset(&command, 0, sizeof(command));
    command.Opcode = 0x02;
    command.CommandId = commandId;
    command.Cdw10 = 0xC0DE0000U + commandId;
    assert(NvmeQueueSubmit(queue, &command) == OS_EOK);
}

static void
__TestDoorbells(void)
{
    NvmeQueue_t queue;

    // DSTRD 0: doorbells 4 bytes apart.
    assert(NvmeQueueDoorbellOffset(0, NvmeRingSubmission, 4) == 0x1000);
    assert(NvmeQueueDoorbellOffset(0, NvmeRingCompletion, 4) == 0x1004);
    assert(NvmeQueueDoorbellOffset(1, NvmeRingSubmission, 4) == 0x1008);
    assert(NvmeQueueDoorbellOffset(1, NvmeRingCompletion, 4) == 0x100C);
    // DSTRD 2: 16 bytes apart.
    assert(NvmeQueueDoorbellOffset(0, NvmeRingCompletion, 16) == 0x1010);
    assert(NvmeQueueDoorbellOffset(1, NvmeRingSubmission, 16) == 0x1020);
    assert(NvmeQueueDoorbellOffset(1, NvmeRingCompletion, 16) == 0x1030);

    __Reset(&queue, 16);
    assert(queue.Id == 1 && queue.Depth == TEST_DEPTH);
    assert(queue.SubmissionDoorbell == 0x1020 && queue.CompletionDoorbell == 0x1030);
    assert(queue.SubmissionTail == 0 && queue.SubmissionHead == 0 && queue.CompletionHead == 0);
    assert(queue.ExpectedPhase == 1);
    puts("NVMe queue: doorbell offsets for strides 4 and 16 passed");
}

static void
__TestFullRing(void)
{
    NvmeQueue_t      queue;
    NvmeCommand_t    command;
    NvmeCompletion_t completion;
    uint16_t         i;

    __Reset(&queue, 4);
    assert(NvmeQueueFreeSlots(&queue) == TEST_DEPTH - 1);

    // One slot always stays free, so a ring of 8 takes 7 commands.
    for (i = 0; i < TEST_DEPTH - 1; i++) {
        __Submit(&queue, i);
        assert(g_submissions[i].CommandId == i && g_submissions[i].Cdw10 == 0xC0DE0000U + i);
    }
    assert(NvmeQueueFreeSlots(&queue) == 0 && queue.SubmissionTail == TEST_DEPTH - 1);
    memset(&command, 0, sizeof(command));
    command.CommandId = 99;
    assert(NvmeQueueSubmit(&queue, &command) == OS_EBUSY);
    assert(queue.SubmissionTail == TEST_DEPTH - 1 && g_submissions[TEST_DEPTH - 1].CommandId == 0);

    // The controller took three commands: the head it reports frees three
    // slots, and the tail wraps into them.
    __Complete(0, 3);
    assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_EOK);
    assert(completion.CommandId == 0 && completion.Result == 0x1000U && queue.SubmissionHead == 3);
    assert(NvmeQueueFreeSlots(&queue) == 3);
    __Submit(&queue, 20);
    __Submit(&queue, 21);
    __Submit(&queue, 22);
    assert(queue.SubmissionTail == 2 && g_submissions[7].CommandId == 20 && g_submissions[0].CommandId == 21);
    assert(NvmeQueueFreeSlots(&queue) == 0 && NvmeQueueSubmit(&queue, &command) == OS_EBUSY);

    // A head outside the ring is not used. The entry is still taken.
    __Complete(1, TEST_DEPTH);
    assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_EPROTOCOL);
    assert(completion.CommandId == 1 && queue.SubmissionHead == 3 && queue.CompletionHead == 2);
    assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_ENOENT);
    puts("NVMe queue: full ring, slots freed by the reported head, and a head outside the ring passed");
}

static void
__TestPhaseOverWraps(void)
{
    NvmeQueue_t      queue;
    NvmeCompletion_t completion;
    uint16_t         commandId = 0;
    uint16_t         taken = 0;
    int              round;
    uint16_t         i;

    __Reset(&queue, 4);

    // Nothing written yet: the zeroed memory has phase 0, the queue expects 1.
    assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_ENOENT);

    // Three full wraps and a half, in batches of three, so the batches end
    // at different places in the ring.
    for (round = 0; round < 10; round++) {
        for (i = 0; i < 3; i++) {
            __Submit(&queue, commandId);
            __Complete(commandId, queue.SubmissionTail);
            commandId++;
        }
        for (i = 0; i < 3; i++) {
            assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_EOK);
            assert(completion.CommandId == taken);
            taken++;
        }

        // The entry at the head is from the previous wrap. Its phase is the
        // old one, so it is not taken a second time.
        assert(NvmeQueueTakeCompletion(&queue, &completion) == OS_ENOENT);
        assert(queue.CompletionHead == (uint16_t)(taken % TEST_DEPTH));
        assert(queue.ExpectedPhase == (uint16_t)(((taken / TEST_DEPTH) % 2) == 0 ? 1 : 0));
        assert(queue.SubmissionHead == queue.SubmissionTail);
        assert(NvmeQueueFreeSlots(&queue) == TEST_DEPTH - 1);
    }
    assert(taken == 30 && queue.ExpectedPhase == 0);
    puts("NVMe queue: ring indexes and phase bit over three and a half wraps passed");
}

int
main(void)
{
    __TestDoorbells();
    __TestFullRing();
    __TestPhaseOverWraps();
    return 0;
}
