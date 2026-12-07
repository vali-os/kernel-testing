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
 * Host test of deviced's pm owner (services/deviced/bus/platform/owners/pm.c),
 * run by pm_owner_test.py.
 *
 * The real owner, the real dependency registry (dependency/owners.c) and the
 * real plan decoder (firmware/bindings/dependencies.c) run against a bundled
 * Raspberry Pi tree with the vali-v3d overlay applied. The DDK register calls
 * are replaced by a model of the two register blocks the owner uses: the pm
 * block and the GPU's bus bridge ("rpivid_asb"). The model records every
 * access in order, ignores a write without the password, and lets each
 * bridge side answer a stop or run request late or never.
 *
 * Usage: pm_owner_test <dtb> pi4|pi5|cm5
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
#ifndef DEPENDENCIES_SOURCE
#define DEPENDENCIES_SOURCE "../services/deviced/firmware/bindings/dependencies.c"
#endif
#include DEPENDENCIES_SOURCE
#include "../services/deviced/dependency/owners.c"
#include "../services/deviced/core/io.c"
#ifndef PM_SOURCE
#define PM_SOURCE "../services/deviced/bus/platform/owners/pm.c"
#endif
#include PM_SOURCE

// The password and the bits the model checks. They are written out here
// on purpose, so a changed constant in pm.c fails the test.
#define MODEL_PASSWORD        0x5a000000U
#define MODEL_RESET_BIT       0x40U
#define MODEL_STOP_REQUEST    0x1U
#define MODEL_STOP_ACKNOWLEDGE 0x2U
#define MODEL_IDENTITY        0x62726467U
#define MODEL_SLAVE           0x08U
#define MODEL_MASTER          0x0cU
#define MODEL_IDENTITY_OFFSET 0x20U
#define MODEL_POLL_LIMIT      1000U

// Bits of the GRAFX register that the owner must leave as they are.
#define MODEL_GRAFX_OTHER     0x00001235U
// What the model returns in the top byte of a read. The owner must replace
// it with the password.
#define MODEL_READ_TOP        0xa5000000U

enum ModelBlock {
    ModelBlockPm,
    ModelBlockBridge
};

enum ModelSide {
    ModelSideSlave,
    ModelSideMaster,
    ModelSideCount
};

/**
 * @brief One recorded register access.
 */
struct ModelAccess {
    int             Write;
    enum ModelBlock Block;
    uint32_t        Offset;
    uint32_t        Value;
};

/**
 * @brief One side of the bus bridge. Request is the stop request bit the
 * owner last wrote, Acknowledge what bit 1 reads. After a write the side
 * answers after Delay reads. Stuck[0] keeps it from ever answering a run
 * request, Stuck[1] a stop request: bit 1 then keeps its old value. An
 * Inverted side always reports the opposite of its request, so it answers
 * neither a run nor a stop request.
 */
struct ModelSide_t {
    uint32_t Request;
    uint32_t Acknowledge;
    uint32_t Pending;
    uint32_t Delay;
    int      Stuck[2];
    int      Inverted;
};

