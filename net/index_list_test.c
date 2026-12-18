/**
 * Host tests for the lists of record indices. A list is compared with a plain
 * array that holds the same indices in the same order.
 */

#include "net_test.h"
#include "base/util/indexlist.h"
#include <stdbool.h>

#define RECORDS 12

// Checks that walking the list forwards gives the expected indices, and that
// the links backwards and the tail agree with that.
static void
CheckOrder(
    const NetIndexList_t* list,
    const NetIndexLink_t* links,
    const uint32_t*       expected,
    uint32_t              count)
{
    uint32_t previous = NET_SLOT_NONE;
    uint32_t seen = 0;
    uint32_t i;

    CHECK(NetIndexListIsEmpty(list) == (count == 0));
    for (i = list->Head; i != NET_SLOT_NONE; i = links[i].Next) {
        CHECK(seen < count && i == expected[seen]);
        CHECK(links[i].Previous == previous);
        previous = i;
        seen++;
    }
    CHECK(seen == count);
    CHECK(list->Tail == previous);
}

static void
TestAppendAndPrepend(void)
{
    NetIndexLink_t links[RECORDS];
    NetIndexList_t list;

    NetIndexListInit(&list);
    CheckOrder(&list, links, NULL, 0);

    NetIndexListAppend(&list, links, 4);
    CheckOrder(&list, links, (uint32_t[]) { 4 }, 1);
    NetIndexListAppend(&list, links, 0);
    NetIndexListAppend(&list, links, 9);
    CheckOrder(&list, links, (uint32_t[]) { 4, 0, 9 }, 3);

    NetIndexListPrepend(&list, links, 7);
    CheckOrder(&list, links, (uint32_t[]) { 7, 4, 0, 9 }, 4);

    // Prepending to an empty list sets the tail as well.
    NetIndexListInit(&list);
    NetIndexListPrepend(&list, links, 2);
    CheckOrder(&list, links, (uint32_t[]) { 2 }, 1);
    NetIndexListAppend(&list, links, 3);
    CheckOrder(&list, links, (uint32_t[]) { 2, 3 }, 2);
}

static void
TestRemove(void)
{
    NetIndexLink_t links[RECORDS];
    NetIndexList_t list;
    uint32_t       i;

    NetIndexListInit(&list);
    for (i = 0; i < 5; i++) {
        NetIndexListAppend(&list, links, i);
    }

    // From the middle, the start and the end.
    NetIndexListRemove(&list, links, 2);
    CheckOrder(&list, links, (uint32_t[]) { 0, 1, 3, 4 }, 4);
    CHECK(links[2].Previous == NET_SLOT_NONE && links[2].Next == NET_SLOT_NONE);
    NetIndexListRemove(&list, links, 0);
    CheckOrder(&list, links, (uint32_t[]) { 1, 3, 4 }, 3);
    NetIndexListRemove(&list, links, 4);
    CheckOrder(&list, links, (uint32_t[]) { 1, 3 }, 2);

    // A removed record can be added again.
    NetIndexListAppend(&list, links, 2);
    CheckOrder(&list, links, (uint32_t[]) { 1, 3, 2 }, 3);

    NetIndexListRemove(&list, links, 1);
    NetIndexListRemove(&list, links, 2);
    NetIndexListRemove(&list, links, 3);
    CheckOrder(&list, links, NULL, 0);
    CHECK(list.Head == NET_SLOT_NONE && list.Tail == NET_SLOT_NONE);
}

// Two lists share one link array, the way the dispatch and done lists of the
// operation engine do. A record moves from one to the other.
static void
TestSharedLinks(void)
{
    NetIndexLink_t links[RECORDS];
    NetIndexList_t waiting;
    NetIndexList_t done;

    NetIndexListInit(&waiting);
    NetIndexListInit(&done);
    NetIndexListAppend(&waiting, links, 1);
    NetIndexListAppend(&waiting, links, 2);
    NetIndexListAppend(&waiting, links, 3);

    NetIndexListRemove(&waiting, links, 2);
    NetIndexListAppend(&done, links, 2);
    NetIndexListRemove(&waiting, links, 1);
    NetIndexListAppend(&done, links, 1);

    CheckOrder(&waiting, links, (uint32_t[]) { 3 }, 1);
    CheckOrder(&done, links, (uint32_t[]) { 2, 1 }, 2);
}

// Adds and removes records at random and compares the list with an array.
static void
TestModel(void)
{
    NetIndexLink_t links[RECORDS];
    NetIndexList_t list;
    uint32_t       model[RECORDS];
    bool           listed[RECORDS] = { false };
    uint32_t       count = 0;
    uint64_t       seed = 0x11571;
    uint32_t       step;
    uint32_t       i;

    NetIndexListInit(&list);
    for (step = 0; step < 20000; step++) {
        uint32_t index = NetTestRandom(&seed) % RECORDS;

        if (listed[index]) {
            for (i = 0; model[i] != index; i++) {
            }
            memmove(&model[i], &model[i + 1], (count - i - 1) * sizeof(uint32_t));
            count--;
            listed[index] = false;
            NetIndexListRemove(&list, links, index);
        } else if ((NetTestRandom(&seed) & 1) != 0) {
            model[count++] = index;
            listed[index] = true;
            NetIndexListAppend(&list, links, index);
        } else {
            memmove(&model[1], &model[0], count * sizeof(uint32_t));
            model[0] = index;
            count++;
            listed[index] = true;
            NetIndexListPrepend(&list, links, index);
        }
        CheckOrder(&list, links, model, count);
    }
}

int
main(void)
{
    TestAppendAndPrepend();
    TestRemove();
    TestSharedLinks();
    TestModel();
    printf("index_list_test: ok\n");
    return 0;
}
