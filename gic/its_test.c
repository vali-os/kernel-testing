// Compile the production ITS code against the ITS register model
// (its_model.inc) and check the bring-up of each unit, the device table
// layouts, the command queue, every command's words and every failure the
// model can inject.

// The fake device pool of its_model.inc hands out host addresses as
// physical addresses. An identity limit above every user address makes
// Arm64RamKernelAddress return them unchanged.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arch/utils.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/cpu.h>
#include <arm64/gic-ids.h>
#include <arm64/gic-its.h>
#include <arm64/its.h>
#include <arm64/lpi.h>
#include <arm64/memory.h>
#include <arm64/platform.h>
#include "../../kernel/arch/aarch64/interrupts/gic/its/its-unit.h"

#include "its_model.inc"

// The pool allocations the LPI tables take before any ITS table.
#define LPI_TABLE_ALLOCATIONS 2U

// Pool allocations of one unit with a collection table: the device table
// (or its first level), the collection table and the command queue.
#define UNIT_ALLOCATIONS 3U

// The command queue of a ready unit starts after MAPC and SYNC.
#define QUEUE_OFFSET_AFTER_BRING_UP 64U

// Give the platform count units and bring them up through the platform hook,
// with LPIs on when lpisOn is set.
static void
__Boot(
    _In_ unsigned int count,
    _In_ int          lpisOn)
{
    g_arm64Platform.Gic.ItsCount = count;
    g_arm64Platform.Gic.ItsControllers = count ? g_descriptions : NULL;
    if (lpisOn) {
        __ModelLpisOn();
    }
    assert(Arm64BoardInterruptInitialize(0, 64) == OS_EOK);
    assert(g_lockDepth == 0);
}

static Arm64ItsUnit_t*
__Unit(
    _In_ unsigned int index)
{
    assert(index < g_itsUnitCount);
    return &g_itsUnits[index];
}

// Tell whether count bytes at a physical address are all zero.
static int
__IsZero(
    _In_ uint64_t physical,
    _In_ size_t   count)
{
    const uint8_t* bytes = (const uint8_t*)(uintptr_t)physical;
    size_t         i;

    for (i = 0; i < count; i++) {
        if (bytes[i]) {
            return 0;
        }
    }
    return 1;
}

// Send one command and the SYNC after it.
static oserr_t
__SendWithSync(
    _In_ Arm64ItsUnit_t*               unit,
    _In_ const struct Arm64ItsCommand* command)
{
    struct Arm64ItsCommand commands[2];
    oserr_t                status;

    commands[0] = *command;
    Arm64ItsCommandSync(&commands[1], unit->Target);
    status = Arm64ItsSendCommands(unit, commands, 2);
    assert(g_lockDepth == 0);
    return status;
}

