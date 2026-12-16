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
 * Host test of deviced's dvp owner (services/deviced/bus/platform/owners/dvp.c),
 * run by dvp_owner_test.py.
 *
 * The real owner, the real dependency registry (dependency/owners.c), the
 * real plan decoder (firmware/bindings/dependencies.c) and the real list of
 * managed nodes run against a bundled Raspberry Pi tree that the runner has
 * changed with fdtput. The DDK register calls are replaced by a model of the
 * dvp block: two registers, every access recorded in order, and a register
 * call that fails on request.
 *
 * Usage: dvp_owner_test <dtb> <case>
 * Cases:
 * - pi4-stock: the bundled Pi 4 tree, whose dvp node is disabled.
 * - pi4, cm5: dvp and HDMI nodes enabled.
 * - pi4-firmware-parent: as pi4, the dvp parent clock is a firmware clock.
 * - pi4-two-parents: as pi4, the dvp node names two parent clocks.
 * - cm5-stock: the bundled Compute Module 5 tree, whose dvp node is enabled
 *   and whose HDMI nodes are disabled.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../services/deviced/firmware/tree/decode-log.c"
#include "../services/deviced/firmware/tree/reader.c"
#include "../services/deviced/firmware/tree/tree.c"
#include "../services/deviced/firmware/tree/resources.c"
#include "../services/deviced/firmware/bindings/ethernet.c"
#include "../services/deviced/firmware/bindings/gpio.c"
#include "../services/deviced/firmware/bindings/dependencies.c"
#include "../services/deviced/dependency/owners.c"
#include "../services/deviced/core/io.c"
#ifndef MANAGED_NODES_SOURCE
#define MANAGED_NODES_SOURCE "../services/deviced/bus/platform/lifecycle/managed-nodes.c"
#endif
#include MANAGED_NODES_SOURCE
#ifndef DVP_SOURCE
#define DVP_SOURCE "../services/deviced/bus/platform/owners/dvp.c"
#endif
#include DVP_SOURCE

// The register offsets and bits the model checks. They are written out here
// on purpose, so a changed constant in dvp.c fails the test. Linux:
// DVP_HT_RPI_SW_INIT 0x04, DVP_HT_RPI_MISC_CONFIG 0x08, gate bits 3 and 4.
#define MODEL_RESETS        0x04U
#define MODEL_GATES         0x08U
#define MODEL_GATE0         (1U << 3)
#define MODEL_GATE1         (1U << 4)
#define MODEL_RESET_COUNT   6U
#define MODEL_CLOCK_COUNT   2U
#define MODEL_LENGTH        0x10U
#define MODEL_PARENT_RATE   108000000ULL

// Bits of the two registers that the owner must leave as they are. The
// model starts with every reset line held and both clocks stopped.
#define MODEL_RESETS_OTHER  0xa5000000U
#define MODEL_GATES_OTHER   0x5a000005U
#define MODEL_RESETS_HELD   0x3fU
#define MODEL_GATES_STOPPED (MODEL_GATE0 | MODEL_GATE1)

/**
 * @brief One recorded register access.
 */
struct ModelAccess {
    int      Write;
    uint32_t Offset;
    uint32_t Value;
};

/**
 * @brief The model of the dvp block. FailCreate, FailMap and FailWrite make
 * the next registration, map or write fail once with OS_EDEVFAULT.
 */
static struct {
    uint64_t           Base;
    uint32_t           Resets;
    uint32_t           Gates;
    struct ModelAccess Log[256];
    uint32_t           Count;
    uint32_t           Created;
    uint32_t           Acquired;
    uint32_t           Released;
    uint32_t           Destroyed;
    uint32_t           Errors;
    uint32_t           NextId;
    int                FailCreate;
    int                FailMap;
    int                FailWrite;
} g_model;

static struct FdtTree* g_tree;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_model.Errors++;
    }
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    (void)mutex;
    (void)type;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
}

