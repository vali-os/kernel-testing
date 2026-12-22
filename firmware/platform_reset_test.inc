/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * Device reset (OSIOCTLREQUEST_DEVICE_RESET) on the platform bus, against the
 * reset-owner, reset-bus, reset-device and reset-sibling nodes of the
 * synthetic fixture. A fake owner records every Acquire and Release with the
 * selector it was called for, and can fail one call of either kind.
 *
 * The plan of reset-device, which is also the order DevicePrepare acquires
 * it in: the bus's reset 9, then the device's power domain 1, clock 2, and
 * resets 3, 4 and 5.
 */

#define RESET_LOG_SIZE 32

static struct {
    char     Calls[RESET_LOG_SIZE][4];
    uint32_t Count;
    uint32_t FailAcquire;
    uint32_t FailRelease;
} g_resetOwner;

static void
__ResetLog(char kind, uint32_t selector)
{
    CHECK(g_resetOwner.Count < RESET_LOG_SIZE && selector < 10);
    g_resetOwner.Calls[g_resetOwner.Count][0] = kind;
    g_resetOwner.Calls[g_resetOwner.Count][1] = (char)('0' + selector);
    g_resetOwner.Calls[g_resetOwner.Count][2] = 0;
    g_resetOwner.Count++;
}

static oserr_t
__ResetOwnerAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    (void)context;
    __CheckOwnerCallLocks(NULL);
    CHECK(dependency->ArgumentCount == 1);
    // A failed call is logged in lower case, so a test can see it was made.
    if (dependency->Arguments[0] == g_resetOwner.FailAcquire) {
        g_resetOwner.FailAcquire = 0;
        __ResetLog('a', dependency->Arguments[0]);
        return OS_ETIMEOUT;
    }
    __ResetLog('A', dependency->Arguments[0]);
    *token = (void*)(uintptr_t)(dependency->Arguments[0] + 1000);
    return OS_EOK;
}

static oserr_t
__ResetOwnerRelease(void* context, void* token)
{
    uint32_t selector = (uint32_t)((uintptr_t)token - 1000);

    (void)context;
    __CheckOwnerCallLocks(NULL);
    CHECK((uintptr_t)token > 1000 && selector < 10);
    if (selector == g_resetOwner.FailRelease) {
        g_resetOwner.FailRelease = 0;
        __ResetLog('r', selector);
        return OS_ETIMEOUT;
    }
    __ResetLog('R', selector);
    return OS_EOK;
}

static const struct DmDependencyOperations g_resetOwnerOperations = {
    .Acquire = __ResetOwnerAcquire,
    .Release = __ResetOwnerRelease
};

// Compares the owner calls since the last clear with a space separated list
// such as "R5 R4 A4 A5", then clears them.
static void
__ResetExpect(const char* expected)
{
    char     actual[RESET_LOG_SIZE * 3 + 1] = { 0 };
    uint32_t offset = 0;

    for (uint32_t i = 0; i < g_resetOwner.Count; i++) {
        offset += (uint32_t)snprintf(actual + offset, sizeof(actual) - offset, "%s%s",
                                     i ? " " : "", g_resetOwner.Calls[i]);
    }
    if (strcmp(actual, expected)) {
        printf("owner calls \"%s\", expected \"%s\"\n", actual, expected);
    }
    CHECK(!strcmp(actual, expected));
    g_resetOwner.Count = 0;
}

// Sends the request the way a driver does, through the libddk call.
static oserr_t
__ResetRequest(struct PlatformEntry* entry, uuid_t principal)
{
    CHECK(principal == g_ioctlPrincipal);
    return DeviceReset(entry->DeviceId);
}

