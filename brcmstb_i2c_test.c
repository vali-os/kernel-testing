/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test for the Broadcom BSC I2C driver (modules/serial/i2c/brcmstb),
 * linked with the real device.c and engine.c, the shared controller host
 * (modules/platform/common) and the shared I2C library (modules/serial/i2c/
 * common). The cases of the contract go through the generated ctt_i2c client
 * and server.
 *
 * No QEMU machine is known to model the controller, so the controller is a
 * model with its own numbers, taken from Linux's i2c-brcmstb.c:
 * - Two register ranges on the BCM2711 and one on the BCM2712. Every access
 *   must be 32 bits wide, aligned, on a mapped range and at a register that
 *   the driver may use.
 * - An access before the device's "first access now" line, or before deviced
 *   knows the device as an I2C controller, fails the test.
 * - On the BCM2711 the automatic reader holds the controller until its
 *   release bit is written. A step before that fails the test.
 * - A step starts when START is written. It needs the speed, the interrupt
 *   bit and the wide data registers. It ends after StepUs of the fake clock,
 *   or never. DONE stays set until 0 is written to the enable register.
 * - The bus is written down as tokens: S (START), Sr (repeated START), S?
 *   (a START on a kept bus that no RESTART announced), A50w/A50r (address and
 *   direction), N (NACK), w<n> and r<n> (bytes of a step), P (STOP), X (a
 *   step that was given up).
 * - Behind the bus sits an EDID device: a write to 0x30 sets the segment, a
 *   write to 0x50 the offset, and a read from 0x50 returns the bytes. A STOP
 *   sets the segment back to 0.
 * - The test has one thread. A call that has to wait for the bus is made from
 *   inside the sleep of the call that holds it, and its wait moves the fake
 *   clock to its deadline.
 * - The fake clock only moves when the driver sleeps or waits. More than a few looks
 *   at the status without a sleep count as spinning and fail the test.
 *
 * Where the model shares the driver's guesses: what RESTART, NO_START and
 * NO_STOP do on the bus follows from their names. A step that ends with a
 * NACK sends a STOP in the model. The hardware may keep the bus.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_driver_service_server.h>
#include <ctt_i2c_service_client.h>
#include <ctt_i2c_service_server.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <os/convert/grants.h>
#include <os/device.h>
#include <os/shm.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include "device.h"

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

// The devices: both controllers of a Pi 4, one of a Pi 5.
#define PI4_ID       40U
#define PI4_ID_2     41U
#define PI5_ID       42U
#define DEVICE_COUNT 3U

// The controller as Linux describes it. The test uses its own numbers, so a
// wrong number in registers.h is caught.
#define MODEL_ADDRESS     0x00U
#define MODEL_DATA_IN     0x04U
#define MODEL_COUNT       0x24U
#define MODEL_CONTROL     0x28U
#define MODEL_ENABLE      0x2CU
#define MODEL_DATA_OUT    0x30U
#define MODEL_HIGH        0x50U
#define MODEL_LENGTH      0x58U
#define MODEL_WORDS       (MODEL_LENGTH / 4U)
#define MODEL_RELEASE     0x26CU
#define MODEL_AUTO_LENGTH 0x300U
#define MODEL_STEP        32U
#define MODEL_SPEED_97500 0x90U

#define EDID_BYTES  1024U
#define STEP_NEVER  UINT64_MAX
#define NO_FAILURE  0xFFFFFFFFU
#define MAX_EVENTS  64U
#define MAX_LINES   64U
#define MAX_MUTEXES 64U
#define CLIENT_BUFFER 8192U
#define SHM_HANDLE    0x5150U

enum EventKind {
    EvPrepare,
    EvStop,
    EvAcquire,
    EvRelease,
    EvEnable,
    EvDisable,
    EvAuto,
    EvReset,
    EvStep
};

struct Model {
    // Setup.
    int      Prepared;
    int      Mapped[2];
    uint32_t Kinds;
    int      Announced;

    // The controller.
    uint32_t Registers[MODEL_WORDS];
    int      Released;
    unsigned Releases;
    unsigned Accesses;
    int      Running;
    int      Done;
    int      StuckDone;
    int      Nack;
    int      PendingNack;
    uint64_t EndUs;
    uint8_t  PendingRead[MODEL_STEP];
    int      PendingIsRead;
    unsigned Steps;

    // The bus and the device behind it.
    char     Bus[8192];
    int      Held;
    int      Restart;
    uint32_t Segment;
    uint32_t Offset;
    uint32_t AbsentAddress;
    int      RefuseData;
    unsigned RefuseAtStep;
    uint8_t  Edid[EDID_BYTES];

    // Faults and times.
    uint64_t StepUs;
    unsigned HangAtStep;
    uint32_t FailOffset;
};

static struct Model   g_models[DEVICE_COUNT];
static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventCount;
static uint64_t       g_nowUs;
static uint64_t       g_oversleepUs;
static int            g_sleepFails;
static unsigned       g_looks;
static oserr_t        g_enableStatus;
static uint32_t       g_speed;
static int            g_withoutSpeed;
static int            g_swapRanges;
static uint32_t       g_registersLength;
static char           g_lines[MAX_LINES][512];
static int            g_levels[MAX_LINES];
static uint32_t       g_lineCount;
static int            g_deadlineFails;
static unsigned       g_i2cProtocols;
// Called once from the next sleep of a transfer, or from a wait for the bus.
static void           (*g_onSleep)(void);
static void           (*g_onWait)(void);
// Called while deviced handles the enable of the kind.
static void           (*g_onEnable)(void);
// Called when the host stops a device, while its record still exists.
static void           (*g_onStop)(void);
// How often a deadline was made. The library makes one for every call to a
// controller it knows.
static unsigned       g_deadlines;

static const char* const g_names[DEVICE_COUNT] = { "i2c@7ef04500", "i2c@7ef09500", "i2c@7d508200" };
static const uint64_t    g_bases[DEVICE_COUNT] = { 0xfef04500U, 0xfef09500U, 0x107d508200U };

static struct Model*
__Model(
    _In_ uuid_t device)
{
    CHECK(device >= PI4_ID && device < PI4_ID + DEVICE_COUNT);
    return &g_models[device - PI4_ID];
}

static void
__Record(
    _In_ enum EventKind kind)
{
    // Steps repeat, so only the first of a row is kept.
    if (kind == EvStep && g_eventCount != 0 && g_events[g_eventCount - 1] == EvStep) {
        return;
    }
    CHECK(g_eventCount < MAX_EVENTS);
    g_events[g_eventCount++] = kind;
}

static int
__EventsAre(
    _In_ const enum EventKind* expected,
    _In_ uint32_t              count)
{
    return g_eventCount == count && memcmp(g_events, expected, count * sizeof(expected[0])) == 0;
}

// ---------------------------------------------------------------------------
// The log
// ---------------------------------------------------------------------------

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    char*   line;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }

    CHECK(g_lineCount < MAX_LINES);
    line = g_lines[g_lineCount];
    va_start(arguments, format);
    vsnprintf(line, sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_levels[g_lineCount++] = (int)level;

    for (uint32_t i = 0; i < DEVICE_COUNT; i++) {
        char base[32];

        snprintf(base, sizeof(base), "0x%llx", (unsigned long long)g_bases[i]);
        if (strstr(line, "first access now") != NULL && strstr(line, g_names[i]) != NULL &&
            strstr(line, base) != NULL) {
            CHECK(!g_models[i].Announced);
            g_models[i].Announced = 1;
        }
    }
}