oserr_t
DeviceIoCreateMemory(
    _In_ DeviceIo_t* io,
    _In_ uintptr_t   physical,
    _In_ size_t      length)
{
    // Only the dvp block may be registered, with the length the tree gives.
    assert(physical == g_model.Base && length == MODEL_LENGTH);
    if (g_model.FailCreate) {
        g_model.FailCreate = 0;
        return OS_EDEVFAULT;
    }
    memset(io, 0, sizeof(*io));
    io->Id = ++g_model.NextId;
    io->Type = DeviceIoMemoryBased;
    io->Access.Memory.PhysicalBase = physical;
    io->Access.Memory.Length = length;
    g_model.Created++;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* io)
{
    assert(io->Id != UUID_INVALID && io->Access.Memory.VirtualBase == 0);
    if (g_model.FailMap) {
        g_model.FailMap = 0;
        return OS_EDEVFAULT;
    }
    io->Access.Memory.VirtualBase = 0x1000;
    g_model.Acquired++;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* io)
{
    assert(io->Access.Memory.VirtualBase != 0);
    io->Access.Memory.VirtualBase = 0;
    g_model.Released++;
    return OS_EOK;
}

oserr_t
DeviceIoDestroy(
    _In_ DeviceIo_t* io)
{
    assert(io->Id != UUID_INVALID && io->Access.Memory.VirtualBase == 0);
    g_model.Destroyed++;
    return OS_EOK;
}

static uint32_t*
__Register(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    // The real DeviceIoRead and DeviceIoWrite assert the same.
    assert(length == 4 && io->Access.Memory.VirtualBase != 0);
    assert(offset + length <= io->Access.Memory.Length);
    assert(io->Access.Memory.PhysicalBase == g_model.Base);
    if (offset == MODEL_RESETS) {
        return &g_model.Resets;
    }
    assert(offset == MODEL_GATES);
    return &g_model.Gates;
}

static void
__Record(
    _In_ int      write,
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    assert(g_model.Count < sizeof(g_model.Log) / sizeof(g_model.Log[0]));
    g_model.Log[g_model.Count++] = (struct ModelAccess) { write, offset, value };
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint32_t* value = __Register(io, offset, length);

    __Record(0, (uint32_t)offset, *value);
    return *value;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    uint32_t* target = __Register(io, offset, length);

    __Record(1, (uint32_t)offset, (uint32_t)value);
    if (g_model.FailWrite) {
        g_model.FailWrite = 0;
        return OS_EDEVFAULT;
    }
    *target = (uint32_t)value;
    return OS_EOK;
}

/**
 * @brief How far a case runs.
 */
enum CaseScope {
    // The dvp node is disabled: no owner may be registered.
    CaseNoOwner,
    // The stock tree with an enabled dvp node and disabled HDMI nodes, as on
    // every Pi 5 boot: the owner is registered and removed, and nothing is
    // mapped, read or written.
    CaseRegisterOnly,
    // Every check of the owner.
    CaseFull
};

/**
 * @brief Facts of one case. DvpPath, Hdmi0Path and Hdmi1Path are the node
 * paths. The HDMI nodes name ResetOf[0] and ResetOf[1] as their reset and
 * clock 0 and 1 as their audio clock. Gates says whether the owner must
 * handle the clocks.
 */
struct Case {
    const char*    Name;
    const char*    DvpPath;
    const char*    Hdmi0Path;
    const char*    Hdmi1Path;
    uint64_t       Base;
    enum CaseScope Scope;
    int            Gates;
    uint32_t       ResetOf[2];
};

static const struct Case g_cases[] = {
    { "pi4-stock", "/soc/clock@7ef00000", "/soc/hdmi@7ef00700", "/soc/hdmi@7ef05700",
      0xfef00000ULL, CaseNoOwner, 1, { 0, 1 } },
    { "pi4", "/soc/clock@7ef00000", "/soc/hdmi@7ef00700", "/soc/hdmi@7ef05700",
      0xfef00000ULL, CaseFull, 1, { 0, 1 } },
    { "pi4-firmware-parent", "/soc/clock@7ef00000", "/soc/hdmi@7ef00700", "/soc/hdmi@7ef05700",
      0xfef00000ULL, CaseFull, 0, { 0, 1 } },
    { "pi4-two-parents", "/soc/clock@7ef00000", "/soc/hdmi@7ef00700", "/soc/hdmi@7ef05700",
      0xfef00000ULL, CaseFull, 0, { 0, 1 } },
    { "cm5-stock", "/soc@107c000000/clock@7c700000", "/soc@107c000000/hdmi@7c701400",
      "/soc@107c000000/hdmi@7c706400", 0x107c700000ULL, CaseRegisterOnly, 1, { 1, 2 } },
    { "cm5", "/soc@107c000000/clock@7c700000", "/soc@107c000000/hdmi@7c701400",
      "/soc@107c000000/hdmi@7c706400", 0x107c700000ULL, CaseFull, 1, { 1, 2 } }
};