static void
__TestQemuShape(void)
{
    Arm64ItsUnit_t* unit;
    Arm64ItsUnit_t* found = NULL;
    uint64_t        level1;
    uint64_t        collections;
    uint64_t        queue;
    unsigned int    enable;

    __ModelReset();
    __ModelSetProcessorNumber(3);
    __Boot(1, 1);
    unit = __Unit(0);
    assert(unit->State == Arm64ItsUnitReady);
    assert(Arm64ItsFindUnit(0, &found) == OS_EOK && found == unit);
    assert(unit->Registers == (uintptr_t)g_its[0].Frame);
    assert(unit->DeviceIdBits == 16 && unit->EventIdBits == 16 && unit->IttEntrySize == 12);
    assert(unit->CollectionCount == 0 && unit->Target == 3);

    // 2^16 DeviceIDs of 8 bytes are 512 KiB flat, so two levels: one 64 KiB
    // first level page of 8 entries, each covering 8192 DeviceIDs.
    assert(unit->DeviceTable.Layout == Arm64ItsDeviceTableTwoLevel);
    assert(unit->DeviceTable.PageSize == 0x10000 && unit->DeviceTable.EntrySize == 8);
    assert(unit->DeviceTable.TableSize == 0x10000 && unit->DeviceTable.DeviceIdsPerPage == 8192);
    assert(unit->DeviceTable.DeviceIdCount == 65536);

    // The pool requests: first level, collection table and queue, each 64
    // KiB aligned.
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS);
    assert(g_poolRequests[2].Length == 0x10000 && g_poolRequests[2].Alignment == 0x10000);
    assert(g_poolRequests[3].Length == 0x10000 && g_poolRequests[3].Alignment == 0x10000);
    assert(g_poolRequests[4].Length == 0x1000 && g_poolRequests[4].Alignment == 0x10000);
    level1 = g_poolRequests[2].Physical;
    collections = g_poolRequests[3].Physical;
    queue = g_poolRequests[4].Physical;
    assert(__IsZero(level1, 0x10000) && __IsZero(collections, 0x10000));

    // The exact register writes, in order: each table register is probed
    // for 64 KiB pages (and Indirect for the device table) with Valid clear,
    // then given its table. The queue follows, then Enabled after a barrier,
    // then MAPC and SYNC after another barrier.
    assert(g_records[0].Kind == ModelBaserWritten && g_records[0].Index == 0);
    assert(g_records[0].Value == (MODEL_INDIRECT | (2ULL << MODEL_PAGE_SIZE_SHIFT)));
    assert(g_records[1].Kind == ModelBaserWritten && g_records[1].Index == 0);
    assert(g_records[1].Value == (MODEL_VALID | MODEL_INDIRECT | MODEL_INNER_NC | (2ULL << MODEL_PAGE_SIZE_SHIFT) | level1));
    assert(g_records[2].Kind == ModelBaserWritten && g_records[2].Index == 1);
    assert(g_records[2].Value == (2ULL << MODEL_PAGE_SIZE_SHIFT));
    assert(g_records[3].Kind == ModelBaserWritten && g_records[3].Index == 1);
    assert(g_records[3].Value == (MODEL_VALID | MODEL_INNER_NC | (2ULL << MODEL_PAGE_SIZE_SHIFT) | collections));
    assert(g_records[4].Kind == ModelCbaserWritten && g_records[4].Value == (MODEL_VALID | MODEL_INNER_NC | queue));
    assert(g_records[5].Kind == ModelCwriterWritten && g_records[5].Value == 0);
    assert(g_records[6].Kind == ModelBarrier);
    assert(g_records[7].Kind == ModelControlWritten && g_records[7].Value == MODEL_CTLR_ENABLE);
    assert(g_records[8].Kind == ModelBarrier);
    assert(g_records[9].Kind == ModelCwriterWritten && g_records[9].Value == QUEUE_OFFSET_AFTER_BRING_UP);
    assert(g_records[10].Kind == ModelCommandRun && g_records[10].Index == MODEL_CMD_MAPC);
    assert(g_records[11].Kind == ModelCommandRun && g_records[11].Index == MODEL_CMD_SYNC);
    assert(g_recordCount == 12);

    // The registers hold what was written, with the read-only fields.
    assert(g_its[0].Baser[0] == (g_records[1].Value | (1ULL << MODEL_TYPE_SHIFT) | (7ULL << MODEL_ENTRY_SIZE_SHIFT)));
    assert(MODEL_CBASER_ADDRESS(g_its[0].Cbaser) % 0x10000 == 0);
    assert(g_its[0].Creadr == QUEUE_OFFSET_AFTER_BRING_UP && unit->CommandOffset == QUEUE_OFFSET_AFTER_BRING_UP);

    // Collection 0 is bound to processor 3.
    assert(g_its[0].CollectionValid[0] && g_its[0].CollectionTarget[0] == 3);
    assert(g_its[0].MapcCount == 1 && g_its[0].SyncCount == 1);

    // One line says the unit is ready, and nothing is logged as an error.
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG,
        "GICv3 ITS on: id=0 base=8080000 device-id-bits=16 event-id-bits=16 itt-entry-size=12 "
        "device-table=two-level entry-size=8 page-size=65536 device-ids=65536 collection-0=processor 3") == 1);
    assert(g_logCount == 1);

    // The uncached pool needs no cache maintenance. Enabled was written once.
    assert(g_cacheCallCount == 0);
    enable = __FindRecord(0, ModelControlWritten, 0);
    assert(__FindRecord(enable + 1, ModelControlWritten, 0) == g_recordCount);
}

// A processor number uses all 16 bits of GICR_TYPER.Processor_Number.
static void
__TestWideProcessorNumber(void)
{
    __ModelReset();
    __ModelSetProcessorNumber(0xabcd);
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady && __Unit(0)->Target == 0xabcd);
    assert(g_its[0].CollectionTarget[0] == 0xabcd);
}

// GITS_TYPER.PTA 1 names the redistributor by its physical address.
static void
__TestPhysicalTarget(void)
{
    __ModelReset();
    __ModelSetProcessorNumber(3);
    g_its[0].Type |= MODEL_TYPER_PTA;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
    assert(__Unit(0)->Target == (MODEL_RD_PHYSICAL >> 16));
    assert(g_its[0].CollectionTarget[0] == (MODEL_RD_PHYSICAL >> 16));
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "collection-0=redistributor 80a0000") == 1);
}

// Each page size the hardware can fix, for both tables.
static void
__TestPageSizes(void)
{
    static const struct {
        int          Field;
        unsigned int Size;
        uint64_t     Level1Size;
    } cases[] = {
        // 2^16 DeviceIDs over 512, 2048 and 8192 IDs per page: 128, 32 and
        // 8 first level entries, which fit in one page each.
        { 0, 0x1000,  0x1000 },
        { 1, 0x4000,  0x4000 },
        { 2, 0x10000, 0x10000 }
    };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Arm64ItsUnit_t* unit;

        __ModelReset();
        g_its[0].BaserSetup[0].FixedPageSize = cases[i].Field;
        g_its[0].BaserSetup[1].FixedPageSize = cases[i].Field;
        __ModelApplyBaserSetup(0);
        __Boot(1, 1);
        unit = __Unit(0);
        assert(unit->State == Arm64ItsUnitReady);
        assert(unit->DeviceTable.Layout == Arm64ItsDeviceTableTwoLevel);
        assert(unit->DeviceTable.PageSize == cases[i].Size);
        assert(unit->DeviceTable.DeviceIdsPerPage == cases[i].Size / 8);
        assert(unit->DeviceTable.TableSize == cases[i].Level1Size);
        assert(unit->DeviceTable.DeviceIdCount == 65536);
        assert(((g_its[0].Baser[0] >> MODEL_PAGE_SIZE_SHIFT) & 3) == (uint64_t)cases[i].Field);
        assert(((g_its[0].Baser[1] >> MODEL_PAGE_SIZE_SHIFT) & 3) == (uint64_t)cases[i].Field);
        assert((g_its[0].Baser[0] & 0xff) == 0 && (g_its[0].Baser[1] & 0xff) == 0);

        // Both tables are aligned to their page size, and the collection
        // table is one page.
        assert(g_poolRequests[2].Alignment == cases[i].Size && g_poolRequests[2].Length == cases[i].Level1Size);
        assert(g_poolRequests[3].Alignment == cases[i].Size && g_poolRequests[3].Length == cases[i].Size);
        assert(MODEL_BASER_ADDRESS(g_its[0].Baser[0]) % cases[i].Size == 0);
        assert(MODEL_BASER_ADDRESS(g_its[0].Baser[1]) % cases[i].Size == 0);
    }
}

