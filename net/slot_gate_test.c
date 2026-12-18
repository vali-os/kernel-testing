/**
 * Host tests for the slot and gate helpers. The gate test has threads that
 * enter while another thread closes the gate. Run it under ThreadSanitizer too
 * (core_test.py --tsan).
 */

#include "net_test.h"
#include "base/util/gate.h"
#include "base/util/slot.h"
#include <pthread.h>
#include <stdbool.h>

// The record of the test tables. The tests only need to tell records apart.
typedef struct TestTableRecord {
    uint32_t Value;
    uint64_t Padding;
} TestTableRecord_t;

static void
TestSlotRange(void)
{
    CHECK(NetSlotIsInRange(0, NET_SLOT_FIRST_GENERATION, 1));
    CHECK(NetSlotIsInRange(7, 99, 8));
    // A zeroed reference is never valid, and neither is a slot past the table.
    CHECK(!NetSlotIsInRange(0, 0, 8));
    CHECK(!NetSlotIsInRange(8, 1, 8));
    CHECK(!NetSlotIsInRange(NET_SLOT_NONE, 1, 8));
    CHECK(!NetSlotIsInRange(0, 1, 0));
}

static void
TestSlotAdvance(void)
{
    uint64_t generation = NET_SLOT_FIRST_GENERATION;

    CHECK(NetSlotAdvance(&generation) && generation == 2);
    generation = UINT64_MAX - 1;
    CHECK(NetSlotAdvance(&generation) && generation == UINT64_MAX);
    // The last generation is never left, so the slot can only be retired.
    CHECK(!NetSlotAdvance(&generation) && generation == UINT64_MAX);
}

static void
TestSlotTableSetup(void)
{
    NetSlotTable_t table = { 0 };
    uint32_t       slot;
    uint64_t       generation;

    // Destroying a table that was never set up is allowed.
    NetSlotTableDestroy(&table);

    CHECK_STATUS(OS_EINVALPARAMS, NetSlotTableInit(NULL, "test", 4, sizeof(TestTableRecord_t)));
    CHECK_STATUS(OS_EINVALPARAMS, NetSlotTableInit(&table, NULL, 4, sizeof(TestTableRecord_t)));
    CHECK_STATUS(OS_EINVALPARAMS, NetSlotTableInit(&table, "test", 0, sizeof(TestTableRecord_t)));
    CHECK_STATUS(OS_EINVALPARAMS, NetSlotTableInit(&table, "test", NET_SLOT_NONE, sizeof(TestTableRecord_t)));
    CHECK_STATUS(OS_EINVALPARAMS, NetSlotTableInit(&table, "test", 4, 0));
    // A refused setup leaves the table as it was.
    CHECK(table.Status == NULL && table.Records == NULL && table.Capacity == 0);

    CHECK_OK(NetSlotTableInit(&table, "test", 3, sizeof(TestTableRecord_t)));
    CHECK(table.Capacity == 3 && table.UsedCount == 0 && NetSlotTableHasFree(&table));
    CHECK(table.Records != NULL && table.RecordSize == sizeof(TestTableRecord_t));
    for (slot = 0; slot < 3; slot++) {
        CHECK(!NetSlotTableIsUsed(&table, slot));
        CHECK(!NetSlotTableIsCurrent(&table, slot, NET_SLOT_FIRST_GENERATION));
    }
    // A slot outside the table is never in use.
    CHECK(!NetSlotTableIsUsed(&table, 3));
    CHECK(!NetSlotTableIsUsed(&table, NET_SLOT_NONE));

    // The lowest slot is handed out first.
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 0 && generation == NET_SLOT_FIRST_GENERATION);
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 1 && generation == NET_SLOT_FIRST_GENERATION);
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 2 && table.UsedCount == 3 && !NetSlotTableHasFree(&table));

    // A full table refuses and writes nothing.
    slot = 77;
    generation = 88;
    CHECK_STATUS(OS_EBUSY, NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 77 && generation == 88);

    NetSlotTableDestroy(&table);
    CHECK(table.Status == NULL && table.Records == NULL && table.Capacity == 0);
    // A destroyed table has no free slot and hands none out.
    CHECK(!NetSlotTableHasFree(&table));
    CHECK_STATUS(OS_EBUSY, NetSlotTableTake(&table, &slot, &generation));
}