static struct {
    uint64_t           PmBase;
    uint64_t           PmLength;
    uint64_t           BridgeBase;
    uint64_t           BridgeLength;
    uint32_t           Grafx;
    uint32_t           GrafxOffset;
    uint32_t           Identity;
    struct ModelSide_t Sides[ModelSideCount];
    struct ModelAccess Log[8192];
    uint32_t           Count;
    uint32_t           Created;
    uint32_t           Acquired;
    uint32_t           Released;
    uint32_t           Destroyed;
    uint32_t           Errors;
    uint32_t           NextId;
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
    // Only the two blocks of the board may be registered, each with its
    // exact length.
    assert((physical == g_model.PmBase && length == g_model.PmLength) ||
           (physical == g_model.BridgeBase && length == g_model.BridgeLength));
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

static enum ModelBlock
__Block(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    // The real DeviceIoRead and DeviceIoWrite assert the same.
    assert(length == 4 && io->Access.Memory.VirtualBase != 0);
    assert(offset + length <= io->Access.Memory.Length);
    if (io->Access.Memory.PhysicalBase == g_model.PmBase) {
        return ModelBlockPm;
    }
    assert(io->Access.Memory.PhysicalBase == g_model.BridgeBase);
    return ModelBlockBridge;
}

static void
__Record(
    _In_ int             write,
    _In_ enum ModelBlock block,
    _In_ uint32_t        offset,
    _In_ uint32_t        value)
{
    assert(g_model.Count < sizeof(g_model.Log) / sizeof(g_model.Log[0]));
    g_model.Log[g_model.Count++] = (struct ModelAccess) { write, block, offset, value };
}

static struct ModelSide_t*
__Side(
    _In_ uint32_t offset)
{
    if (offset == MODEL_SLAVE) {
        return &g_model.Sides[ModelSideSlave];
    }
    if (offset == MODEL_MASTER) {
        return &g_model.Sides[ModelSideMaster];
    }
    return NULL;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    enum ModelBlock     block = __Block(io, offset, length);
    struct ModelSide_t* side;
    uint32_t            value = 0;

    if (block == ModelBlockPm) {
        if (offset == g_model.GrafxOffset) {
            value = g_model.Grafx | MODEL_READ_TOP;
        }
    } else if (offset == MODEL_IDENTITY_OFFSET) {
        value = g_model.Identity;
    } else if ((side = __Side((uint32_t)offset)) != NULL) {
        // A side answers a request after its delay, unless it is stuck for
        // that direction.
        if (side->Inverted) {
            side->Acknowledge = side->Request ? 0 : 1;
        } else if (side->Pending != 0) {
            side->Pending--;
        } else if (!side->Stuck[side->Request]) {
            side->Acknowledge = side->Request;
        }
        value = MODEL_READ_TOP | side->Request | (side->Acknowledge ? MODEL_STOP_ACKNOWLEDGE : 0);
    }
    __Record(0, block, (uint32_t)offset, value);
    return value;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    enum ModelBlock     block = __Block(io, offset, length);
    struct ModelSide_t* side;

    __Record(1, block, (uint32_t)offset, (uint32_t)value);

    // Without the password the hardware ignores the write.
    if (((uint32_t)value & 0xff000000U) != MODEL_PASSWORD) {
        return OS_EOK;
    }

    if (block == ModelBlockPm) {
        if (offset == g_model.GrafxOffset) {
            g_model.Grafx = (uint32_t)value & 0x00ffffffU;
        }
        return OS_EOK;
    }

    side = __Side((uint32_t)offset);
    if (side != NULL) {
        side->Request = (uint32_t)value & MODEL_STOP_REQUEST;
        side->Pending = side->Delay;
    }
    return OS_EOK;
}

// Board facts the test checks the owner against.
struct Board {
    const char* Name;
    const char* PmNode;
    const char* V3DNode;
    uint64_t    PmBase;
    uint64_t    PmLength;
    uint64_t    BridgeBase;
    uint32_t    GrafxOffset;
    int         HasBridge;
};

static const struct Board g_boards[] = {
    { "pi4", "watchdog@7e100000", "v3d@7ec04000", 0xfe100000ULL, 0x114, 0xfec11000ULL, 0x10c, 1 },
    { "pi5", "watchdog@7d200000", "v3d@2000000", 0x107d200000ULL, 0x308, 0, 0x304, 0 },
    { "cm5", "watchdog@7d200000", "v3d@2000000", 0x107d200000ULL, 0x308, 0, 0x304, 0 }
};

static const struct Board* g_board;

struct __Search {
    const char* Name;
    uint32_t    Node;
    uint32_t    Matches;
};

static void
__FindNamed(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __Search* search = context;

    if (!strcmp(nodes[depth].Name, search->Name)) {
        search->Node = nodes[depth].NodeOffset;
        search->Matches++;
    }
}

static uint32_t
__Node(
    _In_ const char* name)
{
    struct __Search search = { .Name = name, .Node = UINT32_MAX };

    assert(FdtWalkResources(g_tree, __FindNamed, &search) == OS_EOK);
    assert(search.Matches >= 1);
    return search.Node;
}

// Puts the model back to what the firmware leaves: the GPU in reset and both
// bridge sides stopped.
static void
__ModelReset(void)
{
    g_model.Grafx = MODEL_GRAFX_OTHER;
    g_model.Identity = MODEL_IDENTITY;
    for (int i = 0; i < ModelSideCount; i++) {
        g_model.Sides[i] = (struct ModelSide_t) { .Request = 1, .Acknowledge = 1, .Delay = 3 };
    }
    g_model.Count = 0;
    g_model.Errors = 0;
}

static void
__LogClear(void)
{
    g_model.Count = 0;
    g_model.Errors = 0;
}

// Collects the writes of the log in order.
static uint32_t
__Writes(
    _Out_ struct ModelAccess* writes,
    _In_  uint32_t            capacity)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_model.Count; i++) {
        if (g_model.Log[i].Write) {
            assert(count < capacity);
            writes[count++] = g_model.Log[i];
        }
    }
    return count;
}

