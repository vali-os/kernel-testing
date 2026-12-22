// The calls of sci_fake.c for the tests that link it.
#ifndef __TEST_SCI_FAKE_H__
#define __TEST_SCI_FAKE_H__

#include <os/osdefs.h>

// Makes DeviceInterruptAllocate of the SCI answer status.
void TestSciRefuse(oserr_t status);

// The line deviced reserved for the SCI and its flags, or -1 when it is not
// enabled.
int TestSciLine(unsigned int* flags);

// Runs the fast handler once, as on an interrupt. Returns 1 when it answered
// handled.
int TestSciFire(void);

// Waits until the SCI job has handled every signal and waits again.
void TestSciSettle(void);

// The jobs queued so far: detached ones (the AML thread) and ones on the
// main unit (the SCI job), 0 or 1 each.
void TestJobsQueued(int* detached, int* shared);

#endif //!__TEST_SCI_FAKE_H__