static const struct Case* g_case;

static struct FdtResources
__Node(
    _In_ const char* path)
{
    const struct FdtResources* node = FdtTreeFindPath(g_tree, path, strlen(path));

    assert(node != NULL);
    return *node;
}

static void
__ModelReset(void)
{
    g_model.Resets = MODEL_RESETS_OTHER | MODEL_RESETS_HELD;
    g_model.Gates = MODEL_GATES_OTHER | MODEL_GATES_STOPPED;
    g_model.Count = 0;
    g_model.Errors = 0;
}

static void
__LogClear(void)
{
    g_model.Count = 0;
    g_model.Errors = 0;
}

static struct FdtPlatformDependency
__Dependency(
    _In_ enum FdtPlatformDependencyKind kind,
    _In_ uint32_t                       node,
    _In_ uint32_t                       selector)
{
    struct FdtPlatformDependency dependency = { 0 };

    dependency.Kind = kind;
    dependency.NodeOffset = node;
    dependency.ArgumentCount = 1;
    dependency.Arguments[0] = selector;
    return dependency;
}

// Acquires like DevicePrepare does, counting the user.
static oserr_t
__Acquire(
    _In_  struct DmDependencyOwner*      owner,
    _In_  enum FdtPlatformDependencyKind kind,
    _In_  uint32_t                       selector,
    _Out_ void**                         token)
{
    struct FdtPlatformDependency dependency = __Dependency(kind, owner->Node, selector);
    oserr_t                      status;

    status = owner->Operations->Acquire(owner->Context, &dependency, token);
    if (status == OS_EOK) {
        owner->Users++;
    }
    return status;
}

static oserr_t
__Release(
    _In_ struct DmDependencyOwner* owner,
    _In_ void*                     token)
{
    oserr_t status;

    status = owner->Operations->Release(owner->Context, token);
    if (status == OS_EOK) {
        owner->Users--;
    }
    return status;
}

// Checks that the log holds exactly one switch: a read of the register,
// then a write of what was read with only bit changed.
static void
__ExpectSwitch(
    _In_ uint32_t first,
    _In_ uint32_t offset,
    _In_ uint32_t bit,
    _In_ int      run)
{
    const struct ModelAccess* read = &g_model.Log[first];
    const struct ModelAccess* write = &g_model.Log[first + 1];
    uint32_t                  expected;

    assert(g_model.Count >= first + 2);
    assert(!read->Write && read->Offset == offset);
    expected = run ? (read->Value & ~bit) : (read->Value | bit);
    if (!write->Write || write->Offset != offset || write->Value != expected) {
        fprintf(stderr, "write %d offset 0x%x value 0x%x, expected offset 0x%x value 0x%x\n",
                write->Write, write->Offset, write->Value, offset, expected);
    }
    assert(write->Write && write->Offset == offset && write->Value == expected);
    // The switch must change the bit, or it switched nothing.
    assert(expected != read->Value);
}

static uint32_t
__GateBit(
    _In_ uint32_t clock)
{
    return clock == 0 ? MODEL_GATE0 : MODEL_GATE1;
}

static void
__ExpectUntouchedOtherBits(void)
{
    assert((g_model.Resets & ~MODEL_RESETS_HELD) == MODEL_RESETS_OTHER);
    assert((g_model.Gates & ~MODEL_GATES_STOPPED) == MODEL_GATES_OTHER);
}