static uint32_t
__CountLines(
    _In_ int         level,
    _In_ const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_lineCount; i++) {
        if ((level < 0 || g_levels[i] == level) && strstr(g_lines[i], text) != NULL) {
            count++;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// The controller model
// ---------------------------------------------------------------------------

static void
__Token(
    _In_ struct Model* model,
    _In_ const char*   format, ...)
{
    size_t  length = strlen(model->Bus);
    va_list arguments;

    if (length != 0) {
        CHECK(length + 1 < sizeof(model->Bus));
        model->Bus[length++] = ' ';
        model->Bus[length] = '\0';
    }
    va_start(arguments, format);
    CHECK((size_t)vsnprintf(model->Bus + length, sizeof(model->Bus) - length, format, arguments) <
          sizeof(model->Bus) - length);
    va_end(arguments);
}

// Compares the bus since the last call, then clears it.
static int
__BusIs(
    _In_ uuid_t      device,
    _In_ const char* expected)
{
    struct Model* model = __Model(device);
    int           same = strcmp(model->Bus, expected) == 0;

    if (!same) {
        printf("bus \"%s\", expected \"%s\"\n", model->Bus, expected);
    }
    model->Bus[0] = '\0';
    return same;
}

static void
__Stop(
    _In_ struct Model* model)
{
    __Token(model, "P");
    model->Held = 0;
    model->Restart = 0;
    model->Segment = 0;
}

static void
__DeviceWrite(
    _In_ struct Model* model,
    _In_ uint32_t      address,
    _In_ uint8_t       value)
{
    if (address == 0x30U) {
        model->Segment = value;
    } else {
        model->Offset = value;
    }
}

// Runs the bytes of a step on the bus. The driver sees the end of it after
// StepUs.
static void
__StartStep(
    _In_ struct Model* model,
    _In_ uint32_t      enable)
{
    uint32_t control = model->Registers[MODEL_CONTROL / 4U];
    uint32_t count = model->Registers[MODEL_COUNT / 4U];
    uint32_t address = model->Registers[MODEL_ADDRESS / 4U];
    int      isRead = (control & 0x3U) == 1U;

    CHECK(model->Released);
    CHECK(!model->Running && !model->Done);
    CHECK((control & ~0x3U) == (MODEL_SPEED_97500 | 0x40U));
    CHECK((control & 0x3U) <= 1U);
    CHECK(model->Registers[MODEL_HIGH / 4U] == 0x40U);
    CHECK(count >= 1 && count <= MODEL_STEP);
    CHECK((enable & ~0x71U) == 0);
    CHECK((int)(address & 1U) == isRead);
    address >>= 1;

    __Record(EvStep);
    model->Steps++;
    model->Running = 1;
    model->PendingNack = 0;
    model->PendingIsRead = isRead;
    model->EndUs = model->StepUs == STEP_NEVER || model->Steps == model->HangAtStep ?
        STEP_NEVER : g_nowUs + model->StepUs;

    if (enable & 0x20U) {
        CHECK(model->Held);
    } else {
        __Token(model, model->Held ? (model->Restart ? "Sr" : "S?") : "S");
        __Token(model, "A%02x%c", address, isRead ? 'r' : 'w');
        if (address == model->AbsentAddress || (address != 0x30U && address != 0x50U)) {
            __Token(model, "N");
            model->PendingNack = 1;
            __Stop(model);
            return;
        }
    }

    __Token(model, "%c%u", isRead ? 'r' : 'w', count);
    if ((!isRead && model->RefuseData) || model->Steps == model->RefuseAtStep) {
        __Token(model, "N");
        model->PendingNack = 1;
        __Stop(model);
        return;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (isRead) {
            model->PendingRead[i] = model->Edid[(model->Segment * 256U + model->Offset) % EDID_BYTES];
            model->Offset++;
        } else {
            uint32_t word = model->Registers[(MODEL_DATA_IN + (i & ~3U)) / 4U];
            __DeviceWrite(model, address, (uint8_t)(word >> ((i & 3U) * 8U)));
        }
    }

    model->Held = 1;
    model->Restart = (enable & 0x40U) != 0;
    if (!(enable & 0x10U)) {
        CHECK(!model->Restart);
        __Stop(model);
    }
}

// Lets a step end once its time has passed.
static void
__Advance(
    _In_ struct Model* model)
{
    if (!model->Running || g_nowUs < model->EndUs) {
        return;
    }

    model->Running = 0;
    model->Done = 1;
    model->Nack = model->PendingNack;
    if (model->PendingIsRead && !model->Nack) {
        memcpy(&model->Registers[MODEL_DATA_OUT / 4U], model->PendingRead, MODEL_STEP);
    }
}

static void
__WriteEnable(
    _In_ struct Model* model,
    _In_ uint32_t      value)
{
    g_looks = 0;
    if (value & 1U) {
        __StartStep(model, value);
        return;
    }

    CHECK(value == 0);
    if (model->Steps == 0) {
        __Record(EvReset);
    }
    if (model->Running) {
        __Token(model, "X");
        model->Held = 0;
    }
    model->Running = 0;
    model->Done = 0;
    model->Nack = 0;
}

// Range ids: two for each device, the controller's range first.
static struct Model*
__CheckAccess(
    _In_  DeviceIo_t* io,
    _In_  size_t      offset,
    _In_  size_t      length,
    _Out_ int*        isAuto)
{
    struct Model* model;

    CHECK(io->Id < DEVICE_COUNT * 2U);
    model = &g_models[io->Id / 2U];
    *isAuto = (int)(io->Id % 2U);
    CHECK(length == 4U && offset % 4U == 0U);
    CHECK(offset < (*isAuto ? MODEL_AUTO_LENGTH : MODEL_LENGTH));
    CHECK(model->Mapped[*isAuto]);
    // The two rules of the first access.
    CHECK(model->Kinds == DEVICE_CONTROLLER_I2C);
    CHECK(model->Announced);
    model->Accesses++;
    return model;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    struct Model* model;
    int           isAuto;

    model = __CheckAccess(io, offset, length, &isAuto);
    CHECK(!isAuto);
    __Advance(model);
    if (offset == MODEL_ENABLE) {
        CHECK(++g_looks < 6U);
        return (model->Done || model->StuckDone ? 2U : 0U) | (model->Nack ? 4U : 0U);
    }

    CHECK(offset >= MODEL_DATA_OUT && offset < MODEL_HIGH);
    CHECK(!model->Running);
    return model->Registers[offset / 4U];
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    struct Model* model;
    int           isAuto;

    model = __CheckAccess(io, offset, length, &isAuto);
    if (model->FailOffset == offset) {
        return OS_EINVALPARAMS;
    }
    if (isAuto) {
        CHECK(offset == MODEL_RELEASE && value == 2U);
        model->Released = 1;
        model->Releases++;
        __Record(EvAuto);
        return OS_EOK;
    }

    CHECK(offset < MODEL_DATA_OUT || offset == MODEL_HIGH);
    if (offset == MODEL_ENABLE) {
        __WriteEnable(model, (uint32_t)value);
        return OS_EOK;
    }
    model->Registers[offset / 4U] = (uint32_t)value;
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// The clock
// ---------------------------------------------------------------------------

uint64_t
DDKGetTimeUs(
    _In_ enum OSTimeSource source)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    return g_nowUs;
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    CHECK(microseconds != 0);
    if (g_sleepFails) {
        errno = EINVAL;
        return -1;
    }
    g_nowUs += microseconds + g_oversleepUs;
    if (g_onSleep != NULL) {
        void (*hook)(void) = g_onSleep;

        g_onSleep = NULL;
        hook();
    }
    g_looks = 0;
    return 0;
}

int
usched_deadline_after_us(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* until)
{
    uint64_t deadlineUs = g_nowUs + microseconds;

    g_deadlines++;
    if (g_deadlineFails) {
        errno = EINVAL;
        return -1;
    }
    until->tv_sec = (time_t)(deadlineUs / 1000000U);
    until->tv_nsec = (long)(deadlineUs % 1000000U) * 1000L;
    return 0;
}

// ---------------------------------------------------------------------------
// Locks. The test has one thread, so a wait would never end.
// ---------------------------------------------------------------------------

static struct usched_mtx* g_held[MAX_MUTEXES];

static int
__HeldSlot(
    _In_ struct usched_mtx* mutex)
{
    for (int i = 0; i < (int)MAX_MUTEXES; i++) {
        if (g_held[i] == mutex) {
            return i;
        }
    }
    return -1;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; CHECK(type == USCHED_MUTEX_PLAIN); }

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    int slot;

    CHECK(__HeldSlot(mutex) < 0);
    slot = __HeldSlot(NULL);
    CHECK(slot >= 0);
    g_held[slot] = mutex;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    int slot = __HeldSlot(mutex);

    CHECK(slot >= 0);
    g_held[slot] = NULL;
}

static int
__NothingHeld(void)
{
    for (uint32_t i = 0; i < MAX_MUTEXES; i++) {
        if (g_held[i] != NULL) {
            return 0;
        }
    }
    return 1;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; }
void
usched_cnd_wait(
    struct usched_cnd* condition,
    struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    CHECK(0);
}

// Nothing can wake the only thread, so the wait lasts until its deadline.
int
usched_cnd_timedwait(
    struct usched_cnd*     condition,
    struct usched_mtx*     mutex,
    const struct timespec* until)
{
    uint64_t deadlineUs = (uint64_t)until->tv_sec * 1000000U + (uint64_t)until->tv_nsec / 1000U;

    (void)condition;
    usched_mtx_unlock(mutex);
    if (g_onWait != NULL) {
        g_onWait();
    }
    if (g_nowUs < deadlineUs) {
        g_nowUs = deadlineUs;
    }
    usched_mtx_lock(mutex);
    errno = ETIME;
    return -1;
}

// ---------------------------------------------------------------------------
// deviced
// ---------------------------------------------------------------------------

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    struct Model* model = __Model(device);

    CHECK(stage == DevicePrepare || stage == DeviceStop);
    CHECK(model->Prepared == (stage == DeviceStop));
    if (stage == DeviceStop && g_onStop != NULL) {
        g_onStop();
    }
    model->Prepared = stage == DevicePrepare;
    __Record(stage == DevicePrepare ? EvPrepare : EvStop);
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* io)
{
    CHECK(io->Id < DEVICE_COUNT * 2U && g_models[io->Id / 2U].Prepared);
    g_models[io->Id / 2U].Mapped[io->Id % 2U] = 1;
    __Record(EvAcquire);
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* io)
{
    CHECK(io->Id < DEVICE_COUNT * 2U);
    g_models[io->Id / 2U].Mapped[io->Id % 2U] = 0;
    __Record(EvRelease);
    return OS_EOK;
}

