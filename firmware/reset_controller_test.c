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
 * Host test of the reset and power domain controller kinds: the lookup of
 * their nodes (bindings/controllers.c), the reset owner and the power domain
 * owner of a controller (dependency/controller/reset-owner.c,
 * power-domain-owner.c and the counting they share in switch-owner.c, with
 * controller.c), and DeviceReset through the reset owner (DmConsumerReset in
 * dependency/consumer/prepare.c).
 *
 * The real owner list, controller code, clock owner and preparation code run
 * against a fake controller driver. The fake replaces the request layer
 * (calls.c) and keeps its rules: an ended controller gets no request, and a
 * request that finds the driver gone ends the controller.
 */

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
#include <firmware/tree/tree.h>
#include <os/usched/mutex.h>

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define FAKE_DRIVER_HANDLE 0x42U
#define FAKE_DEVICE_ID     100U
#define FAKE_PRINCIPAL     0x77U
#define CONSUMER_PRINCIPAL 0x78U

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

void
usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void
usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void
usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }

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

#include "../../services/deviced/firmware/tree/decode-log.c"
#include "../../services/deviced/firmware/tree/reader.c"
#include "../../services/deviced/firmware/tree/resources.c"
#include "../../services/deviced/firmware/tree/tree.c"
#include "../../services/deviced/firmware/bindings/gpio.c"
#include "../../services/deviced/firmware/bindings/pins.c"
#include "../../services/deviced/firmware/bindings/controllers.c"
#include "../../services/deviced/dependency/owners.c"
#include "../../services/deviced/dependency/consumer/prepare.c"
#include "../../services/deviced/dependency/controller/controller.c"
#include "../../services/deviced/dependency/controller/clock-owner.c"
#include "../../services/deviced/dependency/controller/pins-owner.c"
#include "../../services/deviced/dependency/controller/switch-owner.c"
#include "../../services/deviced/dependency/controller/reset-owner.c"
#include "../../services/deviced/dependency/controller/power-domain-owner.c"

void DmWaitingInitialize(void) {}

// The plan of every consumer here is set by the test, and nothing in it is
// a supply that a driver runs itself.
oserr_t
DmConsumerPlanRequire(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->PlanStatus;
}

void
DmConsumerSupplyChoicesFor(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal)
{
    (void)principal;
    consumer->SupplyManaged = 0;
}

struct DmController*
DmGpioFindController(uint32_t gpioNode) { (void)gpioNode; return NULL; }
struct DmController*
DmFirmwareFindController(void) { return NULL; }

/******************************************************************************
 * The fake controller driver.
 *****************************************************************************/

// What the fake does with the next request of one kind (reset or clock).
enum __FakeAnswer {
    // The driver does what it is asked and answers OS_EOK.
    FakeAnswerOk = 0,
    // The driver answers with Status and changes nothing.
    FakeAnswerFails,
    // The request finds the driver gone (OS_ECONNABORTED). The controller
    // ends, as calls.c ends it.
    FakeAnswerGone
};

#define FAKE_LOG_SIZE 32

// The fake driver. Log holds the requests that reached the driver since the
// last __Expect, such as "D3" (deassert line 3), "A3" (assert line 3), "C7"
// (clock 7 started), "S7" (clock 7 stopped), "P1" (power domain 1 switched
// on), "O1" (power domain 1 switched off). Reading whether a clock runs is
// not logged. Answer and Status apply to the next request of their kind
// only.
static struct {
    char              Log[FAKE_LOG_SIZE][8];
    uint32_t          Count;
    enum __FakeAnswer ResetAnswer;
    oserr_t           ResetStatus;
    enum __FakeAnswer ClockAnswer;
    oserr_t           ClockStatus;
    enum __FakeAnswer PowerAnswer;
    oserr_t           PowerStatus;
    int               Running[32];
} g_driver;

static void
__DriverLog(char kind, uint32_t number)
{
    CHECK(g_driver.Count < FAKE_LOG_SIZE);
    snprintf(g_driver.Log[g_driver.Count], sizeof(g_driver.Log[0]), "%c%u", kind, number);
    g_driver.Count++;
}

// Compares the requests since the last call with a space separated list such
// as "A3 D3", then clears them.
static void
__Expect(const char* expected)
{
    char     actual[FAKE_LOG_SIZE * 8 + 1] = { 0 };
    uint32_t offset = 0;

    for (uint32_t i = 0; i < g_driver.Count; i++) {
        offset += (uint32_t)snprintf(actual + offset, sizeof(actual) - offset, "%s%s",
                                     i ? " " : "", g_driver.Log[i]);
    }
    if (strcmp(actual, expected)) {
        printf("driver requests \"%s\", expected \"%s\"\n", actual, expected);
    }
    CHECK(!strcmp(actual, expected));
    g_driver.Count = 0;
}