static void
__CheckManaged(
    _In_ const struct FdtResources* dvp)
{
    // deviced keeps the node away from drivers, enabled or not.
    assert(PlatformNodeIsManaged(g_tree, dvp));
    printf("%s: the dvp node is kept from drivers\n", g_case->Name);
}

static void
__CheckAccepts(
    _In_ struct DmDependencyOwner* owner)
{
    struct FdtPlatformDependency dependency;
    void*                        token = NULL;

    for (uint32_t selector = 0; selector < 8; selector++) {
        dependency = __Dependency(FdtPlatformReset, owner->Node, selector);
        assert(owner->Operations->Accepts(owner->Context, &dependency) == (selector < MODEL_RESET_COUNT));
        dependency = __Dependency(FdtPlatformClock, owner->Node, selector);
        assert(owner->Operations->Accepts(owner->Context, &dependency) ==
               (g_case->Gates && selector < MODEL_CLOCK_COUNT));
        dependency = __Dependency(FdtPlatformPower, owner->Node, selector);
        assert(!owner->Operations->Accepts(owner->Context, &dependency));
    }

    // A reference with the wrong number of cells names nothing.
    dependency = __Dependency(FdtPlatformReset, owner->Node, 0);
    dependency.ArgumentCount = 2;
    assert(!owner->Operations->Accepts(owner->Context, &dependency));
    dependency = __Dependency(FdtPlatformReset, owner->Node, 0);
    dependency.ArgumentCount = 0;
    assert(!owner->Operations->Accepts(owner->Context, &dependency));

    // Acquire refuses a number the block does not have, with one log line,
    // and touches nothing. Nothing is even mapped.
    __LogClear();
    assert(__Acquire(owner, FdtPlatformReset, MODEL_RESET_COUNT, &token) == OS_ENOTSUPPORTED);
    assert(g_model.Errors == 1 && g_model.Count == 0);
    __LogClear();
    assert(__Acquire(owner, FdtPlatformClock, MODEL_CLOCK_COUNT, &token) == OS_ENOTSUPPORTED);
    assert(g_model.Errors == 1 && g_model.Count == 0);
    __LogClear();
    dependency = __Dependency(FdtPlatformReset, owner->Node, 0);
    dependency.ArgumentCount = 2;
    assert(owner->Operations->Acquire(owner->Context, &dependency, &token) == OS_ENOTSUPPORTED);
    assert(g_model.Errors == 1 && g_model.Count == 0);
    assert(g_model.Created == 0 && owner->Users == 0);
    printf("%s: resets 0 to 5%s are handled, others are refused with one log line\n",
           g_case->Name, g_case->Gates ? " and clocks 0 and 1" : "");
}

// A failed registration and a failed map touch nothing, hand out nothing,
// and the next acquire works.
static void
__CheckFailedMap(
    _In_ struct DmDependencyOwner* owner)
{
    void* token = NULL;

    __ModelReset();
    g_model.FailCreate = 1;
    assert(__Acquire(owner, FdtPlatformReset, 0, &token) == OS_EDEVFAULT);
    assert(g_model.Count == 0 && g_model.Created == 0 && owner->Users == 0);
    assert(g_model.Errors >= 1);

    __LogClear();
    g_model.FailMap = 1;
    assert(__Acquire(owner, FdtPlatformReset, 0, &token) == OS_EDEVFAULT);
    assert(g_model.Count == 0 && g_model.Created == 1 && g_model.Acquired == 0 && owner->Users == 0);
    assert(g_model.Errors >= 1);

    // A release of the line that was never handed out is refused.
    __LogClear();
    assert(__Release(owner, &((struct PlatformDvpBlock*)owner->Context)->Resets[0]) == OS_EINVALPARAMS);
    assert(g_model.Count == 0 && g_model.Errors == 1);

    // The registration is kept, so the next acquire only maps.
    __LogClear();
    assert(__Acquire(owner, FdtPlatformReset, 0, &token) == OS_EOK);
    assert(g_model.Created == 1 && g_model.Acquired == 1);
    assert(g_model.Count == 2);
    __ExpectSwitch(0, MODEL_RESETS, 1U << 0, 1);
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    assert(g_model.Count == 2);
    __ExpectSwitch(0, MODEL_RESETS, 1U << 0, 0);
    __ExpectUntouchedOtherBits();
    printf("%s: a failed registration or map touches nothing, the next acquire maps\n", g_case->Name);
}