// The kind a tree device gets once part A of stage 1c is in deviced. deviced
// refuses a device that is not prepared.
oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(kinds == DEVICE_CONTROLLER_I2C && __Model(device)->Prepared);
    if (g_enableStatus != OS_EOK) {
        return g_enableStatus;
    }
    __Model(device)->Kinds = kinds;
    __Record(EvEnable);
    if (g_onEnable != NULL) {
        g_onEnable();
    }
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(kinds == __Model(device)->Kinds);
    __Model(device)->Kinds = 0;
    __Record(EvDisable);
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    uint32_t index = device - PI4_ID;
    uint32_t bsc = g_swapRanges ? 1U : 0U;

    CHECK(__Model(device)->Prepared);
    memset(resources, 0, sizeof(*resources));
    resources->Count = device == PI5_ID ? 1U : 2U;
    if (device == PI5_ID) {
        bsc = 0;
    } else {
        resources->Registers[1U - bsc].Id = index * 2U + 1U;
        resources->Registers[1U - bsc].Type = DeviceIoMemoryBased;
        resources->Registers[1U - bsc].Access.Memory.PhysicalBase = 0xfef00b00U;
        resources->Registers[1U - bsc].Access.Memory.Length = MODEL_AUTO_LENGTH;
    }
    resources->Registers[bsc].Id = index * 2U;
    resources->Registers[bsc].Type = DeviceIoMemoryBased;
    resources->Registers[bsc].Access.Memory.PhysicalBase = g_bases[index];
    resources->Registers[bsc].Access.Memory.Length = g_registersLength;
    return OS_EOK;
}

static uint8_t*
__Text(
    _In_ uint8_t*    cursor,
    _In_ const void* bytes,
    _In_ uint32_t    length)
{
    memcpy(cursor, bytes, length);
    return cursor + ((length + 3U) & ~3U);
}

static uint8_t*
__Property(
    _In_ uint8_t*    cursor,
    _In_ const char* name,
    _In_ const void* value,
    _In_ uint32_t    valueLength)
{
    uint32_t lengths[2] = { (uint32_t)strlen(name) + 1U, valueLength };

    cursor = __Text(cursor, lengths, sizeof(lengths));
    cursor = __Text(cursor, name, lengths[0]);
    return __Text(cursor, value, valueLength);
}

static const char*
__CompatibleOf(
    _In_ uuid_t device)
{
    return device == PI5_ID ? "brcm,brcmstb-i2c" : "brcm,bcm2711-hdmi-i2c";
}

// The node of a device as the bundled trees have it, in the version 2 layout
// of firmware-node.h.
oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              device,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    static const char                   names[] = "bsc\0auto-i2c";
    static const char                   swapped[] = "auto-i2c\0bsc";
    const char*                         name = g_names[device - PI4_ID];
    const char*                         compatible = __CompatibleOf(device);
    uint8_t                             speed[4] = {
        (uint8_t)(g_speed >> 24), (uint8_t)(g_speed >> 16), (uint8_t)(g_speed >> 8), (uint8_t)g_speed
    };
    struct DeviceFirmwareNodeRequest*   chunk = buffer;
    struct DeviceFirmwareTreeHeader     tree = { 0 };
    struct DeviceFirmwareTreeNodeHeader record = { 0 };
    struct DeviceFirmwareNodeHeader     node = { 0 };
    uint8_t                             data[512] = { 0 };
    uint8_t*                            nodeStart;
    uint8_t*                            cursor;

    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*chunk));
    CHECK(chunk->Depth == 1U && chunk->Offset == 0);

    nodeStart = data + sizeof(tree) + sizeof(record) + ((strlen(name) + 1U + 3U) & ~3U);
    cursor = nodeStart + sizeof(node);
    cursor = __Property(cursor, "compatible", compatible, (uint32_t)strlen(compatible) + 1U);
    node.PropertyCount = 1;
    if (!g_withoutSpeed) {
        cursor = __Property(cursor, "clock-frequency", speed, sizeof(speed));
        node.PropertyCount++;
    }
    if (device != PI5_ID) {
        cursor = __Property(cursor, "reg-names", g_swapRanges ? swapped : names, sizeof(names));
        node.PropertyCount++;
    }

    node.Version = DEVICE_FIRMWARE_NODE_VERSION;
    node.Length = (uint32_t)(cursor - nodeStart);
    node.ParentAddressCells = 1;
    node.ParentSizeCells = 1;
    record.Parent = DEVICE_FIRMWARE_NODE_NO_PARENT;
    record.Flags = DEVICE_FIRMWARE_NODE_ENABLED | DEVICE_FIRMWARE_NODE_HAS_REG;
    record.NameLength = (uint32_t)strlen(name) + 1U;
    record.Length = node.Length;
    tree.Version = DEVICE_FIRMWARE_TREE_VERSION;
    tree.Length = (uint32_t)(cursor - data);
    tree.Depth = 1;
    tree.NodeCount = 1;
    memcpy(data, &tree, sizeof(tree));
    memcpy(data + sizeof(tree), &record, sizeof(record));
    memcpy(data + sizeof(tree) + sizeof(record), name, record.NameLength);
    memcpy(nodeStart, &node, sizeof(node));

    chunk->Length = tree.Length;
    chunk->Count = tree.Length;
    memcpy(chunk->Data, data, tree.Length);
    return OS_EOK;
}

static gracht_server_t* const g_server = (gracht_server_t*)0x2222;
gracht_protocol_t             ctt_driver_server_protocol = { .id = 1 };

gracht_server_t* __crt_get_module_server(void) { return g_server; }

int
gracht_server_register_protocol(
    gracht_server_t*   server,
    gracht_protocol_t* protocol)
{
    CHECK(server == g_server);
    if (protocol == &ctt_i2c_server_protocol) {
        g_i2cProtocols++;
        return 0;
    }
    CHECK(protocol == &ctt_driver_server_protocol);
    return 0;
}

int
ctt_driver_ioctl_response(
    struct gracht_message* message,
    uint8_t*               data,
    uint32_t               count,
    oserr_t                result)
{
    (void)message; (void)data; (void)count; (void)result;
    return 0;
}

// ---------------------------------------------------------------------------
// The client's buffer, and the gracht client and server
// ---------------------------------------------------------------------------

static uint8_t                        g_client[CLIENT_BUFFER];
static int                            g_mappings;
static uint8_t                        g_request[GRACHT_DEFAULT_MESSAGE_SIZE];
static uint32_t                       g_requestLength;
static uint8_t                        g_response[GRACHT_DEFAULT_MESSAGE_SIZE];
static uint32_t                       g_responseLength;
static struct gracht_security_context g_security;

oserr_t
SHMAttachToken(
    const GrantToken_t* token,
    OSHandle_t*         handle)
{
    CHECK(token->Options.ResourceType == GrantTokenResourceTypeSHM);
    memset(handle, 0, sizeof(*handle));
    handle->ID = SHM_HANDLE;
    return OS_EOK;
}

