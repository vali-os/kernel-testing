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
 * Host test of generic pin-state decoding (bindings/pins.c), pin controller
 * lookup (bindings/controllers.c) and the deviced pin controller owner
 * (dependency/controller/pins-owner.c + controller.c).
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/calls.h>
#include <dependency/controller/controller.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>
#include <devices.h>
#include <drivers.h>
#include <firmware/bindings/controllers.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/bindings/pins.h>
#include <firmware/tree/tree.h>
#include <os/usched/mutex.h>

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define FAKE_DRIVER_HANDLE 0x42U
#define FAKE_DEVICE_ID     100U
#define FAKE_PRINCIPAL     0x77U

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

// The locks of this test, which runs on one thread: the dependency lock
// and the operation locks of the controller records. Nothing is taken while
// the dependency lock is held, and a lock is never taken twice. The locks of
// the job that __RunAsOtherJob set aside may not be taken by the other job,
// which would wait for a job that never runs again here.
static struct usched_mtx* g_heldLocks[4];
static unsigned int       g_heldLockCount;
static struct usched_mtx* g_setAsideLocks[4];
static unsigned int       g_setAsideLockCount;
static struct usched_mtx* g_dependencyLockAddress;

void
usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }

static int
__LockHeld(const struct usched_mtx* mutex)
{
    for (unsigned int i = 0; i < g_heldLockCount; i++) {
        if (g_heldLocks[i] == mutex) {
            return 1;
        }
    }
    return 0;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(!__LockHeld(mutex) && g_heldLockCount < 4);
    for (unsigned int i = 0; i < g_setAsideLockCount; i++) {
        CHECK(g_setAsideLocks[i] != mutex);
    }
    CHECK(g_dependencyLockAddress == NULL || !__LockHeld(g_dependencyLockAddress));
    g_heldLocks[g_heldLockCount++] = mutex;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(g_heldLockCount != 0 && g_heldLocks[g_heldLockCount - 1] == mutex);
    g_heldLockCount--;
}

// A request goes to the driver with the controller's operation lock held,
// and without the dependency lock.
static void
__CheckDriverCallLocks(const struct DmController* controller)
{
    CHECK(__LockHeld(&controller->OperationLock) && !__LockHeld(g_dependencyLockAddress));
}

// Runs work as another job of the scheduler would, while the current job
// waits for the driver: with no lock held, while the locks of the current
// job stay held and may not be taken.
static void
__RunAsOtherJob(void (*work)(void))
{
    struct usched_mtx* held[4];
    unsigned int       heldCount = g_heldLockCount;

    CHECK(g_setAsideLockCount == 0);
    memcpy(held, g_heldLocks, sizeof(held));
    memcpy(g_setAsideLocks, g_heldLocks, sizeof(held));
    g_setAsideLockCount = heldCount;
    g_heldLockCount = 0;
    work();
    CHECK(g_heldLockCount == 0);
    g_setAsideLockCount = 0;
    memcpy(g_heldLocks, held, sizeof(held));
    g_heldLockCount = heldCount;
}

// Runs once inside the next restore request, after it has gone out and
// before its answer comes back, as another job would run meanwhile.
static void (*g_duringRestore)(void);

oserr_t
DmDeviceGetDriver(
    _In_  uuid_t   deviceId,
    _In_  uint64_t principal,
    _Out_ uuid_t*  driverHandle)
{
    (void)deviceId;
    (void)principal;
    *driverHandle = FAKE_DRIVER_HANDLE;
    return OS_EOK;
}

oserr_t
DmDriverControllerManifest(
    _In_  uuid_t                           driverHandle,
    _Out_ struct DriverControllerManifest* manifest)
{
    (void)driverHandle;
    memset(manifest, 0, sizeof(*manifest));
    return OS_EOK;
}

static struct {
    int      ApplyCalls;
    int      RestoreCalls;
    int      FailApplyAt;
    oserr_t  ApplyStatus;
    int      FailRestoreOnce;
    oserr_t  RestoreStatus;
    char     LastApplied[16][FDT_PIN_NAME_MAX];
    char     LastRestored[16][FDT_PIN_NAME_MAX];
    uint32_t LastAppliedCount;
    uint32_t LastRestoredCount;
} g_driver;

static void
__ResetDriver(void)
{
    memset(&g_driver, 0, sizeof(g_driver));
    g_driver.FailApplyAt = -1;
}