// The table holds the records. A reference resolves to the record of its slot
// for as long as it is current.
static void
TestSlotTableRecords(void)
{
    NetSlotTable_t table;
    TestTableRecord_t*  records;
    TestTableRecord_t*  record;
    uint32_t       first;
    uint32_t       second;
    uint32_t       slot;
    uint64_t       firstGeneration;
    uint64_t       secondGeneration;
    uint64_t       generation;

    CHECK_OK(NetSlotTableInit(&table, "test", 3, sizeof(TestTableRecord_t)));
    records = table.Records;
    // Every record starts zeroed.
    for (slot = 0; slot < 3; slot++) {
        CHECK(records[slot].Value == 0 && records[slot].Padding == 0);
    }

    // No reference resolves before its slot was taken.
    CHECK(NetSlotTableResolve(&table, 0, NET_SLOT_FIRST_GENERATION) == NULL);

    CHECK_OK(NetSlotTableTake(&table, &first, &firstGeneration));
    CHECK_OK(NetSlotTableTake(&table, &second, &secondGeneration));
    record = NetSlotTableResolve(&table, first, firstGeneration);
    CHECK(record == &records[first]);
    record->Value = 11;
    record = NetSlotTableResolve(&table, second, secondGeneration);
    CHECK(record == &records[second]);
    record->Value = 22;
    CHECK(records[first].Value == 11 && records[second].Value == 22);

    // A zeroed reference, another generation and a slot past the table do not
    // resolve.
    CHECK(NetSlotTableResolve(&table, first, 0) == NULL);
    CHECK(NetSlotTableResolve(&table, first, firstGeneration + 1) == NULL);
    CHECK(NetSlotTableResolve(&table, 3, firstGeneration) == NULL);
    CHECK(NetSlotTableResolve(&table, NET_SLOT_NONE, firstGeneration) == NULL);

    // A released slot no longer resolves with the old reference. The next
    // record of the slot resolves with the new one, at the same place.
    NetSlotTableRelease(&table, first);
    CHECK(NetSlotTableResolve(&table, first, firstGeneration) == NULL);
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == first && NetSlotTableResolve(&table, first, firstGeneration) == NULL);
    CHECK(NetSlotTableResolve(&table, slot, generation) == &records[first]);

    NetSlotTableDestroy(&table);
}

static void
TestSlotTableReferences(void)
{
    NetSlotTable_t table;
    uint32_t       first;
    uint32_t       second;
    uint32_t       slot;
    uint64_t       firstGeneration;
    uint64_t       secondGeneration;
    uint64_t       generation;

    CHECK_OK(NetSlotTableInit(&table, "test", 4, sizeof(TestTableRecord_t)));
    CHECK_OK(NetSlotTableTake(&table, &first, &firstGeneration));
    CHECK_OK(NetSlotTableTake(&table, &second, &secondGeneration));

    CHECK(NetSlotTableIsUsed(&table, first));
    CHECK(NetSlotTableIsCurrent(&table, first, firstGeneration));
    // A zeroed reference, another generation and a slot past the table are stale.
    CHECK(!NetSlotTableIsCurrent(&table, first, 0));
    CHECK(!NetSlotTableIsCurrent(&table, first, firstGeneration + 1));
    CHECK(!NetSlotTableIsCurrent(&table, 4, firstGeneration));

    // Releasing makes the old reference stale, also once the slot is used again.
    NetSlotTableRelease(&table, first);
    CHECK(table.UsedCount == 1 && !NetSlotTableIsUsed(&table, first));
    CHECK(!NetSlotTableIsCurrent(&table, first, firstGeneration));

    // The slot that was released last is taken first, with a new generation.
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == first && generation == firstGeneration + 1);
    CHECK(NetSlotTableIsCurrent(&table, slot, generation));
    CHECK(!NetSlotTableIsCurrent(&table, first, firstGeneration));
    CHECK(NetSlotTableIsCurrent(&table, second, secondGeneration));

    // Releasing a slot that is not in use, or outside the table, changes nothing.
    NetSlotTableRelease(&table, 3);
    NetSlotTableRelease(&table, 4);
    NetSlotTableRelease(&table, NET_SLOT_NONE);
    CHECK(table.UsedCount == 2 && !NetSlotTableIsUsed(&table, 3));
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 2 && generation == NET_SLOT_FIRST_GENERATION);

    NetSlotTableDestroy(&table);
}