oserr_t
SHMMap(
    OSHandle_t*  handle,
    size_t       offset,
    size_t       length,
    unsigned int flags)
{
    CHECK(handle->ID == SHM_HANDLE && offset + length <= CLIENT_BUFFER);
    CHECK(flags == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    handle->Payload = &g_client[offset];
    g_mappings++;
    return OS_EOK;
}

void*
SHMBuffer(
    OSHandle_t* handle)
{
    CHECK(handle->Payload != NULL);
    return handle->Payload;
}

void
OSHandleDestroy(
    struct OSHandle* handle)
{
    CHECK(handle->ID == SHM_HANDLE && handle->Payload != NULL);
    g_mappings--;
    memset(handle, 0, sizeof(*handle));
}

const struct gracht_security_context*
gracht_server_get_security_context(
    const struct gracht_message* request)
{
    if (request->security.source == GRACHT_SECURITY_NONE || request->security.principal == 0) {
        return NULL;
    }
    return &request->security;
}

int
gracht_client_get_buffer(
    gracht_client_t* client,
    gracht_buffer_t* buffer)
{
    (void)client;
    *buffer = (gracht_buffer_t) { .data = (char*)g_request, .limit = sizeof(g_request) };
    return 0;
}

int
gracht_client_invoke(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    gracht_buffer_t*               buffer)
{
    (void)client; (void)context;
    CHECK(buffer->error == 0);
    g_requestLength = buffer->index;
    return 0;
}

int
gracht_client_get_status_buffer(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    gracht_buffer_t*               buffer)
{
    (void)client; (void)context; (void)buffer;
    CHECK(0);
    return -1;
}

int
gracht_client_status_finalize(
    gracht_client_t*      client,
    struct gracht_buffer* buffer)
{
    (void)client; (void)buffer;
    CHECK(0);
    return -1;
}

int
gracht_server_get_buffer(
    gracht_server_t* server,
    gracht_buffer_t* buffer)
{
    (void)server;
    *buffer = (gracht_buffer_t) { .data = (char*)g_response, .limit = sizeof(g_response) };
    return 0;
}

int
gracht_server_respond(
    struct gracht_message* message,
    gracht_buffer_t*       buffer)
{
    (void)message;
    CHECK(buffer->error == 0);
    g_responseLength = buffer->index;
    return 0;
}

// ---------------------------------------------------------------------------
// Calls of the contract
// ---------------------------------------------------------------------------

struct Answer {
    oserr_t             Result;
    enum ctt_i2c_status Status;
    uint32_t            Completed;
    uint32_t            Written;
    uint32_t            Read;
};

static void
__DescribeBuffer(
    uint32_t                 length,
    struct sys_shm_transfer* wire)
{
    SHMTransfer_t transfer = {
        .Token = {
            .Version = GRANT_TOKEN_VERSION,
            .ControlHandleID = 0x1234,
            .ExportGlobalHandleID = 0x1234,
            .Options = {
                .ResourceType = GrantTokenResourceTypeSHM,
                .Data.SHM.Length = CLIENT_BUFFER,
                .TargetGlobalHandleID = UUID_INVALID,
                .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
                .TargetType = GrantTokenTargetTypeAny
            }
        },
        .RangeMode = SHMTransferRangeSubrange,
        .RequestedLength = length
    };

    memset(wire, 0, sizeof(*wire));
    if (length != 0) {
        CHECK(__ToSysSHMTransfer(&transfer, wire) == OS_EOK);
    }
}

// Runs the encoded request through the generated server. The request is copied
// first, as another call may be made while this one runs.
static struct Answer
__Dispatch(
    uint8_t function)
{
    struct gracht_message message = { .server = g_server, .security = g_security };
    uint8_t               request[GRACHT_DEFAULT_MESSAGE_SIZE];
    gracht_buffer_t       buffer;
    struct Answer         answer = { 0 };
    int                   mappings = g_mappings;
    void (*dispatch)(struct gracht_message*, gracht_buffer_t*) = NULL;

    for (uint32_t i = 0; i < ctt_i2c_server_protocol.num_functions; i++) {
        if (ctt_i2c_server_protocol.functions[i].id == function) {
            dispatch = ctt_i2c_server_protocol.functions[i].address;
        }
    }
    CHECK(dispatch != NULL);

    memcpy(request, g_request, sizeof(request));
    buffer = (gracht_buffer_t) {
        .data = (char*)request, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = g_requestLength
    };
    dispatch(&message, &buffer);

    buffer = (gracht_buffer_t) {
        .data = (char*)g_response, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = g_responseLength
    };
    answer.Result = deserialize_oserr_t(&buffer);
    answer.Status = (enum ctt_i2c_status)deserialize_int(&buffer);
    if (function == SERVICE_CTT_I2C_TRANSFER_LIST_ID) {
        answer.Completed = deserialize_uint32(&buffer);
    }
    answer.Written = deserialize_uint32(&buffer);
    answer.Read = deserialize_uint32(&buffer);
    CHECK(buffer.error == 0 && buffer.index == g_responseLength);
    CHECK(g_mappings == mappings);
    return answer;
}

static struct Answer
__Transfer(
    uuid_t         device,
    uint16_t       address,
    const uint8_t* writeData,
    uint32_t       writeLength,
    uint32_t       readLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(readLength, &wire);
    CHECK(ctt_i2c_transfer(NULL, &context, device, address, writeData, writeLength, readLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_ID);
}

#define WRITE_TO(a, n)  { .address = (a), .direction = CTT_I2C_DIRECTION_WRITE, .length = (n) }
#define READ_FROM(a, n) { .address = (a), .direction = CTT_I2C_DIRECTION_READ, .length = (n) }

static struct Answer
__TransferList(
    uuid_t                        device,
    const struct ctt_i2c_message* messages,
    uint32_t                      count,
    const uint8_t*                writeData,
    uint32_t                      writeLength,
    uint32_t                      bufferLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(bufferLength, &wire);
    CHECK(ctt_i2c_transfer_list(NULL, &context, device, messages, count, writeData, writeLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_LIST_ID);
}

// ---------------------------------------------------------------------------
// Helpers of the cases
// ---------------------------------------------------------------------------

extern oserr_t OnLoad(void);
extern void    OnUnload(void);

static void
__Reset(void)
{
    memset(g_models, 0, sizeof(g_models));
    for (uint32_t i = 0; i < DEVICE_COUNT; i++) {
        struct Model* model = &g_models[i];

        model->StepUs = 3000;
        model->FailOffset = NO_FAILURE;
        // Only the BCM2711 has the automatic reader.
        model->Released = PI4_ID + i == PI5_ID;
        for (uint32_t j = 0; j < EDID_BYTES; j++) {
            model->Edid[j] = (uint8_t)(j * 7U + j / 256U + 3U);
        }
        // Left over from before the driver.
        memset(&model->Registers[MODEL_DATA_IN / 4U], 0xA5, MODEL_STEP);
    }
    g_eventCount = 0;
    g_lineCount = 0;
    g_nowUs = 5000000;
    g_oversleepUs = 0;
    g_sleepFails = 0;
    g_looks = 0;
    g_enableStatus = OS_EOK;
    g_speed = 97500;
    g_withoutSpeed = 0;
    g_swapRanges = 0;
    g_registersLength = MODEL_LENGTH;
    g_deadlineFails = 0;
    g_onSleep = NULL;
    g_onWait = NULL;
    g_onEnable = NULL;
    g_onStop = NULL;
    memset(&g_security, 0, sizeof(g_security));
    memset(g_client, 0xEE, sizeof(g_client));
    CHECK(OnLoad() == OS_EOK);
}

static void
__Register(
    _In_ uuid_t device)
{
    struct sys_device description = { 0 };

    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = device;
    description.content.platform.compatibles = (uint8_t*)__CompatibleOf(device);
    description.content.platform.compatibles_count = (uint32_t)strlen(__CompatibleOf(device)) + 1U;
    ctt_driver_register_device_invocation(NULL, &description);
}

static void
__Start(
    _In_ uuid_t device)
{
    __Reset();
    __Register(device);
    CHECK(__Model(device)->Kinds == DEVICE_CONTROLLER_I2C);
}

static void
__Finish(void)
{
    OnUnload();
    for (uint32_t i = 0; i < DEVICE_COUNT; i++) {
        CHECK(!g_models[i].Prepared && !g_models[i].Mapped[0] && !g_models[i].Mapped[1]);
        CHECK(g_models[i].Kinds == 0);
    }
    CHECK(__NothingHeld());
}

static BscMessage_t
__WriteOf(
    _In_ uint32_t       address,
    _In_ const uint8_t* data,
    _In_ uint32_t       length)
{
    return (BscMessage_t) { .Address = address, .Direction = BSC_WRITE, .Source = data, .Length = length };
}

static BscMessage_t
__ReadOf(
    _In_ uint32_t address,
    _In_ uint8_t* data,
    _In_ uint32_t length)
{
    return (BscMessage_t) { .Address = address, .Direction = BSC_READ, .Target = data, .Length = length };
}

static oserr_t
__Run(
    _In_  uuid_t         device,
    _In_  BscMessage_t*  messages,
    _In_  uint32_t       count,
    _Out_ BscTransfer_t* transfer)
{
    oserr_t status;

    *transfer = (BscTransfer_t) { .Messages = messages, .Count = count };
    status = BscDeviceTransfer(device, transfer);
    CHECK(__NothingHeld());
    return status;
}

// Reads one byte from the EDID device, the shortest transfer.
static oserr_t
__ReadByte(
    _In_  uuid_t         device,
    _Out_ BscTransfer_t* transfer)
{
    static uint8_t      byte;
    static BscMessage_t message;

    message = __ReadOf(0x50, &byte, 1);
    return __Run(device, &message, 1, transfer);
}

// ---------------------------------------------------------------------------
// The cases
// ---------------------------------------------------------------------------

// The start maps the ranges and enables the kind, and touches no register.
// The first transfer logs the device, takes the controller from the automatic
// reader, resets it and only then runs a step. The release happens once.
static void
TestStart(void)
{
    static const enum EventKind start[] = { EvPrepare, EvAcquire, EvAcquire, EvEnable };
    static const enum EventKind transfer4[] = { EvAuto, EvReset, EvStep };
    static const enum EventKind stop[] = { EvDisable, EvRelease, EvRelease, EvStop };
    static const enum EventKind start5[] = { EvPrepare, EvAcquire, EvEnable, EvStep };
    BscTransfer_t               transfer;

    __Reset();
    __Register(PI4_ID);
    CHECK(__EventsAre(start, 4));
    CHECK(__Model(PI4_ID)->Accesses == 0 && g_lineCount == 0);

    g_eventCount = 0;
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__EventsAre(transfer4, 3));
    CHECK(__CountLines(-1, "i2c@7ef04500 registers at 0xfef04500 (0x58 bytes) and 0xfef00b00 (0x300 bytes)") == 1);

    CHECK(__ReadByte(PI4_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__Model(PI4_ID)->Releases == 1);
    CHECK(__CountLines(-1, "first access now") == 1);

    g_eventCount = 0;
    __Finish();
    CHECK(__EventsAre(stop, 4));

    // The BCM2712 has one range and nothing to release.
    __Start(PI5_ID);
    CHECK(__Model(PI5_ID)->Accesses == 0);
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__EventsAre(start5, 4));
    CHECK(__CountLines(-1, "i2c@7d508200 registers at 0x107d508200 (0x58 bytes), first access now") == 1);
    __Finish();
    printf("start touches no register, the release comes once and first: passed\n");
}

// Both controllers of a board work on their own registers.
static void
TestTwoControllers(void)
{
    BscTransfer_t transfer;

    __Start(PI4_ID);
    __Register(PI4_ID_2);
    CHECK(__ReadByte(PI4_ID_2, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__Model(PI4_ID)->Accesses == 0 && __Model(PI4_ID_2)->Accesses != 0);
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_ENOENT);
    __Finish();
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_ENOENT);
    printf("two controllers: passed\n");
}

// What the start refuses: an enable that deviced refuses, a bad speed, a
// short range. The ranges are found by name.
static void
TestStartRefusals(void)
{
    BscTransfer_t transfer;

    __Reset();
    g_enableStatus = OS_ENOTSUPPORTED;
    __Register(PI4_ID);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "enabling controller kinds") == 1);
    CHECK(!__Model(PI4_ID)->Prepared && !__Model(PI4_ID)->Mapped[0]);
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_ENOENT);
    CHECK(__Model(PI4_ID)->Accesses == 0);
    __Finish();

    __Reset();
    g_speed = 100000;
    __Register(PI4_ID);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "no bus speed of 100000 Hz") == 1);
    CHECK(__Model(PI4_ID)->Kinds == 0);
    __Finish();

    __Reset();
    g_withoutSpeed = 1;
    __Register(PI5_ID);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "no usable clock-frequency") == 1);
    CHECK(__Model(PI5_ID)->Kinds == 0);
    __Finish();

    __Reset();
    g_registersLength = MODEL_LENGTH - 1U;
    __Register(PI5_ID);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "the bsc range must be memory of at least 0x58 bytes") == 1);
    CHECK(__Model(PI5_ID)->Kinds == 0);
    for (uint32_t i = 0; i < g_eventCount; i++) {
        CHECK(g_events[i] != EvAcquire);
    }
    __Finish();

    __Reset();
    g_swapRanges = 1;
    __Register(PI4_ID);
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Finish();
    printf("start refusals: passed\n");
}