#include "../../services/deviced/firmware/tree/decode-log.c"
#include "../../services/deviced/firmware/tree/reader.c"
#include "../../services/deviced/firmware/tree/resources.c"
#include "../../services/deviced/firmware/tree/tree.c"
#include "../../services/deviced/firmware/bindings/gpio.c"
#include "../../services/deviced/firmware/bindings/pins.c"
#include "../../services/deviced/firmware/bindings/controllers.c"
#include "../../services/deviced/dependency/owners.c"
#include "../../services/deviced/dependency/controller/controller.c"
#include "../../services/deviced/dependency/controller/clock-owner.c"
#include "../../services/deviced/dependency/controller/pins-owner.c"
#include "../../services/deviced/dependency/controller/switch-owner.c"
#include "../../services/deviced/dependency/controller/reset-owner.c"
#include "../../services/deviced/dependency/controller/power-domain-owner.c"
#include "../../services/deviced/dependency/controller/i2c-owner.c"

// Satisfy linker for unused waiting/consumer helpers referenced by owners.c.
void DmWaitingInitialize(void) {}
oserr_t
DmConsumerRequirePreparedBy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             principal,
    _In_ const char*                        operation)
{
    (void)consumer;
    (void)principal;
    (void)operation;
    return OS_EOK;
}

