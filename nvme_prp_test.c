// Checks the NVMe PRP builder (modules/storage/nvme/prp.c) with every segment
// shape from "Tests under testing" in docs/nvme-driver-design.md: one page,
// two pages, a PRP list, a list that fills its slot, a first segment with an
// offset, several segments, and each shape it must refuse. A refused shape
// must leave the PRP list as it was.
//
// prp.c has no dependencies, so it is compiled into this file as it is.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifndef NVME_PRP_SOURCE
#define NVME_PRP_SOURCE "../modules/storage/nvme/prp.c"
#endif
#include NVME_PRP_SOURCE

#define PAGE           NVME_PRP_PAGE_SIZE
#define LIST_ENTRIES   128U
#define LIST_ADDRESS   0x7F0000400ULL
#define UNTOUCHED      0xA5A5A5A5A5A5A5A5ULL

static uint64_t      g_entries[LIST_ENTRIES + 8];
static NvmePrpList_t g_list;

static void
__ResetList(void)
{
    for (size_t i = 0; i < sizeof(g_entries) / sizeof(g_entries[0]); i++) {
        g_entries[i] = UNTOUCHED;
    }
    g_list.Entries = g_entries;
    g_list.Address = LIST_ADDRESS;
    g_list.Capacity = LIST_ENTRIES;
}

static oserr_t
__Build(
    _In_  const struct DMASegment* segments,
    _In_  uint32_t                 count,
    _Out_ uint64_t*                prp1,
    _Out_ uint64_t*                prp2,
    _Out_ const char**             reason)
{
    __ResetList();
    *prp1 = UNTOUCHED;
    *prp2 = UNTOUCHED;
    return NvmePrpBuild(segments, count, &g_list, prp1, prp2, reason);
}

static void
__ExpectListUntouched(
    _In_ uint32_t from)
{
    for (size_t i = from; i < sizeof(g_entries) / sizeof(g_entries[0]); i++) {
        assert(g_entries[i] == UNTOUCHED);
    }
}

// A refused shape: the error, a reason, and nothing written to the list.
static void
__ExpectRefused(
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 count,
    _In_ oserr_t                  expected)
{
    uint64_t    prp1;
    uint64_t    prp2;
    const char* reason = NULL;

    assert(__Build(segments, count, &prp1, &prp2, &reason) == expected);
    assert(reason != NULL && reason[0] != '\0');
    __ExpectListUntouched(0);
}