// The rules of calls.c, then the answer of the fake for one request.
static oserr_t
__DriverAnswer(
    _In_    struct DmController* controller,
    _InOut_ enum __FakeAnswer*   answer,
    _In_    oserr_t              status)
{
    enum __FakeAnswer next = *answer;

    if (controller->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    CHECK(controller->Target.DriverHandle == FAKE_DRIVER_HANDLE);
    CHECK(controller->Target.DeviceId == FAKE_DEVICE_ID);

    *answer = FakeAnswerOk;
    if (next == FakeAnswerGone) {
        return DmControllerEndIfDriverLost(controller, OS_ECONNABORTED);
    }
    if (next == FakeAnswerFails) {
        return status;
    }
    return OS_EOK;
}

oserr_t
DmControllerResetAssert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    oserr_t status = __DriverAnswer(controller, &g_driver.ResetAnswer, g_driver.ResetStatus);

    if (status == OS_EOK) {
        __DriverLog('A', line);
    }
    return status;
}

oserr_t
DmControllerResetDeassert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    oserr_t status = __DriverAnswer(controller, &g_driver.ResetAnswer, g_driver.ResetStatus);

    if (status == OS_EOK) {
        __DriverLog('D', line);
    }
    return status;
}

oserr_t
DmControllerPowerDomainSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  enabled)
{
    oserr_t status = __DriverAnswer(controller, &g_driver.PowerAnswer, g_driver.PowerStatus);

    if (status == OS_EOK) {
        __DriverLog(enabled ? 'P' : 'O', domain);
    }
    return status;
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    oserr_t status = __DriverAnswer(controller, &g_driver.ClockAnswer, g_driver.ClockStatus);

    CHECK(clock < 32);
    if (status == OS_EOK) {
        *enabled = g_driver.Running[clock];
    }
    return status;
}

oserr_t
DmControllerClockSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock,
    _In_ int                  enabled)
{
    oserr_t status = __DriverAnswer(controller, &g_driver.ClockAnswer, g_driver.ClockStatus);

    CHECK(clock < 32);
    if (status == OS_EOK) {
        g_driver.Running[clock] = enabled;
        __DriverLog(enabled ? 'C' : 'S', clock);
    }
    return status;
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
DmControllerPinsApply(struct DmController* c, const char* pin, const char* function, uint32_t bias)
{
    (void)c; (void)pin; (void)function; (void)bias; CHECK(0); return OS_ENOTSUPPORTED;
}
oserr_t
DmControllerPinsRestore(struct DmController* c, const char* pin)
{
    (void)c; (void)pin; CHECK(0); return OS_ENOTSUPPORTED;
}

static void
__ResetDriver(void)
{
    memset(&g_driver, 0, sizeof(g_driver));
}

/******************************************************************************
 * Helpers.
 *****************************************************************************/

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

struct __FindByName {
    const char* Name;
    uint32_t    Offset;
};

static void
__FindByNameVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __FindByName* search = context;

    if (search->Offset == UINT32_MAX && strcmp(nodes[depth].View.Name, search->Name) == 0) {
        search->Offset = nodes[depth].NodeOffset;
    }
}

static uint32_t
__FindNode(
    _In_ const struct FdtTree* tree,
    _In_ const char*           name)
{
    struct __FindByName search = { .Name = name, .Offset = UINT32_MAX };

    CHECK(FdtWalkResources(tree, __FindByNameVisit, &search) == OS_EOK);
    CHECK(search.Offset != UINT32_MAX);
    return search.Offset;
}

static oserr_t
__CheckIdle(void* context, enum DeviceStage stage)
{
    (void)context;
    (void)stage;
    return OS_EOK;
}

static const struct DmConsumerStageChecks g_checks = {
    .CheckIdle = __CheckIdle
};

static struct FdtTree* g_tree;

// Sets up the consumer record of one node, without a plan.
static void
__Consumer(
    _Out_ struct DmDependencyConsumer* consumer,
    _In_  const char*                  name)
{
    memset(consumer, 0, sizeof(*consumer));
    consumer->Tree = g_tree;
    consumer->Node = __FindNode(g_tree, name);
    consumer->Name = name;
    consumer->PlanStatus = OS_EOK;
}

// Prepares the controller's device and enables kinds on it, as a controller
// driver does.
static oserr_t
__Enable(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uint32_t                     kinds)
{
    struct DeviceControllerRequest request = { .Kinds = kinds };

    if (consumer->Preparation == NULL) {
        CHECK(DmConsumerSetStage(consumer, FAKE_PRINCIPAL, DevicePrepare, &g_checks) == OS_EOK);
    }
    return DmControllerControl(consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                               &request, sizeof(request));
}

static oserr_t
__Disable(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uint32_t                     kinds)
{
    struct DeviceControllerRequest request = { .Kinds = kinds };

    return DmControllerControl(consumer, FAKE_DEVICE_ID, FAKE_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_DISABLE,
                               &request, sizeof(request));
}