// Every speed of the hardware, against Linux's table.
static void
TestSpeeds(void)
{
    static const uint32_t speeds[][2] = {
        { 375000, 0x00 }, { 390000, 0x10 }, { 187500, 0x20 }, { 200000, 0x30 },
        { 93750, 0x80 }, { 97500, 0x90 }, { 46875, 0xA0 }, { 50000, 0xB0 }
    };
    BscEngine_t engine;

    g_lineCount = 0;
    for (uint32_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        CHECK(BscEngineInitialize(&engine, "speed", BSC_CHIP_BCM2712, speeds[i][0]) == OS_EOK);
        CHECK(engine.SpeedBits == speeds[i][1] && engine.BusHz == speeds[i][0]);
    }
    CHECK(BscEngineInitialize(&engine, "speed", BSC_CHIP_BCM2712, 0) == OS_ENOTSUPPORTED);
    printf("bus speeds: passed\n");
}

// An EDID block: a write of the offset, then a read of 128 bytes in four
// steps, joined by one repeated START.
static void
TestReadBlock(
    _In_ uuid_t device)
{
    static const uint8_t offset = 0x80;
    uint8_t              block[130];
    BscMessage_t         messages[2];
    BscTransfer_t        transfer;

    __Start(device);
    memset(block, 0xEE, sizeof(block));
    messages[0] = __WriteOf(0x50, &offset, 1);
    messages[1] = __ReadOf(0x50, block, 128);
    CHECK(__Run(device, messages, 2, &transfer) == OS_EOK);
    CHECK(transfer.Result == BSC_RESULT_SUCCESS && transfer.Completed == 2);
    CHECK(messages[0].Moved == 1 && messages[1].Moved == 128);
    CHECK(memcmp(block, &__Model(device)->Edid[0x80], 128) == 0);
    CHECK(block[128] == 0xEE && block[129] == 0xEE);
    CHECK(__BusIs(device, "S A50w w1 Sr A50r r32 r32 r32 r32 P"));

    // A length that fills neither its last step nor its last register.
    memset(block, 0xEE, sizeof(block));
    messages[1] = __ReadOf(0x50, block, 37);
    CHECK(__Run(device, messages, 2, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(memcmp(block, &__Model(device)->Edid[0x80], 37) == 0 && block[37] == 0xEE);
    CHECK(__BusIs(device, "S A50w w1 Sr A50r r32 r5 P"));

    // The controller is left idle, with its interrupt off.
    CHECK(__Model(device)->Registers[MODEL_CONTROL / 4U] == MODEL_SPEED_97500);
    CHECK(__Model(device)->Registers[MODEL_COUNT / 4U] == 0);
    CHECK(!__Model(device)->Done && !__Model(device)->Running);
    __Finish();
}

// The EDID blocks after the second: the segment, the offset and the read are
// one transfer.
static void
TestThreeMessages(void)
{
    static const uint8_t segment = 1;
    static const uint8_t offset = 0x80;
    uint8_t              block[128] = { 0 };
    BscMessage_t         messages[5];
    BscTransfer_t        transfer;

    __Start(PI5_ID);
    messages[0] = __WriteOf(0x30, &segment, 1);
    messages[1] = __WriteOf(0x50, &offset, 1);
    messages[2] = __ReadOf(0x50, block, 128);
    CHECK(__Run(PI5_ID, messages, 3, &transfer) == OS_EOK);
    CHECK(transfer.Result == BSC_RESULT_SUCCESS && transfer.Completed == 3);
    CHECK(memcmp(block, &__Model(PI5_ID)->Edid[0x180], 128) == 0);
    CHECK(__BusIs(PI5_ID, "S A30w w1 Sr A50w w1 Sr A50r r32 r32 r32 r32 P"));

    // The STOP has set the segment back.
    messages[0] = __WriteOf(0x50, &offset, 1);
    messages[1] = __ReadOf(0x50, block, 32);
    messages[2] = __ReadOf(0x50, block + 32, 2);
    messages[3] = __WriteOf(0x50, &offset, 1);
    messages[4] = __ReadOf(0x50, block + 34, 1);
    CHECK(__Run(PI5_ID, messages, 5, &transfer) == OS_EOK && transfer.Completed == 5);
    CHECK(memcmp(block, &__Model(PI5_ID)->Edid[0x80], 34) == 0);
    CHECK(block[34] == __Model(PI5_ID)->Edid[0x80]);
    CHECK(__BusIs(PI5_ID, "S A50w w1 Sr A50r r32 Sr A50r r2 Sr A50w w1 Sr A50r r1 P"));
    __Finish();
    printf("three and five messages: passed\n");
}

// Written bytes come from the right place of the message, in the order of the
// bytes, over more than one step.
static void
TestLongWrite(void)
{
    uint8_t       data[70];
    BscMessage_t  message;
    BscTransfer_t transfer;

    __Start(PI4_ID);
    for (uint32_t i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)(i + 1U);
        message = __WriteOf(0x50, data, i + 1U);
        // The device keeps the last byte it got.
        CHECK(__Run(PI4_ID, &message, 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
        CHECK(message.Moved == i + 1U && __Model(PI4_ID)->Offset == i + 1U);
        __Model(PI4_ID)->Bus[0] = '\0';
    }
    CHECK(__Run(PI4_ID, &message, 1, &transfer) == OS_EOK);
    CHECK(__BusIs(PI4_ID, "S A50w w32 w32 w6 P"));
    // Unused bytes of the last register are 0.
    CHECK(__Model(PI4_ID)->Registers[MODEL_DATA_IN / 4U + 1U] == 0x00004645U);
    __Finish();
    printf("long write: passed\n");
}

// No answer to an address ends the transfer there. The next one works.
static void
TestNack(void)
{
    static const uint8_t byte = 1;
    uint8_t              block[128];
    BscMessage_t         messages[3];
    BscTransfer_t        transfer;

    __Start(PI4_ID);
    __Model(PI4_ID)->AbsentAddress = 0x50;
    messages[0] = __WriteOf(0x30, &byte, 1);
    messages[1] = __WriteOf(0x50, &byte, 1);
    messages[2] = __ReadOf(0x50, block, 128);
    memset(block, 0xEE, sizeof(block));
    CHECK(__Run(PI4_ID, messages, 3, &transfer) == OS_EOK);
    CHECK(transfer.Result == BSC_RESULT_NACK && transfer.Completed == 1);
    CHECK(messages[0].Moved == 1 && messages[1].Moved == 0 && messages[2].Moved == 0);
    CHECK(__BusIs(PI4_ID, "S A30w w1 Sr A50w N P"));

    // A read that nobody answers gives no bytes.
    CHECK(__Run(PI4_ID, &messages[2], 1, &transfer) == OS_EOK);
    CHECK(transfer.Result == BSC_RESULT_NACK && transfer.Completed == 0);
    CHECK(block[0] == 0xEE);
    CHECK(__BusIs(PI4_ID, "S A50r N P"));

    // A refused byte gives the same result, as the hardware has one bit.
    __Model(PI4_ID)->AbsentAddress = 0;
    __Model(PI4_ID)->RefuseData = 1;
    CHECK(__Run(PI4_ID, &messages[1], 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_NACK);
    __Model(PI4_ID)->RefuseData = 0;
    CHECK(__CountLines(-1, "no acknowledge") == 1);
    CHECK(__Run(PI4_ID, messages, 3, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Finish();
    printf("no acknowledge: passed\n");
}

// A step that never ends stops after 100 ms and is given up on the
// controller. The next transfer works.
static void
TestStepLimit(void)
{
    uint8_t       block[128];
    BscMessage_t  message = __ReadOf(0x50, block, 128);
    BscTransfer_t transfer;
    uint64_t      startUs;

    __Start(PI4_ID);
    __Model(PI4_ID)->HangAtStep = 2;
    startUs = g_nowUs;
    CHECK(__Run(PI4_ID, &message, 1, &transfer) == OS_EOK);
    CHECK(transfer.Result == BSC_RESULT_TIMEOUT && transfer.Completed == 0 && message.Moved == 32);
    CHECK(g_nowUs - startUs >= 103000 && g_nowUs - startUs <= 105000);
    CHECK(__BusIs(PI4_ID, "S A50r r32 r32 X"));
    CHECK(__Model(PI4_ID)->Registers[MODEL_CONTROL / 4U] == MODEL_SPEED_97500);
    CHECK(__CountLines(-1, "timed out after 32 of 128 bytes") == 1);

    CHECK(__Run(PI4_ID, &message, 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);

    // A job that sleeps far too long still sees a step that ended meanwhile.
    g_oversleepUs = 150000;
    CHECK(__ReadByte(PI4_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Finish();
    printf("time limit of a step: passed\n");
}

// Steps that each stay below their limit still end at the limit of the
// message.
static void
TestMessageLimit(void)
{
    static uint8_t data[4096];
    BscMessage_t   message = __ReadOf(0x50, data, 128);
    BscTransfer_t  transfer;
    uint64_t       startUs;

    CHECK(BscMessageLimitUs(1, 97500) == 300000);
    CHECK(BscMessageLimitUs(3250, 97500) == 3000000);
    CHECK(BscMessageLimitUs(4096, 97500) == 3780923);

    // Four steps of 60 ms are within the 300 ms, four of 90 ms are not.
    __Start(PI5_ID);
    __Model(PI5_ID)->StepUs = 60000;
    CHECK(__Run(PI5_ID, &message, 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Model(PI5_ID)->StepUs = 90000;
    startUs = g_nowUs;
    CHECK(__Run(PI5_ID, &message, 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_TIMEOUT);
    CHECK(message.Moved == 96);
    CHECK(g_nowUs - startUs >= 300000 && g_nowUs - startUs <= 301000);

    // The longest read. Its 128 steps would take 12.7 s.
    message = __ReadOf(0x50, data, sizeof(data));
    __Model(PI5_ID)->StepUs = 99000;
    startUs = g_nowUs;
    CHECK(__Run(PI5_ID, &message, 1, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_TIMEOUT);
    CHECK(g_nowUs - startUs >= 3780923 && g_nowUs - startUs <= 3782000);
    __Finish();
    printf("time limit of a message: passed\n");
}

// A controller that still reports an earlier step gets no new one.
static void
TestBusy(void)
{
    BscTransfer_t transfer;
    uint64_t      startUs;

    __Start(PI5_ID);
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Model(PI5_ID)->Bus[0] = '\0';
    __Model(PI5_ID)->StuckDone = 1;
    startUs = g_nowUs;
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_BUSY);
    CHECK(g_nowUs - startUs >= 100000 && g_nowUs - startUs <= 101000);
    CHECK(__BusIs(PI5_ID, ""));
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_BUSY);
    CHECK(__CountLines(-1, "stayed busy") == 1);
    __Model(PI5_ID)->StuckDone = 0;
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Finish();
    printf("busy controller: passed\n");
}

// A setup that fails is the answer to every transfer. The device stays an
// enabled controller, the line comes once and no register is touched again.
static void
TestFailedSetup(void)
{
    static const uint32_t offsets[] = { MODEL_RELEASE, MODEL_ENABLE, MODEL_HIGH, MODEL_CONTROL };
    BscTransfer_t         transfer;
    unsigned              accesses;

    for (uint32_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        __Start(PI4_ID);
        __Model(PI4_ID)->FailOffset = offsets[i];
        CHECK(__ReadByte(PI4_ID, &transfer) == OS_EDEVFAULT);
        CHECK(__Model(PI4_ID)->Kinds == DEVICE_CONTROLLER_I2C && __Model(PI4_ID)->Prepared);
        CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "setting the controller up failed") == 1);

        accesses = __Model(PI4_ID)->Accesses;
        __Model(PI4_ID)->FailOffset = NO_FAILURE;
        CHECK(__ReadByte(PI4_ID, &transfer) == OS_EDEVFAULT);
        CHECK(__Model(PI4_ID)->Accesses == accesses && __Model(PI4_ID)->Steps == 0);
        CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "setting the controller up failed") == 1);
        CHECK(__Model(PI4_ID)->Kinds == DEVICE_CONTROLLER_I2C);
        __Finish();
    }
    printf("failed setup keeps the controller enabled: passed\n");
}

// Errors after the setup: a refused register write, and a clock that can't be
// read, which must end the wait.
static void
TestTransferErrors(void)
{
    BscTransfer_t transfer;

    __Start(PI5_ID);
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK);
    __Model(PI5_ID)->FailOffset = MODEL_COUNT;
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EINVALPARAMS && transfer.Completed == 0);
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EINVALPARAMS);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "writing register 0x24 failed") == 1);
    __Model(PI5_ID)->FailOffset = NO_FAILURE;
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    __Finish();

    __Start(PI5_ID);
    g_sleepFails = 1;
    CHECK(__ReadByte(PI5_ID, &transfer) == OS_EUNKNOWN);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "sleeping between two polls failed") == 1);
    CHECK(!__Model(PI5_ID)->Running);
    __Finish();
    printf("errors of a transfer: passed\n");
}