// Every reset line and every gate: acquire lets it run, release stops it,
// one read and one write each, nothing else changes.
static void
__CheckEachSwitch(
    _In_ struct DmDependencyOwner* owner)
{
    void* token = NULL;

    for (uint32_t line = 0; line < MODEL_RESET_COUNT; line++) {
        __ModelReset();
        assert(__Acquire(owner, FdtPlatformReset, line, &token) == OS_EOK);
        assert(g_model.Count == 2 && g_model.Errors == 0);
        __ExpectSwitch(0, MODEL_RESETS, 1U << line, 1);
        // A clear bit lets the line run. The other lines stay in reset.
        assert((g_model.Resets & MODEL_RESETS_HELD) == (MODEL_RESETS_HELD & ~(1U << line)));
        __ExpectUntouchedOtherBits();

        __LogClear();
        assert(__Release(owner, token) == OS_EOK);
        assert(g_model.Count == 2 && g_model.Errors == 0);
        __ExpectSwitch(0, MODEL_RESETS, 1U << line, 0);
        assert((g_model.Resets & MODEL_RESETS_HELD) == MODEL_RESETS_HELD);
        __ExpectUntouchedOtherBits();
    }
    printf("%s: reset n clears bit n of 0x04 on acquire and sets it on release\n", g_case->Name);

    if (!g_case->Gates) {
        return;
    }

    for (uint32_t clock = 0; clock < MODEL_CLOCK_COUNT; clock++) {
        __ModelReset();
        assert(__Acquire(owner, FdtPlatformClock, clock, &token) == OS_EOK);
        assert(g_model.Count == 2 && g_model.Errors == 0);
        __ExpectSwitch(0, MODEL_GATES, __GateBit(clock), 1);
        assert((g_model.Gates & MODEL_GATES_STOPPED) == (MODEL_GATES_STOPPED & ~__GateBit(clock)));
        __ExpectUntouchedOtherBits();

        __LogClear();
        assert(__Release(owner, token) == OS_EOK);
        assert(g_model.Count == 2 && g_model.Errors == 0);
        __ExpectSwitch(0, MODEL_GATES, __GateBit(clock), 0);
        assert((g_model.Gates & MODEL_GATES_STOPPED) == MODEL_GATES_STOPPED);
        __ExpectUntouchedOtherBits();
    }
    assert(g_model.Created == 1 && g_model.Acquired == 1);
    printf("%s: clock 0 and 1 clear bit 3 and 4 of 0x08 on acquire and set them on release\n", g_case->Name);
}

// Two users of one line and one gate: only the first acquire and the last
// release touch the hardware.
static void
__CheckTwoUsers(
    _In_ struct DmDependencyOwner*      owner,
    _In_ enum FdtPlatformDependencyKind kind,
    _In_ uint32_t                       selector,
    _In_ uint32_t                       offset,
    _In_ uint32_t                       bit)
{
    void*    first = NULL;
    void*    second = NULL;
    uint32_t value;

    __ModelReset();
    assert(__Acquire(owner, kind, selector, &first) == OS_EOK);
    assert(g_model.Count == 2);
    __LogClear();
    assert(__Acquire(owner, kind, selector, &second) == OS_EOK);
    assert(g_model.Count == 0);

    // The first release leaves the line on for the second user.
    assert(__Release(owner, first) == OS_EOK);
    assert(g_model.Count == 0);
    value = offset == MODEL_RESETS ? g_model.Resets : g_model.Gates;
    assert((value & bit) == 0);

    // The last release switches it off.
    assert(__Release(owner, second) == OS_EOK);
    assert(g_model.Count == 2 && g_model.Errors == 0);
    __ExpectSwitch(0, offset, bit, 0);

    // One release more than acquires is refused and touches nothing.
    __LogClear();
    assert(__Release(owner, second) == OS_EINVALPARAMS);
    assert(g_model.Count == 0 && g_model.Errors == 1);
    assert(owner->Users == 0);
}