// Stops the controller's device once its controller is gone.
static void
__StopController(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    DmControllerCollect();
    CHECK(consumer->Controller == NULL);
    CHECK(DmConsumerSetStage(consumer, FAKE_PRINCIPAL, DeviceStop, &g_checks) == OS_EOK);
}

static struct FdtPlatformDependency
__Dependency(
    _In_ enum FdtPlatformDependencyKind kind,
    _In_ uint32_t                       node,
    _In_ uint32_t                       selector)
{
    struct FdtPlatformDependency dependency;

    memset(&dependency, 0, sizeof(dependency));
    dependency.Kind = kind;
    dependency.NodeOffset = node;
    dependency.ArgumentCount = 1;
    dependency.Arguments[0] = selector;
    return dependency;
}

// Acquire and release through an owner, with the user count that
// consumer/prepare.c keeps for the owner. The owner is passed in, because an
// ended controller's owner is no longer found, and a prepared device keeps
// the owner it found.
static oserr_t
__AcquireFrom(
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
__ReleaseTo(
    _In_ struct DmDependencyOwner* owner,
    _In_ void*                     token)
{
    oserr_t status = owner->Operations->Release(owner->Context, token);

    if (status == OS_EOK) {
        owner->Users--;
    }
    return status;
}

static oserr_t
__Acquire(
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmDependencyOwner* owner = DmDependencyFindOwner(dependency);

    CHECK(owner != NULL);
    return __AcquireFrom(owner, dependency, token);
}

static oserr_t
__Release(
    _In_ const struct FdtPlatformDependency* dependency,
    _In_ void*                               token)
{
    struct DmDependencyOwner* owner = DmDependencyFindOwner(dependency);

    CHECK(owner != NULL);
    return __ReleaseTo(owner, token);
}

/******************************************************************************
 * Tests.
 *****************************************************************************/

// The reset node is found by the rule of the clock node without routes, and
// refused in the same cases.
static void
TestLookup(void)
{
    struct FdtControllerNodes nodes;
    uint32_t                  resets = __FindNode(g_tree, "resets@1000");
    uint32_t                  both = __FindNode(g_tree, "dvp@2000");

    CHECK(FdtFindControllerNodes(g_tree, resets, DEVICE_CONTROLLER_RESET, NULL, &nodes) == OS_EOK);
    CHECK(nodes.ResetNode == resets && nodes.ClockNode == FDT_CONTROLLER_NONE);
    CHECK(FdtFindControllerNodes(g_tree, both, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK, NULL,
                                 &nodes) == OS_EOK);
    CHECK(nodes.ResetNode == both && nodes.ClockNode == both);

    // No property: OS_ENOENT for both kinds.
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "plain@3000"), DEVICE_CONTROLLER_RESET, NULL,
                                 &nodes) == OS_ENOENT);
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "plain@3000"), DEVICE_CONTROLLER_CLOCK, NULL,
                                 &nodes) == OS_ENOENT);
    // Two cells: OS_ENOTSUPPORTED for both kinds.
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "wide@4000"), DEVICE_CONTROLLER_RESET, NULL,
                                 &nodes) == OS_ENOTSUPPORTED);
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "wide@4000"), DEVICE_CONTROLLER_CLOCK, NULL,
                                 &nodes) == OS_ENOTSUPPORTED);
    // The candidate child of a client node: the mailbox has no cells of its
    // own, and its client node has one child with each.
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "mailbox@5000"), DEVICE_CONTROLLER_RESET, NULL,
                                 &nodes) == OS_EOK);
    CHECK(nodes.ResetNode == __FindNode(g_tree, "child-resets"));
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "mailbox@5000"), DEVICE_CONTROLLER_CLOCK, NULL,
                                 &nodes) == OS_EOK);
    CHECK(nodes.ClockNode == __FindNode(g_tree, "child-clocks"));
    // Two candidate children with the property: OS_ENOTSUPPORTED for both
    // kinds.
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "mailbox@6000"), DEVICE_CONTROLLER_RESET, NULL,
                                 &nodes) == OS_ENOTSUPPORTED);
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "mailbox@6000"), DEVICE_CONTROLLER_CLOCK, NULL,
                                 &nodes) == OS_ENOTSUPPORTED);
    printf("reset node lookup: passed\n");
}