// What the engine refuses, before any register access.
static void
TestRefusals(void)
{
    uint8_t       data[64] = { 0 };
    BscMessage_t  messages[2];
    BscTransfer_t transfer;

    __Start(PI4_ID);
    messages[0] = __ReadOf(0x50, data, 1);
    CHECK(__Run(PI4_ID, messages, 0, &transfer) == OS_EINVALPARAMS);
    CHECK(__Run(PI4_ID, NULL, 1, &transfer) == OS_EINVALPARAMS);
    messages[0] = __ReadOf(0x50, data, 0);
    CHECK(__Run(PI4_ID, messages, 1, &transfer) == OS_EINVALPARAMS);
    messages[0] = __ReadOf(0x80, data, 1);
    CHECK(__Run(PI4_ID, messages, 1, &transfer) == OS_EINVALPARAMS);
    messages[0] = __ReadOf(0x50, NULL, 1);
    CHECK(__Run(PI4_ID, messages, 1, &transfer) == OS_EINVALPARAMS);

    // A message of more than one step may only be the last one.
    messages[0] = __WriteOf(0x50, data, 33);
    messages[1] = __ReadOf(0x50, data, 1);
    CHECK(__Run(PI4_ID, messages, 2, &transfer) == OS_ENOTSUPPORTED);
    CHECK(__Model(PI4_ID)->Accesses == 0 && g_lineCount == 0);
    messages[0] = __WriteOf(0x50, data, 32);
    CHECK(__Run(PI4_ID, messages, 2, &transfer) == OS_EOK && transfer.Result == BSC_RESULT_SUCCESS);
    CHECK(__BusIs(PI4_ID, "S A50w w32 Sr A50r r1 P"));
    __Finish();
    printf("refused transfers: passed\n");
}