// A token that looks like a held line but that the owner never handed out
// is refused without a register access.
static void
__CheckForeignToken(
    _In_ struct DmDependencyOwner* owner)
{
    struct PlatformDvpSwitch foreign = {
        .Kind = PlatformDvpSwitchReset,
        .Number = 0,
        .Register = MODEL_RESETS,
        .Bit = 0,
        .Users = 1
    };

    __ModelReset();
    assert(__Release(owner, &foreign) == OS_EINVALPARAMS);
    assert(g_model.Count == 0 && g_model.Errors == 1 && foreign.Users == 1);
    printf("%s: a token the owner did not hand out is refused\n", g_case->Name);
}

static void
__CheckFailedWrite(
    _In_ struct DmDependencyOwner* owner)
{
    struct PlatformDvpBlock* block = owner->Context;
    void*                    token = NULL;

    // A failed first write hands out nothing. The line has no user, so a
    // release of it is refused.
    __ModelReset();
    g_model.FailWrite = 1;
    assert(__Acquire(owner, FdtPlatformReset, 2, &token) == OS_EDEVFAULT);
    assert(g_model.Errors == 1 && owner->Users == 0 && block->Resets[2].Users == 0);
    __LogClear();
    assert(__Release(owner, &block->Resets[2]) == OS_EINVALPARAMS);
    assert(g_model.Count == 0);

    // The next acquire works.
    __ModelReset();
    assert(__Acquire(owner, FdtPlatformReset, 2, &token) == OS_EOK);
    __ExpectSwitch(0, MODEL_RESETS, 1U << 2, 1);

    // A failed last release keeps the token, and the line stays counted.
    __LogClear();
    g_model.FailWrite = 1;
    assert(__Release(owner, token) == OS_EDEVFAULT);
    assert(g_model.Errors == 1 && owner->Users == 1 && block->Resets[2].Users == 1);

    // The retry switches it off.
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    assert(g_model.Count == 2);
    __ExpectSwitch(0, MODEL_RESETS, 1U << 2, 0);
    assert(owner->Users == 0 && block->Resets[2].Users == 0);
    printf("%s: a failed write hands out no token, or keeps the token for a retry\n", g_case->Name);
}

static void
__CheckClockRate(
    _In_ struct DmDependencyOwner* owner)
{
    void*    token = NULL;
    void*    reset = NULL;
    uint64_t rate = 0;

    __ModelReset();
    assert(__Acquire(owner, FdtPlatformClock, 1, &token) == OS_EOK);
    assert(__Acquire(owner, FdtPlatformReset, 1, &reset) == OS_EOK);
    __LogClear();
    assert(owner->Operations->ClockRate(owner->Context, token, &rate) == OS_EOK);
    assert(rate == MODEL_PARENT_RATE);

    // A reset is not a clock, and the rate is read from the tree only.
    assert(owner->Operations->ClockRate(owner->Context, reset, &rate) == OS_EINVALPARAMS);
    assert(owner->Operations->ClockRate(owner->Context, &g_model, &rate) == OS_EINVALPARAMS);
    assert(g_model.Count == 0);
    assert(__Release(owner, reset) == OS_EOK);
    assert(__Release(owner, token) == OS_EOK);
    printf("%s: a clock runs at the 108 MHz of its fixed parent\n", g_case->Name);
}

