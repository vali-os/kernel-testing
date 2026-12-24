/**
 * Shared by the two halves of the futex wait test. The userspace half and the
 * kernel half include different system headers, so they are built apart.
 */
#ifndef __FUTEX_ASYNC_WAIT_H__
#define __FUTEX_ASYNC_WAIT_H__

#define TEST_QUEUE_ID  0x51
#define TEST_BUFFER_ID 0x52

// The page with the results that the kernel and the scheduler share.
extern unsigned char g_testRing[4096];

// Sets up the futexes and creates the queue of the scheduler.
extern void TestKernelInitialize(void);

// Returns how many wait records are linked to a futex.
extern int TestRecordCount(void);

#endif //!__FUTEX_ASYNC_WAIT_H__