static void
TestSlotTableRetire(void)
{
    NetSlotTable_t table;
    uint32_t       slot;
    uint64_t       generation;

    CHECK_OK(NetSlotTableInit(&table, "test", 2, sizeof(TestTableRecord_t)));
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 0);

    // The last generation cannot be reached through the public functions
    // within the time of a test, so it is set here.
    table.Status[0].Generation = UINT64_MAX;
    CHECK(NetSlotTableIsCurrent(&table, 0, UINT64_MAX));
    NetSlotTableRelease(&table, 0);

    // The slot is retired: not in use, not current and never handed out again.
    CHECK(table.UsedCount == 0 && !NetSlotTableIsUsed(&table, 0));
    CHECK(!NetSlotTableIsCurrent(&table, 0, UINT64_MAX));
    CHECK(table.Status[0].State == NET_SLOT_STATE_RETIRED);
    CHECK_OK(NetSlotTableTake(&table, &slot, &generation));
    CHECK(slot == 1);
    CHECK_STATUS(OS_EBUSY, NetSlotTableTake(&table, &slot, &generation));

    // A retired slot cannot be released a second time.
    NetSlotTableRelease(&table, 0);
    CHECK(table.Status[0].State == NET_SLOT_STATE_RETIRED && table.UsedCount == 1);

    NetSlotTableDestroy(&table);
}

// Takes and releases slots at random and compares the table with a model that
// remembers which slots are in use and with which generation.
static void
TestSlotTableModel(void)
{
    enum { CAPACITY = 16, STEPS = 20000 };
    NetSlotTable_t table;
    bool           used[CAPACITY] = { false };
    uint64_t       generations[CAPACITY];
    uint64_t       seed = 0x5107;
    uint32_t       usedCount = 0;
    uint32_t       step;
    uint32_t       i;

    CHECK_OK(NetSlotTableInit(&table, "test", CAPACITY, sizeof(TestTableRecord_t)));
    for (i = 0; i < CAPACITY; i++) {
        generations[i] = NET_SLOT_FIRST_GENERATION;
    }

    for (step = 0; step < STEPS; step++) {
        uint32_t slot = NetTestRandom(&seed) % CAPACITY;

        if ((NetTestRandom(&seed) & 1) != 0) {
            uint64_t generation;
            oserr_t  oserr = NetSlotTableTake(&table, &slot, &generation);

            if (usedCount == CAPACITY) {
                CHECK(oserr == OS_EBUSY);
            } else {
                CHECK(oserr == OS_EOK && slot < CAPACITY && !used[slot]);
                CHECK(generation == generations[slot]);
                used[slot] = true;
                usedCount++;
            }
        } else if (used[slot]) {
            NetSlotTableRelease(&table, slot);
            used[slot] = false;
            usedCount--;
            generations[slot]++;
        }

        CHECK(table.UsedCount == usedCount);
        CHECK(NetSlotTableHasFree(&table) == (usedCount < CAPACITY));
        for (i = 0; i < CAPACITY; i++) {
            CHECK(NetSlotTableIsUsed(&table, i) == used[i]);
            CHECK(NetSlotTableIsCurrent(&table, i, generations[i]) == used[i]);
            CHECK(!NetSlotTableIsCurrent(&table, i, generations[i] + 1));
        }
    }
    NetSlotTableDestroy(&table);
}

