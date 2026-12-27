// Checks ArchProcessorSendInterrupt in kernel/arch/x86/interrupts/api.c.
// The test verifies core ID and vector validation for both xAPIC and x2APIC
// modes, checks that an uninitialized APIC returns OS_ENOTSUPPORTED without
// sending anything, and checks that ApicSendInterrupt errors come back to the
// caller instead of panicking.
//
// x86_send_interrupt_test.py builds it with API_SOURCE naming the file so it
// can test mutated copies. Only ArchProcessorSendInterrupt is called, and the
// linker drops the rest of api.c.
#ifndef API_SOURCE
#define API_SOURCE "../kernel/arch/x86/interrupts/api.c"
#endif

#include API_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static oserr_t           g_apicInitializedStatus = OS_EOK;
static int               g_x2ApicMode            = 0;
static oserr_t           g_sendResult            = OS_EOK;
static unsigned int      g_isX2ApicCalls         = 0;
static unsigned int      g_sendCalls             = 0;
static InterruptTarget_t g_lastTarget            = InterruptTarget_ALL;
static uuid_t            g_lastCoreId            = 0;
static uint32_t          g_lastVector            = 0;

static void
__Reset(
    _In_ oserr_t initializedStatus,
    _In_ int     x2ApicMode,
    _In_ oserr_t sendResult)
{
    g_apicInitializedStatus = initializedStatus;
    g_x2ApicMode            = x2ApicMode;
    g_sendResult            = sendResult;
    g_isX2ApicCalls         = 0;
    g_sendCalls             = 0;
    g_lastTarget            = InterruptTarget_ALL;
    g_lastCoreId            = 0;
    g_lastVector            = 0;
}

oserr_t
ApicIsInitialized(void)
{
    return g_apicInitializedStatus;
}

int
ApicIsX2Apic(void)
{
    g_isX2ApicCalls++;
    return g_x2ApicMode;
}

oserr_t
ApicSendInterrupt(
    _In_ InterruptTarget_t type,
    _In_ uuid_t            specific,
    _In_ uint32_t          vector)
{
    g_sendCalls++;
    g_lastTarget = type;
    g_lastCoreId = specific;
    g_lastVector = vector;
    return g_sendResult;
}

void
DebugPanic(
    _In_ int         scope,
    _In_ Context_t*  context,
    _In_ const char* message, ...)
{
    (void)scope;
    (void)context;
    printf("unexpected DebugPanic: %s\n", message);
    exit(1);
}

static void
__CheckValidSend(
    _In_ int      x2ApicMode,
    _In_ uuid_t   coreId,
    _In_ uuid_t   interruptId,
    _In_ uint32_t expectedVector)
{
    oserr_t status;

    __Reset(OS_EOK, x2ApicMode, OS_EOK);
    status = ArchProcessorSendInterrupt(coreId, interruptId);
    CHECK(status == OS_EOK);
    CHECK(g_sendCalls == 1);
    CHECK(g_lastTarget == InterruptTarget_SPECIFIC);
    CHECK(g_lastCoreId == coreId);
    CHECK(g_lastVector == expectedVector);
}

static void
__CheckRejected(
    _In_ int     x2ApicMode,
    _In_ uuid_t  coreId,
    _In_ uuid_t  interruptId,
    _In_ oserr_t expectedStatus)
{
    oserr_t status;

    __Reset(OS_EOK, x2ApicMode, OS_EOK);
    status = ArchProcessorSendInterrupt(coreId, interruptId);
    CHECK(status == expectedStatus);
    CHECK(g_sendCalls == 0);
}

int
main(void)
{
    // Valid xAPIC sends, including boot core 0 and non-zero high 16 bits.
    __CheckValidSend(0, 0, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);
    __CheckValidSend(0, 0xFEU, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);
    __CheckValidSend(0, 0, (5U << 16) | 32U, 32U);
    __CheckValidSend(0, 1, (0x1234U << 16) | 0xE0U, 0xE0U);
    __CheckValidSend(0, 7, (0xFFFFU << 16) | 0xFFU, 0xFFU);

    // Valid x2APIC sends accept IDs above the 8-bit xAPIC limit except broadcast.
    __CheckValidSend(1, 0, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);
    __CheckValidSend(1, 0xFFU, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);
    __CheckValidSend(1, 0x100U, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);
    __CheckValidSend(1, 0x12345678U, (9U << 16) | 0xE1U, 0xE1U);
    __CheckValidSend(1, 0xFFFFFFFEU, INTERRUPT_SCHEDULER, INTERRUPT_SCHEDULER);

    // Delivery errors come back to the caller without panicking.
    __Reset(OS_EOK, 0, OS_ETIMEOUT);
    CHECK(ArchProcessorSendInterrupt(1, INTERRUPT_SCHEDULER) == OS_ETIMEOUT);
    CHECK(g_sendCalls == 1);

    __Reset(OS_EOK, 1, OS_EUNKNOWN);
    CHECK(ArchProcessorSendInterrupt(0x100U, INTERRUPT_SCHEDULER) == OS_EUNKNOWN);
    CHECK(g_sendCalls == 1);

    // Uninitialized APIC returns OS_ENOTSUPPORTED without querying mode or sending.
    __Reset(OS_ENOTSUPPORTED, 0, OS_EOK);
    CHECK(ArchProcessorSendInterrupt(1, INTERRUPT_SCHEDULER) == OS_ENOTSUPPORTED);
    CHECK(g_isX2ApicCalls == 0);
    CHECK(g_sendCalls == 0);

    // Invalid interrupt IDs and CPU exception vectors are rejected before sending.
    __CheckRejected(0, 1, UUID_INVALID, OS_EINVALPARAMS);
    __CheckRejected(0, 1, 14U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, 31U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, (7U << 16) | 31U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, 0x100U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, (1U << 16) | 0x100U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, (1U << 16) | 0x1E0U, OS_EINVALPARAMS);
    __CheckRejected(0, 1, 0xFFFFU, OS_EINVALPARAMS);
    __CheckRejected(0, 1, 0xFFFFFFFFU, OS_EINVALPARAMS);

    // Broadcast and out-of-range physical APIC IDs are rejected for each mode.
    __CheckRejected(0, 0xFFU, INTERRUPT_SCHEDULER, OS_EINVALPARAMS);
    __CheckRejected(0, 0x100U, INTERRUPT_SCHEDULER, OS_EINVALPARAMS);
    __CheckRejected(0, 0xFFFFFFFFU, INTERRUPT_SCHEDULER, OS_EINVALPARAMS);
    __CheckRejected(1, 0xFFFFFFFFU, INTERRUPT_SCHEDULER, OS_EINVALPARAMS);

    printf("x86 send interrupt: xAPIC/x2APIC routing, bounds checks, and error propagation passed\n");
    return 0;
}