// Check a device table layout that comes from deviceBits, the entry size and
// the page size field, with Indirect accepted or refused.
static void
__CheckLayout(
    _In_ unsigned int                   deviceBits,
    _In_ unsigned int                   entrySize,
    _In_ int                            pageField,
    _In_ int                            refuseIndirect,
    _In_ enum Arm64ItsDeviceTableLayout layout,
    _In_ size_t                         tableSize,
    _In_ uint64_t                       deviceIds)
{
    Arm64ItsUnit_t* unit;
    uint64_t        pageSize = 0x1000ULL << (2 * pageField);

    __ModelReset();
    g_its[0].Type = MODEL_TYPER(8, 16, deviceBits);
    g_its[0].BaserSetup[0].EntrySize = entrySize;
    g_its[0].BaserSetup[0].FixedPageSize = pageField;
    g_its[0].BaserSetup[0].RefuseIndirect = refuseIndirect;
    __ModelApplyBaserSetup(0);
    __Boot(1, 1);
    unit = __Unit(0);
    assert(unit->State == Arm64ItsUnitReady);
    assert(unit->DeviceTable.Layout == layout);
    assert(unit->DeviceTable.TableSize == tableSize);
    assert(unit->DeviceTable.DeviceIdCount == deviceIds);
    assert(g_poolRequests[2].Length == tableSize);
    assert(((g_its[0].Baser[0] & 0xff) + 1) * pageSize == tableSize);
    assert(!!(g_its[0].Baser[0] & MODEL_INDIRECT) == (layout == Arm64ItsDeviceTableTwoLevel));
    assert(__IsZero(g_poolRequests[2].Physical, tableSize));

    // The first DeviceID past the table is refused, the last one is not.
    assert(Arm64ItsCheckDeviceId(unit, (uint32_t)(deviceIds - 1)) == OS_EOK);
    if (deviceIds < (1ULL << 32)) {
        char text[96];

        snprintf(text, sizeof(text), "DeviceID %llu is past the device table, which covers %llu DeviceIDs",
            (unsigned long long)deviceIds, (unsigned long long)deviceIds);
        assert(Arm64ItsCheckDeviceId(unit, (uint32_t)deviceIds) == OS_ENOTSUPPORTED);
        assert(__LogCount(OSSYSLOGLEVEL_ERROR, text) == 1);
    }
}

static void
__TestDeviceTableLayouts(void)
{
    // Flat: 2^10 DeviceIDs of 8 bytes are 8 KiB, which round up to one 64
    // KiB page or two 4 KiB pages.
    __CheckLayout(10, 8, 2, 0, Arm64ItsDeviceTableFlat, 0x10000, 1024);
    __CheckLayout(10, 8, 0, 0, Arm64ItsDeviceTableFlat, 0x2000, 1024);

    // Flat at the limit: 2^14 DeviceIDs of 8 bytes are exactly 128 KiB.
    __CheckLayout(14, 8, 2, 0, Arm64ItsDeviceTableFlat, 0x20000, 16384);

    // One bit more needs two levels: 4 first level entries in one page.
    __CheckLayout(15, 8, 2, 0, Arm64ItsDeviceTableTwoLevel, 0x10000, 32768);

    // Indirect refused: the flat table is cut off at 128 KiB, which holds
    // 16384 8-byte entries or 10922 12-byte entries.
    __CheckLayout(16, 8, 2, 1, Arm64ItsDeviceTableFlat, 0x20000, 16384);
    __CheckLayout(16, 12, 0, 1, Arm64ItsDeviceTableFlat, 0x20000, 10922);

    // Two levels with entries that do not divide the page: 5461 12-byte
    // entries per 64 KiB page, 13 first level entries for 2^16 DeviceIDs.
    __CheckLayout(16, 12, 2, 0, Arm64ItsDeviceTableTwoLevel, 0x10000, 65536);

    // 32 DeviceID bits with 4 KiB pages need 2^23 first level entries. The
    // first level is cut off at 128 KiB, 16384 entries of 512 DeviceIDs.
    __CheckLayout(32, 8, 0, 0, Arm64ItsDeviceTableTwoLevel, 0x20000, 16384ULL * 512);
    assert(Arm64ItsPrepareDeviceEntry(__Unit(0), 16384U * 512 - 1) == OS_EOK);
    assert(*(uint64_t*)(uintptr_t)(g_poolRequests[2].Physical + 16383 * 8) & MODEL_LVL1_VALID);
}