static void
TestGateStates(void)
{
    NetGate_t gate;

    NetGateInit(&gate);
    CHECK(!NetGateIsClosed(&gate) && NetGateIsEmpty(&gate) && !NetGateIsDrained(&gate));
    CHECK(NetGateEnter(&gate));
    CHECK(NetGateEnter(&gate));
    CHECK(!NetGateIsEmpty(&gate));

    // Closing leaves the threads that are inside where they are.
    NetGateClose(&gate);
    CHECK(NetGateIsClosed(&gate) && !NetGateIsEmpty(&gate) && !NetGateIsDrained(&gate));
    CHECK(!NetGateEnter(&gate));
    NetGateLeave(&gate);
    CHECK(!NetGateIsDrained(&gate));
    NetGateLeave(&gate);
    CHECK(NetGateIsEmpty(&gate) && NetGateIsDrained(&gate));

    // A refused entry leaves no trace, and closing twice changes nothing.
    CHECK(!NetGateEnter(&gate));
    NetGateClose(&gate);
    CHECK(NetGateIsDrained(&gate));
}

#define VISITORS 4
#define VISITS   20000

static NetGate_t   g_gate;
// What the gate protects. It is only valid while the gate is not drained.
static atomic_bool g_alive;
static atomic_uint g_entered;
static atomic_uint g_refused;

static void*
Visit(void* context)
{
    uint32_t i;

    (void)context;
    for (i = 0; i < VISITS; i++) {
        if (!NetGateEnter(&g_gate)) {
            atomic_fetch_add(&g_refused, 1);
            continue;
        }
        // Nobody may free the object while a thread is inside.
        CHECK(atomic_load(&g_alive));
        atomic_fetch_add(&g_entered, 1);
        NetGateLeave(&g_gate);
    }
    return NULL;
}

