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
 * Host test for the SD disk list (librt/libddk/sd/disks.c) and the slot
 * teardown (librt/libddk/sd/teardown.c). Both run against fakes:
 *
 * - usched mutexes are real pthread mutexes, so a handler and a removal can
 *   race on two threads. The fake records which thread holds each mutex.
 * - The usched condition is scripted. Each timed wait takes the next action
 *   from a script: the slot's Stopped callback arrives during the wait, the
 *   wait times out, the callback arrives together with the timeout, or it
 *   arrives just after the wait has given up the lock.
 * - The storage adapter is a small struct defined here. SDStorageDescribe,
 *   SDStorageTransfer and SDStorageFlush check that the disk lock is held by
 *   the calling thread,
 *   and the transfer can be made to stay inside the adapter until the test
 *   lets it go.
 * - SDSlotStop and SDSlotDestroy count their calls and return scripted
 *   results. The ctt_storage answers and the system log are recorded.
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctt_storage_service_server.h>
#include <os/syslog.h>
#include <ddk/sd/disks.h>
#include <ddk/sd/teardown.h>

#define MAX_LOGS       512
#define LOG_LENGTH     192
#define MAX_MUTEXES    8
#define MAX_WAITS      8
#define LOG_ID         9U
#define TEARDOWN_ID    7U
#define STOP_WAIT_US   45000000ULL
#define THREAD_IDS     1000
#define ID_THREADS     4
// How long the race test keeps the handler inside the adapter after the
// removal has started. The removal must still be waiting at the end.
#define RACE_HOLD_US   100000

/////////////////////////////////////////////////////////////////////////////
// System log.

static pthread_mutex_t g_logLock = PTHREAD_MUTEX_INITIALIZER;
static char            g_logs[MAX_LOGS][LOG_LENGTH];
static int             g_logLevels[MAX_LOGS];
static int             g_logCount;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    text[LOG_LENGTH];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    pthread_mutex_lock(&g_logLock);
    assert(g_logCount < MAX_LOGS);
    memcpy(g_logs[g_logCount], text, sizeof(text));
    g_logLevels[g_logCount] = (int)level;
    g_logCount++;
    pthread_mutex_unlock(&g_logLock);
    if (getenv("SD_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "log %d: %s\n", (int)level, text);
    }
}

static void
__DumpLogs(void)
{
    int i;

    for (i = 0; i < g_logCount; i++) {
        fprintf(stderr, "  %3d [%d] %s\n", i, g_logLevels[i], g_logs[i]);
    }
}

// Number of log lines that contain text.
static int
__CountLogs(
    _In_ const char* text)
{
    int count = 0;
    int i;

    pthread_mutex_lock(&g_logLock);
    for (i = 0; i < g_logCount; i++) {
        if (strstr(g_logs[i], text) != NULL) {
            count++;
        }
    }
    pthread_mutex_unlock(&g_logLock);
    return count;
}

static void
__ExpectLogs(
    _In_ const char* text,
    _In_ int         expected)
{
    int count = __CountLogs(text);

    if (count != expected) {
        fprintf(stderr, "log \"%s\": %d lines, expected %d\n", text, count, expected);
        __DumpLogs();
    }
    assert(count == expected);
}

static int
__CountLevel(
    _In_ enum OSSysLogLevel level)
{
    int count = 0;
    int i;

    for (i = 0; i < g_logCount; i++) {
        if (g_logLevels[i] == (int)level) {
            count++;
        }
    }
    return count;
}

/////////////////////////////////////////////////////////////////////////////
// Spinlocks of the list library. Every list call in disks.c runs under the
// disk lock, so these only have to exist.

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

/////////////////////////////////////////////////////////////////////////////
// usched mutexes on pthread mutexes.

struct FakeMutex {
    struct usched_mtx* Key;
    pthread_mutex_t    Mutex;
    pthread_t          Owner;
    atomic_bool        Held;
};

static pthread_mutex_t    g_tableLock = PTHREAD_MUTEX_INITIALIZER;
static struct FakeMutex   g_mutexes[MAX_MUTEXES];
static int                g_mutexCount;
static struct usched_mtx* g_lastInitialized;
static struct usched_mtx* g_diskLock;

// Set by the "after unlock" wait action: the next unlock of the teardown
// lock delivers the slot's Stopped callback with this status.
static bool               g_stoppedOnUnlock;
static oserr_t            g_stoppedOnUnlockStatus;
static SDSlotTeardown_t   g_teardown;

static struct FakeMutex*
__FindMutex(
    _In_ struct usched_mtx* mutex)
{
    struct FakeMutex* found = NULL;
    int               i;

    pthread_mutex_lock(&g_tableLock);
    for (i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Key == mutex) {
            found = &g_mutexes[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_tableLock);
    assert(found != NULL);
    return found;
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    int i;

    assert(type == USCHED_MUTEX_PLAIN);
    pthread_mutex_lock(&g_tableLock);
    g_lastInitialized = mutex;
    for (i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Key == mutex) {
            // Prepared again for the next test. It must not be held.
            assert(!atomic_load(&g_mutexes[i].Held));
            pthread_mutex_unlock(&g_tableLock);
            return;
        }
    }
    assert(g_mutexCount < MAX_MUTEXES);
    g_mutexes[g_mutexCount].Key = mutex;
    pthread_mutex_init(&g_mutexes[g_mutexCount].Mutex, NULL);
    atomic_init(&g_mutexes[g_mutexCount].Held, false);
    g_mutexCount++;
    pthread_mutex_unlock(&g_tableLock);
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    struct FakeMutex* fake = __FindMutex(mutex);

    // A plain mutex is never taken twice by one job.
    assert(!(atomic_load(&fake->Held) && pthread_equal(fake->Owner, pthread_self())));
    pthread_mutex_lock(&fake->Mutex);
    fake->Owner = pthread_self();
    atomic_store(&fake->Held, true);
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    struct FakeMutex* fake = __FindMutex(mutex);

    assert(atomic_load(&fake->Held) && pthread_equal(fake->Owner, pthread_self()));
    atomic_store(&fake->Held, false);
    pthread_mutex_unlock(&fake->Mutex);

    // The worker's Stopped callback lands just after the teardown has let go
    // of its lock, before it takes the lock again.
    if (mutex == &g_teardown.Lock && g_stoppedOnUnlock) {
        g_stoppedOnUnlock = false;
        SDSlotTeardownOnStopped(&g_teardown, g_stoppedOnUnlockStatus);
    }
}

