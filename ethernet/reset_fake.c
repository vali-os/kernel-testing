// See reset_fake.h.

#include <assert.h>
#include <errno.h>
#include <string.h>

#include "reset_fake.h"

struct ResetFakeEvent g_resetEvents[RESET_FAKE_MAX_EVENTS];
unsigned              g_resetEventCount;
DeviceGpioLine_t      g_resetLine;
char                  g_resetProperty[32];
oserr_t               g_resetOutputStatus;
oserr_t               g_resetSetStatus;
int                   g_resetSleepFails;
int                   (*g_resetLineAllowed)(void);

static void
__Record(
    _In_ enum ResetFakeCall call,
    _In_ uint32_t           value)
{
    assert(g_resetEventCount < RESET_FAKE_MAX_EVENTS);
    g_resetEvents[g_resetEventCount++] = (struct ResetFakeEvent) { call, value };
}

static void
__RecordLine(
    _In_ const DeviceGpioLine_t* line)
{
    assert(line != NULL && line->Property != NULL && strlen(line->Property) < sizeof(g_resetProperty));
    assert(g_resetLineAllowed == NULL || g_resetLineAllowed());
    g_resetLine = *line;
    strcpy(g_resetProperty, line->Property);
    g_resetLine.Property = g_resetProperty;
}

oserr_t
DeviceGpioLineSetOutput(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level)
{
    __RecordLine(line);
    __Record(ResetFakeOutput, level);
    return g_resetOutputStatus;
}

oserr_t
DeviceGpioLineSet(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level)
{
    __RecordLine(line);
    __Record(ResetFakeSet, level);
    return g_resetSetStatus;
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    if (g_resetSleepFails) {
        errno = EIO;
        return -1;
    }
    __Record(ResetFakeSleep, (uint32_t)microseconds);
    return 0;
}

void
ResetFakeClear(void)
{
    memset(g_resetEvents, 0, sizeof(g_resetEvents));
    memset(&g_resetLine, 0, sizeof(g_resetLine));
    memset(g_resetProperty, 0, sizeof(g_resetProperty));
    g_resetEventCount = 0;
    g_resetOutputStatus = OS_EOK;
    g_resetSetStatus = OS_EOK;
    g_resetSleepFails = 0;
}

int
ResetFakeIsPulse(
    _In_ uint32_t assertUs,
    _In_ uint32_t deassertUs)
{
    struct ResetFakeEvent expected[4];
    unsigned              count = 0;

    expected[count++] = (struct ResetFakeEvent) { ResetFakeOutput, DEVICE_GPIO_LINE_ASSERTED };
    if (assertUs != 0) {
        expected[count++] = (struct ResetFakeEvent) { ResetFakeSleep, assertUs };
    }
    expected[count++] = (struct ResetFakeEvent) { ResetFakeSet, DEVICE_GPIO_LINE_RELEASED };
    if (deassertUs != 0) {
        expected[count++] = (struct ResetFakeEvent) { ResetFakeSleep, deassertUs };
    }

    if (g_resetEventCount != count) {
        return 0;
    }
    for (unsigned i = 0; i < count; i++) {
        if (g_resetEvents[i].Call != expected[i].Call || g_resetEvents[i].Value != expected[i].Value) {
            return 0;
        }
    }
    return 1;
}