static void
__ExpectWrite(
    _In_ const struct ModelAccess* write,
    _In_ enum ModelBlock           block,
    _In_ uint32_t                  offset,
    _In_ uint32_t                  value)
{
    if (write->Block != block || write->Offset != offset || write->Value != value) {
        fprintf(stderr, "write: block %u offset 0x%x value 0x%x, expected block %u offset 0x%x value 0x%x\n",
                write->Block, write->Offset, write->Value, block, offset, value);
    }
    assert(write->Block == block && write->Offset == offset && write->Value == value);
}

// Position in the log of the write number index (counting from zero).
static uint32_t
__WritePosition(
    _In_ uint32_t index)
{
    for (uint32_t i = 0; i < g_model.Count; i++) {
        if (g_model.Log[i].Write && index-- == 0) {
            return i;
        }
    }
    assert(0);
    return 0;
}

// Counts the polls after the write at position from: the reads of the same
// register that follow it. When the next write goes to that register too,
// the last of those reads is the read that comes before that write, and it
// is not a poll.
static uint32_t
__PollsAfter(
    _In_ uint32_t from)
{
    const struct ModelAccess* write = &g_model.Log[from];
    uint32_t                  next = from + 1;

    while (next < g_model.Count && !g_model.Log[next].Write &&
           g_model.Log[next].Block == write->Block && g_model.Log[next].Offset == write->Offset) {
        next++;
    }
    if (next < g_model.Count && g_model.Log[next].Write &&
        g_model.Log[next].Block == write->Block && g_model.Log[next].Offset == write->Offset) {
        next--;
    }
    return next - from - 1;
}

// Checks that after the write at position from, its register was polled
// until bit 1 read acknowledge, and polled no further.
static void
__ExpectPolledUntil(
    _In_ uint32_t from,
    _In_ uint32_t offset,
    _In_ uint32_t acknowledge)
{
    uint32_t polls = __PollsAfter(from);
    uint32_t last = from + polls;

    assert(g_model.Log[from].Block == ModelBlockBridge && g_model.Log[from].Offset == offset);
    assert(polls >= 1);
    assert(((g_model.Log[last].Value & MODEL_STOP_ACKNOWLEDGE) != 0) == (acknowledge != 0));
    // Every earlier poll still read the old state.
    for (uint32_t i = from + 1; i < last; i++) {
        assert(((g_model.Log[i].Value & MODEL_STOP_ACKNOWLEDGE) != 0) != (acknowledge != 0));
    }
}

static uint32_t
__Grafx(
    _In_ int running)
{
    return MODEL_PASSWORD | MODEL_GRAFX_OTHER | (running ? MODEL_RESET_BIT : 0);
}

