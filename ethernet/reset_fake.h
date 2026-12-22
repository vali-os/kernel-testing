// A fake of the GPIO line request (ddk/devices/gpio-line.h) and of the job
// sleep, for the Ethernet driver tests that run the real reset pulse
// (modules/eth/common/firmware-reset.c). Each call is recorded in order, so
// a test can check the order of the line levels against the waits.

#ifndef __TESTING_ETHERNET_RESET_FAKE_H__
#define __TESTING_ETHERNET_RESET_FAKE_H__

#include <ddk/devices/gpio-line.h>

enum ResetFakeCall {
    // DeviceGpioLineSetOutput. Value is the level.
    ResetFakeOutput,
    // DeviceGpioLineSet. Value is the level.
    ResetFakeSet,
    // usched_job_sleep_us. Value is the time in microseconds.
    ResetFakeSleep
};

struct ResetFakeEvent {
    enum ResetFakeCall Call;
    uint32_t           Value;
};

#define RESET_FAKE_MAX_EVENTS 16U

// The calls so far, in order.
extern struct ResetFakeEvent g_resetEvents[RESET_FAKE_MAX_EVENTS];
extern unsigned              g_resetEventCount;

// The line of the last line request, with its property name copied.
extern DeviceGpioLine_t g_resetLine;
extern char             g_resetProperty[32];

// The answer of the next DeviceGpioLineSetOutput and DeviceGpioLineSet.
extern oserr_t g_resetOutputStatus;
extern oserr_t g_resetSetStatus;

// Nonzero makes usched_job_sleep_us fail, so the pulse busy-waits with
// DDKStallUs, which the test itself supplies.
extern int g_resetSleepFails;

// Called on each line request when set. Returns nonzero when a line request
// is allowed now, for example only while the device is prepared.
extern int (*g_resetLineAllowed)(void);

// Clears the log and the failures.
void ResetFakeClear(void);

// Checks that the log is one whole pulse: output at the asserted level, a
// wait of assertUs when nonzero, the release, and a wait of deassertUs when
// nonzero. Returns nonzero when it is.
int ResetFakeIsPulse(uint32_t assertUs, uint32_t deassertUs);

#endif //!__TESTING_ETHERNET_RESET_FAKE_H__