// The words of every command, compared with values written out by hand.
static void
__TestCommandWords(void)
{
    struct Arm64ItsCommand command;

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandMapc(&command, 0x1234, 0x80a);
    assert(command.Words[0] == 0x09 && command.Words[1] == 0);
    assert(command.Words[2] == (0x8000000000000000ULL | 0x80a0000ULL | 0x1234));
    assert(command.Words[3] == 0);

    // RDbase has 36 bits, so a larger target does not reach bits 63:52.
    Arm64ItsCommandMapc(&command, 0, 0xfff123456789ULL);
    assert(command.Words[2] == 0x8001234567890000ULL);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandMapd(&command, 0xdeadbeef, 5, 0xfff0001234567800ULL);
    assert(command.Words[0] == 0xdeadbeef00000008ULL && command.Words[1] == 4);
    assert(command.Words[2] == 0x8000001234567800ULL && command.Words[3] == 0);
    Arm64ItsCommandMapd(&command, 1, 32, 0x10000);
    assert(command.Words[1] == 31);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandMapti(&command, 0x00010008, 0xcafebabe, 8200, 7);
    assert(command.Words[0] == 0x000100080000000aULL);
    assert(command.Words[1] == (0x0000200800000000ULL | 0xcafebabe));
    assert(command.Words[2] == 7 && command.Words[3] == 0);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandInv(&command, 0x12345678, 0x9abcdef0);
    assert(command.Words[0] == 0x123456780000000cULL && command.Words[1] == 0x9abcdef0);
    assert(command.Words[2] == 0 && command.Words[3] == 0);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandDiscard(&command, 0x12345678, 0x9abcdef0);
    assert(command.Words[0] == 0x123456780000000fULL && command.Words[1] == 0x9abcdef0);
    assert(command.Words[2] == 0 && command.Words[3] == 0);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandInt(&command, 0x12345678, 0x9abcdef0);
    assert(command.Words[0] == 0x1234567800000003ULL && command.Words[1] == 0x9abcdef0);
    assert(command.Words[2] == 0 && command.Words[3] == 0);

    memset(&command, 0xa5, sizeof(command));
    Arm64ItsCommandSync(&command, 0xabcd);
    assert(command.Words[0] == 0x05 && command.Words[1] == 0);
    assert(command.Words[2] == 0xabcd0000ULL && command.Words[3] == 0);
    Arm64ItsCommandSync(&command, 0xfff123456789ULL);
    assert(command.Words[2] == 0x0001234567890000ULL);
}

// Map a device and an event, raise it, and remove it again, as I2b will.
static void
__TestCommandsOnReadyUnit(void)
{
    struct Arm64ItsCommand commands[3];
    struct Arm64ItsCommand command;
    Arm64ItsUnit_t*        unit;
    uint64_t*              level1;
    uint64_t               page;

    __ModelReset();
    __Boot(1, 1);
    unit = __Unit(0);
    level1 = (uint64_t*)(uintptr_t)g_poolRequests[2].Physical;

    // DeviceID 8 lives in the first second level page, which does not exist
    // yet. Preparing it allocates one zeroed 64 KiB page and links it.
    assert(Arm64ItsPrepareDeviceEntry(unit, 8) == OS_EOK);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 1);
    assert(g_poolRequests[5].Length == 0x10000 && g_poolRequests[5].Alignment == 0x10000);
    page = g_poolRequests[5].Physical;
    assert(level1[0] == (page | MODEL_LVL1_VALID) && __IsZero(page, 0x10000));
    assert(level1[1] == 0);

    // The second use of the range allocates nothing.
    assert(Arm64ItsPrepareDeviceEntry(unit, 8191) == OS_EOK);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 1);

    Arm64ItsCommandMapd(&command, 8, 5, 0x12345600);
    assert(__SendWithSync(unit, &command) == OS_EOK);
    assert(g_its[0].DeviceCount == 1 && g_its[0].Devices[0].EventBits == 5);
    assert(g_its[0].Devices[0].Itt == 0x12345600);

    Arm64ItsCommandMapti(&commands[0], 8, 3, 8200, ARM64_ITS_BOOT_COLLECTION);
    Arm64ItsCommandInv(&commands[1], 8, 3);
    Arm64ItsCommandSync(&commands[2], unit->Target);
    assert(Arm64ItsSendCommands(unit, commands, 3) == OS_EOK);
    assert(__ModelTranslate(0, 8, 3) == 8200 && g_its[0].InvCount == 1);

    Arm64ItsCommandInt(&command, 8, 3);
    assert(__SendWithSync(unit, &command) == OS_EOK);
    assert(g_its[0].RaisedCount == 1 && g_its[0].Raised[0] == 8200);

    Arm64ItsCommandDiscard(&command, 8, 3);
    assert(__SendWithSync(unit, &command) == OS_EOK);
    assert(__ModelTranslate(0, 8, 3) == 0);

    // The next range gets its own page, linked in the second entry. The last
    // DeviceID lives in the eighth.
    assert(Arm64ItsPrepareDeviceEntry(unit, 8192) == OS_EOK);
    assert(level1[1] == (g_poolRequests[6].Physical | MODEL_LVL1_VALID));
    assert(Arm64ItsPrepareDeviceEntry(unit, 65535) == OS_EOK);
    assert(level1[7] == (g_poolRequests[7].Physical | MODEL_LVL1_VALID));
    assert(level1[2] == 0);

    // A DeviceID past the table is refused, and nothing is allocated.
    assert(Arm64ItsPrepareDeviceEntry(unit, 65536) == OS_ENOTSUPPORTED);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "DeviceID 65536 is past the device table, which covers 65536 DeviceIDs") == 1);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 3);

    // A failed allocation links nothing, and the next try works.
    g_poolFailAt = g_poolAllocationCount + 1;
    assert(Arm64ItsPrepareDeviceEntry(unit, 16384) == OS_EOOM);
    assert(level1[2] == 0);
    assert(__PoolSlotsTaken() == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 3);
    assert(Arm64ItsPrepareDeviceEntry(unit, 16384) == OS_EOK);
    assert(level1[2] & MODEL_LVL1_VALID);

    // A MAPD for a DeviceID whose page was never linked stalls the ITS, as
    // the hardware has nowhere to put the device. The unit is then failed.
    Arm64ItsCommandMapd(&command, 24576, 5, 0x12345600);
    assert(__SendWithSync(unit, &command) == OS_EDEVFAULT);
    assert(unit->State == Arm64ItsUnitFailed);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "stalled at a command") == 1);
}