static uint32_t
__Bridge(
    _In_ int stop)
{
    // The owner writes back what it read, password in place of the top
    // byte, and bit 1 as it read it.
    return MODEL_PASSWORD | (stop ? MODEL_STOP_REQUEST : 0);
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

// The bridge write that takes a side from its present state to stop or run.
// The read before the write returns bit 1 as the side reports it.
static uint32_t
__BridgeWrite(
    _In_ int stop,
    _In_ int acknowledged)
{
    return __Bridge(stop) | (acknowledged ? MODEL_STOP_ACKNOWLEDGE : 0);
}

static void
__CheckPlan(
    _In_ uint32_t pmNode)
{
    struct FdtPlatformDependencies plan;
    const struct FdtResources*     clock;

    // The V3D node lists its power domain first, then its clock, then its
    // reset, whatever order the tree writes them in. pm.c relies on that.
    assert(FdtPlatformDependencies(g_tree, __Node(g_board->V3DNode), &plan) == OS_EOK);
    assert(plan.Count == 3);
    assert(plan.Entries[0].Kind == FdtPlatformPower && plan.Entries[0].NodeOffset == pmNode &&
           plan.Entries[0].ArgumentCount == 1 && plan.Entries[0].Arguments[0] == 1);
    assert(plan.Entries[1].Kind == FdtPlatformClock &&
           plan.Entries[1].ArgumentCount == 1 && plan.Entries[1].Arguments[0] == 5);
    clock = FdtTreeNode(g_tree, plan.Entries[1].NodeOffset);
    assert(clock != NULL && FdtCompatible(&clock->View, "raspberrypi,firmware-clocks"));
    assert(plan.Entries[2].Kind == FdtPlatformReset && plan.Entries[2].NodeOffset == pmNode &&
           plan.Entries[2].ArgumentCount == 1 && plan.Entries[2].Arguments[0] == 0);

    // The registry finds the pm owner for both pm entries, and none for the
    // clock, which this test registers no owner for.
    assert(DmDependencyFindOwner(&plan.Entries[0]) != NULL);
    assert(DmDependencyFindOwner(&plan.Entries[1]) == NULL);
    assert(DmDependencyFindOwner(&plan.Entries[2]) != NULL);
    printf("%s: V3D plan is power domain, clock, reset\n", g_board->Name);
}

static void
__CheckAccepts(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    struct FdtPlatformDependency dependency;

    dependency = __Dependency(FdtPlatformPower, pmNode, 1);
    assert(owner->Operations->Accepts(owner->Context, &dependency));
    dependency = __Dependency(FdtPlatformReset, pmNode, 0);
    assert(owner->Operations->Accepts(owner->Context, &dependency));

    // Every other domain and reset of the node has no owner.
    for (uint32_t selector = 0; selector < 8; selector++) {
        if (selector != 1) {
            dependency = __Dependency(FdtPlatformPower, pmNode, selector);
            assert(!owner->Operations->Accepts(owner->Context, &dependency));
            assert(DmDependencyFindOwner(&dependency) == NULL);
        }
        if (selector != 0) {
            dependency = __Dependency(FdtPlatformReset, pmNode, selector);
            assert(!owner->Operations->Accepts(owner->Context, &dependency));
        }
    }
    dependency = __Dependency(FdtPlatformClock, pmNode, 0);
    assert(!owner->Operations->Accepts(owner->Context, &dependency));
    dependency = __Dependency(FdtPlatformReset, pmNode, 0);
    dependency.ArgumentCount = 2;
    assert(!owner->Operations->Accepts(owner->Context, &dependency));
}

// Power on as the model sees it after a first acquire from the firmware's
// state. Checks every write in order and the polls between them.
static void
__ExpectPowerOn(void)
{
    struct ModelAccess writes[8];
    uint32_t           count = __Writes(writes, 8);

    if (!g_board->HasBridge) {
        assert(count == 1);
        __ExpectWrite(&writes[0], ModelBlockPm, g_board->GrafxOffset, __Grafx(1));
        return;
    }

    // The identity is read before anything is written.
    assert(!g_model.Log[0].Write && g_model.Log[0].Block == ModelBlockBridge &&
           g_model.Log[0].Offset == MODEL_IDENTITY_OFFSET);
    assert(count == 3);
    __ExpectWrite(&writes[0], ModelBlockPm, g_board->GrafxOffset, __Grafx(1));
    __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(0, 1));
    __ExpectWrite(&writes[2], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 1));
    __ExpectPolledUntil(__WritePosition(1), MODEL_MASTER, 0);
    __ExpectPolledUntil(__WritePosition(2), MODEL_SLAVE, 0);
}

static void
__ExpectPowerOff(void)
{
    struct ModelAccess writes[8];
    uint32_t           count = __Writes(writes, 8);

    if (!g_board->HasBridge) {
        assert(count == 1);
        __ExpectWrite(&writes[0], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
        return;
    }

    assert(count == 3);
    __ExpectWrite(&writes[0], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(1, 0));
    __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 0));
    __ExpectWrite(&writes[2], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
    __ExpectPolledUntil(__WritePosition(0), MODEL_SLAVE, 1);
    __ExpectPolledUntil(__WritePosition(1), MODEL_MASTER, 1);
}

static void
__ExpectRunning(
    _In_ int running)
{
    assert(((g_model.Grafx & MODEL_RESET_BIT) != 0) == (running != 0));
    assert((g_model.Grafx & ~MODEL_RESET_BIT) == MODEL_GRAFX_OTHER);
    if (g_board->HasBridge) {
        for (int i = 0; i < ModelSideCount; i++) {
            assert(g_model.Sides[i].Request == (running ? 0U : 1U));
            assert(g_model.Sides[i].Acknowledge == (running ? 0U : 1U));
        }
    }
}