oserr_t
DmControllerClockGetEnabled(struct DmController* c, uint32_t clk, int* en)
{
    (void)c; (void)clk; (void)en; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerClockSetEnabled(struct DmController* c, uint32_t clk, int en)
{
    (void)c; (void)clk; (void)en; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerClockGetRate(struct DmController* c, uint32_t clk, uint64_t* r)
{
    (void)c; (void)clk; (void)r; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerClockSetMinRate(struct DmController* c, uint32_t clk, uint64_t min, uint64_t* r)
{
    (void)c; (void)clk; (void)min; (void)r; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerResetAssert(struct DmController* c, uint32_t line)
{
    (void)c; (void)line; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerResetDeassert(struct DmController* c, uint32_t line)
{
    (void)c; (void)line; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerPowerDomainSetEnabled(struct DmController* c, uint32_t domain, int enabled)
{
    (void)c; (void)domain; (void)enabled; CHECK(0); return OS_ENOTSUPPORTED;
}
struct DmController*
DmGpioFindController(uint32_t gpioNode) { (void)gpioNode; return NULL; }
// The GPIO line owner (controller/gpio.c) is not built here. This test enables
// no GPIO kind that a plan would name.
oserr_t
DmGpioLinesRegister(struct DmController* c, uint32_t gpioNode) { (void)c; (void)gpioNode; return OS_EOK; }
oserr_t
DmGpioLinesUnregister(struct DmController* c) { (void)c; return OS_EOK; }
uint32_t
DmGpioLinesUsers(const struct DmController* c) { (void)c; return 0; }
struct DmController*
DmFirmwareFindController(void) { return NULL; }

oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias)
{
    (void)function;
    (void)bias;
    __CheckDriverCallLocks(controller);
    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    if (g_driver.FailApplyAt == g_driver.ApplyCalls) {
        g_driver.ApplyCalls++;
        if (g_driver.ApplyStatus == OS_ECONNABORTED) {
            return DmControllerEndIfDriverLost(controller, g_driver.ApplyStatus);
        }
        return g_driver.ApplyStatus;
    }
    g_driver.ApplyCalls++;
    if (g_driver.LastAppliedCount < 16U) {
        strncpy(g_driver.LastApplied[g_driver.LastAppliedCount], pin, FDT_PIN_NAME_MAX - 1U);
        g_driver.LastAppliedCount++;
    }
    return OS_EOK;
}

oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin)
{
    void (*duringRestore)(void) = g_duringRestore;

    __CheckDriverCallLocks(controller);
    if (!DmControllerIsWorking(controller)) {
        return OS_ENOTCONNECTED;
    }
    if (duringRestore != NULL) {
        g_duringRestore = NULL;
        __RunAsOtherJob(duringRestore);
    }
    g_driver.RestoreCalls++;
    if (g_driver.FailRestoreOnce) {
        g_driver.FailRestoreOnce = 0;
        return g_driver.RestoreStatus;
    }
    if (g_driver.LastRestoredCount < 16U) {
        strncpy(g_driver.LastRestored[g_driver.LastRestoredCount], pin, FDT_PIN_NAME_MAX - 1U);
        g_driver.LastRestoredCount++;
    }
    return OS_EOK;
}

static struct FdtTree*
__LoadTree(
    _In_  const char* path,
    _Out_ uint8_t**   blobOut)
{
    FILE*           fp = fopen(path, "rb");
    struct FdtTree* tree = NULL;
    long            length;
    uint8_t*        blob;

    CHECK(fp != NULL);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    length = ftell(fp);
    CHECK(length > 0);
    CHECK(fseek(fp, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL);
    CHECK(fread(blob, 1, (size_t)length, fp) == (size_t)length);
    fclose(fp);
    CHECK(FdtTreeCreate(blob, (size_t)length, &tree) == OS_EOK);
    *blobOut = blob;
    return tree;
}

struct __FindByNameCtx {
    const char* Name;
    uint32_t    Offset;
};

static void
__FindByNameCb(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __FindByNameCtx* ctx = context;

    if (ctx->Offset == UINT32_MAX && strcmp(nodes[depth].View.Name, ctx->Name) == 0) {
        ctx->Offset = nodes[depth].NodeOffset;
    }
}

static uint32_t
__FindNode(
    _In_ const struct FdtTree* tree,
    _In_ const char*           name)
{
    struct __FindByNameCtx ctx = { .Name = name, .Offset = UINT32_MAX };

    CHECK(FdtWalkResources(tree, __FindByNameCb, &ctx) == OS_EOK);
    return ctx.Offset;
}

static void
TestBundledDtbs(
    _In_ const char* pi5Dtb,
    _In_ const char* cm5Dtb)
{
    uint8_t*                  blob5 = NULL;
    uint8_t*                  blobCm5 = NULL;
    struct FdtTree*           pi5 = __LoadTree(pi5Dtb, &blob5);
    struct FdtTree*           cm5 = __LoadTree(cm5Dtb, &blobCm5);
    struct FdtPinState        decoded;
    struct FdtControllerNodes nodes;
    uint32_t                  gpioNode;
    uint32_t                  leafNode;

    // Pi 5 rp1_uart0_14_15 has two subnodes.
    CHECK(FdtPinStateDecode(pi5, __FindNode(pi5, "rp1_uart0_14_15"), &decoded) == OS_EOK);
    CHECK(decoded.Count == 2U);
    CHECK(strcmp(decoded.Pins[0].Pin, "gpio14") == 0);
    CHECK(strcmp(decoded.Pins[0].Function, "uart0") == 0);
    CHECK(decoded.Pins[0].Bias == FdtPinBiasNone);
    CHECK(strcmp(decoded.Pins[1].Pin, "gpio15") == 0);
    CHECK(decoded.Pins[1].Bias == FdtPinBiasPullUp);

    // Pi 5 usb_vbus_pins is a single node with two pins in one list.
    CHECK(FdtPinStateDecode(pi5, __FindNode(pi5, "usb_vbus_pins"), &decoded) == OS_EOK);
    CHECK(decoded.Count == 2U);
    CHECK(strcmp(decoded.Pins[0].Pin, "gpio42") == 0);
    CHECK(strcmp(decoded.Pins[1].Pin, "gpio43") == 0);
    CHECK(strcmp(decoded.Pins[0].Function, "vbus1") == 0);
    CHECK(decoded.Pins[0].Bias == FdtPinBiasUnchanged);

    // CM5 eth0_irq_pins uses input-enable and pull-up.
    CHECK(FdtPinStateDecode(cm5, __FindNode(cm5, "eth0_irq_pins"), &decoded) == OS_EOK);
    CHECK(decoded.Count == 1U);
    CHECK(strcmp(decoded.Pins[0].Pin, "gpio37") == 0);
    CHECK(strcmp(decoded.Pins[0].Function, "gpio") == 0);
    CHECK(decoded.Pins[0].Bias == FdtPinBiasPullUp);

    // FdtFindControllerNodes accepts gpio@d0000 for PINS and rejects a leaf node.
    gpioNode = __FindNode(pi5, "gpio@d0000");
    leafNode = __FindNode(pi5, "usb_vbus_pins");
    CHECK(gpioNode != UINT32_MAX && leafNode != UINT32_MAX);
    CHECK(FdtFindControllerNodes(pi5, gpioNode, DEVICE_CONTROLLER_PINS, NULL, &nodes) == OS_EOK);
    CHECK(nodes.PinsNode == gpioNode);
    CHECK(FdtFindControllerNodes(pi5, leafNode, DEVICE_CONTROLLER_PINS, NULL, &nodes) == OS_ENOENT);

    FdtTreeRelease(pi5);
    FdtTreeRelease(cm5);
    free(blob5);
    free(blobCm5);
    printf("bundled DTBs pin decoding and controller lookup: passed\n");
}

static void
TestSyntheticStates(
    _In_ const char* synthDtb)
{
    uint8_t*           blob = NULL;
    struct FdtTree*    tree = __LoadTree(synthDtb, &blob);
    struct FdtPinState decoded;

    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "good_nofunc"), &decoded) == OS_EOK);
    CHECK(decoded.Count == 1U && strcmp(decoded.Pins[0].Function, "") == 0 &&
          decoded.Pins[0].Bias == FdtPinBiasPullDown);

    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_prop"), &decoded) == OS_ENOTSUPPORTED);
    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_group_prop"), &decoded) == OS_ENOTSUPPORTED);
    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_bias"), &decoded) == OS_EINVALPARAMS);
    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_dup"), &decoded) == OS_EINVALPARAMS);
    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_nested"), &decoded) == OS_ENOTSUPPORTED);
    CHECK(FdtPinStateDecode(tree, __FindNode(tree, "bad_empty"), &decoded) == OS_EINVALPARAMS);

    FdtTreeRelease(tree);
    free(blob);
    printf("synthetic pin state validation: passed\n");
}

static oserr_t
__TestAcquire(
    _In_  struct DmDependencyOwner*           owner,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    oserr_t status = owner->Operations->Acquire(owner->Context, dependency, token);

    if (status == OS_EOK) {
        owner->Users++;
    }
    return status;
}

static oserr_t
__TestRelease(
    _In_ struct DmDependencyOwner* owner,
    _In_ void*                     token)
{
    oserr_t status = owner->Operations->Release(owner->Context, token);

    if (status == OS_EOK) {
        owner->Users--;
    }
    return status;
}

static void
TestOwnerLifecycle(
    _In_ const char* synthDtb)
{
    uint8_t*                      blob = NULL;
    struct FdtTree*               tree = __LoadTree(synthDtb, &blob);
    struct DmDependencyConsumer   consumer;
    struct DeviceControllerRequest req = { .Kinds = DEVICE_CONTROLLER_PINS };
    struct FdtPlatformDependency  depUart;
    struct FdtPlatformDependency  depConflict;
    struct DmDependencyOwner*     owner;
    void*                         tok1 = NULL;
    void*                         tok2 = NULL;
    uint32_t                      pinctrl = __FindNode(tree, "pinctrl@1000");
    uint32_t                      stateUart = __FindNode(tree, "state_uart");
    uint32_t                      stateConflict = __FindNode(tree, "state_conflict");

    DmDependencyInitialize();
    g_dependencyLockAddress = &g_dependencyLock;
    memset(&consumer, 0, sizeof(consumer));
    consumer.Tree = tree;
    consumer.Node = pinctrl;
    consumer.Name = "pinctrl@1000";

    __ResetDriver();
    CHECK(DmControllerControl(&consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL,
                              OSIOCTLREQUEST_CONTROLLER_ENABLE, &req, sizeof(req)) == OS_EOK);

    memset(&depUart, 0, sizeof(depUart));
    depUart.Kind = FdtPlatformPins;
    depUart.NodeOffset = pinctrl;
    depUart.ArgumentCount = 1;
    depUart.Arguments[0] = stateUart;

    memset(&depConflict, 0, sizeof(depConflict));
    depConflict.Kind = FdtPlatformPins;
    depConflict.NodeOffset = pinctrl;
    depConflict.ArgumentCount = 1;
    depConflict.Arguments[0] = stateConflict;

    owner = DmDependencyFindOwner(&depUart);
    CHECK(owner != NULL);

    // Acquire twice shares one set of driver applies.
    CHECK(__TestAcquire(owner, &depUart, &tok1) == OS_EOK);
    CHECK(__TestAcquire(owner, &depUart, &tok2) == OS_EOK);
    CHECK(g_driver.ApplyCalls == 2);

    // Conflicting state sharing gpio14 is rejected with OS_EBUSY.
    CHECK(__TestAcquire(owner, &depConflict, &tok2) == OS_EBUSY);

    // Disable while pins are in use is rejected with OS_EBUSY.
    CHECK(DmControllerControl(&consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL,
                              OSIOCTLREQUEST_CONTROLLER_DISABLE, &req, sizeof(req)) == OS_EBUSY);

    // Release first user leaves pins applied; release second restores in reverse.
    CHECK(__TestRelease(owner, tok1) == OS_EOK);
    CHECK(g_driver.RestoreCalls == 0);
    CHECK(__TestRelease(owner, tok2) == OS_EOK);
    CHECK(g_driver.RestoreCalls == 2);
    CHECK(strcmp(g_driver.LastRestored[0], "gpio15") == 0);
    CHECK(strcmp(g_driver.LastRestored[1], "gpio14") == 0);

    // Partial apply failure rolls back gpio14.
    __ResetDriver();
    g_driver.FailApplyAt = 1;
    g_driver.ApplyStatus = OS_EDEVFAULT;
    CHECK(__TestAcquire(owner, &depUart, &tok1) == OS_EDEVFAULT);
    CHECK(g_driver.RestoreCalls == 1);
    CHECK(strcmp(g_driver.LastRestored[0], "gpio14") == 0);

    // Failed restore keeps state pending and retries cleanly on next release.
    __ResetDriver();
    CHECK(__TestAcquire(owner, &depUart, &tok1) == OS_EOK);
    g_driver.FailRestoreOnce = 1;
    g_driver.RestoreStatus = OS_EDEVFAULT;
    CHECK(__TestRelease(owner, tok1) == OS_EDEVFAULT);
    CHECK(__TestRelease(owner, tok1) == OS_EOK);
    CHECK(g_driver.RestoreCalls == 3);

    // Disable succeeds once all users released.
    CHECK(DmControllerControl(&consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL,
                              OSIOCTLREQUEST_CONTROLLER_DISABLE, &req, sizeof(req)) == OS_EOK);
    CHECK(consumer.Controller == NULL);

    // Driver lost ends controller and subsequent acquire fails with OS_ENOTCONNECTED.
    __ResetDriver();
    CHECK(DmControllerControl(&consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL,
                              OSIOCTLREQUEST_CONTROLLER_ENABLE, &req, sizeof(req)) == OS_EOK);
    owner = DmDependencyFindOwner(&depUart);
    g_driver.FailApplyAt = 0;
    g_driver.ApplyStatus = OS_ECONNABORTED;
    CHECK(__TestAcquire(owner, &depUart, &tok1) == OS_ECONNABORTED);
    CHECK(__TestAcquire(owner, &depUart, &tok1) == OS_ENOTCONNECTED);
    DmControllerEnd(&consumer);
    CHECK(consumer.Controller == NULL);

    FdtTreeRelease(tree);
    free(blob);
    printf("pin controller owner lifecycle: passed\n");
}

// The controller requests of a driver, with the dependency lock that
// DmConsumerRequest holds for them.
static oserr_t
__Control(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    enum OSIOCtlRequest          request,
    _In_    uint32_t                     kinds)
{
    struct DeviceControllerRequest body = { .Kinds = kinds };
    oserr_t                        status;

    DmDependencyLock();
    status = DmControllerControl(consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL, request, &body, sizeof(body));
    DmDependencyUnlock();
    return status;
}

// The controller's device during the case below, and its record.
static struct DmDependencyConsumer* g_pendingConsumer;
static struct DmController*         g_pendingRecord;
static unsigned int                 g_pendingJobs;

// The controller's device goes away while the disable restores a pin. The
// restore is counted as a call in flight, so the record stays for it.
static void
__JobEndDuringRestore(void)
{
    DmDependencyLock();
    CHECK(g_pendingRecord->CallsInFlight == 1);
    DmControllerEnd(g_pendingConsumer);
    DmControllerCollect();
    CHECK(g_pendingConsumer->Controller == g_pendingRecord && g_pendingRecord->State == DmControllerEnded);
    DmDependencyUnlock();
    g_pendingJobs++;
}

// Only checks the count while the restore is out.
static void
__JobCheckRestoreCounted(void)
{
    DmDependencyLock();
    CHECK(g_pendingRecord->CallsInFlight == 1);
    DmDependencyUnlock();
    g_pendingJobs++;
}

// Leaves the uart state applied without users, as a failed rollback does:
// the second pin fails to apply, and the restore of the first pin fails.
static void
__LeavePendingState(
    _In_ struct DmDependencyOwner*           owner,
    _In_ const struct FdtPlatformDependency* dependency)
{
    void* token = NULL;

    __ResetDriver();
    g_driver.FailApplyAt = 1;
    g_driver.ApplyStatus = OS_EDEVFAULT;
    g_driver.FailRestoreOnce = 1;
    g_driver.RestoreStatus = OS_EDEVFAULT;
    CHECK(owner->Operations->Acquire(owner->Context, dependency, &token) == OS_EDEVFAULT);
    CHECK(g_pendingRecord->PinStates != NULL && g_pendingRecord->PinStates->Users == 0);
    CHECK(g_pendingRecord->PinStates->AppliedCount == 1);
    __ResetDriver();
}

// A disable of the pin kind restores the pins that a failed rollback left
// applied, without the dependency lock. The record counts the restore as a
// call in flight on every path, and is not freed while it is out.
static void
TestPendingRestore(
    _In_ const char* synthDtb)
{
    uint8_t*                     blob = NULL;
    struct FdtTree*              tree = __LoadTree(synthDtb, &blob);
    struct DmDependencyConsumer  consumer;
    struct FdtPlatformDependency depUart;
    struct DmDependencyOwner*    owner;
    void*                        held = NULL;
    void*                        other = NULL;
    uint32_t                     pinctrl = __FindNode(tree, "pinctrl@1000");

    memset(&consumer, 0, sizeof(consumer));
    consumer.Tree = tree;
    consumer.Node = pinctrl;
    consumer.Name = "pinctrl@1000";
    memset(&depUart, 0, sizeof(depUart));
    depUart.Kind = FdtPlatformPins;
    depUart.NodeOffset = pinctrl;
    depUart.ArgumentCount = 1;
    depUart.Arguments[0] = __FindNode(tree, "state_uart");
    g_pendingConsumer = &consumer;

    __ResetDriver();
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    g_pendingRecord = consumer.Controller;
    owner = DmDependencyFindOwner(&depUart);
    CHECK(owner != NULL);

    // Failure path: the restore fails, the disable fails with it, the state
    // stays, and the count is back to zero.
    __LeavePendingState(owner, &depUart);
    g_driver.FailRestoreOnce = 1;
    g_driver.RestoreStatus = OS_EDEVFAULT;
    g_pendingJobs = 0;
    g_duringRestore = __JobCheckRestoreCounted;
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_PINS) == OS_EDEVFAULT);
    CHECK(g_pendingJobs == 1 && g_pendingRecord->CallsInFlight == 0);
    CHECK(consumer.Controller == g_pendingRecord && g_pendingRecord->PinStates != NULL);

    // Success path: the restore runs, the count is back to zero, and the pin
    // kind goes.
    g_pendingJobs = 0;
    g_duringRestore = __JobCheckRestoreCounted;
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(g_pendingJobs == 1 && g_driver.RestoreCalls == 2 && consumer.Controller == NULL);
    printf("pin restore of a disable counted on every path: passed\n");

    // The controller ends while the restore is out. Collect keeps the record
    // for the restore. Once the restore has returned, nothing uses the
    // record any more and the disable frees it.
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    g_pendingRecord = consumer.Controller;
    owner = DmDependencyFindOwner(&depUart);
    CHECK(owner != NULL);
    __LeavePendingState(owner, &depUart);
    g_pendingJobs = 0;
    g_duringRestore = __JobEndDuringRestore;
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    CHECK(g_pendingJobs == 1 && consumer.Controller == NULL && DmControllerNext(NULL) == NULL);
    g_pendingRecord = NULL;
    printf("a record with a pin restore in flight outlives its end: passed\n");

    // A device that kept the owner gets no token from an ended controller,
    // also for a state that another device holds and that needs no request.
    // The holder's release then restores nothing.
    __ResetDriver();
    CHECK(__Control(&consumer, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_PINS) == OS_EOK);
    owner = DmDependencyFindOwner(&depUart);
    CHECK(owner != NULL);
    CHECK(__TestAcquire(owner, &depUart, &held) == OS_EOK && g_driver.ApplyCalls == 2);
    DmDependencyLock();
    DmControllerEnd(&consumer);
    DmDependencyUnlock();
    CHECK(__TestAcquire(owner, &depUart, &other) == OS_ENOTCONNECTED && other == NULL);
    CHECK(__TestRelease(owner, held) == OS_EOK && g_driver.RestoreCalls == 0);
    DmDependencyLock();
    DmControllerCollect();
    DmDependencyUnlock();
    CHECK(consumer.Controller == NULL && DmControllerNext(NULL) == NULL);

    FdtTreeRelease(tree);
    free(blob);
    printf("an ended pin controller hands out no token: passed\n");
}

int
main(int argc, char** argv)
{
    CHECK(argc == 4);
    TestBundledDtbs(argv[1], argv[2]);
    TestSyntheticStates(argv[3]);
    TestOwnerLifecycle(argv[3]);
    TestPendingRestore(argv[3]);
    printf("pins controller tests: passed\n");
    return 0;
}