// The queue wraps from the end of its page to the start, also inside a
// group of commands.
static void
__TestQueueWrap(void)
{
    struct Arm64ItsCommand commands[5];
    Arm64ItsUnit_t*        unit;
    unsigned int           expected = QUEUE_OFFSET_AFTER_BRING_UP;
    unsigned int           group;
    unsigned int           i;

    __ModelReset();
    __Boot(1, 1);
    unit = __Unit(0);
    for (i = 0; i < 5; i++) {
        Arm64ItsCommandSync(&commands[i], unit->Target);
    }

    // 30 groups of five are 150 commands. Group 26 starts in the last slot
    // (offset 4064) and goes on at the start of the page.
    for (group = 0; group < 30; group++) {
        assert(Arm64ItsSendCommands(unit, commands, 5) == OS_EOK);
        expected = (expected + 5 * 32) % 0x1000;
        assert(unit->CommandOffset == expected);
        assert(g_its[0].Cwriter == expected && g_its[0].Creadr == expected);
    }
    assert(g_its[0].SyncCount == 1 + 150);
    assert(unit->State == Arm64ItsUnitReady);

    // Group sizes: 1 to ARM64_ITS_COMMAND_GROUP_LIMIT.
    assert(Arm64ItsSendCommands(unit, commands, 0) == OS_EINVALPARAMS);
    {
        struct Arm64ItsCommand many[ARM64_ITS_COMMAND_GROUP_LIMIT + 1];

        for (i = 0; i < ARM64_ITS_COMMAND_GROUP_LIMIT + 1; i++) {
            Arm64ItsCommandSync(&many[i], unit->Target);
        }
        assert(Arm64ItsSendCommands(unit, many, ARM64_ITS_COMMAND_GROUP_LIMIT + 1) == OS_EINVALPARAMS);
        assert(g_its[0].SyncCount == 1 + 150);
        assert(Arm64ItsSendCommands(unit, many, ARM64_ITS_COMMAND_GROUP_LIMIT) == OS_EOK);
        assert(g_its[0].SyncCount == 1 + 150 + ARM64_ITS_COMMAND_GROUP_LIMIT);
    }
    assert(g_lockDepth == 0);
}

// A unit that fails after it was ready answers OS_EDEVFAULT from then on,
// without touching its registers.
static void
__TestFailureAfterReady(void)
{
    struct Arm64ItsCommand command;
    Arm64ItsUnit_t*        unit;
    Arm64ItsUnit_t*        found = NULL;
    unsigned int           records;

    __ModelReset();
    __Boot(1, 1);
    unit = __Unit(0);
    g_its[0].HoldReadOffset = 1;
    Arm64ItsCommandSync(&command, unit->Target);
    assert(Arm64ItsSendCommands(unit, &command, 1) == OS_EDEVFAULT);
    assert(unit->State == Arm64ItsUnitFailed);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR,
        "GICv3 ITS 0 did not run the commands within one second: GITS_CREADR 40 GITS_CWRITER 60 GITS_CTLR 1") == 1);

    records = g_recordCount;
    g_its[0].HoldReadOffset = 0;
    assert(Arm64ItsSendCommands(unit, &command, 1) == OS_EDEVFAULT);
    assert(Arm64ItsCheckDeviceId(unit, 8) == OS_EDEVFAULT);
    assert(Arm64ItsPrepareDeviceEntry(unit, 8) == OS_EDEVFAULT);
    assert(Arm64ItsFindUnit(0, &found) == OS_EDEVFAULT && found == NULL);
    assert(g_recordCount == records);
    assert(g_lockDepth == 0);

    // The memory of an enabled unit is kept.
    assert(__PoolSlotsTaken() == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS);
}

// The counter has no frequency, so no poll can be timed.
static void
__TestNoCounter(void)
{
    __ModelReset();
    g_counterFrequency = 0;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitFailed);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "failed in step 7") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "cannot be waited for") == 1);

    // A unit that firmware left on must be waited for in step 2.
    __ModelReset();
    g_counterFrequency = 0;
    g_its[0].Control = MODEL_CTLR_ENABLE;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitFailed);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "failed in step 2") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "the CPU counter has no frequency") == 1);
}

// One way to make unit 0 fail. Step is the bring-up step it fails in, and
// Kept is how many pool slots the unit keeps.
struct FailureCase {
    const char*  Name;
    void         (*Prepare)(void);
    unsigned int Step;
    unsigned int Kept;
};