static oserr_t
__ResetStage(struct PlatformEntry* entry, enum DeviceStage stage)
{
    return DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

// Calls the shared request handler directly with the rules of the platform
// bus, with the bus lock held as the bus holds it after DmHandleIoctl has
// checked the caller, so other principals and bad arguments reach it. The
// handler takes the dependency lock itself.
static oserr_t
__ResetDirect(struct PlatformBus* bus, struct PlatformEntry* entry, uuid_t principal,
              const void* buffer, size_t length)
{
    struct DmConsumerRequestRules rules;
    oserr_t                       status;

    PlatformRequestRules(entry, &rules);
    usched_mtx_lock(&bus->Lock);
    status = DmConsumerRequest(&entry->Consumer, entry->DeviceId, principal, OSIOCTLREQUEST_DEVICE_RESET,
                               (void*)buffer, length, &rules);
    usched_mtx_unlock(&bus->Lock);
    return status;
}

// Makes the device look busy to the stop check: one DMA lease and one
// attached interrupt line.
static void
__ResetInUse(struct PlatformEntry* entry, int inUse)
{
    CHECK(entry->Firmware.InterruptCount == 1);
    DmDeviceFindLocked(entry->DeviceId)->DmaLeases = inUse ? 1 : 0;
    entry->Interrupts[0].State = inUse ? DmInterruptLeaseAttached : DmInterruptLeaseFree;
}

static void
__ResetRequests(struct PlatformBus* bus)
{
    struct PlatformEntry* device = __FindCompatible(bus, "test,reset-device");
    struct PlatformEntry* sibling = __FindCompatible(bus, "test,reset-sibling");
    struct PlatformEntry* owner = __FindCompatible(bus, "test,reset-owner");
    uint32_t              reserved = 0;
    uint32_t              nonzero = 1;
    uint32_t              ownerNode;

    CHECK(device != NULL && sibling != NULL && owner != NULL);
    // The request number comes from the header. It follows the firmware
    // node request and carries no __IOCTL_IN.
    CHECK(OSIOCTLREQUEST_DEVICE_RESET == (OSIOCTLREQUEST_FIRMWARE_NODE & ~__IOCTL_IN) + 1);
    ownerNode = owner->Firmware.FirmwareNode;
    memset(&g_resetOwner, 0, sizeof(g_resetOwner));
    __TestLock(bus);
    CHECK(__TestRegisterKinds(ownerNode, &g_resetOwnerOperations) == OS_EOK);
    PlatformWaitingRelease(bus);
    __TestUnlock(bus);
    __ControllerJobsRun();

    // Before DevicePrepare there is nothing to reset.
    CHECK(__ResetRequest(device, 1) == OS_EBUSY);
    __ResetExpect("");

    CHECK(__ResetStage(device, DevicePrepare) == OS_EOK);
    __ResetExpect("A9 A1 A2 A3 A4 A5");
    CHECK(__TestOwnerUsers(ownerNode) == 6);

    // Another process, and a bad argument, are refused without a call.
    CHECK(__ResetDirect(bus, device, 2, &reserved, sizeof(reserved)) == OS_EPERMISSIONS);
    CHECK(__ResetDirect(bus, device, 1, &nonzero, sizeof(nonzero)) == OS_EINVALPARAMS);
    CHECK(__ResetDirect(bus, device, 1, &reserved, 2) == OS_EINVALPARAMS);
    CHECK(__ResetDirect(bus, device, 1, NULL, sizeof(reserved)) == OS_EINVALPARAMS);
    __ResetExpect("");

    // DMA and an attached interrupt stop DeviceStop, but not a reset. Only
    // the device's own resets move: last acquired released first, then taken
    // again in order. The bus's reset 9, the power domain and the clock stay.
    __ResetInUse(device, 1);
    CHECK(__ResetStage(device, DeviceStop) == OS_EBUSY);
    __ResetExpect("");
    CHECK(__ResetRequest(device, 1) == OS_EOK);
    __ResetExpect("R5 R4 R3 A3 A4 A5");
    CHECK(__TestOwnerUsers(ownerNode) == 6);
    CHECK(__ResetStage(device, DeviceStart) == OS_EOK);
    CHECK(__ResetRequest(device, 1) == OS_EOK);
    __ResetExpect("R5 R4 R3 A3 A4 A5");

    // A failed release: reset 4 keeps its token, reset 5 stays released. The
    // device is not prepared until a reset completes, so DeviceStart waits.
    g_resetOwner.FailRelease = 4;
    CHECK(__ResetRequest(device, 1) == OS_ETIMEOUT);
    __ResetExpect("R5 r4");
    CHECK(__TestOwnerUsers(ownerNode) == 5);
    CHECK(__ResetStage(device, DeviceStart) == OS_EBUSY);
    CHECK(__ResetDirect(bus, device, 2, &reserved, sizeof(reserved)) == OS_EPERMISSIONS);
    __ResetExpect("");
    // The next reset releases what still holds a token and takes all back.
    CHECK(__ResetRequest(device, 1) == OS_EOK);
    __ResetExpect("R4 R3 A3 A4 A5");
    CHECK(__TestOwnerUsers(ownerNode) == 6);
    CHECK(__ResetStage(device, DeviceStart) == OS_EOK);

    // A failed acquire after the release: resets 4 and 5 stay released.
    g_resetOwner.FailAcquire = 4;
    CHECK(__ResetRequest(device, 1) == OS_ETIMEOUT);
    __ResetExpect("R5 R4 R3 A3 a4");
    CHECK(__TestOwnerUsers(ownerNode) == 4);
    CHECK(__ResetStage(device, DeviceStart) == OS_EBUSY);
    CHECK(__ResetRequest(device, 1) == OS_EOK);
    __ResetExpect("R3 A3 A4 A5");
    CHECK(__TestOwnerUsers(ownerNode) == 6);

    // DeviceStop after a failed release releases each token once.
    g_resetOwner.FailRelease = 4;
    CHECK(__ResetRequest(device, 1) == OS_ETIMEOUT);
    __ResetExpect("R5 r4");
    __ResetInUse(device, 0);
    CHECK(__ResetStage(device, DeviceStop) == OS_EOK);
    __ResetExpect("R4 R3 R2 R1 R9");
    CHECK(device->Consumer.Preparation == NULL && __TestOwnerUsers(ownerNode) == 0);

    // DeviceStop after a failed acquire releases each token once.
    CHECK(__ResetStage(device, DevicePrepare) == OS_EOK);
    __ResetExpect("A9 A1 A2 A3 A4 A5");
    __ResetInUse(device, 1);
    g_resetOwner.FailAcquire = 4;
    CHECK(__ResetRequest(device, 1) == OS_ETIMEOUT);
    __ResetExpect("R5 R4 R3 A3 a4");
    __ResetInUse(device, 0);
    CHECK(__ResetStage(device, DeviceStop) == OS_EOK);
    __ResetExpect("R3 R2 R1 R9");
    CHECK(device->Consumer.Preparation == NULL && __TestOwnerUsers(ownerNode) == 0);

    // A preparation left part way by a failed DeviceStop is not prepared.
    CHECK(__ResetStage(device, DevicePrepare) == OS_EOK);
    __ResetExpect("A9 A1 A2 A3 A4 A5");
    g_resetOwner.FailRelease = 2;
    CHECK(__ResetStage(device, DeviceStop) == OS_ETIMEOUT);
    __ResetExpect("R5 R4 R3 r2");
    CHECK(__ResetRequest(device, 1) == OS_EBUSY);
    __ResetExpect("");
    CHECK(__ResetStage(device, DeviceStop) == OS_EOK);
    __ResetExpect("R2 R1 R9");

    // The sibling's only reset belongs to the bus, so it has nothing to reset.
    CHECK(__ResetStage(sibling, DevicePrepare) == OS_EOK);
    __ResetExpect("A9 A2");
    CHECK(__ResetRequest(sibling, 1) == OS_ENOTSUPPORTED);
    __ResetExpect("");
    CHECK(__ResetStage(sibling, DeviceStop) == OS_EOK);
    __ResetExpect("R2 R9");

    __TestLock(bus);
    CHECK(__TestUnregisterKinds(ownerNode) == OS_EOK);
    __TestUnlock(bus);
}