// Enabling the kind registers the owner for the node. The node of a
// controller without "#reset-cells", or with two cells, is refused as the
// clock kind refuses it.
static void
TestEnable(void)
{
    struct DmDependencyConsumer  controller;
    struct DmDependencyConsumer  plain;
    struct DmDependencyConsumer  wide;
    struct FdtPlatformDependency line;
    struct DmDependencyOwner*    owner;

    __ResetDriver();
    __Consumer(&controller, "resets@1000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(controller.Controller != NULL && controller.Controller->Resets.Node == controller.Node);
    line = __Dependency(FdtPlatformReset, controller.Node, 3);
    owner = DmDependencyFindOwner(&line);
    CHECK(owner != NULL && owner->Kind == FdtPlatformReset && owner->Context == &controller.Controller->Resets);
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET) == OS_EEXISTS);
    // A reset entry with two cells is not one this owner handles.
    line.ArgumentCount = 2;
    CHECK(DmDependencyFindOwner(&line) == NULL);
    __Expect("");

    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    line.ArgumentCount = 1;
    CHECK(DmDependencyFindOwner(&line) == NULL);
    __StopController(&controller);

    __Consumer(&plain, "plain@3000");
    CHECK(__Enable(&plain, DEVICE_CONTROLLER_RESET) == OS_ENOENT);
    CHECK(__Enable(&plain, DEVICE_CONTROLLER_CLOCK) == OS_ENOENT);
    CHECK(plain.Controller == NULL);
    __StopController(&plain);

    __Consumer(&wide, "wide@4000");
    CHECK(__Enable(&wide, DEVICE_CONTROLLER_RESET) == OS_ENOTSUPPORTED);
    CHECK(__Enable(&wide, DEVICE_CONTROLLER_CLOCK) == OS_ENOTSUPPORTED);
    CHECK(wide.Controller == NULL);
    __StopController(&wide);
    __Expect("");
    printf("reset kind enable and refusals: passed\n");
}

// The use counts of the lines, a failed deassert and a failed assert, and
// disable with and without users.
static void
TestUseCounts(void)
{
    struct DmDependencyConsumer  controller;
    struct FdtPlatformDependency line3;
    struct FdtPlatformDependency line4;
    void*                        first = NULL;
    void*                        second = NULL;
    void*                        other = NULL;
    void*                        unused = NULL;

    __ResetDriver();
    __Consumer(&controller, "resets@1000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    line3 = __Dependency(FdtPlatformReset, controller.Node, 3);
    line4 = __Dependency(FdtPlatformReset, controller.Node, 4);

    // First acquire sends one deassert, the second sends nothing.
    CHECK(__Acquire(&line3, &first) == OS_EOK);
    __Expect("D3");
    CHECK(__Acquire(&line3, &second) == OS_EOK && second == first);
    __Expect("");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 2);
    CHECK(DmControllerInUse(&controller));

    // Another line is counted apart.
    CHECK(__Acquire(&line4, &other) == OS_EOK && other != first);
    __Expect("D4");

    // Disable with users is refused and leaves the owner.
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EBUSY);
    CHECK(DmDependencyFindOwner(&line3) != NULL);

    // The first release sends nothing, the last one asserts.
    CHECK(__Release(&line3, first) == OS_EOK);
    __Expect("");
    CHECK(__Release(&line3, second) == OS_EOK);
    __Expect("A3");
    CHECK(__Release(&line4, other) == OS_EOK);
    __Expect("A4");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 0);
    CHECK(!DmControllerInUse(&controller));

    // A failed deassert hands out no token and leaves the count: the next
    // acquire is a first acquire again.
    g_driver.ResetAnswer = FakeAnswerFails;
    g_driver.ResetStatus = OS_EDEVFAULT;
    CHECK(__Acquire(&line3, &unused) == OS_EDEVFAULT && unused == NULL);
    __Expect("");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 0);
    // The driver's OS_ENOTSUPPORTED is a failed request.
    g_driver.ResetAnswer = FakeAnswerFails;
    g_driver.ResetStatus = OS_ENOTSUPPORTED;
    CHECK(__Acquire(&line3, &unused) == OS_EDEVFAULT && unused == NULL);
    CHECK(__Acquire(&line3, &first) == OS_EOK);
    __Expect("D3");

    // A failed assert keeps the token and the count, and the second release
    // asserts and succeeds.
    g_driver.ResetAnswer = FakeAnswerFails;
    g_driver.ResetStatus = OS_EDEVFAULT;
    CHECK(__Release(&line3, first) == OS_EDEVFAULT);
    __Expect("");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 1);
    CHECK(((struct DmControllerSwitch*)first)->Users == 1);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EBUSY);
    CHECK(__Release(&line3, first) == OS_EOK);
    __Expect("A3");

    // Disable without users removes the owner.
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(DmDependencyFindOwner(&line3) == NULL && controller.Controller == NULL);
    __StopController(&controller);
    printf("reset line use counts: passed\n");
}

/**
 * @brief The answers of one scenario of a driver that fails, so the reset
 * owner can be compared with the clock owner.
 */
struct __Outcome {
    oserr_t FirstAcquire;
    oserr_t NextAcquire;
    oserr_t FirstRelease;
    oserr_t NextRelease;
    int     EndedAfterAcquire;
    int     EndedAfterRelease;
};