static void __MapRefused(void) { g_its[0].DenyMap = 1; }
static void __OldRevision(void) { g_its[0].Pidr2 = 0x2b; }
static void __NoPhysicalLpis(void) { g_its[0].Type &= ~MODEL_TYPER_PLPIS; }
static void __NeverQuiescentFromFirmware(void) { g_its[0].NeverQuiescent = 1; g_its[0].Control = MODEL_CTLR_ENABLE; }
static void __NeverQuiescent(void) { g_its[0].NeverQuiescent = 1; }
static void __ReservedPageSize(void) { g_its[0].BaserSetup[0].FixedPageSize = 3; __ModelApplyBaserSetup(0); }
static void __DeviceAddressDropped(void) { g_its[0].BaserSetup[0].FixedMask = 0x0000fffffffff000ULL; }
static void __CollectionAddressDropped(void) { g_its[0].BaserSetup[1].FixedMask = 0x0000fffffffff000ULL; }
static void __DeviceSizeDropped(void) { g_its[0].BaserSetup[0].FixedMask = 0xff; g_its[0].Type = MODEL_TYPER(8, 16, 14); g_its[0].BaserSetup[0].FixedPageSize = 0; __ModelApplyBaserSetup(0); }
static void __DeviceValidDropped(void) { g_its[0].BaserSetup[0].FixedMask = MODEL_VALID; }
static void __IndirectDropped(void) { g_its[0].BaserSetup[0].ValidFixedMask = MODEL_INDIRECT; }
static void __PageSizeDropped(void) { g_its[0].BaserSetup[1].ValidFixedMask = MODEL_PAGE_SIZE_MASK; }
static void __NoDeviceTable(void) { g_its[0].BaserSetup[0].Type = 0; __ModelApplyBaserSetup(0); }
static void __NoCollectionTable(void) { g_its[0].BaserSetup[1].Type = 0; __ModelApplyBaserSetup(0); }
static void __TwoDeviceTables(void) { g_its[0].BaserSetup[5] = g_its[0].BaserSetup[0]; __ModelApplyBaserSetup(0); }
static void __TwoCollectionTables(void) { g_its[0].BaserSetup[6] = g_its[0].BaserSetup[1]; __ModelApplyBaserSetup(0); }
static void __NoDeviceTableMemory(void) { g_poolFailAt = LPI_TABLE_ALLOCATIONS + 1; }
static void __NoCollectionTableMemory(void) { g_poolFailAt = LPI_TABLE_ALLOCATIONS + 2; }
static void __NoQueueMemory(void) { g_poolFailAt = LPI_TABLE_ALLOCATIONS + 3; }
static void __QueueAddressDropped(void) { g_its[0].CbaserFixedMask = 0x000ffffffffff000ULL; }
static void __QueueSizeDropped(void) { g_its[0].CbaserFixedMask = 0xff; g_its[0].CbaserFixedValue = 1; }
static void __QueueValidDropped(void) { g_its[0].CbaserFixedMask = MODEL_VALID; }
static void __EnableRefused(void) { g_its[0].RefuseEnable = 1; }
static void __ReadOffsetHeld(void) { g_its[0].HoldReadOffset = 1; }
static void __StallAtMapc(void) { g_its[0].StallAtCommand = 1; }
static void __StallAtSync(void) { g_its[0].StallAtCommand = 2; }

static void
__TestFailures(void)
{
    static const struct FailureCase cases[] = {
        { "mapping refused",            __MapRefused,                1, 0 },
        { "GITS_PIDR2 revision 2",      __OldRevision,               1, 0 },
        { "no physical LPIs",           __NoPhysicalLpis,            1, 0 },
        { "never quiescent, was on",    __NeverQuiescentFromFirmware, 2, 0 },
        { "never quiescent",            __NeverQuiescent,            2, 0 },
        { "reserved page size",         __ReservedPageSize,          4, 0 },
        { "device address dropped",     __DeviceAddressDropped,      4, 0 },
        { "collection address dropped", __CollectionAddressDropped,  4, 0 },
        { "device size dropped",        __DeviceSizeDropped,         4, 0 },
        { "device valid dropped",       __DeviceValidDropped,        4, 0 },
        { "indirect dropped",           __IndirectDropped,           4, 0 },
        { "page size dropped",          __PageSizeDropped,           4, 0 },
        { "no device table",            __NoDeviceTable,             4, 0 },
        { "no collection table",        __NoCollectionTable,         4, 0 },
        { "two device tables",          __TwoDeviceTables,           4, 0 },
        { "two collection tables",      __TwoCollectionTables,       4, 0 },
        { "no device table memory",     __NoDeviceTableMemory,       4, 0 },
        { "no collection table memory", __NoCollectionTableMemory,   4, 0 },
        { "no queue memory",            __NoQueueMemory,             5, 0 },
        { "queue address dropped",      __QueueAddressDropped,       5, 0 },
        { "queue size dropped",         __QueueSizeDropped,          5, 0 },
        { "queue valid dropped",        __QueueValidDropped,         5, 0 },
        { "enable refused",             __EnableRefused,             6, UNIT_ALLOCATIONS },
        { "read offset held",           __ReadOffsetHeld,            7, UNIT_ALLOCATIONS },
        { "stalled at MAPC",            __StallAtMapc,               7, UNIT_ALLOCATIONS },
        { "stalled at SYNC",            __StallAtSync,               7, UNIT_ALLOCATIONS }
    };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Arm64ItsUnit_t* found = NULL;
        char            text[64];

        __ModelReset();
        cases[i].Prepare();
        __Boot(2, 1);
        printf("  failure: %s\n", cases[i].Name);

        // Unit 0 failed in the expected step and keeps only the memory of
        // an enabled unit. Unit 1 works.
        assert(__Unit(0)->State == Arm64ItsUnitFailed);
        snprintf(text, sizeof(text), "GICv3 ITS 0 at 8080000 failed in step %u", cases[i].Step);
        assert(__LogCount(OSSYSLOGLEVEL_ERROR, text) == 1);
        assert(__LogCount(OSSYSLOGLEVEL_ERROR, "failed in step") == 1);
        assert(__PoolSlotsTaken() == LPI_TABLE_ALLOCATIONS + cases[i].Kept + UNIT_ALLOCATIONS);
        if (!cases[i].Kept) {
            assert(!__Unit(0)->DeviceTable.Memory.Owner && !__Unit(0)->CollectionTable.Owner &&
                !__Unit(0)->CommandQueue.Owner);
        }
        assert(Arm64ItsFindUnit(0, &found) == OS_EDEVFAULT);
        assert(__Unit(1)->State == Arm64ItsUnitReady);
        assert(Arm64ItsFindUnit(1, &found) == OS_EOK && found == __Unit(1));
        assert(g_its[1].CollectionValid[0]);
        assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS on: id=1 base=80c0000") == 1);
        assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS on: id=0") == 0);
    }
}