static bool
__HeldBySelf(
    _In_ struct usched_mtx* mutex)
{
    struct FakeMutex* fake = __FindMutex(mutex);

    return atomic_load(&fake->Held) && pthread_equal(fake->Owner, pthread_self());
}

/////////////////////////////////////////////////////////////////////////////
// usched condition and clock, scripted.

enum WaitAction {
    // The Stopped callback arrives during the wait.
    WaitStopped,
    // The wait ends without the callback.
    WaitTimeout,
    // The callback arrives together with the timeout.
    WaitTimeoutStoppedDuring,
    // The wait times out, and the callback arrives just after the wait has
    // let go of the lock.
    WaitTimeoutStoppedAfter,
    // A wake-up without a change. The wait goes on.
    WaitWokenWithoutChange
};

static enum WaitAction g_waitActions[MAX_WAITS];
static oserr_t         g_waitStatuses[MAX_WAITS];
static int             g_waitScriptCount;
static int             g_waitCount;
static int             g_notifyCount;
static bool            g_clockFails;

static void
__ScriptWait(
    _In_ enum WaitAction action,
    _In_ oserr_t         status)
{
    assert(g_waitScriptCount < MAX_WAITS);
    g_waitActions[g_waitScriptCount] = action;
    g_waitStatuses[g_waitScriptCount] = status;
    g_waitScriptCount++;
}

void
usched_cnd_init(struct usched_cnd* condition)
{
    assert(condition == &g_teardown.Changed);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    assert(condition == &g_teardown.Changed && __HeldBySelf(&g_teardown.Lock));
    g_notifyCount++;
}