// Acquires the reset like DevicePrepare does, counting the user.
static oserr_t
__AcquireReset(
    _In_  struct DmDependencyOwner* owner,
    _In_  uint32_t                  pmNode,
    _Out_ void**                    token)
{
    struct FdtPlatformDependency dependency = __Dependency(FdtPlatformReset, pmNode, 0);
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

static void
__CheckDomain(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    struct FdtPlatformDependency dependency = __Dependency(FdtPlatformPower, pmNode, 1);
    void*                        first = NULL;
    void*                        second = NULL;

    // Any number of devices may hold the domain, and it touches nothing.
    __LogClear();
    assert(owner->Operations->Acquire(owner->Context, &dependency, &first) == OS_EOK && first != NULL);
    assert(owner->Operations->Acquire(owner->Context, &dependency, &second) == OS_EOK && second != NULL);
    assert(owner->Operations->Release(owner->Context, first) == OS_EOK);
    assert(owner->Operations->Release(owner->Context, second) == OS_EOK);
    assert(g_model.Count == 0 && g_model.Created == 0);
    printf("%s: power domain 1 changes nothing\n", g_board->Name);
}

static void
__CheckPowerCycle(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    void* token = NULL;
    void* other = NULL;

    // First acquire: the registers are mapped, and the GPU powered on.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK && token != NULL);
    assert(g_model.Created == (g_board->HasBridge ? 2U : 1U) && g_model.Acquired == g_model.Created);
    __ExpectPowerOn();
    __ExpectRunning(1);
    assert(g_model.Errors == 0);

    // A second device gets nothing, and nothing is touched.
    __LogClear();
    assert(__AcquireReset(owner, pmNode, &other) == OS_EBUSY);
    assert(g_model.Count == 0 && g_model.Errors == 1);
    __ExpectRunning(1);
    printf("%s: a second device is refused the reset\n", g_board->Name);

    // Release powers the GPU off.
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    __ExpectPowerOff();
    __ExpectRunning(0);
    assert(g_model.Errors == 0);

    // A token that was released, or that the owner never handed out, is
    // refused without touching the hardware.
    __LogClear();
    assert(owner->Operations->Release(owner->Context, token) == OS_EINVALPARAMS);
    assert(owner->Operations->Release(owner->Context, &g_model) == OS_EINVALPARAMS);
    assert(g_model.Count == 0);

    // DeviceStop and DevicePrepare again: off and on, without mapping again.
    __LogClear();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __ExpectPowerOn();
    assert(g_model.Created == (g_board->HasBridge ? 2U : 1U));
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    __ExpectPowerOff();
    printf("%s: reset acquire powers on, release powers off, again without a new map\n", g_board->Name);
}

static void
__CheckIdentity(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    void* token = NULL;

    // QEMU's raspi4b reads zero in the bridge block.
    __ModelReset();
    g_model.Identity = 0;
    assert(__AcquireReset(owner, pmNode, &token) == OS_EDEVFAULT);
    assert(g_model.Count == 1 && !g_model.Log[0].Write && g_model.Log[0].Offset == MODEL_IDENTITY_OFFSET);
    assert(g_model.Errors == 1);
    __ExpectRunning(0);

    // The owner is not faulted by it. A bridge that answers works.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __ExpectPowerOn();
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    printf("%s: a wrong bridge identity fails the acquire with one log line and no write\n", g_board->Name);
}

// A side that never answers a run request during power on.
static void
__CheckPowerOnMissed(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode,
    _In_ enum ModelSide            side)
{
    struct ModelAccess writes[16];
    uint32_t           count;
    uint32_t           position;
    void*              token = NULL;

    __ModelReset();
    g_model.Sides[side].Stuck[0] = 1;
    assert(__AcquireReset(owner, pmNode, &token) == OS_ETIMEOUT);
    assert(owner->Users == 0);
    count = __Writes(writes, 16);
    __ExpectWrite(&writes[0], ModelBlockPm, g_board->GrafxOffset, __Grafx(1));
    __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(0, 1));
    if (side == ModelSideMaster) {
        // Master missed: master stopped again, then the reset bit cleared.
        assert(count == 4);
        position = __WritePosition(1);
        assert(__PollsAfter(position) == MODEL_POLL_LIMIT);
        __ExpectWrite(&writes[2], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 1));
        __ExpectWrite(&writes[3], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
        __ExpectPolledUntil(__WritePosition(2), MODEL_MASTER, 1);
    } else {
        // Slave missed: slave stopped again, master stopped, reset bit cleared.
        assert(count == 6);
        __ExpectWrite(&writes[2], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 1));
        position = __WritePosition(2);
        assert(__PollsAfter(position) == MODEL_POLL_LIMIT);
        __ExpectWrite(&writes[3], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(1, 1));
        __ExpectWrite(&writes[4], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 0));
        __ExpectWrite(&writes[5], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
        __ExpectPolledUntil(__WritePosition(3), MODEL_SLAVE, 1);
        __ExpectPolledUntil(__WritePosition(4), MODEL_MASTER, 1);
    }
    // Nothing is left half powered: reset bit clear, both sides stopped.
    __ExpectRunning(0);

    // The owner is not faulted, the next acquire works.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __ExpectPowerOn();
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    printf("%s: a missed %s answer at power on is undone in full\n", g_board->Name,
           side == ModelSideMaster ? "master" : "slave");
}