// Hardware that differs from QEMU in ways the bring-up accepts.
static void
__TestAcceptedShapes(void)
{
    unsigned int first;
    unsigned int i;

    // A GICv4 ITS is driven as a GICv3 ITS.
    __ModelReset();
    g_its[0].Pidr2 = 0x4b;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);

    // Firmware left the unit on. It is turned off before any table register
    // is written, and turned on again at the end.
    __ModelReset();
    g_its[0].Control = MODEL_CTLR_ENABLE | 0x2;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
    assert(g_records[0].Kind == ModelControlWritten && g_records[0].Value == 0x2);
    first = __FindRecord(0, ModelBaserWritten, 0);
    assert(first > 0 && first < g_recordCount);
    assert(__FindRecord(1, ModelControlWritten, 0) > __FindRecord(0, ModelCbaserWritten, 0));

    // A unit that holds its collections in itself needs no collection table.
    __ModelReset();
    g_its[0].Type |= MODEL_TYPER_HCC(1);
    g_its[0].BaserSetup[1].Type = 0;
    __ModelApplyBaserSetup(0);
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady && __Unit(0)->CollectionCount == 1);
    assert(!__Unit(0)->CollectionTable.Owner);
    assert(__PoolSlotsTaken() == LPI_TABLE_ALLOCATIONS + 2);

    // Table types the kernel does not use stay invalid, also when firmware
    // left them valid. Registers that are not implemented are not written.
    __ModelReset();
    g_its[0].BaserSetup[2].Type = MODEL_TYPE_VPE;
    g_its[0].BaserSetup[2].EntrySize = 16;
    __ModelApplyBaserSetup(0);
    g_its[0].Baser[2] |= MODEL_VALID | 0x1234000;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
    assert(!(g_its[0].Baser[2] & MODEL_VALID) && MODEL_BASER_ADDRESS(g_its[0].Baser[2]) == 0);
    for (i = 3; i < 8; i++) {
        unsigned int record;

        for (record = 0; record < g_recordCount; record++) {
            assert(!(g_records[record].Kind == ModelBaserWritten && g_records[record].Index == i));
        }
    }
}