// The Stopped callback, as the worker runs it: without the teardown lock.
static void
__DeliverStopped(
    _In_ struct usched_mtx* mutex,
    _In_ oserr_t            status)
{
    usched_mtx_unlock(mutex);
    SDSlotTeardownOnStopped(&g_teardown, status);
    usched_mtx_lock(mutex);
}

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* restrict until)
{
    enum WaitAction action;
    oserr_t         status;

    assert(condition == &g_teardown.Changed && mutex == &g_teardown.Lock && until != NULL);
    assert(__HeldBySelf(mutex));
    if (g_waitCount >= g_waitScriptCount) {
        fprintf(stderr, "wait %d has no scripted action\n", g_waitCount);
        __DumpLogs();
        assert(!"unscripted wait");
    }
    action = g_waitActions[g_waitCount];
    status = g_waitStatuses[g_waitCount];
    g_waitCount++;
    switch (action) {
        case WaitStopped:
            __DeliverStopped(mutex, status);
            return 0;
        case WaitTimeout:
            return ETIMEDOUT;
        case WaitTimeoutStoppedDuring:
            __DeliverStopped(mutex, status);
            return ETIMEDOUT;
        case WaitTimeoutStoppedAfter:
            g_stoppedOnUnlock = true;
            g_stoppedOnUnlockStatus = status;
            return ETIMEDOUT;
        default:
            return 0;
    }
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    assert(microseconds == STOP_WAIT_US && until != NULL);
    if (g_clockFails) {
        errno = EIO;
        return -1;
    }
    until->tv_sec = (time_t)(microseconds / 1000000U);
    until->tv_nsec = 0;
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// Fake slot.

static int       g_slotStorage;
static int       g_stopCount;
static oserr_t   g_stopStatus;
static int       g_destroyCount;
static oserr_t   g_destroyStatus;
static SDSlot_t* g_slot;

#define FAKE_SLOT ((SDSlot_t*)&g_slotStorage)

oserr_t
SDSlotStop(
    _In_ SDSlot_t* slot)
{
    assert(slot == FAKE_SLOT);
    // The teardown never waits under its own lock for something outside.
    assert(!__HeldBySelf(&g_teardown.Lock));
    g_stopCount++;
    return g_stopStatus;
}

oserr_t
SDSlotDestroy(
    _In_ SDSlot_t* slot)
{
    assert(slot == FAKE_SLOT);
    assert(!__HeldBySelf(&g_teardown.Lock));
    g_destroyCount++;
    return g_destroyStatus;
}

/////////////////////////////////////////////////////////////////////////////
// Fake storage adapter and ctt_storage answers.

struct SDStorage {
    uuid_t          Id;
    // The serial from the CID, and the media generation for the "-G" suffix.
    char            BaseSerial[32];
    uint32_t        Generation;
    // The serial the disk list chose (SDStorageSetSerialSuffix).
    char            Serial[32];
    oserr_t         SuffixStatus;
    oserr_t         DescribeStatus;
    int             DescribeCount;
    int             TransferCount;
    int             FlushCount;
    oserr_t         FlushStatus;
    // The last transfer that reached the adapter.
    struct gracht_message*         Message;
    enum sys_transfer_direction    Direction;
    uint64_t                       FirstSector;
    size_t                         SectorCount;
    const struct sys_shm_transfer* Buffer;
    // Race test: a transfer stays inside until Release is set.
    bool            Hold;
    atomic_bool     Inside;
    atomic_bool     Entered;
    atomic_bool     Release;
};

static struct gracht_message g_message;
static struct gracht_message g_otherMessage;
static int                   g_statAnswers;
static oserr_t               g_statResult;
static struct sys_disk_descriptor g_statDescriptor;
static char                  g_statSerial[32];
static char                  g_statModel[64];
static int                   g_transferAnswers;
static oserr_t               g_transferResult;
static int                   g_flushAnswers;
static oserr_t               g_flushResult;
static size_t                g_transferSectors;
static struct gracht_message* g_transferMessage;
static int                   g_answerSendStatus;

static void
__SleepUs(
    _In_ long microseconds)
{
    struct timespec delay = { microseconds / 1000000L, (microseconds % 1000000L) * 1000L };

    nanosleep(&delay, NULL);
}

oserr_t
SDStorageDescribe(
    _In_  SDStorage_t*         adapter,
    _Out_ StorageDescriptor_t* descriptorOut)
{
    // The adapter is only ever called under the disk lock.
    assert(__HeldBySelf(g_diskLock));
    assert(adapter != NULL && descriptorOut != NULL);
    adapter->DescribeCount++;
    if (adapter->DescribeStatus != OS_EOK) {
        return adapter->DescribeStatus;
    }
    memset(descriptorOut, 0, sizeof(*descriptorOut));
    descriptorOut->DeviceID = adapter->Id;
    descriptorOut->DriverID = 41U;
    descriptorOut->SectorSize = 512U;
    descriptorOut->SectorCount = 1000U + adapter->Id;
    descriptorOut->LUNCount = 1U;
    snprintf(descriptorOut->Model, sizeof(descriptorOut->Model), "Fake %u", adapter->Id);
    snprintf(descriptorOut->Serial, sizeof(descriptorOut->Serial), "%s", adapter->Serial);
    return OS_EOK;
}

oserr_t
SDStorageSetSerialSuffix(
    _In_ SDStorage_t*               adapter,
    _In_ enum SDStorageSerialSuffix suffix)
{
    // The serial changes only under the disk lock, before the disk is listed.
    assert(__HeldBySelf(g_diskLock));
    assert(adapter != NULL);
    if (adapter->SuffixStatus != OS_EOK) {
        return adapter->SuffixStatus;
    }
    switch (suffix) {
        case SDStorageSerialSuffixNone:
            snprintf(adapter->Serial, sizeof(adapter->Serial), "%s", adapter->BaseSerial);
            break;
        case SDStorageSerialSuffixGeneration:
            snprintf(adapter->Serial, sizeof(adapter->Serial), "%s-G%u", adapter->BaseSerial, adapter->Generation);
            break;
        case SDStorageSerialSuffixDeviceId:
            snprintf(adapter->Serial, sizeof(adapter->Serial), "%s-D%u", adapter->BaseSerial, adapter->Id);
            break;
        default:
            assert(!"unknown serial suffix");
    }
    return OS_EOK;
}

void
SDStorageTransfer(
    _In_ SDStorage_t*                   adapter,
    _In_ struct gracht_message*         message,
    _In_ enum sys_transfer_direction    direction,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer)
{
    assert(__HeldBySelf(g_diskLock));
    assert(adapter != NULL);
    adapter->TransferCount++;
    adapter->Message = message;
    adapter->Direction = direction;
    adapter->FirstSector = firstSector;
    adapter->SectorCount = sectorCount;
    adapter->Buffer = buffer;
    if (!adapter->Hold) {
        return;
    }
    atomic_store(&adapter->Inside, true);
    atomic_store(&adapter->Entered, true);
    while (!atomic_load(&adapter->Release)) {
        __SleepUs(1000);
    }
    atomic_store(&adapter->Inside, false);
}

oserr_t
SDStorageFlush(
    _In_ SDStorage_t* adapter)
{
    assert(__HeldBySelf(g_diskLock));
    assert(adapter != NULL);
    adapter->FlushCount++;
    return adapter->FlushStatus;
}

int
ctt_storage_flush_response(struct gracht_message* message, oserr_t result)
{
    assert(message == &g_message);
    // The answer is sent without the disk lock.
    assert(!__HeldBySelf(g_diskLock));
    g_flushAnswers++;
    g_flushResult = result;
    return g_answerSendStatus;
}

int
ctt_storage_stat_response(struct gracht_message* message, oserr_t result, struct sys_disk_descriptor* descriptor)
{
    assert(message == &g_message && descriptor != NULL);
    // The answer is sent without the disk lock.
    assert(!__HeldBySelf(g_diskLock));
    g_statAnswers++;
    g_statResult = result;
    g_statDescriptor = *descriptor;
    g_statSerial[0] = '\0';
    g_statModel[0] = '\0';
    if (descriptor->serial != NULL) {
        snprintf(g_statSerial, sizeof(g_statSerial), "%s", descriptor->serial);
    }
    if (descriptor->model != NULL) {
        snprintf(g_statModel, sizeof(g_statModel), "%s", descriptor->model);
    }
    return g_answerSendStatus;
}

int
ctt_storage_transfer_response(struct gracht_message* message, oserr_t result, size_t sectorsTransferred)
{
    assert(!__HeldBySelf(g_diskLock));
    g_transferAnswers++;
    g_transferResult = result;
    g_transferSectors = sectorsTransferred;
    g_transferMessage = message;
    return g_answerSendStatus;
}

static void
__ResetAnswers(void)
{
    g_statAnswers = 0;
    g_statResult = OS_EUNKNOWN;
    memset(&g_statDescriptor, 0, sizeof(g_statDescriptor));
    g_statSerial[0] = '\0';
    g_statModel[0] = '\0';
    g_transferAnswers = 0;
    g_transferResult = OS_EUNKNOWN;
    g_flushAnswers = 0;
    g_flushResult = OS_EUNKNOWN;
    g_transferSectors = 1234;
    g_transferMessage = NULL;
    g_answerSendStatus = 0;
    pthread_mutex_lock(&g_logLock);
    g_logCount = 0;
    pthread_mutex_unlock(&g_logLock);
}

static void
__Stat(
    _In_ uuid_t storageId)
{
    ctt_storage_stat_invocation(&g_message, storageId);
}

static const struct sys_shm_transfer* const g_buffer = (const struct sys_shm_transfer*)&g_otherMessage;

static void
__TransferRequest(
    _In_ uuid_t storageId)
{
    ctt_storage_transfer_invocation(&g_message, storageId, SYS_TRANSFER_DIRECTION_WRITE, 5U, 1U, g_buffer, 8U);
}

/////////////////////////////////////////////////////////////////////////////
// Disk list tests.

static int
__CompareIds(
    _In_ const void* left,
    _In_ const void* right)
{
    uuid_t a = *(const uuid_t*)left;
    uuid_t b = *(const uuid_t*)right;

    return a < b ? -1 : (a > b ? 1 : 0);
}

static void*
__AllocateIds(
    _In_ void* argument)
{
    uuid_t* ids = argument;
    int     i;

    for (i = 0; i < THREAD_IDS; i++) {
        ids[i] = SDDisksAllocateId();
    }
    return NULL;
}

static void
TestIdsNeverRepeat(void)
{
    static uuid_t threadIds[ID_THREADS * THREAD_IDS];
    pthread_t     threads[ID_THREADS];
    uuid_t        previous;
    uuid_t        id;
    int           i;

    __ResetAnswers();
    // The first ID of the module is 1, and each next one is one higher.
    previous = SDDisksAllocateId();
    assert(previous == 1U);
    for (i = 0; i < 100; i++) {
        id = SDDisksAllocateId();
        assert(id == previous + 1U);
        previous = id;
    }

    // Workers of several controllers take IDs at the same time. None
    // repeats, and none repeats an ID handed out before.
    for (i = 0; i < ID_THREADS; i++) {
        assert(pthread_create(&threads[i], NULL, __AllocateIds, &threadIds[i * THREAD_IDS]) == 0);
    }
    for (i = 0; i < ID_THREADS; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    qsort(threadIds, ID_THREADS * THREAD_IDS, sizeof(uuid_t), __CompareIds);
    for (i = 0; i < ID_THREADS * THREAD_IDS; i++) {
        assert(threadIds[i] > previous);
        assert(i == 0 || threadIds[i] != threadIds[i - 1]);
    }
    assert(SDDisksAllocateId() == previous + 1U + ID_THREADS * THREAD_IDS);
    printf("storage device IDs never repeat passed\n");
}

static void
__MakeAdapter(
    _Out_ SDStorage_t* adapter,
    _In_  const char*  serial)
{
    memset(adapter, 0, sizeof(*adapter));
    adapter->Id = SDDisksAllocateId();
    snprintf(adapter->BaseSerial, sizeof(adapter->BaseSerial), "%s", serial);
    snprintf(adapter->Serial, sizeof(adapter->Serial), "%s", serial);
    adapter->Generation = 2U;
    adapter->DescribeStatus = OS_EOK;
    adapter->SuffixStatus = OS_EOK;
}

// Serials that the threads of TestSerialRace chose, one per thread.
#define SERIAL_THREADS 6

struct SerialThread {
    SDStorage_t   Adapter;
    SDDiskEntry_t Entry;
    oserr_t       Status;
};

static void*
__AddSameSerial(
    _In_ void* argument)
{
    struct SerialThread* thread = argument;

    thread->Status = SDDisksAdd(&thread->Entry, &thread->Adapter, thread->Adapter.Id, LOG_ID);
    return NULL;
}

static void
TestSerialChoice(void)
{
    SDStorage_t   first;
    SDStorage_t   second;
    SDStorage_t   third;
    SDStorage_t   fourth;
    SDStorage_t   other;
    SDDiskEntry_t firstEntry = { 0 };
    SDDiskEntry_t secondEntry = { 0 };
    SDDiskEntry_t thirdEntry = { 0 };
    SDDiskEntry_t fourthEntry = { 0 };
    SDDiskEntry_t otherEntry = { 0 };
    char          expected[LOG_LENGTH];

    __ResetAnswers();
    __MakeAdapter(&first, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&second, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&third, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&other, "M15-8GTF4R-A1B2C3D4");

    // The first card keeps the plain serial, and a card with another CID
    // too. The entry says the disk is listed.
    assert(!SDDisksIsListed(&firstEntry));
    assert(SDDisksAdd(&firstEntry, &first, first.Id, LOG_ID) == OS_EOK);
    assert(SDDisksIsListed(&firstEntry));
    assert(strcmp(first.Serial, "SD03-SU08G-1A2B3C4D") == 0);
    assert(SDDisksAdd(&otherEntry, &other, other.Id, LOG_ID + 1U) == OS_EOK);
    assert(strcmp(other.Serial, "M15-8GTF4R-A1B2C3D4") == 0);

    // A second card with the same CID gets the media generation, and a
    // third, whose generation is the same, the storage device ID.
    assert(SDDisksAdd(&secondEntry, &second, second.Id, LOG_ID + 2U) == OS_EOK);
    assert(strcmp(second.Serial, "SD03-SU08G-1A2B3C4D-G2") == 0);
    assert(SDDisksAdd(&thirdEntry, &third, third.Id, LOG_ID + 3U) == OS_EOK);
    snprintf(expected, sizeof(expected), "SD03-SU08G-1A2B3C4D-D%u", third.Id);
    assert(strcmp(third.Serial, expected) == 0);
    snprintf(expected, sizeof(expected), "another disk has the same CID, storage device %u is listed as", third.Id);
    __ExpectLogs(expected, 1);

    // A disk that has left the list frees its serial.
    SDDisksRemove(&firstEntry);
    assert(!SDDisksIsListed(&firstEntry));
    __MakeAdapter(&fourth, "SD03-SU08G-1A2B3C4D");
    assert(SDDisksAdd(&fourthEntry, &fourth, fourth.Id, LOG_ID) == OS_EOK);
    assert(strcmp(fourth.Serial, "SD03-SU08G-1A2B3C4D") == 0);
    SDDisksRemove(&fourthEntry);
    SDDisksRemove(&secondEntry);
    SDDisksRemove(&thirdEntry);

    // A listed disk whose description fails does not hold its serial.
    other.DescribeStatus = OS_EUNKNOWN;
    __MakeAdapter(&fourth, "M15-8GTF4R-A1B2C3D4");
    assert(SDDisksAdd(&fourthEntry, &fourth, fourth.Id, LOG_ID) == OS_EOK);
    assert(strcmp(fourth.Serial, "M15-8GTF4R-A1B2C3D4") == 0);
    SDDisksRemove(&fourthEntry);
    other.DescribeStatus = OS_EOK;

    // When the serial cannot be set, or the new disk cannot describe
    // itself, the disk is not listed and the handlers never find it.
    __MakeAdapter(&fourth, "SD03-SU08G-1A2B3C4D");
    fourth.SuffixStatus = OS_EBUFFER;
    memset(&fourthEntry, 0, sizeof(fourthEntry));
    assert(SDDisksAdd(&fourthEntry, &fourth, fourth.Id, LOG_ID) == OS_EBUFFER);
    assert(!SDDisksIsListed(&fourthEntry));
    __Stat(fourth.Id);
    assert(g_statResult == OS_ENOENT);
    fourth.SuffixStatus = OS_EOK;
    fourth.DescribeStatus = OS_EUNKNOWN;
    assert(SDDisksAdd(&fourthEntry, &fourth, fourth.Id, LOG_ID) == OS_EUNKNOWN);
    assert(!SDDisksIsListed(&fourthEntry));

    // Every serial in use: the disk is refused.
    __MakeAdapter(&first, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&second, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&fourth, "SD03-SU08G-1A2B3C4D");
    __MakeAdapter(&third, "");
    snprintf(third.BaseSerial, sizeof(third.BaseSerial), "SD03-SU08G-1A2B3C4D-D%u", fourth.Id);
    memset(&firstEntry, 0, sizeof(firstEntry));
    memset(&secondEntry, 0, sizeof(secondEntry));
    memset(&thirdEntry, 0, sizeof(thirdEntry));
    memset(&fourthEntry, 0, sizeof(fourthEntry));
    assert(SDDisksAdd(&firstEntry, &first, first.Id, LOG_ID) == OS_EOK);
    assert(SDDisksAdd(&secondEntry, &second, second.Id, LOG_ID) == OS_EOK);
    assert(SDDisksAdd(&thirdEntry, &third, third.Id, LOG_ID) == OS_EOK);
    assert(SDDisksAdd(&fourthEntry, &fourth, fourth.Id, LOG_ID) == OS_EEXISTS);
    assert(!SDDisksIsListed(&fourthEntry));
    SDDisksRemove(&firstEntry);
    SDDisksRemove(&secondEntry);
    SDDisksRemove(&thirdEntry);
    SDDisksRemove(&otherEntry);
    printf("serial choice passed\n");
}

// Workers of several controllers list cards with the same CID at the same
// time. The check and the listing are one step, so no two serials match.
static void
TestSerialRace(void)
{
    struct SerialThread threads[SERIAL_THREADS];
    pthread_t           ids[SERIAL_THREADS];
    int                 i;
    int                 j;

    __ResetAnswers();
    for (i = 0; i < SERIAL_THREADS; i++) {
        __MakeAdapter(&threads[i].Adapter, "SD03-SU08G-1A2B3C4D");
        memset(&threads[i].Entry, 0, sizeof(threads[i].Entry));
    }
    for (i = 0; i < SERIAL_THREADS; i++) {
        assert(pthread_create(&ids[i], NULL, __AddSameSerial, &threads[i]) == 0);
    }
    for (i = 0; i < SERIAL_THREADS; i++) {
        assert(pthread_join(ids[i], NULL) == 0);
    }
    for (i = 0; i < SERIAL_THREADS; i++) {
        assert(threads[i].Status == OS_EOK);
        for (j = i + 1; j < SERIAL_THREADS; j++) {
            assert(strcmp(threads[i].Adapter.Serial, threads[j].Adapter.Serial) != 0);
        }
    }
    for (i = 0; i < SERIAL_THREADS; i++) {
        SDDisksRemove(&threads[i].Entry);
    }
    printf("serial choice under concurrent listing passed\n");
}

static void
TestStat(void)
{
    SDStorage_t   adapter;
    SDDiskEntry_t entry;
    char          line[LOG_LENGTH];
    int           describes;

    __ResetAnswers();
    __MakeAdapter(&adapter, "SD03-SU08G-1A2B3C4D");
    assert(SDDisksAdd(&entry, &adapter, adapter.Id, LOG_ID) == OS_EOK);

    // A listed disk: the adapter's description, logged once.
    __Stat(adapter.Id);
    assert(g_statAnswers == 1 && g_statResult == OS_EOK);
    assert(g_statDescriptor.device_id == adapter.Id && g_statDescriptor.driver_id == 41U);
    assert(g_statDescriptor.geometry.sector_size == 512U);
    assert(g_statDescriptor.geometry.sectors_total == 1000U + adapter.Id);
    assert(strcmp(g_statSerial, "SD03-SU08G-1A2B3C4D") == 0);
    snprintf(line, sizeof(line), "SD disks: stat for storage device %u: \"Fake %u\", %llu sectors of 512 bytes, flags 0x0",
             adapter.Id, adapter.Id, (unsigned long long)(1000U + adapter.Id));
    __ExpectLogs(line, 1);

    // An ID that was never handed out.
    __ResetAnswers();
    describes = adapter.DescribeCount;
    __Stat(adapter.Id + 1000U);
    assert(g_statAnswers == 1 && g_statResult == OS_ENOENT);
    assert(g_statDescriptor.device_id == 0 && g_statSerial[0] == '\0');
    assert(adapter.DescribeCount == describes);
    snprintf(line, sizeof(line), "SD disks: stat for storage device %u failed: %u", adapter.Id + 1000U, OS_ENOENT);
    __ExpectLogs(line, 1);

    // The adapter's own error is the answer.
    __ResetAnswers();
    adapter.DescribeStatus = OS_EUNKNOWN;
    __Stat(adapter.Id);
    assert(g_statAnswers == 1 && g_statResult == OS_EUNKNOWN);
    adapter.DescribeStatus = OS_EOK;

    // An answer that cannot be sent is logged.
    __ResetAnswers();
    g_answerSendStatus = -1;
    __Stat(adapter.Id);
    assert(g_statAnswers == 1 && g_statResult == OS_EOK);
    snprintf(line, sizeof(line), "SD disks: sending the stat answer for storage device %u failed: -1", adapter.Id);
    __ExpectLogs(line, 1);

    // A disk that has left the list: the adapter is not called again.
    __ResetAnswers();
    SDDisksRemove(&entry);
    snprintf(line, sizeof(line), "SD slot %u: storage device %u is no longer listed", LOG_ID, adapter.Id);
    __ExpectLogs(line, 1);
    describes = adapter.DescribeCount;
    __Stat(adapter.Id);
    assert(g_statAnswers == 1 && g_statResult == OS_ENOENT);
    assert(adapter.DescribeCount == describes);
    printf("stat for known and unknown IDs passed\n");
}

static void
TestTransfer(void)
{
    SDStorage_t   first;
    SDStorage_t   second;
    SDDiskEntry_t firstEntry;
    SDDiskEntry_t secondEntry;
    char          line[LOG_LENGTH];

    __ResetAnswers();
    __MakeAdapter(&first, "SD03-SU08G-1A2B3C4D");
    assert(SDDisksAdd(&firstEntry, &first, first.Id, LOG_ID) == OS_EOK);

    // A listed disk: the adapter gets the request with the 64-bit sector
    // and answers it itself.
    __TransferRequest(first.Id);
    assert(first.TransferCount == 1 && g_transferAnswers == 0);
    assert(first.Message == &g_message && first.Direction == SYS_TRANSFER_DIRECTION_WRITE);
    assert(first.FirstSector == ((1ULL << 32) | 5U) && first.SectorCount == 8U && first.Buffer == g_buffer);
    assert(g_logCount == 0);

    // An unknown ID is answered here with OS_ENOENT and no sectors.
    __TransferRequest(first.Id + 1000U);
    assert(first.TransferCount == 1);
    assert(g_transferAnswers == 1 && g_transferResult == OS_ENOENT && g_transferSectors == 0);
    assert(g_transferMessage == &g_message);
    snprintf(line, sizeof(line), "SD disks: transfer for unknown storage device %u", first.Id + 1000U);
    __ExpectLogs(line, 1);

    // An answer that cannot be sent is logged.
    __ResetAnswers();
    g_answerSendStatus = -1;
    __TransferRequest(first.Id + 1000U);
    assert(g_transferAnswers == 1);
    snprintf(line, sizeof(line), "SD disks: sending the answer for storage device %u failed: -1", first.Id + 1000U);
    __ExpectLogs(line, 1);

    // The card is replaced: its old ID never reaches the new disk.
    __ResetAnswers();
    SDDisksRemove(&firstEntry);
    __MakeAdapter(&second, "SD03-SU08G-1A2B3C4D");
    assert(second.Id != first.Id);
    assert(SDDisksAdd(&secondEntry, &second, second.Id, LOG_ID) == OS_EOK);
    __TransferRequest(first.Id);
    assert(first.TransferCount == 1 && second.TransferCount == 0);
    assert(g_transferAnswers == 1 && g_transferResult == OS_ENOENT);
    __TransferRequest(second.Id);
    assert(second.TransferCount == 1 && g_transferAnswers == 1);
    SDDisksRemove(&secondEntry);
    printf("transfer for known and unknown IDs passed\n");
}

static void
TestFlush(void)
{
    SDStorage_t   first;
    SDStorage_t   second;
    SDDiskEntry_t firstEntry;
    SDDiskEntry_t secondEntry;
    char          line[LOG_LENGTH];

    __ResetAnswers();
    __MakeAdapter(&first, "SD03-SU08G-1A2B3C4D");
    assert(SDDisksAdd(&firstEntry, &first, first.Id, LOG_ID) == OS_EOK);

    // A listed disk: the adapter decides, and the answer is sent here.
    first.FlushStatus = OS_EOK;
    ctt_storage_flush_invocation(&g_message, first.Id);
    assert(first.FlushCount == 1 && g_flushAnswers == 1 && g_flushResult == OS_EOK);
    assert(g_logCount == 0);

    // A stopped adapter's cause is passed on and logged.
    first.FlushStatus = OS_ENOENT;
    ctt_storage_flush_invocation(&g_message, first.Id);
    assert(first.FlushCount == 2 && g_flushAnswers == 2 && g_flushResult == OS_ENOENT);
    snprintf(line, sizeof(line), "SD disks: flush for storage device %u failed: %u", first.Id, OS_ENOENT);
    __ExpectLogs(line, 1);

    // An unknown ID is answered here with OS_ENOENT.
    __ResetAnswers();
    ctt_storage_flush_invocation(&g_message, first.Id + 1000U);
    assert(first.FlushCount == 2 && g_flushAnswers == 1 && g_flushResult == OS_ENOENT);

    // An answer that cannot be sent is logged.
    __ResetAnswers();
    first.FlushStatus = OS_EOK;
    g_answerSendStatus = -1;
    ctt_storage_flush_invocation(&g_message, first.Id);
    snprintf(line, sizeof(line), "SD disks: sending the flush answer for storage device %u failed: -1", first.Id);
    __ExpectLogs(line, 1);

    // The card is replaced: its old ID never reaches the new disk.
    __ResetAnswers();
    SDDisksRemove(&firstEntry);
    __MakeAdapter(&second, "SD03-SU08G-1A2B3C4D");
    assert(SDDisksAdd(&secondEntry, &second, second.Id, LOG_ID) == OS_EOK);
    ctt_storage_flush_invocation(&g_message, first.Id);
    assert(first.FlushCount == 3 && second.FlushCount == 0);
    assert(g_flushAnswers == 1 && g_flushResult == OS_ENOENT);
    SDDisksRemove(&secondEntry);
    printf("flush for known, stopped and unknown IDs passed\n");
}

struct RaceRemoval {
    SDDiskEntry_t* Entry;
    SDStorage_t*   Adapter;
    atomic_bool    Started;
    atomic_bool    Returned;
    // The adapter was still in use when the removal returned.
    atomic_bool    ReturnedWhileInside;
};

static void*
__RaceHandler(
    _In_ void* argument)
{
    SDStorage_t* adapter = argument;

    __TransferRequest(adapter->Id);
    return NULL;
}

static void*
__RaceRemoval(
    _In_ void* argument)
{
    struct RaceRemoval* removal = argument;

    atomic_store(&removal->Started, true);
    SDDisksRemove(removal->Entry);
    atomic_store(&removal->ReturnedWhileInside, atomic_load(&removal->Adapter->Inside));
    atomic_store(&removal->Returned, true);
    return NULL;
}

// A handler is inside the adapter when the worker takes the disk away. The
// removal must wait for the handler, because the slot stops and destroys the
// adapter as soon as the removal returns.
static void
TestRemovalWaitsForHandler(void)
{
    struct RaceRemoval removal;
    SDStorage_t        adapter;
    SDDiskEntry_t      entry;
    pthread_t          handler;
    pthread_t          worker;

    __ResetAnswers();
    __MakeAdapter(&adapter, "SD03-SU08G-1A2B3C4D");
    adapter.Hold = true;
    atomic_init(&adapter.Inside, false);
    atomic_init(&adapter.Entered, false);
    atomic_init(&adapter.Release, false);
    assert(SDDisksAdd(&entry, &adapter, adapter.Id, LOG_ID) == OS_EOK);

    assert(pthread_create(&handler, NULL, __RaceHandler, &adapter) == 0);
    while (!atomic_load(&adapter.Entered)) {
        __SleepUs(1000);
    }

    removal.Entry = &entry;
    removal.Adapter = &adapter;
    atomic_init(&removal.Started, false);
    atomic_init(&removal.Returned, false);
    atomic_init(&removal.ReturnedWhileInside, false);
    assert(pthread_create(&worker, NULL, __RaceRemoval, &removal) == 0);
    while (!atomic_load(&removal.Started)) {
        __SleepUs(1000);
    }
    __SleepUs(RACE_HOLD_US);
    // The handler is still inside, so the removal must still be waiting.
    assert(!atomic_load(&removal.Returned));

    atomic_store(&adapter.Release, true);
    assert(pthread_join(handler, NULL) == 0);
    assert(pthread_join(worker, NULL) == 0);
    assert(atomic_load(&removal.Returned) && !atomic_load(&removal.ReturnedWhileInside));
    assert(adapter.TransferCount == 1 && g_transferAnswers == 0);

    // After the removal the handler answers by itself.
    __TransferRequest(adapter.Id);
    assert(adapter.TransferCount == 1 && g_transferAnswers == 1 && g_transferResult == OS_ENOENT);
    printf("removal waits for a handler inside the adapter passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// Teardown tests.

static void
__ResetTeardown(void)
{
    __ResetAnswers();
    SDSlotTeardownInitialize(&g_teardown, TEARDOWN_ID);
    assert(g_lastInitialized == &g_teardown.Lock);
    g_slot = FAKE_SLOT;
    g_waitScriptCount = 0;
    g_waitCount = 0;
    g_notifyCount = 0;
    g_clockFails = false;
    g_stoppedOnUnlock = false;
    g_stopCount = 0;
    g_stopStatus = OS_EOK;
    g_destroyCount = 0;
    g_destroyStatus = OS_EOK;
}

static void
__ExpectState(
    _In_ enum SDSlotTeardownState state)
{
    usched_mtx_lock(&g_teardown.Lock);
    if (g_teardown.State != state) {
        fprintf(stderr, "teardown state %u, expected %u\n", g_teardown.State, state);
        __DumpLogs();
    }
    assert(g_teardown.State == state);
    usched_mtx_unlock(&g_teardown.Lock);
}

static void
TestTeardownStops(void)
{
    // The slot stops during the first wait and is destroyed.
    __ResetTeardown();
    __ScriptWait(WaitStopped, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 1);
    assert(g_notifyCount == 1 && !SDSlotTeardownIsKept(&g_teardown));
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    // Nothing is left to do.
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 1);

    // A wake-up without the callback: the wait goes on.
    __ResetTeardown();
    __ScriptWait(WaitWokenWithoutChange, OS_EOK);
    __ScriptWait(WaitStopped, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_waitCount == 2 && g_destroyCount == 1);

    // No slot was ever created.
    __ResetTeardown();
    g_slot = NULL;
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_stopCount == 0 && g_waitCount == 0 && g_destroyCount == 0);
    __ExpectState(SDSlotTeardownNotStarted);
    printf("teardown of a slot that stops passed\n");
}

static void
TestTeardownStopNotScheduled(void)
{
    char line[LOG_LENGTH];

    __ResetTeardown();
    g_stopStatus = OS_EUNKNOWN;
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EUNKNOWN);
    assert(g_slot == FAKE_SLOT && g_stopCount == 1 && g_waitCount == 0 && g_destroyCount == 0);
    snprintf(line, sizeof(line), "SD slot %u: scheduling the slot stop failed: %u", TEARDOWN_ID, OS_EUNKNOWN);
    __ExpectLogs(line, 1);
    __ExpectState(SDSlotTeardownNotStarted);

    // No callback can come for that attempt, so the next one asks again and
    // waits.
    g_stopStatus = OS_EOK;
    __ScriptWait(WaitStopped, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_stopCount == 2 && g_waitCount == 1 && g_destroyCount == 1);
    printf("teardown after a stop that could not be scheduled passed\n");
}

static void
TestTeardownLate(void)
{
    char line[LOG_LENGTH];

    __ResetTeardown();
    __ScriptWait(WaitTimeout, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_ETIMEOUT);
    assert(g_slot == FAKE_SLOT && g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 0);
    snprintf(line, sizeof(line),
             "SD slot %u: the slot did not report stopped within 45000 ms: %u, later passes check without waiting",
             TEARDOWN_ID, OS_ETIMEOUT);
    __ExpectLogs(line, 1);
    __ExpectState(SDSlotTeardownLate);
    assert(!SDSlotTeardownIsKept(&g_teardown));

    // Later passes neither stop nor wait again, and log nothing new.
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_ETIMEOUT);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_ETIMEOUT);
    assert(g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);

    // The callback arrives later. The next pass destroys the slot.
    SDSlotTeardownOnStopped(&g_teardown, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    printf("teardown of a late slot passed\n");
}