// A side that never answers a stop request during power off.
static void
__CheckPowerOffMissed(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode,
    _In_ enum ModelSide            side)
{
    struct ModelAccess writes[16];
    uint32_t           count;
    void*              token = NULL;

    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __LogClear();
    g_model.Sides[side].Stuck[1] = 1;
    assert(__Release(owner, token) == OS_ETIMEOUT);
    assert(owner->Users == 1);
    count = __Writes(writes, 16);
    __ExpectWrite(&writes[0], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(1, 0));
    if (side == ModelSideSlave) {
        // Slave missed: slave runs again.
        assert(count == 2);
        assert(__PollsAfter(__WritePosition(0)) == MODEL_POLL_LIMIT);
        __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 0));
        __ExpectPolledUntil(__WritePosition(1), MODEL_SLAVE, 0);
    } else {
        // Master missed: master runs again, then the slave.
        assert(count == 4);
        __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 0));
        assert(__PollsAfter(__WritePosition(1)) == MODEL_POLL_LIMIT);
        __ExpectWrite(&writes[2], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(0, 0));
        __ExpectWrite(&writes[3], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 1));
        __ExpectPolledUntil(__WritePosition(2), MODEL_MASTER, 0);
        __ExpectPolledUntil(__WritePosition(3), MODEL_SLAVE, 0);
    }
    // The GPU is left fully powered, and the token stays valid for a retry.
    __ExpectRunning(1);
    g_model.Sides[side].Stuck[1] = 0;
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    __ExpectPowerOff();
    __ExpectRunning(0);
    printf("%s: a missed %s answer at power off leaves the GPU on and the token valid\n", g_board->Name,
           side == ModelSideMaster ? "master" : "slave");
}

// The undo fails too: the GPU is faulted.
static void
__CheckFaulted(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    struct ModelAccess writes[16];
    uint32_t           count;
    void*              token = NULL;
    void*              other = NULL;

    // Power off: the slave answers neither stop nor run. The undo cannot
    // start it again, so the GPU is faulted, but the token stays valid.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __LogClear();
    g_model.Sides[ModelSideSlave].Inverted = 1;
    assert(__Release(owner, token) == OS_ETIMEOUT);
    assert(owner->Users == 1);
    count = __Writes(writes, 16);
    assert(count == 2);
    assert(__PollsAfter(__WritePosition(0)) == MODEL_POLL_LIMIT);
    assert(__PollsAfter(__WritePosition(1)) == MODEL_POLL_LIMIT);

    // The faulted GPU still has its holder, so a second device is refused.
    assert(__AcquireReset(owner, pmNode, &other) == OS_EBUSY);

    // The slave recovers and runs. A full power off clears the fault.
    g_model.Sides[ModelSideSlave] = (struct ModelSide_t) { .Delay = 3 };
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    __ExpectPowerOff();
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __ExpectPowerOn();
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    printf("%s: a failed undo at power off is cleared by a full power off\n", g_board->Name);

    // Power off: the master answers neither stop nor run. The undo still
    // starts the slave side again after the master failed.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    __LogClear();
    g_model.Sides[ModelSideMaster].Inverted = 1;
    assert(__Release(owner, token) == OS_ETIMEOUT);
    count = __Writes(writes, 16);
    assert(count == 4);
    __ExpectWrite(&writes[0], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(1, 0));
    assert(__PollsAfter(__WritePosition(1)) == MODEL_POLL_LIMIT);
    assert(__PollsAfter(__WritePosition(2)) == MODEL_POLL_LIMIT);
    __ExpectWrite(&writes[3], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 1));
    __ExpectPolledUntil(__WritePosition(3), MODEL_SLAVE, 0);
    assert((g_model.Grafx & MODEL_RESET_BIT) != 0);
    g_model.Sides[ModelSideMaster] = (struct ModelSide_t) { .Delay = 3 };
    __LogClear();
    assert(__Release(owner, token) == OS_EOK);
    __ExpectPowerOff();
    printf("%s: a failed undo step at power off does not stop the undo\n", g_board->Name);

    // Power on: the master answers neither run nor stop. Every undo step
    // still runs, the reset bit is cleared, and the GPU is faulted.
    __ModelReset();
    g_model.Sides[ModelSideMaster].Inverted = 1;
    assert(__AcquireReset(owner, pmNode, &token) == OS_ETIMEOUT);
    count = __Writes(writes, 16);
    assert(count == 4);
    __ExpectWrite(&writes[2], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 1));
    assert(__PollsAfter(__WritePosition(2)) == MODEL_POLL_LIMIT);
    __ExpectWrite(&writes[3], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
    assert((g_model.Grafx & MODEL_RESET_BIT) == 0);

    // A faulted GPU is never powered on again, and nothing is touched.
    __ModelReset();
    assert(__AcquireReset(owner, pmNode, &token) == OS_EDEVFAULT);
    assert(g_model.Count == 0 && g_model.Errors == 1);
    printf("%s: a failed undo at power on faults the GPU, later acquires are refused\n", g_board->Name);
}