// The cache and shareability fields follow the pool.
static void
__TestCacheAttributes(void)
{
    Arm64ItsUnit_t* unit;
    uint64_t        level1;
    uint64_t        queue;
    unsigned int    i;
    unsigned int    cleans = 0;

    // A cached pool: write-back and inner shareable, every table zeroed in
    // RAM and thrown out of the cache, and every command written back.
    __ModelReset();
    g_poolCached = 1;
    __Boot(1, 1);
    unit = __Unit(0);
    assert(unit->State == Arm64ItsUnitReady);
    assert((g_its[0].Baser[0] & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == (MODEL_INNER_WB | MODEL_INNER_SHAREABLE));
    assert((g_its[0].Baser[1] & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == (MODEL_INNER_WB | MODEL_INNER_SHAREABLE));
    assert((g_its[0].Cbaser & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == (MODEL_INNER_WB | MODEL_INNER_SHAREABLE));
    level1 = g_poolRequests[2].Physical;
    queue = g_poolRequests[4].Physical;
    for (i = 0; i < g_cacheCallCount; i++) {
        if (g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == level1) {
            assert(g_cacheCalls[i].Length == 0x10000);
            cleans |= 1;
        } else if (g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == g_poolRequests[3].Physical) {
            assert(g_cacheCalls[i].Length == 0x10000);
            cleans |= 2;
        } else if (g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == queue) {
            assert(g_cacheCalls[i].Length == 0x1000);
            cleans |= 4;
        } else if (!g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == queue) {
            assert(g_cacheCalls[i].Length == 32);
            cleans |= 8;
        } else if (!g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == queue + 32) {
            assert(g_cacheCalls[i].Length == 32);
            cleans |= 16;
        }
    }
    assert(cleans == 31);

    // A second level page is zeroed in RAM, and its first level entry is
    // written back.
    g_cacheCallCount = 0;
    assert(Arm64ItsPrepareDeviceEntry(unit, 8192 * 3) == OS_EOK);
    assert(g_cacheCallCount == 2);
    assert(g_cacheCalls[0].Invalidate && g_cacheCalls[0].Physical == g_poolRequests[5].Physical);
    assert(g_cacheCalls[0].Length == 0x10000);
    assert(!g_cacheCalls[1].Invalidate && g_cacheCalls[1].Physical == level1 + 3 * 8 && g_cacheCalls[1].Length == 8);

    // An ITS that answers non-shareable for the device table gets it as
    // non-cacheable. The other tables stay as they were.
    __ModelReset();
    g_poolCached = 1;
    g_its[0].BaserSetup[0].FixedMask = MODEL_SHAREABILITY_MASK;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
    assert((g_its[0].Baser[0] & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == MODEL_INNER_NC);
    assert(g_records[2].Kind == ModelBaserWritten && g_records[2].Index == 0 &&
        (g_records[2].Value & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == MODEL_INNER_NC);
    assert((g_its[0].Baser[1] & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == (MODEL_INNER_WB | MODEL_INNER_SHAREABLE));

    // The same for the queue.
    __ModelReset();
    g_poolCached = 1;
    g_its[0].CbaserFixedMask = MODEL_SHAREABILITY_MASK;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
    assert((g_its[0].Cbaser & (MODEL_INNER_MASK | MODEL_SHAREABILITY_MASK)) == MODEL_INNER_NC);

    // Cache fields fixed in hardware are accepted as they are.
    __ModelReset();
    g_its[0].BaserSetup[0].FixedMask = MODEL_INNER_MASK;
    g_its[0].BaserSetup[0].FixedValue = 2ULL << MODEL_INNER_SHIFT;
    g_its[0].CbaserFixedMask = MODEL_INNER_MASK;
    g_its[0].CbaserFixedValue = 5ULL << MODEL_INNER_SHIFT;
    __Boot(1, 1);
    assert(__Unit(0)->State == Arm64ItsUnitReady);
}

// Without LPIs nothing is touched, mapped, allocated or logged.
static void
__TestLpisOff(void)
{
    struct Arm64ItsCommand command;
    Arm64ItsUnit_t*        found = NULL;
    unsigned int           i;

    __ModelReset();
    g_its[0].DenyMap = 1;
    __Boot(3, 0);
    for (i = 0; i < 3; i++) {
        assert(__Unit(i)->State == Arm64ItsUnitUnused && !__Unit(i)->Registers);
        assert(__Unit(i)->Description == &g_descriptions[i]);
        assert(Arm64ItsFindUnit(i, &found) == OS_ENOTSUPPORTED && found == NULL);
    }
    assert(g_recordCount == 0 && g_poolAllocationCount == 0 && g_logCount == 0);

    // Calls on an unused unit are refused.
    Arm64ItsCommandSync(&command, 0);
    assert(Arm64ItsSendCommands(__Unit(0), &command, 1) == OS_ENOTSUPPORTED);
    assert(Arm64ItsCheckDeviceId(__Unit(0), 0) == OS_ENOTSUPPORTED);
    assert(Arm64ItsPrepareDeviceEntry(__Unit(0), 0) == OS_ENOTSUPPORTED);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "GICv3 ITS 0 is not in use (state 0), DeviceID 0 is refused") == 2);
    assert(g_recordCount == 0 && g_poolAllocationCount == 0 && g_lockDepth == 0);

    // No ITS in the MADT: no records.
    __ModelReset();
    __Boot(0, 1);
    assert(g_itsUnits == NULL && g_itsUnitCount == 0);
    assert(Arm64ItsFindUnit(0, &found) == OS_ENOENT);

    // An identifier no unit has.
    __ModelReset();
    __Boot(2, 1);
    assert(Arm64ItsFindUnit(2, &found) == OS_ENOENT);
    assert(Arm64ItsFindUnit(1, &found) == OS_EOK && found == __Unit(1));
}

// The records cannot be allocated: the platform hook logs it and the boot
// goes on.
static void
__TestNoRecords(void)
{
    __ModelReset();
    g_denyHeap = 1;
    g_arm64Platform.Gic.ItsCount = 1;
    g_arm64Platform.Gic.ItsControllers = g_descriptions;
    __ModelLpisOn();
    assert(Arm64ItsInitialize() == OS_EOOM);
    assert(g_itsUnits == NULL && g_recordCount == 0);
    assert(Arm64BoardInterruptInitialize(0, 64) == OS_EOK);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "no GICv3 ITS can be used") == 1);
}

// A flat table holds every entry it covers, so preparing a DeviceID in it
// allocates nothing.
static void
__TestFlatPrepare(void)
{
    __ModelReset();
    g_its[0].Type = MODEL_TYPER(8, 16, 10);
    __Boot(1, 1);
    assert(__Unit(0)->DeviceTable.Layout == Arm64ItsDeviceTableFlat);
    assert(Arm64ItsPrepareDeviceEntry(__Unit(0), 1023) == OS_EOK);
    assert(Arm64ItsPrepareDeviceEntry(__Unit(0), 1024) == OS_ENOTSUPPORTED);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS);
}

int
main(void)
{
    __TestQemuShape();
    __TestWideProcessorNumber();
    __TestPhysicalTarget();
    __TestPageSizes();
    __TestDeviceTableLayouts();
    __TestCommandWords();
    __TestCommandsOnReadyUnit();
    __TestQueueWrap();
    __TestFailureAfterReady();
    __TestNoCounter();
    __TestFailures();
    __TestAcceptedShapes();
    __TestCacheAttributes();
    __TestLpisOff();
    __TestNoRecords();
    __TestFlatPrepare();
    puts("GICv3 ITS bring-up, device table, command queue, command and failure tests: PASS");
    return 0;
}