static void
TestTeardownClockError(void)
{
    char line[LOG_LENGTH];

    // Without a clock there is no wait. That counts as late, with the clock
    // error as the status of the first attempt.
    __ResetTeardown();
    g_clockFails = true;
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EUNKNOWN);
    assert(g_stopCount == 1 && g_waitCount == 0 && g_destroyCount == 0);
    snprintf(line, sizeof(line), "SD slot %u: reading the monotonic clock for the worker wait failed: errno %i",
             TEARDOWN_ID, EIO);
    __ExpectLogs(line, 1);
    snprintf(line, sizeof(line), "SD slot %u: the slot did not report stopped within 45000 ms: %u",
             TEARDOWN_ID, OS_EUNKNOWN);
    __ExpectLogs(line, 1);
    __ExpectState(SDSlotTeardownLate);

    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_ETIMEOUT);
    assert(g_stopCount == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 2);
    printf("teardown without a clock passed\n");
}

static void
TestTeardownCallbackAtTheEnd(void)
{
    // The callback arrives together with the timeout. The wait sees it.
    __ResetTeardown();
    __ScriptWait(WaitTimeoutStoppedDuring, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_waitCount == 1 && g_destroyCount == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0);

    // The callback arrives after the wait has ended and let go of the lock,
    // before the teardown marks the slot late. The slot is not late.
    __ResetTeardown();
    __ScriptWait(WaitTimeoutStoppedAfter, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(!g_stoppedOnUnlock);
    assert(g_slot == NULL && g_waitCount == 1 && g_destroyCount == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0);

    // The same with a slot that keeps memory.
    __ResetTeardown();
    __ScriptWait(WaitTimeoutStoppedAfter, OS_EBUSY);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(g_slot == FAKE_SLOT && g_destroyCount == 0 && SDSlotTeardownIsKept(&g_teardown));
    __ExpectLogs("did not report stopped", 0);
    __ExpectLogs("keeps DMA memory", 1);
    printf("teardown with the callback at the end of the wait passed\n");
}

static void
TestTeardownKept(void)
{
    char line[LOG_LENGTH];

    __ResetTeardown();
    assert(!SDSlotTeardownIsKept(&g_teardown));
    __ScriptWait(WaitStopped, OS_EBUSY);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(g_slot == FAKE_SLOT && g_stopCount == 1 && g_destroyCount == 0);
    snprintf(line, sizeof(line),
             "SD slot %u: the slot keeps DMA memory the host may still use, keeping the device for good: %u",
             TEARDOWN_ID, OS_EBUSY);
    __ExpectLogs(line, 1);
    assert(SDSlotTeardownIsKept(&g_teardown));

    // Kept for good: the same answer, nothing new in the log, never
    // destroyed.
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(SDSlotTeardownIsKept(&g_teardown));

    // Late first, then the callback says the slot keeps memory. Each is
    // logged once. The slot counts as kept only once a pass has seen it.
    __ResetTeardown();
    __ScriptWait(WaitTimeout, OS_EOK);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_ETIMEOUT);
    SDSlotTeardownOnStopped(&g_teardown, OS_EBUSY);
    assert(!SDSlotTeardownIsKept(&g_teardown));
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(SDSlotTeardownIsKept(&g_teardown));
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    __ExpectLogs("did not report stopped", 1);
    __ExpectLogs("keeps DMA memory", 1);
    assert(g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 0);
    printf("teardown of a slot kept for good passed\n");
}