// A device reset as deviced runs it (OSIOCTLREQUEST_DEVICE_RESET): release
// of reset 0 and acquire again by the same device, with the domain held.
static void
__ExpectReset(void)
{
    struct ModelAccess writes[8];
    uint32_t           count = __Writes(writes, 8);

    if (!g_board->HasBridge) {
        assert(count == 2);
        __ExpectWrite(&writes[0], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
        __ExpectWrite(&writes[1], ModelBlockPm, g_board->GrafxOffset, __Grafx(1));
        return;
    }

    // Slave and master stop, the GPU goes into reset, then out of it, and
    // master and slave run again. The identity is read before the bit is set.
    assert(count == 6);
    __ExpectWrite(&writes[0], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(1, 0));
    __ExpectWrite(&writes[1], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(1, 0));
    __ExpectWrite(&writes[2], ModelBlockPm, g_board->GrafxOffset, __Grafx(0));
    __ExpectWrite(&writes[3], ModelBlockPm, g_board->GrafxOffset, __Grafx(1));
    __ExpectWrite(&writes[4], ModelBlockBridge, MODEL_MASTER, __BridgeWrite(0, 1));
    __ExpectWrite(&writes[5], ModelBlockBridge, MODEL_SLAVE, __BridgeWrite(0, 1));
    __ExpectPolledUntil(__WritePosition(0), MODEL_SLAVE, 1);
    __ExpectPolledUntil(__WritePosition(1), MODEL_MASTER, 1);
    __ExpectPolledUntil(__WritePosition(4), MODEL_MASTER, 0);
    __ExpectPolledUntil(__WritePosition(5), MODEL_SLAVE, 0);
    for (uint32_t i = __WritePosition(2) + 1; i < __WritePosition(3); i++) {
        if (!g_model.Log[i].Write && g_model.Log[i].Block == ModelBlockBridge) {
            assert(g_model.Log[i].Offset == MODEL_IDENTITY_OFFSET);
            return;
        }
    }
    assert(0);
}

static void
__CheckReset(
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    struct FdtPlatformDependency domain = __Dependency(FdtPlatformPower, pmNode, 1);
    void*                        domainToken = NULL;
    void*                        token = NULL;
    void*                        other = NULL;

    // The device holds the domain and the reset, as after DevicePrepare.
    __ModelReset();
    assert(owner->Operations->Acquire(owner->Context, &domain, &domainToken) == OS_EOK);
    owner->Users++;
    assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);

    // Three resets in a row, each with the full sequence and no new map.
    for (int i = 0; i < 3; i++) {
        __LogClear();
        assert(__Release(owner, token) == OS_EOK);
        assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
        __ExpectReset();
        __ExpectRunning(1);
        assert(g_model.Errors == 0);
        assert(g_model.Created == (g_board->HasBridge ? 2U : 1U));
    }

    // After a reset the device still holds the reset alone.
    __LogClear();
    assert(__AcquireReset(owner, pmNode, &other) == OS_EBUSY);
    assert(g_model.Count == 0);
    printf("%s: a reset is release then acquire of reset 0, three times in a row\n", g_board->Name);

    if (g_board->HasBridge) {
        // The slave misses its stop answer during the release half. The GPU
        // stays on and the token stays valid, so the next reset works.
        __LogClear();
        g_model.Sides[ModelSideSlave].Stuck[1] = 1;
        assert(__Release(owner, token) == OS_ETIMEOUT);
        __ExpectRunning(1);
        g_model.Sides[ModelSideSlave].Stuck[1] = 0;
        __LogClear();
        assert(__Release(owner, token) == OS_EOK);
        assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
        __ExpectReset();

        // The master misses its run answer during the acquire half. The power
        // on is undone, the GPU is off, and deviced keeps the entry released.
        // The next reset only acquires, and it works once the master answers.
        __LogClear();
        assert(__Release(owner, token) == OS_EOK);
        g_model.Sides[ModelSideMaster].Stuck[0] = 1;
        assert(__AcquireReset(owner, pmNode, &token) == OS_ETIMEOUT);
        __ExpectRunning(0);
        g_model.Sides[ModelSideMaster] = (struct ModelSide_t) { .Request = 1, .Acknowledge = 1, .Delay = 3 };
        __LogClear();
        assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
        __ExpectPowerOn();
        __ExpectRunning(1);
        printf("%s: a missed bridge answer in either half of a reset can be retried\n", g_board->Name);
    }

    // The device stops: reset and domain are released.
    assert(__Release(owner, token) == OS_EOK);
    assert(owner->Operations->Release(owner->Context, domainToken) == OS_EOK);
    owner->Users--;
    __ExpectRunning(0);
}