static void
__TestSmallPieces(void)
{
    uint64_t    prp1;
    uint64_t    prp2;
    const char* reason = (const char*)1;

    // One page, page aligned, and a sector inside a page.
    struct DMASegment page[] = { { 0x100000, PAGE } };
    assert(__Build(page, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x100000 && prp2 == 0 && reason == NULL);
    __ExpectListUntouched(0);

    struct DMASegment sector[] = { { 0x100600, 512 } };
    assert(__Build(sector, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x100600 && prp2 == 0);

    // Two pages in one segment with an offset: PRP2 is the next page.
    struct DMASegment across[] = { { 0x200200, PAGE } };
    assert(__Build(across, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x200200 && prp2 == 0x201000);
    __ExpectListUntouched(0);

    // Two pages in two segments that are not next to each other: PRP2 is the
    // second segment, not the page after the first.
    struct DMASegment split[] = { { 0x300800, 0x800 }, { 0x900000, 0x400 } };
    assert(__Build(split, 2, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x300800 && prp2 == 0x900000);
    __ExpectListUntouched(0);
    puts("NVMe PRP: one page, a sector, two pages in one and in two segments passed");
}

static void
__TestLists(void)
{
    uint64_t    prp1;
    uint64_t    prp2;
    const char* reason;

    // Four whole pages: PRP1 and a list of three.
    struct DMASegment four[] = { { 0x400000, 4 * PAGE } };
    assert(__Build(four, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x400000 && prp2 == LIST_ADDRESS);
    assert(g_entries[0] == 0x401000 && g_entries[1] == 0x402000 && g_entries[2] == 0x403000);
    __ExpectListUntouched(3);

    // A first segment with an offset: 8 KiB from 0x200 touches three pages.
    struct DMASegment offset[] = { { 0x500200, 2 * PAGE } };
    assert(__Build(offset, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x500200 && prp2 == LIST_ADDRESS);
    assert(g_entries[0] == 0x501000 && g_entries[1] == 0x502000);
    __ExpectListUntouched(2);

    // Three segments, the inner ones on page boundaries, in buffer order.
    struct DMASegment three[] = { { 0x600C00, 0x400 }, { 0xA00000, 2 * PAGE }, { 0x700000, 0x200 } };
    assert(__Build(three, 3, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x600C00 && prp2 == LIST_ADDRESS);
    assert(g_entries[0] == 0xA00000 && g_entries[1] == 0xA01000 && g_entries[2] == 0x700000);
    __ExpectListUntouched(3);

    // A list that fills its slot: 512 KiB from 0x200 touches 129 pages,
    // PRP1 and 128 entries.
    struct DMASegment full[] = { { 0x1000200, 128 * PAGE } };
    assert(__Build(full, 1, &prp1, &prp2, &reason) == OS_EOK);
    assert(prp1 == 0x1000200 && prp2 == LIST_ADDRESS);
    for (uint32_t i = 0; i < LIST_ENTRIES; i++) {
        assert(g_entries[i] == 0x1001000 + (uint64_t)i * PAGE);
    }
    __ExpectListUntouched(LIST_ENTRIES);
    puts("NVMe PRP: lists for whole pages, an offset, three segments and a full slot passed");
}

static void
__TestRefused(void)
{
    struct DMASegment none[] = { { 0x100000, PAGE } };
    __ExpectRefused(none, 0, OS_EINVALPARAMS);

    struct DMASegment empty[] = { { 0x100000, PAGE }, { 0x200000, 0 } };
    __ExpectRefused(empty, 2, OS_EINVALPARAMS);

    // PRP1 must be four byte aligned.
    struct DMASegment unaligned[] = { { 0x100002, 512 } };
    __ExpectRefused(unaligned, 1, OS_ENOTSUPPORTED);

    // An inner segment that does not start on a page boundary.
    struct DMASegment innerStart[] = { { 0x100000, PAGE }, { 0x200200, PAGE }, { 0x300000, PAGE } };
    __ExpectRefused(innerStart, 3, OS_ENOTSUPPORTED);

    // The last segment does not start on a page boundary.
    struct DMASegment lastStart[] = { { 0x100000, PAGE }, { 0x200200, 0x200 } };
    __ExpectRefused(lastStart, 2, OS_ENOTSUPPORTED);

    // A segment before the last that does not end on a page boundary.
    struct DMASegment innerEnd[] = { { 0x100000, 0x800 }, { 0x200000, PAGE } };
    __ExpectRefused(innerEnd, 2, OS_ENOTSUPPORTED);

    // A list longer than its slot: 129 entries.
    struct DMASegment tooLong[] = { { 0x1000200, 129 * PAGE } };
    __ExpectRefused(tooLong, 1, OS_ENOTSUPPORTED);

    // A list that would cross a page boundary: 0xC08 + 128 * 8 > 4096.
    {
        uint64_t    prp1;
        uint64_t    prp2;
        const char* reason = NULL;

        __ResetList();
        g_list.Address = 0x7F0000C08ULL;
        assert(NvmePrpBuild(&(struct DMASegment) { 0x1000200, 128 * PAGE }, 1, &g_list, &prp1, &prp2, &reason)
               == OS_ENOTSUPPORTED);
        assert(reason != NULL && strstr(reason, "cross a page") != NULL);
        __ExpectListUntouched(0);
    }

    // A list address that is not eight byte aligned, for a short list that
    // stays inside its page.
    {
        uint64_t    prp1;
        uint64_t    prp2;
        const char* reason = NULL;

        __ResetList();
        g_list.Address = 0x7F0000404ULL;
        assert(NvmePrpBuild(&(struct DMASegment) { 0x400000, 4 * PAGE }, 1, &g_list, &prp1, &prp2, &reason)
               == OS_ENOTSUPPORTED);
        assert(reason != NULL && strstr(reason, "eight byte") != NULL);
        __ExpectListUntouched(0);
    }
    puts("NVMe PRP: no segments, an empty segment, PRP1 off four bytes, inner segments off pages, "
         "a list longer than its slot, a misaligned list and a list across a page refused passed");
}

int
main(void)
{
    __TestSmallPieces();
    __TestLists();
    __TestRefused();
    return 0;
}