// Runs one failure on one owner of the dvp node: once on the first acquire,
// once on the last release. answer is what the driver does then.
static struct __Outcome
__FailureOutcome(
    _In_ enum FdtPlatformDependencyKind kind,
    _In_ enum __FakeAnswer              answer,
    _In_ oserr_t                        status)
{
    struct DmDependencyConsumer  controller;
    struct FdtPlatformDependency dependency;
    struct DmDependencyOwner*    owner;
    struct __Outcome             outcome;
    enum __FakeAnswer*           slot;
    oserr_t*                     slotStatus;
    void*                        token = NULL;

    __ResetDriver();
    __Consumer(&controller, "dvp@2000");
    slot = kind == FdtPlatformReset ? &g_driver.ResetAnswer : &g_driver.ClockAnswer;
    slotStatus = kind == FdtPlatformReset ? &g_driver.ResetStatus : &g_driver.ClockStatus;
    dependency = __Dependency(kind, controller.Node, 1);

    // A failure on the first acquire.
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    owner = DmDependencyFindOwner(&dependency);
    CHECK(owner != NULL);
    *slot = answer;
    *slotStatus = status;
    outcome.FirstAcquire = __AcquireFrom(owner, &dependency, &token);
    outcome.EndedAfterAcquire = controller.Controller->State == DmControllerEnded;
    outcome.NextAcquire = __AcquireFrom(owner, &dependency, &token);
    if (outcome.NextAcquire == OS_EOK) {
        CHECK(__ReleaseTo(owner, token) == OS_EOK);
    }
    DmControllerEnd(&controller);
    CHECK(controller.Controller == NULL);

    // A failure on the last release. The token is released again when it
    // was kept.
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    owner = DmDependencyFindOwner(&dependency);
    CHECK(owner != NULL);
    CHECK(__AcquireFrom(owner, &dependency, &token) == OS_EOK);
    *slot = answer;
    *slotStatus = status;
    outcome.FirstRelease = __ReleaseTo(owner, token);
    outcome.EndedAfterRelease = controller.Controller->State == DmControllerEnded;
    outcome.NextRelease = OS_EOK;
    if (outcome.FirstRelease != OS_EOK) {
        outcome.NextRelease = __ReleaseTo(owner, token);
    }
    DmControllerEnd(&controller);
    CHECK(controller.Controller == NULL);
    __StopController(&controller);
    return outcome;
}

// A driver that does not answer, or has ended, gives the same answers from
// the reset owner as from the clock owner.
static void
TestDriverFailures(void)
{
    static const struct {
        enum __FakeAnswer Answer;
        oserr_t           Status;
    } failures[] = {
        { FakeAnswerFails, OS_ETIMEOUT },
        { FakeAnswerGone, OS_ECONNABORTED }
    };

    for (uint32_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        struct __Outcome reset = __FailureOutcome(FdtPlatformReset, failures[i].Answer, failures[i].Status);
        struct __Outcome clock = __FailureOutcome(FdtPlatformClock, failures[i].Answer, failures[i].Status);

        CHECK(reset.FirstAcquire == clock.FirstAcquire && reset.NextAcquire == clock.NextAcquire);
        CHECK(reset.FirstRelease == clock.FirstRelease && reset.NextRelease == clock.NextRelease);
        CHECK(reset.EndedAfterAcquire == clock.EndedAfterAcquire);
        CHECK(reset.EndedAfterRelease == clock.EndedAfterRelease);
        CHECK(reset.FirstAcquire == failures[i].Status);
    }

    // The values the two owners share. A request without an answer keeps
    // the controller and keeps a token for a retry. A gone driver ends the
    // controller, refuses the next acquire without a request, and lets the
    // last release finish.
    {
        struct __Outcome silent = __FailureOutcome(FdtPlatformReset, FakeAnswerFails, OS_ETIMEOUT);
        struct __Outcome gone = __FailureOutcome(FdtPlatformReset, FakeAnswerGone, OS_ECONNABORTED);

        CHECK(!silent.EndedAfterAcquire && silent.NextAcquire == OS_EOK);
        CHECK(silent.FirstRelease == OS_ETIMEOUT && silent.NextRelease == OS_EOK);
        CHECK(gone.EndedAfterAcquire && gone.NextAcquire == OS_ENOTCONNECTED);
        CHECK(gone.EndedAfterRelease && gone.FirstRelease == OS_EOK);
    }
    printf("reset owner driver failures match the clock owner: passed\n");
}