// The dependency plan of one HDMI node: its dvp clock comes before its dvp
// reset, both find the dvp owner, and preparing and stopping the node gives
// the gate and line writes in that order.
static void
__CheckHdmiPlan(
    _In_ struct DmDependencyOwner* owner,
    _In_ const char*               path,
    _In_ uint32_t                  number)
{
    struct FdtPlatformDependencies plan;
    struct FdtResources            hdmi = __Node(path);
    void*                          tokens[FDT_PLATFORM_MAX_DEPENDENCIES];
    uint32_t                       indices[FDT_PLATFORM_MAX_DEPENDENCIES];
    uint32_t                       count = 0;
    uint32_t                       clockIndex = UINT32_MAX;
    uint32_t                       resetIndex = UINT32_MAX;

    assert(FdtPlatformDependencies(g_tree, hdmi.NodeOffset, &plan) == OS_EOK);
    for (uint32_t i = 0; i < plan.Count; i++) {
        if (plan.Entries[i].NodeOffset != owner->Node) {
            continue;
        }

        // Every entry that names the dvp node finds its owner.
        assert(DmDependencyFindOwner(&plan.Entries[i]) == owner);
        assert(plan.Entries[i].ArgumentCount == 1);
        if (plan.Entries[i].Kind == FdtPlatformClock) {
            assert(clockIndex == UINT32_MAX && plan.Entries[i].Arguments[0] == number);
            clockIndex = i;
        } else {
            assert(plan.Entries[i].Kind == FdtPlatformReset && resetIndex == UINT32_MAX);
            assert(plan.Entries[i].Arguments[0] == g_case->ResetOf[number]);
            resetIndex = i;
        }
        indices[count++] = i;
    }
    assert(clockIndex != UINT32_MAX && resetIndex != UINT32_MAX && clockIndex < resetIndex);

    // DevicePrepare acquires the plan in order, DeviceStop releases it in
    // reverse order.
    __ModelReset();
    for (uint32_t i = 0; i < count; i++) {
        assert(owner->Operations->Acquire(owner->Context, &plan.Entries[indices[i]], &tokens[i]) == OS_EOK);
        owner->Users++;
    }
    assert(g_model.Count == 4 && g_model.Errors == 0);
    __ExpectSwitch(0, MODEL_GATES, __GateBit(number), 1);
    __ExpectSwitch(2, MODEL_RESETS, 1U << g_case->ResetOf[number], 1);

    __LogClear();
    for (uint32_t i = count; i > 0; i--) {
        assert(__Release(owner, tokens[i - 1]) == OS_EOK);
    }
    assert(g_model.Count == 4 && g_model.Errors == 0);
    __ExpectSwitch(0, MODEL_RESETS, 1U << g_case->ResetOf[number], 0);
    __ExpectSwitch(2, MODEL_GATES, __GateBit(number), 0);
    __ExpectUntouchedOtherBits();
    printf("%s: %s plan has dvp clock %u then dvp reset %u, both with the dvp owner\n",
           g_case->Name, hdmi.Name, number, g_case->ResetOf[number]);
}

// Without a usable parent the HDMI nodes keep waiting for their dvp clock,
// and their dvp reset still finds the owner.
static void
__CheckHdmiWaits(
    _In_ struct DmDependencyOwner* owner,
    _In_ const char*               path)
{
    struct FdtPlatformDependencies plan;
    struct FdtResources            hdmi = __Node(path);
    uint32_t                       waiting = 0;

    assert(FdtPlatformDependencies(g_tree, hdmi.NodeOffset, &plan) == OS_EOK);
    for (uint32_t i = 0; i < plan.Count; i++) {
        if (plan.Entries[i].NodeOffset != owner->Node) {
            continue;
        }
        if (plan.Entries[i].Kind == FdtPlatformClock) {
            assert(DmDependencyFindOwner(&plan.Entries[i]) == NULL);
            waiting++;
        } else {
            assert(DmDependencyFindOwner(&plan.Entries[i]) == owner);
        }
    }
    assert(waiting == 1);
    printf("%s: %s waits for its dvp clock\n", g_case->Name, hdmi.Name);
}

static void
__CheckRemove(
    _In_ struct PlatformBus*       bus,
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  dvpNode)
{
    void* token = NULL;

    // A device that holds a line keeps the owner in place.
    __ModelReset();
    assert(__Acquire(owner, FdtPlatformReset, 5, &token) == OS_EOK);
    assert(PlatformDvpBlocksRemove(bus) == OS_EBUSY);
    assert(bus->DvpBlocks != NULL && g_model.Released == 0);
    assert(__Release(owner, token) == OS_EOK);

    // Removal unmaps and destroys the range, and touches no register.
    __LogClear();
    assert(PlatformDvpBlocksRemove(bus) == OS_EOK);
    assert(bus->DvpBlocks == NULL && g_model.Count == 0);
    assert(g_model.Released == g_model.Acquired && g_model.Destroyed == g_model.Created);
    assert(DmDependencyUsers(dvpNode) == 0);
    printf("%s: removal waits for users, then unmaps the registers\n", g_case->Name);
}