// ---------------------------------------------------------------------------
// The cases of the contract
// ---------------------------------------------------------------------------

// Block 3 of an EDID: segment 1, offset 0x80.
static const struct ctt_i2c_message g_edidRead[3] = { WRITE_TO(0x30, 1), WRITE_TO(0x50, 1), READ_FROM(0x50, 128) };
static const uint8_t                g_edidWrites[2] = { 0x01, 0x80 };

static struct Answer g_enableAnswer;

static void
__CallDuringEnable(void)
{
    g_enableAnswer = __Transfer(PI4_ID, 0x50, NULL, 0, 1);
}

// A client may call as soon as deviced knows the kind, so the call works
// while the enable still runs. A device that is gone is not served.
static void
TestContractStart(void)
{
    __Reset();
    g_onEnable = __CallDuringEnable;
    __Register(PI4_ID);
    CHECK(g_enableAnswer.Result == OS_EOK && g_enableAnswer.Status == CTT_I2C_STATUS_SUCCESS);
    CHECK(g_enableAnswer.Read == 1);
    // One module registers the contract once, for all its devices.
    g_onEnable = NULL;
    __Register(PI4_ID_2);
    CHECK(g_i2cProtocols == 1);
    CHECK(__Transfer(PI5_ID, 0x50, NULL, 0, 1).Result == OS_ENOENT);
    __Finish();
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_ENOENT);
    CHECK(g_mappings == 0);
    printf("contract served before the enable returns: passed\n");
}

static unsigned g_callsAtStop;

static void
__CallDuringStop(void)
{
    unsigned deadlines = g_deadlines;

    // The host refuses the device by now as well, with the same result. No
    // deadline was made, so the refusal came from the library.
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_ENOENT);
    CHECK(g_deadlines == deadlines);
    g_callsAtStop++;
}

// The library gives the device up before the host frees its record. This case
// runs before every other stop: a record that stays in the library after it was
// freed would end the test in a sanitizer.
static void
TestContractStop(void)
{
    unsigned deadlines;

    __Start(PI4_ID);
    deadlines = g_deadlines;
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EOK);
    CHECK(g_deadlines == deadlines + 1);
    g_callsAtStop = 0;
    g_onStop = __CallDuringStop;
    __Finish();
    CHECK(g_callsAtStop == 1);
    printf("library gives a stopped device up: passed\n");
}

// The reads of an EDID through both calls.
static void
TestContractEdid(void)
{
    static const uint8_t offset = 0x80;
    struct Answer        answer;

    __Start(PI4_ID);
    answer = __Transfer(PI4_ID, 0x50, &offset, 1, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    CHECK(answer.Written == 1 && answer.Read == 128);
    CHECK(memcmp(g_client, &__Model(PI4_ID)->Edid[0x80], 128) == 0 && g_client[128] == 0xEE);
    CHECK(__BusIs(PI4_ID, "S A50w w1 Sr A50r r32 r32 r32 r32 P"));

    answer = __TransferList(PI4_ID, g_edidRead, 3, g_edidWrites, 2, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    CHECK(answer.Completed == 3 && answer.Written == 2 && answer.Read == 128);
    CHECK(memcmp(g_client, &__Model(PI4_ID)->Edid[0x180], 128) == 0 && g_client[128] == 0xEE);
    CHECK(__BusIs(PI4_ID, "S A30w w1 Sr A50w w1 Sr A50r r32 r32 r32 r32 P"));
    __Finish();
    printf("EDID reads through the contract: passed\n");
}

// Eight messages, reads and writes in any order.
static void
TestContractEightMessages(void)
{
    static const struct ctt_i2c_message messages[8] = {
        WRITE_TO(0x50, 1), READ_FROM(0x50, 3), WRITE_TO(0x30, 1), WRITE_TO(0x50, 1),
        READ_FROM(0x50, 32), READ_FROM(0x50, 2), WRITE_TO(0x50, 1), READ_FROM(0x50, 40)
    };
    static const uint8_t writes[4] = { 0x10, 0x02, 0x20, 0x60 };
    struct Answer        answer;

    __Start(PI5_ID);
    answer = __TransferList(PI5_ID, messages, 8, writes, 4, 77);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    CHECK(answer.Completed == 8 && answer.Written == 4 && answer.Read == 77);
    CHECK(memcmp(g_client, &__Model(PI5_ID)->Edid[0x10], 3) == 0);
    CHECK(memcmp(g_client + 3, &__Model(PI5_ID)->Edid[0x220], 34) == 0);
    CHECK(memcmp(g_client + 37, &__Model(PI5_ID)->Edid[0x260], 40) == 0 && g_client[77] == 0xEE);
    CHECK(__BusIs(PI5_ID, "S A50w w1 Sr A50r r3 Sr A30w w1 Sr A50w w1 Sr A50r r32 Sr A50r r2 "
                          "Sr A50w w1 Sr A50r r32 r8 P"));
    __Finish();
    printf("eight messages through the contract: passed\n");
}

// How the results of the hardware become statuses, with completed and both
// counts.
static void
TestContractStatus(void)
{
    static const struct ctt_i2c_message longWrite[2] = { WRITE_TO(0x50, 1), WRITE_TO(0x50, 70) };
    static uint8_t                      data[71];
    struct Model*                       model;
    struct Answer                       answer;

    __Start(PI4_ID);
    model = __Model(PI4_ID);

    model->AbsentAddress = 0x30;
    answer = __TransferList(PI4_ID, g_edidRead, 3, g_edidWrites, 2, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    CHECK(answer.Completed == 0 && answer.Written == 0 && answer.Read == 0);
    model->AbsentAddress = 0x50;
    answer = __TransferList(PI4_ID, g_edidRead, 3, g_edidWrites, 2, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    CHECK(answer.Completed == 1 && answer.Written == 1 && answer.Read == 0);
    model->AbsentAddress = 0;

    // A refused byte in the first step can't be told from the address. In
    // a later step it can, and the steps before it count.
    model->RefuseAtStep = model->Steps + 2;
    answer = __TransferList(PI4_ID, longWrite, 2, data, 71, 0);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    CHECK(answer.Completed == 1 && answer.Written == 1);
    model->RefuseAtStep = model->Steps + 4;
    answer = __TransferList(PI4_ID, longWrite, 2, data, 71, 0);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_DATA_NACK);
    CHECK(answer.Completed == 1 && answer.Written == 65);

    // A device has nothing to refuse in a later step of a read, so this is an
    // error of the bus. The bytes of the first step count.
    model->Bus[0] = '\0';
    model->RefuseAtStep = model->Steps + 4;
    answer = __TransferList(PI4_ID, g_edidRead, 3, g_edidWrites, 2, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_BUS_ERROR);
    CHECK(answer.Completed == 2 && answer.Written == 2 && answer.Read == 32);
    CHECK(__BusIs(PI4_ID, "S A30w w1 Sr A50w w1 Sr A50r r32 r32 N P"));
    model->RefuseAtStep = 0;

    // A step that hangs. The bytes of a write that did not go through do not
    // count, those of a read do.
    model->HangAtStep = model->Steps + 3;
    answer = __TransferList(PI4_ID, longWrite, 2, data, 71, 0);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    CHECK(answer.Completed == 1 && answer.Written == 1);
    model->HangAtStep = model->Steps + 5;
    answer = __TransferList(PI4_ID, g_edidRead, 3, g_edidWrites, 2, 128);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    CHECK(answer.Completed == 2 && answer.Written == 2 && answer.Read == 64);
    model->HangAtStep = 0;

    // A controller that does not become free.
    model->StuckDone = 1;
    answer = __Transfer(PI4_ID, 0x50, NULL, 0, 1);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT && answer.Read == 0);
    model->StuckDone = 0;

    // A refused register write is no end on the bus.
    model->FailOffset = MODEL_COUNT;
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EINVALPARAMS);
    model->FailOffset = NO_FAILURE;
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Status == CTT_I2C_STATUS_SUCCESS);
    __Finish();
    printf("statuses and counts of the contract: passed\n");
}