static void
TestGateThreads(void)
{
    pthread_t threads[VISITORS];
    uint32_t  i;

    NetGateInit(&g_gate);
    atomic_store(&g_alive, true);
    for (i = 0; i < VISITORS; i++) {
        CHECK(pthread_create(&threads[i], NULL, Visit, NULL) == 0);
    }

    // Let some visits through, then shut down the way the stack does: close,
    // wait until the gate is drained, and only then end the object.
    while (atomic_load(&g_entered) < 100) {
        sched_yield();
    }
    NetGateClose(&g_gate);
    while (!NetGateIsDrained(&g_gate)) {
        sched_yield();
    }
    atomic_store(&g_alive, false);

    for (i = 0; i < VISITORS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    CHECK(atomic_load(&g_entered) + atomic_load(&g_refused) == VISITORS * VISITS);
    CHECK(NetGateIsDrained(&g_gate));
}

// A record that keeps its generation itself, like the records of the tables
// that use a free list. Payload stands for the rest of the record, which the
// list must never write.
typedef struct TestRecord {
    uint64_t Generation;
    uint32_t Payload;
    uint32_t NextFree;
} TestRecord_t;

static void
TestFreeListOrder(void)
{
    enum { CAPACITY = 4 };
    TestRecord_t      records[CAPACITY];
    NetSlotFreeList_t list;
    uint32_t          slot = 77;
    uint32_t          i;

    NET_SLOT_FREE_LIST_INIT(&list, "test record", records, NextFree);
    CHECK(NetSlotFreeListIsEmpty(&list) && list.Count == 0);
    // A failed take writes nothing.
    CHECK(!NetSlotFreeListTake(&list, &slot) && slot == 77);

    // Filled back to front, the list hands out the lowest slot first.
    for (i = CAPACITY; i > 0; i--) {
        records[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        records[i - 1].Payload = 0xA0 + i - 1;
        NetSlotFreeListPut(&list, i - 1);
    }
    CHECK(list.Count == CAPACITY && !NetSlotFreeListIsEmpty(&list));
    for (i = 0; i < CAPACITY; i++) {
        CHECK(NetSlotFreeListTake(&list, &slot));
        CHECK(slot == i && records[slot].NextFree == NET_SLOT_NONE);
        CHECK(list.Count == CAPACITY - 1 - i);
    }
    CHECK(NetSlotFreeListIsEmpty(&list));
    slot = 77;
    CHECK(!NetSlotFreeListTake(&list, &slot) && slot == 77);

    // A released slot gets its next generation, and the slot that was released
    // last is taken first. Putting a slot does not change its generation.
    CHECK(NetSlotFreeListRelease(&list, 1, &records[1].Generation));
    CHECK(NetSlotFreeListRelease(&list, 3, &records[3].Generation));
    CHECK(list.Count == 2);
    CHECK(records[1].Generation == NET_SLOT_FIRST_GENERATION + 1);
    CHECK(records[3].Generation == NET_SLOT_FIRST_GENERATION + 1);
    CHECK(records[0].Generation == NET_SLOT_FIRST_GENERATION);
    CHECK(NetSlotFreeListTake(&list, &slot) && slot == 3);
    CHECK(NetSlotFreeListTake(&list, &slot) && slot == 1);
    CHECK(NetSlotFreeListIsEmpty(&list) && list.Count == 0);

    // Only the link field of a record was written.
    for (i = 0; i < CAPACITY; i++) {
        CHECK(records[i].Payload == 0xA0 + i);
    }
}

static void
TestFreeListRetire(void)
{
    enum { CAPACITY = 2 };
    TestRecord_t      records[CAPACITY];
    NetSlotFreeList_t list;
    uint32_t          slot;
    uint32_t          i;

    NET_SLOT_FREE_LIST_INIT(&list, "test record", records, NextFree);
    for (i = CAPACITY; i > 0; i--) {
        records[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&list, i - 1);
    }
    CHECK(NetSlotFreeListTake(&list, &slot) && slot == 0);

    // The last generation cannot be reached within the time of a test, so it
    // is set here. Such a slot is refused and stays off the list.
    records[0].Generation = UINT64_MAX;
    CHECK(!NetSlotFreeListRelease(&list, 0, &records[0].Generation));
    CHECK(records[0].Generation == UINT64_MAX);
    CHECK(list.Count == 1);

    // The other slot is the only one left.
    CHECK(NetSlotFreeListTake(&list, &slot) && slot == 1);
    CHECK(!NetSlotFreeListTake(&list, &slot));
    CHECK(NetSlotFreeListRelease(&list, 1, &records[1].Generation));
    CHECK(NetSlotFreeListTake(&list, &slot) && slot == 1);
}

// Two lists over one array of records, as the block pools of the packet
// storage use them. A slot is only ever handed out by the list it was put on.
static void
TestFreeListsShareRecords(void)
{
    enum { CAPACITY = 8 };
    TestRecord_t      records[CAPACITY];
    NetSlotFreeList_t even;
    NetSlotFreeList_t odd;
    uint32_t          slot;
    uint32_t          i;

    NET_SLOT_FREE_LIST_INIT(&even, "even record", records, NextFree);
    NET_SLOT_FREE_LIST_INIT(&odd, "odd record", records, NextFree);
    for (i = 0; i < CAPACITY; i++) {
        records[i].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(i % 2 == 0 ? &even : &odd, i);
    }
    CHECK(even.Count == CAPACITY / 2 && odd.Count == CAPACITY / 2);

    for (i = 0; i < CAPACITY / 2; i++) {
        CHECK(NetSlotFreeListTake(&even, &slot) && slot % 2 == 0);
        CHECK(NetSlotFreeListTake(&odd, &slot) && slot % 2 == 1);
    }
    CHECK(NetSlotFreeListIsEmpty(&even) && NetSlotFreeListIsEmpty(&odd));

    CHECK(NetSlotFreeListRelease(&odd, 5, &records[5].Generation));
    CHECK(NetSlotFreeListIsEmpty(&even) && odd.Count == 1);
    CHECK(NetSlotFreeListTake(&odd, &slot) && slot == 5);
}

int
main(void)
{
    TestSlotRange();
    TestSlotAdvance();
    TestSlotTableSetup();
    TestSlotTableRecords();
    TestSlotTableReferences();
    TestSlotTableRetire();
    TestSlotTableModel();
    TestFreeListOrder();
    TestFreeListRetire();
    TestFreeListsShareRecords();
    TestGateStates();
    TestGateThreads();
    printf("slot_gate_test: ok\n");
    return 0;
}