int
main(int argc, char** argv)
{
    struct PlatformBus           bus = { 0 };
    struct DmDependencyOwner*    owner;
    struct FdtPlatformDependency dependency;
    struct FdtResources          dvp;
    FILE*                        file;
    long                         length;
    void*                        blob;

    assert(argc == 3);
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (!strcmp(argv[2], g_cases[i].Name)) {
            g_case = &g_cases[i];
        }
    }
    assert(g_case != NULL);

    file = fopen(argv[1], "rb");
    assert(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    assert(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    assert(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    assert(FdtTreeCreate(blob, (size_t)length, &g_tree) == OS_EOK);

    g_model.Base = g_case->Base;
    __ModelReset();

    // Registration reads the tree only: nothing is registered, mapped, read
    // or written.
    DmDependencyInitialize();
    bus.Tree = g_tree;
    assert(PlatformDvpBlocksRegister(&bus) == OS_EOK);
    assert(g_model.Count == 0 && g_model.Created == 0 && g_model.Acquired == 0);
    dvp = __Node(g_case->DvpPath);
    __CheckManaged(&dvp);

    dependency = __Dependency(FdtPlatformReset, dvp.NodeOffset, 0);
    owner = DmDependencyFindOwner(&dependency);
    if (g_case->Scope == CaseNoOwner) {
        assert(bus.DvpBlocks == NULL && owner == NULL);
        assert(PlatformDvpBlocksRemove(&bus) == OS_EOK);
        printf("%s: a disabled dvp node gets no owner\n", g_case->Name);
        FdtTreeRelease(g_tree);
        free(blob);
        printf("%s: dvp owner test passed\n", g_case->Name);
        return 0;
    }
    assert(bus.DvpBlocks != NULL && bus.DvpBlocks->Next == NULL);
    assert(owner != NULL && owner->Node == dvp.NodeOffset);
    printf("%s: one owner registered for %s, nothing mapped or read\n", g_case->Name, dvp.Name);

    if (g_case->Scope == CaseRegisterOnly) {
        assert(PlatformDvpBlocksRemove(&bus) == OS_EOK);
        assert(bus.DvpBlocks == NULL && g_model.Count == 0 && g_model.Created == 0);
        assert(DmDependencyFindOwner(&dependency) == NULL);
        printf("%s: the owner is removed without a register access\n", g_case->Name);
        FdtTreeRelease(g_tree);
        free(blob);
        printf("%s: dvp owner test passed\n", g_case->Name);
        return 0;
    }

    __CheckAccepts(owner);
    __CheckFailedMap(owner);
    __CheckEachSwitch(owner);
    __CheckTwoUsers(owner, FdtPlatformReset, 3, MODEL_RESETS, 1U << 3);
    printf("%s: a reset line held by two devices stays out of reset until both release it\n", g_case->Name);
    if (g_case->Gates) {
        __CheckTwoUsers(owner, FdtPlatformClock, 0, MODEL_GATES, MODEL_GATE0);
        printf("%s: a clock held by two devices runs until both release it\n", g_case->Name);
        __CheckClockRate(owner);
        __CheckHdmiPlan(owner, g_case->Hdmi0Path, 0);
        __CheckHdmiPlan(owner, g_case->Hdmi1Path, 1);
    } else {
        __CheckHdmiWaits(owner, g_case->Hdmi0Path);
        __CheckHdmiWaits(owner, g_case->Hdmi1Path);
    }
    __CheckFailedWrite(owner);
    __CheckForeignToken(owner);
    __CheckRemove(&bus, owner, dvp.NodeOffset);

    FdtTreeRelease(g_tree);
    free(blob);
    printf("%s: dvp owner test passed\n", g_case->Name);
    return 0;
}