// The dvp case: a clock owner and a reset owner on one node both work. A
// disable of both kinds while a reset line is held changes nothing.
static void
TestClockAndReset(void)
{
    struct DmDependencyConsumer  controller;
    struct FdtPlatformDependency clock;
    struct FdtPlatformDependency reset;
    struct DmDependencyOwner*    clockOwner;
    struct DmDependencyOwner*    resetOwner;
    void*                        clockToken = NULL;
    void*                        secondClock = NULL;
    void*                        resetToken = NULL;

    __ResetDriver();
    __Consumer(&controller, "dvp@2000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    clock = __Dependency(FdtPlatformClock, controller.Node, 1);
    reset = __Dependency(FdtPlatformReset, controller.Node, 1);
    clockOwner = DmDependencyFindOwner(&clock);
    resetOwner = DmDependencyFindOwner(&reset);
    CHECK(clockOwner != NULL && resetOwner != NULL && clockOwner != resetOwner);
    CHECK(clockOwner->Kind == FdtPlatformClock && resetOwner->Kind == FdtPlatformReset);

    CHECK(__Acquire(&clock, &clockToken) == OS_EOK);
    CHECK(__Acquire(&reset, &resetToken) == OS_EOK);
    __Expect("C1 D1");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformClock) == 1);
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 1);

    // A clock held twice runs until both have released it, as a reset line
    // stays out of reset (the dvp gates). The second user sends nothing.
    CHECK(__Acquire(&clock, &secondClock) == OS_EOK && secondClock == clockToken);
    __Expect("");
    CHECK(__Release(&clock, secondClock) == OS_EOK);
    __Expect("");

    // The clock is free, the reset line is held: both kinds stay enabled.
    CHECK(__Release(&clock, clockToken) == OS_EOK);
    __Expect("S1");
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(DmDependencyFindOwner(&clock) == clockOwner && DmDependencyFindOwner(&reset) == resetOwner);
    CHECK(controller.Controller->ClockNodeCount == 1);

    // One kind can go while the other stays.
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(DmDependencyFindOwner(&clock) == NULL && DmDependencyFindOwner(&reset) == resetOwner);
    CHECK(__Release(&reset, resetToken) == OS_EOK);
    __Expect("A1");
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);

    // And the other way round: the reset kind goes, the clock kind stays.
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    CHECK(DmDependencyFindOwner(&reset) == NULL && DmDependencyFindOwner(&clock) != NULL);
    CHECK(controller.Controller->Resets.Node == FDT_CONTROLLER_NONE);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    __StopController(&controller);
    printf("clock owner and reset owner on one node: passed\n");
}

// An enable that fails part way takes back the owners it registered. Here
// the device works as the way to the firmware already, so its record stays,
// and an owner of another driver holds the reset kind of the node.
static oserr_t
__ForeignAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    (void)context; (void)dependency; (void)token;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__ForeignRelease(void* context, void* token)
{
    (void)context; (void)token;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

static void
TestEnableUndo(void)
{
    static const struct DmDependencyOperations foreign = {
        .Acquire = __ForeignAcquire,
        .Release = __ForeignRelease
    };
    struct DmDependencyConsumer  controller;
    struct FdtPlatformDependency clock;
    struct FdtPlatformDependency pins;

    __ResetDriver();
    __Consumer(&controller, "dvp@2000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(DmDependencyRegister(controller.Node, FdtPlatformReset, &foreign, NULL) == OS_EOK);

    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EEXISTS);
    clock = __Dependency(FdtPlatformClock, controller.Node, 1);
    CHECK(DmDependencyFindOwner(&clock) == NULL);
    CHECK(controller.Controller != NULL && controller.Controller->ClockNodeCount == 0);
    CHECK(controller.Controller->Resets.Node == FDT_CONTROLLER_NONE);
    CHECK(controller.Controller->Kinds == DEVICE_CONTROLLER_FIRMWARE);

    CHECK(DmDependencyUnregister(controller.Node, FdtPlatformReset) == OS_EOK);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __StopController(&controller);

    // The same with the pin kind: an enable of pins and reset whose reset
    // registration fails takes the pin owner back.
    __Consumer(&controller, "pinreset@9000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    CHECK(DmDependencyRegister(controller.Node, FdtPlatformReset, &foreign, NULL) == OS_EOK);
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_PINS) == OS_EEXISTS);
    pins = __Dependency(FdtPlatformPins, controller.Node, __FindNode(g_tree, "pinreset-state"));
    CHECK(DmDependencyFindOwner(&pins) == NULL);
    CHECK(controller.Controller != NULL && controller.Controller->PinsNode == FDT_CONTROLLER_NONE);
    CHECK(controller.Controller->Kinds == DEVICE_CONTROLLER_FIRMWARE);
    CHECK(DmDependencyUnregister(controller.Node, FdtPlatformReset) == OS_EOK);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __StopController(&controller);
    printf("failed enable takes back its owners: passed\n");
}