// Calls that are refused before any register access. A message of more than
// one step that another one follows is refused by this driver, in both calls.
static void
TestContractRefusals(void)
{
    static const struct ctt_i2c_message longFirst[2] = { READ_FROM(0x50, 33), READ_FROM(0x50, 1) };
    static const struct ctt_i2c_message shortFirst[2] = { READ_FROM(0x50, 32), READ_FROM(0x50, 1) };
    static uint8_t                      data[33];
    struct ctt_i2c_message              messages[9];
    struct Answer                       answer;

    __Start(PI4_ID);
    for (uint32_t i = 0; i < 9; i++) {
        messages[i] = (struct ctt_i2c_message)READ_FROM(0x50, 1);
    }
    CHECK(__TransferList(PI4_ID, messages, 9, NULL, 0, 9).Result == OS_EINVALPARAMS);
    // The engine takes every 7-bit address, the contract does not.
    messages[1].address = 0x78;
    CHECK(__TransferList(PI4_ID, messages, 2, NULL, 0, 9).Result == OS_EINVALPARAMS);

    answer = __Transfer(PI4_ID, 0x50, data, 33, 1);
    CHECK(answer.Result == OS_ENOTSUPPORTED && answer.Written == 0 && answer.Read == 0);
    answer = __TransferList(PI4_ID, longFirst, 2, NULL, 0, 34);
    CHECK(answer.Result == OS_ENOTSUPPORTED && answer.Completed == 0 && answer.Read == 0);
    CHECK(__Model(PI4_ID)->Accesses == 0 && g_lineCount == 0);

    CHECK(__Transfer(PI4_ID, 0x50, data, 32, 1).Status == CTT_I2C_STATUS_SUCCESS);
    answer = __TransferList(PI4_ID, shortFirst, 2, NULL, 0, 33);
    CHECK(answer.Result == OS_EOK && answer.Completed == 2 && answer.Read == 33);
    CHECK(__Transfer(PI4_ID, 0x50, data, 33, 0).Status == CTT_I2C_STATUS_SUCCESS);

    // A clock that can't be read ends the call before it waits.
    g_deadlineFails = 1;
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EUNKNOWN);
    CHECK(__CountLines(OSSYSLOGLEVEL_ERROR, "brcmstb-i2c: i2c@7ef04500: reading the monotonic clock failed") == 1);
    g_deadlineFails = 0;
    __Finish();
    printf("refused calls of the contract: passed\n");
}

#define CALLER_A 0x102U
#define CALLER_B 0x103U
#define CALLER_C 0x104U

static unsigned g_waiters;
static unsigned g_accessesAtWait;

static void
__SetCaller(
    uint64_t principal)
{
    g_security = (struct gracht_security_context) { .source = GRACHT_SECURITY_KERNEL, .principal = principal };
}

// A call that finds no place is refused at once.
static void
__ExpectRefusedAtOnce(
    uint64_t principal)
{
    uint64_t startUs = g_nowUs;

    __SetCaller(principal);
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EBUSY);
    CHECK(g_nowUs == startUs);
}

// Adds one waiting call, whose own wait adds the next. A takes its four
// places, B the other four.
static void
__AddWaiter(void)
{
    uint64_t startUs = g_nowUs;

    if (g_waiters == 4) {
        __ExpectRefusedAtOnce(CALLER_A);
    }
    if (g_waiters == 8) {
        __ExpectRefusedAtOnce(CALLER_C);
        return;
    }

    __SetCaller(g_waiters < 4 ? CALLER_A : CALLER_B);
    g_waiters++;
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EBUSY);
    CHECK(g_nowUs - startUs == 4000000U);
    // The call that holds the bus is alone on the controller.
    CHECK(__Model(PI4_ID)->Accesses == g_accessesAtWait);
}

static void
__StartWaiters(void)
{
    g_accessesAtWait = __Model(PI4_ID)->Accesses;
    g_onWait = __AddWaiter;
    __AddWaiter();
    g_onWait = NULL;
}

// While a transfer runs, at most 8 calls wait for the controller, 4 of one
// caller, each for 4 s. The transfer that runs is not disturbed.
static void
TestContractWaiting(void)
{
    struct Answer answer;

    __Start(PI4_ID);
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EOK);
    __Model(PI4_ID)->Bus[0] = '\0';
    g_waiters = 0;
    g_onSleep = __StartWaiters;
    answer = __TransferList(PI4_ID, g_edidRead, 1, g_edidWrites, 1, 0);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Completed == 1);
    CHECK(g_waiters == 8);
    CHECK(__BusIs(PI4_ID, "S A30w w1 P"));

    // The places are free again.
    __SetCaller(CALLER_A);
    CHECK(__Transfer(PI4_ID, 0x50, NULL, 0, 1).Result == OS_EOK);
    __Finish();
    printf("callers that wait: passed\n");
}

// The longest answers at 97500 Hz, each with the 4 s of waiting: below 9.5 s
// for transfer and 11.1 s for a list. Every step takes just under its limit.
static void
TestContractLongestAnswer(void)
{
    static const struct ctt_i2c_message longest[8] = {
        WRITE_TO(0x50, 32), WRITE_TO(0x50, 32), WRITE_TO(0x50, 32), WRITE_TO(0x50, 32),
        WRITE_TO(0x50, 32), WRITE_TO(0x50, 32), WRITE_TO(0x50, 32), READ_FROM(0x50, 4096)
    };
    static uint8_t data[7 * 32];
    struct Answer  answer;
    uint64_t       startUs;

    __Start(PI5_ID);
    __Model(PI5_ID)->StepUs = 99000;
    startUs = g_nowUs;
    answer = __Transfer(PI5_ID, 0x50, data, 32, 4096);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT && answer.Written == 32);
    CHECK(g_nowUs - startUs > 3780923U && 4000000U + g_nowUs - startUs < 9500000U);

    startUs = g_nowUs;
    answer = __TransferList(PI5_ID, longest, 8, data, sizeof(data), 4096);
    CHECK(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT && answer.Completed == 7);
    CHECK(g_nowUs - startUs > 3780923U + 7U * 99000U && 4000000U + g_nowUs - startUs < 11100000U);
    // The limits of the messages, which no transfer can pass.
    CHECK(4000000U + BscMessageLimitUs(32, 97500) + BscMessageLimitUs(4096, 97500) < 9500000U);
    CHECK(4000000U + 7U * BscMessageLimitUs(32, 97500) + BscMessageLimitUs(4096, 97500) < 11100000U);
    __Finish();
    printf("longest answers: passed\n");
}

int
main(void)
{
    TestSpeeds();
    TestContractStop();
    TestStart();
    TestTwoControllers();
    TestStartRefusals();
    TestReadBlock(PI4_ID);
    TestReadBlock(PI5_ID);
    printf("EDID block in four steps: passed\n");
    TestThreeMessages();
    TestLongWrite();
    TestNack();
    TestStepLimit();
    TestMessageLimit();
    TestBusy();
    TestFailedSetup();
    TestTransferErrors();
    TestRefusals();
    TestContractStart();
    TestContractEdid();
    TestContractEightMessages();
    TestContractStatus();
    TestContractRefusals();
    TestContractWaiting();
    TestContractLongestAnswer();
    return 0;
}