static void
TestTeardownDestroyFails(void)
{
    char line[LOG_LENGTH];

    __ResetTeardown();
    __ScriptWait(WaitStopped, OS_EOK);
    g_destroyStatus = OS_EBUSY;
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EBUSY);
    assert(g_slot == FAKE_SLOT && g_destroyCount == 1 && !SDSlotTeardownIsKept(&g_teardown));
    snprintf(line, sizeof(line), "SD slot %u: destroying the slot failed: %u", TEARDOWN_ID, OS_EBUSY);
    __ExpectLogs(line, 1);

    // The next pass only destroys.
    g_destroyStatus = OS_EOK;
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EOK);
    assert(g_slot == NULL && g_stopCount == 1 && g_waitCount == 1 && g_destroyCount == 2);

    // A second job inside the first attempt is a fault of the caller.
    __ResetTeardown();
    usched_mtx_lock(&g_teardown.Lock);
    g_teardown.State = SDSlotTeardownStopping;
    usched_mtx_unlock(&g_teardown.Lock);
    assert(SDSlotTeardownStop(&g_teardown, &g_slot) == OS_EUNKNOWN);
    assert(g_stopCount == 0 && g_destroyCount == 0);
    __ExpectLogs("slot teardown in unexpected state 1", 1);
    printf("teardown with a failed destroy passed\n");
}

int
main(void)
{
    SDDisksInitialize();
    g_diskLock = g_lastInitialized;
    assert(g_diskLock != NULL);

    TestIdsNeverRepeat();
    TestSerialChoice();
    TestSerialRace();
    TestStat();
    TestTransfer();
    TestFlush();
    TestRemovalWaitsForHandler();
    TestTeardownStops();
    TestTeardownStopNotScheduled();
    TestTeardownLate();
    TestTeardownClockError();
    TestTeardownCallbackAtTheEnd();
    TestTeardownKept();
    TestTeardownDestroyFails();
    printf("SD disk list and teardown tests passed\n");
    return 0;
}