// The limit of one line's user count, and a controller that ended while a
// device still holds a reset line.
static void
TestEndedAndLimits(void)
{
    struct DmDependencyConsumer   controller;
    struct FdtPlatformDependency  reset;
    struct FdtPlatformDependency  clock;
    struct DmDependencyOwner*     owner;
    struct DmControllerSwitch*    line;
    void*                         token = NULL;
    void*                         unused = NULL;

    __ResetDriver();
    __Consumer(&controller, "dvp@2000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    reset = __Dependency(FdtPlatformReset, controller.Node, 2);
    clock = __Dependency(FdtPlatformClock, controller.Node, 1);

    // A line at the highest count refuses one more user and sends nothing.
    CHECK(__Acquire(&reset, &token) == OS_EOK);
    __Expect("D2");
    line = token;
    line->Users = UINT32_MAX;
    CHECK(__Acquire(&reset, &unused) == OS_EOVERFLOW && unused == NULL);
    __Expect("");
    CHECK(line->Users == UINT32_MAX);
    line->Users = 1;

    // The device goes away while the line is held. The ended controller is
    // no longer found as the owner of a reset entry. Its record is kept with
    // every registration, the clock node too, until the line is released.
    owner = DmDependencyFindOwner(&reset);
    CHECK(owner != NULL);
    DmControllerEnd(&controller);
    CHECK(controller.Controller != NULL && controller.Controller->State == DmControllerEnded);
    CHECK(DmDependencyFindOwner(&reset) == NULL);
    CHECK(controller.Controller->ClockNodeCount == 1 && __FindOwner(controller.Node, FdtPlatformClock) != NULL);
    CHECK(DmDependencyFindOwner(&clock) == NULL);
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET) == OS_EBUSY);
    CHECK(controller.Controller->ClockNodeCount == 1);

    // The release finishes without a request, and the record goes.
    CHECK(__ReleaseTo(owner, token) == OS_EOK);
    __Expect("");
    DmControllerCollect();
    CHECK(controller.Controller == NULL);
    __StopController(&controller);
    printf("ended controller and the user count limit: passed\n");
}

// The power domain kind: its node lookup, its owner and its counting, and a
// power domain owner next to a reset owner on one node (the pm case).
static void
TestPowerDomains(void)
{
    struct FdtControllerNodes    nodes;
    struct DmDependencyConsumer  controller;
    struct FdtPlatformDependency domain;
    struct FdtPlatformDependency reset;
    struct DmDependencyOwner*    owner;
    struct DmDependencyOwner*    resetOwner;
    void*                        first = NULL;
    void*                        second = NULL;
    void*                        resetToken = NULL;
    void*                        unused = NULL;

    // The node is found by "#power-domain-cells", and refused as a reset
    // node is refused.
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "domains@a000"), DEVICE_CONTROLLER_POWER_DOMAIN,
                                 NULL, &nodes) == OS_EOK);
    CHECK(nodes.PowerDomainNode == __FindNode(g_tree, "domains@a000") && nodes.ResetNode == FDT_CONTROLLER_NONE);
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "plain@3000"), DEVICE_CONTROLLER_POWER_DOMAIN,
                                 NULL, &nodes) == OS_ENOENT);
    CHECK(FdtFindControllerNodes(g_tree, __FindNode(g_tree, "wide@4000"), DEVICE_CONTROLLER_POWER_DOMAIN,
                                 NULL, &nodes) == OS_ENOTSUPPORTED);

    // Enabling registers an owner of the power domain kind. Its counting is
    // the reset owner's: the first user switches on, the last one off.
    __ResetDriver();
    __Consumer(&controller, "domains@a000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(controller.Controller->PowerDomains.Node == controller.Node);
    domain = __Dependency(FdtPlatformPower, controller.Node, 1);
    owner = DmDependencyFindOwner(&domain);
    CHECK(owner != NULL && owner->Kind == FdtPlatformPower && owner->Context == &controller.Controller->PowerDomains);
    reset = __Dependency(FdtPlatformReset, controller.Node, 1);
    CHECK(DmDependencyFindOwner(&reset) == NULL);

    CHECK(__Acquire(&domain, &first) == OS_EOK);
    __Expect("P1");
    CHECK(__Acquire(&domain, &second) == OS_EOK && second == first);
    __Expect("");
    CHECK(DmControllerInUse(&controller));
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EBUSY);
    CHECK(__Release(&domain, second) == OS_EOK);
    __Expect("");
    CHECK(__Release(&domain, first) == OS_EOK);
    __Expect("O1");
    CHECK(!DmControllerInUse(&controller));

    // A failed switch on hands out no token.
    g_driver.PowerAnswer = FakeAnswerFails;
    g_driver.PowerStatus = OS_ETIMEOUT;
    CHECK(__Acquire(&domain, &unused) == OS_ETIMEOUT && unused == NULL);
    __Expect("");
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(DmDependencyFindOwner(&domain) == NULL && controller.Controller == NULL);
    __StopController(&controller);

    // A power domain owner and a reset owner on one node both work. A
    // disable of both kinds while a reset line is held changes nothing, and
    // each kind can go alone.
    __Consumer(&controller, "pm@b000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET) == OS_EOK);
    domain = __Dependency(FdtPlatformPower, controller.Node, 1);
    reset = __Dependency(FdtPlatformReset, controller.Node, 0);
    owner = DmDependencyFindOwner(&domain);
    resetOwner = DmDependencyFindOwner(&reset);
    CHECK(owner != NULL && resetOwner != NULL && owner != resetOwner);
    CHECK(__Acquire(&domain, &first) == OS_EOK);
    CHECK(__Acquire(&reset, &resetToken) == OS_EOK);
    __Expect("P1 D0");
    CHECK(__Release(&domain, first) == OS_EOK);
    __Expect("O1");
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET) == OS_EBUSY);
    CHECK(DmDependencyFindOwner(&domain) == owner && DmDependencyFindOwner(&reset) == resetOwner);
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(DmDependencyFindOwner(&domain) == NULL && DmDependencyFindOwner(&reset) == resetOwner);
    CHECK(controller.Controller->PowerDomains.Node == FDT_CONTROLLER_NONE);

    // The power domain kind is enabled again, and the line is released. The
    // device goes away while the domain is held: the ended controller is no
    // longer found as the owner, and its record stays with every
    // registration, the reset node too, until the domain is released.
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EOK);
    CHECK(__Acquire(&domain, &first) == OS_EOK);
    __Expect("P1");
    CHECK(__Release(&reset, resetToken) == OS_EOK);
    __Expect("A0");
    // The domain is held, the line is free: a disable of both kinds changes
    // nothing.
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET) == OS_EBUSY);
    CHECK(DmDependencyFindOwner(&reset) == resetOwner);
    owner = DmDependencyFindOwner(&domain);
    DmControllerEnd(&controller);
    CHECK(controller.Controller != NULL && DmDependencyFindOwner(&domain) == NULL);
    CHECK(controller.Controller->Resets.Node == controller.Node);
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_POWER_DOMAIN) == OS_EBUSY);
    CHECK(__ReleaseTo(owner, first) == OS_EOK);
    __Expect("");
    DmControllerCollect();
    CHECK(controller.Controller == NULL);
    __StopController(&controller);
    printf("power domain kind and owner: passed\n");
}