static void
__CheckRemove(
    _In_ struct PlatformBus*       bus,
    _In_ struct DmDependencyOwner* owner,
    _In_ uint32_t                  pmNode)
{
    void* token = NULL;

    // A device that holds the reset keeps the owner in place.
    if (g_board->HasBridge) {
        // The owner of this board is faulted by now. Holding the domain is
        // enough to keep it.
        struct FdtPlatformDependency dependency = __Dependency(FdtPlatformPower, pmNode, 1);
        assert(owner->Operations->Acquire(owner->Context, &dependency, &token) == OS_EOK);
        owner->Users++;
    } else {
        __ModelReset();
        assert(__AcquireReset(owner, pmNode, &token) == OS_EOK);
    }
    assert(PlatformPowerManagersRemove(bus) == OS_EBUSY);
    assert(bus->PowerManagers != NULL && g_model.Released == 0);
    assert(__Release(owner, token) == OS_EOK);

    // Removal unmaps and destroys every range the owner mapped.
    assert(PlatformPowerManagersRemove(bus) == OS_EOK);
    assert(bus->PowerManagers == NULL);
    assert(g_model.Released == g_model.Acquired && g_model.Destroyed == g_model.Created);
    assert(DmDependencyUsers(pmNode) == 0);
    printf("%s: removal waits for users, then unmaps every range\n", g_board->Name);
}

int
main(int argc, char** argv)
{
    struct PlatformBus           bus = { 0 };
    struct DmDependencyOwner*    owner;
    struct FdtPlatformDependency dependency;
    FILE*                        file;
    long                         length;
    void*                        blob;
    uint32_t                     pmNode;

    assert(argc == 3);
    for (size_t i = 0; i < sizeof(g_boards) / sizeof(g_boards[0]); i++) {
        if (!strcmp(argv[2], g_boards[i].Name)) {
            g_board = &g_boards[i];
        }
    }
    assert(g_board != NULL);

    file = fopen(argv[1], "rb");
    assert(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    assert(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    assert(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    assert(FdtTreeCreate(blob, (size_t)length, &g_tree) == OS_EOK);

    g_model.PmBase = g_board->PmBase;
    g_model.PmLength = g_board->PmLength;
    // A board without a bridge must never register one: the model refuses
    // any range but the pm block there.
    g_model.BridgeBase = g_board->HasBridge ? g_board->BridgeBase : UINT64_MAX;
    g_model.BridgeLength = 0x24;
    g_model.GrafxOffset = g_board->GrafxOffset;
    __ModelReset();

    // Registration reads the tree only.
    DmDependencyInitialize();
    bus.Tree = g_tree;
    assert(PlatformPowerManagersRegister(&bus) == OS_EOK);
    assert(bus.PowerManagers != NULL && bus.PowerManagers->Next == NULL);
    assert(g_model.Count == 0 && g_model.Created == 0);
    pmNode = __Node(g_board->PmNode);
    dependency = __Dependency(FdtPlatformReset, pmNode, 0);
    owner = DmDependencyFindOwner(&dependency);
    assert(owner != NULL && owner->Node == pmNode);
    printf("%s: one owner registered for %s, nothing mapped\n", g_board->Name, g_board->PmNode);

    __CheckAccepts(owner, pmNode);
    __CheckPlan(pmNode);
    __CheckDomain(owner, pmNode);
    __CheckPowerCycle(owner, pmNode);
    __CheckReset(owner, pmNode);
    if (g_board->HasBridge) {
        __CheckIdentity(owner, pmNode);
        __CheckPowerOnMissed(owner, pmNode, ModelSideMaster);
        __CheckPowerOnMissed(owner, pmNode, ModelSideSlave);
        __CheckPowerOffMissed(owner, pmNode, ModelSideSlave);
        __CheckPowerOffMissed(owner, pmNode, ModelSideMaster);
        __CheckFaulted(owner, pmNode);
    }
    __CheckRemove(&bus, owner, pmNode);

    FdtTreeRelease(g_tree);
    free(blob);
    printf("%s: pm owner test passed\n", g_board->Name);
    return 0;
}