// DeviceReset of a prepared device is the release and acquire of its reset
// entries. As the only user of its line it sends assert then deassert. With
// a second user of the line it sends nothing.
static void
TestDeviceReset(void)
{
    struct DmDependencyConsumer  controller;
    struct DmDependencyConsumer  device;
    struct DmDependencyConsumer  sibling;
    struct FdtPlatformDependency devicePlan[1];
    struct FdtPlatformDependency siblingPlan[1];

    __ResetDriver();
    __Consumer(&controller, "resets@1000");
    CHECK(__Enable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);

    __Consumer(&device, "device@7000");
    devicePlan[0] = __Dependency(FdtPlatformReset, controller.Node, 3);
    devicePlan[0].Consumer = device.Node;
    device.Plan = devicePlan;
    device.PlanCount = 1;

    __Consumer(&sibling, "sibling@8000");
    siblingPlan[0] = __Dependency(FdtPlatformReset, controller.Node, 3);
    siblingPlan[0].Consumer = sibling.Node;
    sibling.Plan = siblingPlan;
    sibling.PlanCount = 1;

    CHECK(DmConsumerSetStage(&device, CONSUMER_PRINCIPAL, DevicePrepare, &g_checks) == OS_EOK);
    __Expect("D3");
    CHECK(DmConsumerReset(&device, CONSUMER_PRINCIPAL) == OS_EOK);
    __Expect("A3 D3");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 1);

    CHECK(DmConsumerSetStage(&sibling, CONSUMER_PRINCIPAL, DevicePrepare, &g_checks) == OS_EOK);
    __Expect("");
    CHECK(DmConsumerReset(&device, CONSUMER_PRINCIPAL) == OS_EOK);
    __Expect("");
    CHECK(DmDependencyUsers(controller.Node, FdtPlatformReset) == 2);

    CHECK(DmConsumerSetStage(&sibling, CONSUMER_PRINCIPAL, DeviceStop, &g_checks) == OS_EOK);
    __Expect("");
    CHECK(DmConsumerSetStage(&device, CONSUMER_PRINCIPAL, DeviceStop, &g_checks) == OS_EOK);
    __Expect("A3");
    CHECK(__Disable(&controller, DEVICE_CONTROLLER_RESET) == OS_EOK);
    __StopController(&controller);
    printf("device reset through the reset owner: passed\n");
}

int
main(int argc, char** argv)
{
    uint8_t* blob = NULL;

    CHECK(argc == 2);
    g_tree = __LoadTree(argv[1], &blob);
    DmDependencyInitialize();
    TestLookup();
    TestEnable();
    TestUseCounts();
    TestDriverFailures();
    TestClockAndReset();
    TestEnableUndo();
    TestEndedAndLimits();
    TestPowerDomains();
    TestDeviceReset();
    CHECK(g_owners == NULL && g_controllers == NULL);
    FdtTreeRelease(g_tree);
    free(blob);
    printf("reset controller tests: passed\n");
    return 0;
}
