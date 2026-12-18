/**
 * Host tests for the packet layer: identities, storage, construction, sharing,
 * external storage returns, resource exhaustion and a model based fuzz run.
 * They compile the production sources and include the private header to
 * inspect pools and to place generations and counts near their limits.
 */

#include "net_test.h"
#include "base/packet/packet-private.h"
#include "base/packet/cursor.h"

#define MODEL_MAX 8192

static NetPacketConfig_t
SmallConfig(void)
{
    NetPacketConfig_t config = {
        .MaxPackets = 16,
        .MaxExternal = 4,
        .MaxPacketBytes = 4096,
        .BlockPoolCount = 3,
        .BlockPools = { { 64, 8 }, { 256, 4 }, { 1024, 2 } }
    };
    return config;
}

static NetPacketContext_t*
NewContext(
    const NetPacketConfig_t* config)
{
    NetPacketContext_t* context;
    CHECK_OK(NetPacketContextCreate(config, &context));
    return context;
}

// Everything must be back in its pool, and every gauge must be zero.
static void
CheckPoolsFull(
    NetPacketContext_t* context)
{
    NetPacketStats_t stats;
    uint32_t         i;

    NetPacketGetStats(context, &stats);
    CHECK(stats.PacketsInUse == 0);
    CHECK(stats.InternalBlocksInUse == 0);
    CHECK(stats.InternalBytesInUse == 0);
    CHECK(stats.ExternalInUse == 0);
    for (i = 0; i < context->Config.BlockPoolCount; i++) {
        CHECK(context->FreeBlocks[i].Count == context->Config.BlockPools[i].BlockCount);
    }
    CHECK(context->FreeExternals.Count == context->Config.MaxExternal);
}

static void
FillPattern(
    uint8_t* bytes,
    size_t   length,
    uint8_t  seed)
{
    size_t i;
    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(seed + i * 7);
    }
}

// Returns the storage record behind one slice of a packet.
static NetStorage_t*
SliceStorage(
    NetPacketContext_t*   context,
    const NetPacketRef_t* ref,
    uint32_t              index)
{
    return &context->Storage[context->Packets[ref->Slot].Slices[index].Storage];
}

// Reads the bytes of any packet, builder or sealed, and compares them.
static void
CheckBytes(
    NetPacketContext_t*   context,
    const NetPacketRef_t* ref,
    const uint8_t*        expected,
    uint32_t              length)
{
    uint8_t      actual[MODEL_MAX];
    NetPacket_t* packet;
    uint32_t     reported;

    CHECK_OK(NetPacketResolve(context, ref, &packet));
    CHECK_OK(NetPacketGetLength(context, ref, &reported));
    CHECK(reported == length);
    CHECK(length <= sizeof(actual));
    CHECK_OK(NetPacketValidate(context, ref));
    if (length != 0) {
        CHECK_OK(NetPacketCopyOut(context, packet, 0, length, actual));
        CHECK(memcmp(actual, expected, length) == 0);
    }
}

static void
TestEmptyAndStaleReferences(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketContext_t* other = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacketRef_t      copy;
    NetPacketRef_t      foreign = NET_PACKET_REF_INVALID;
    uint32_t            length;

    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK(NetPacketRefIsValid(&ref));
    CHECK_OK(NetPacketGetLength(context, &ref, &length));
    CHECK(length == 0);
    CHECK(context->Packets[ref.Slot].SliceCount == 0);
    CHECK_OK(NetPacketSeal(context, &ref));
    CHECK_OK(NetPacketValidate(context, &ref));

    // Creating needs an invalid output reference.
    copy = ref;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCreate(context, 0, &copy));

    // The same value from another context is not accepted.
    CHECK_OK(NetPacketCreate(other, 0, &foreign));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketGetLength(context, &foreign, &length));
    CHECK_OK(NetPacketRelease(other, &foreign));

    // Release clears the reference, and the copy is stale afterwards.
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK(!NetPacketRefIsValid(&ref));
    CHECK_STATUS(OS_ENOENT, NetPacketRelease(context, &copy));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketRelease(context, &ref));
    CHECK_STATUS(OS_ENOENT, NetPacketGetLength(context, &copy, &length));

    // A new packet reuses the slot with a different generation.
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK(ref.Slot == copy.Slot && ref.Generation != copy.Generation);
    CHECK_STATUS(OS_ENOENT, NetPacketGetLength(context, &copy, &length));

    CHECK_STATUS(OS_EBUSY, NetPacketContextDestroy(context));
    CHECK_OK(NetPacketRelease(context, &ref));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
    CHECK_OK(NetPacketContextDestroy(other));
}

static void
TestConfigValidation(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NULL;

    config.BlockPools[1].BlockSize = 64;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    config = SmallConfig();
    config.BlockPoolCount = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    config = SmallConfig();
    config.MaxPackets = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    config = SmallConfig();
    config.BlockPools[2].BlockCount = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));

    // Data packets must keep some of every pool.
    config = SmallConfig();
    config.ControlPackets = config.MaxPackets;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    config = SmallConfig();
    config.ControlBlocks[1] = config.BlockPools[1].BlockCount;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    config = SmallConfig();
    config.BlockPoolCount = 2;
    config.ControlBlocks[2] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketContextCreate(&config, &context));
    CHECK(context == NULL);

    NetPacketConfigDefault(&config);
    CHECK_OK(NetPacketContextCreate(&config, &context));
    CHECK_OK(NetPacketContextDestroy(context));
}

// Appends one small chunk to each builder in turn until the pools refuse, and
// returns how many chunks were taken. A small chunk uses one block, and moves
// to a block pool with larger blocks once the smaller ones are used up.
static uint32_t
FillBlocks(
    NetPacketContext_t* context,
    NetPacketRef_t*     builders,
    uint32_t            count,
    const uint8_t*      bytes)
{
    uint32_t taken = 0;

    while (taken < count) {
        oserr_t oserr = NetPacketAppendCopy(context, &builders[taken], bytes, 64);
        if (oserr == OS_EBUSY) {
            break;
        }
        CHECK_STATUS(OS_EOK, oserr);
        taken++;
    }
    return taken;
}

// Data packets use every descriptor and block they are allowed to, and a
// control packet can still be built, filled, sealed and cloned. Control
// packets in turn cannot use more than their reserve.
static void
TestControlReserve(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context;
    NetPacketRef_t      data[16];
    NetPacketRef_t      control[16];
    NetPacketRef_t      extra = NET_PACKET_REF_INVALID;
    NetPacketRef_t      clone = NET_PACKET_REF_INVALID;
    NetStorageReturn_t  ret;
    NetPacketStats_t    stats;
    enum NetPacketClass packetClass;
    uint8_t             bytes[1024];
    uint32_t            dataCount = 0;
    uint32_t            controlCount;
    uint32_t            i;

    config.ControlPackets = 4;
    config.ControlBlocks[0] = 2;
    config.ControlBlocks[1] = 1;
    context = NewContext(&config);
    FillPattern(bytes, sizeof(bytes), 5);

    // Data descriptors stop before the reserved ones.
    for (i = 0; i < config.MaxPackets; i++) {
        data[i] = NET_PACKET_REF_INVALID;
        if (NetPacketCreate(context, 0, &data[i]) != OS_EOK) {
            break;
        }
        dataCount++;
    }
    CHECK(dataCount == config.MaxPackets - config.ControlPackets);
    CHECK_STATUS(OS_EBUSY, NetPacketCreate(context, 0, &extra));
    CHECK(!NetPacketRefIsValid(&extra));

    // Data blocks stop before the reserved ones, in every block pool.
    CHECK(FillBlocks(context, data, dataCount, bytes) == 6 + 3 + 2);
    CHECK(context->FreeBlocks[0].Count == config.ControlBlocks[0]);
    CHECK(context->FreeBlocks[1].Count == config.ControlBlocks[1]);
    CHECK(context->FreeBlocks[2].Count == 0);
    CHECK_STATUS(OS_EBUSY, NetPacketPrependCopy(context, &data[dataCount - 1], bytes, 8));

    // With the data pools used up, a control packet is built and sent on.
    control[0] = NET_PACKET_REF_INVALID;
    CHECK_OK(NetPacketCreateWithClass(context, NET_PACKET_CLASS_CONTROL, 16, &control[0]));
    CHECK_OK(NetPacketGetClass(context, &control[0], &packetClass));
    CHECK(packetClass == NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetPacketAppendCopy(context, &control[0], bytes, 28));
    CHECK_OK(NetPacketPrependCopy(context, &control[0], bytes, 14));
    CHECK_OK(NetPacketSeal(context, &control[0]));
    CHECK_OK(NetPacketCloneRange(context, &control[0], 0, 42, &clone));
    CHECK_OK(NetPacketGetClass(context, &clone, &packetClass));
    CHECK(packetClass == NET_PACKET_CLASS_CONTROL);
    NetPacketGetStats(context, &stats);
    CHECK(stats.ControlPacketsInUse == 2);
    CHECK_OK(NetPacketRelease(context, &clone));
    CHECK_OK(NetPacketRelease(context, &control[0]));

    for (i = 0; i < dataCount; i++) {
        CHECK_OK(NetPacketRelease(context, &data[i]));
    }
    CheckPoolsFull(context);

    // Control packets stop at their reserve while data pools are free.
    for (i = 0; i < config.ControlPackets; i++) {
        control[i] = NET_PACKET_REF_INVALID;
        CHECK_OK(NetPacketCreateWithClass(context, NET_PACKET_CLASS_CONTROL, 0, &control[i]));
    }
    CHECK_STATUS(OS_EBUSY, NetPacketCreateWithClass(context, NET_PACKET_CLASS_CONTROL, 0, &extra));
    controlCount = FillBlocks(context, control, config.ControlPackets, bytes);
    CHECK(controlCount == 2 + 1);
    CHECK(context->FreeBlocks[0].Count == config.BlockPools[0].BlockCount - 2);
    CHECK(context->FreeBlocks[2].Count == config.BlockPools[2].BlockCount);
    CHECK_STATUS(OS_EBUSY, NetPacketAppendCopy(context, &control[3], bytes, 1024));

    // Data packets still get everything that is not reserved.
    CHECK_OK(NetPacketCreate(context, 0, &data[0]));
    CHECK(FillBlocks(context, data, 1, bytes) == 1);
    CHECK_OK(NetPacketRelease(context, &data[0]));
    for (i = 0; i < config.ControlPackets; i++) {
        CHECK_OK(NetPacketRelease(context, &control[i]));
    }
    CheckPoolsFull(context);
    NetPacketGetStats(context, &stats);
    CHECK(stats.ControlPacketsInUse == 0);
    for (i = 0; i < config.BlockPoolCount; i++) {
        CHECK(context->ControlBlocksInUse[i] == 0);
    }

    // Copies keep the class of their source, imports are data.
    CHECK_OK(NetPacketCreateWithClass(context, NET_PACKET_CLASS_CONTROL, 0, &control[0]));
    CHECK_OK(NetPacketAppendCopy(context, &control[0], bytes, 20));
    CHECK_OK(NetPacketSeal(context, &control[0]));
    CHECK_OK(NetPacketCopyRange(context, &control[0], 0, 20, 0, &clone));
    CHECK_OK(NetPacketGetClass(context, &clone, &packetClass));
    CHECK(packetClass == NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetPacketRelease(context, &clone));
    CHECK_OK(NetPacketImport(context, bytes, 20, 1, &clone));
    CHECK_OK(NetPacketGetClass(context, &clone, &packetClass));
    CHECK(packetClass == NET_PACKET_CLASS_DATA);
    CHECK_OK(NetPacketRelease(context, &clone));
    CHECK_OK(NetPacketRelease(context, &control[0]));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCreateWithClass(context, (enum NetPacketClass)7, 0, &extra));

    CHECK_OK(NetStorageNextReturn(context, 0, &ret));
    CHECK_OK(NetStorageCompleteReturn(context, &ret));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));

    // A context without a reserve cannot build control packets.
    config = SmallConfig();
    context = NewContext(&config);
    CHECK_STATUS(OS_EBUSY, NetPacketCreateWithClass(context, NET_PACKET_CLASS_CONTROL, 0, &extra));
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestBuildReadAndHeaders(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    uint8_t             payload[300];
    uint8_t             header[14];
    uint8_t             expected[400];
    uint8_t             out[400];
    uint32_t            length = 0;

    FillPattern(payload, sizeof(payload), 3);
    FillPattern(header, sizeof(header), 90);

    // 300 bytes need more than one 256 byte block when headroom is reserved.
    CHECK_OK(NetPacketCreate(context, 32, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, payload, sizeof(payload)));
    memcpy(expected, payload, sizeof(payload));
    length = sizeof(payload);
    CheckBytes(context, &ref, expected, length);

    // Headroom of the first block takes the header without a new slice.
    {
        uint32_t slices = context->Packets[ref.Slot].SliceCount;
        CHECK_OK(NetPacketPrependCopy(context, &ref, header, sizeof(header)));
        CHECK(context->Packets[ref.Slot].SliceCount == slices);
    }
    memmove(expected + sizeof(header), expected, length);
    memcpy(expected, header, sizeof(header));
    length += sizeof(header);
    CheckBytes(context, &ref, expected, length);

    // More than the remaining headroom needs a new first slice.
    {
        uint8_t big[64];
        uint32_t slices = context->Packets[ref.Slot].SliceCount;
        FillPattern(big, sizeof(big), 11);
        CHECK_OK(NetPacketPrependCopy(context, &ref, big, sizeof(big)));
        CHECK(context->Packets[ref.Slot].SliceCount == slices + 1);
        memmove(expected + sizeof(big), expected, length);
        memcpy(expected, big, sizeof(big));
        length += sizeof(big);
        CheckBytes(context, &ref, expected, length);
    }

    CHECK_OK(NetPacketSeal(context, &ref));
    CHECK_OK(NetPacketCopyTo(context, &ref, 0, length, out, sizeof(out)));
    CHECK(memcmp(out, expected, length) == 0);
    // An empty range is fine anywhere inside the packet. A range that ends
    // past the packet is refused, also when its start is far outside.
    CHECK_OK(NetPacketCopyTo(context, &ref, 5, 0, out, sizeof(out)));
    CHECK_STATUS(OS_EBUFFER, NetPacketCopyTo(context, &ref, 1, length, out, sizeof(out)));
    CHECK_STATUS(OS_EBUFFER, NetPacketCopyTo(context, &ref, UINT32_MAX, 1, out, sizeof(out)));

    // A sealed packet cannot change.
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketAppendCopy(context, &ref, payload, 1));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketPrependCopy(context, &ref, payload, 1));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketWrite(context, &ref, 0, payload, 1));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketSeal(context, &ref));

    CHECK_OK(NetPacketRelease(context, &ref));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestPrependIntoEmptyBuilder(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    uint8_t             a[20];
    uint8_t             b[20];
    uint8_t             expected[40];

    FillPattern(a, sizeof(a), 1);
    FillPattern(b, sizeof(b), 100);

    // Two prepends into an empty builder share one block when headroom allows.
    CHECK_OK(NetPacketCreate(context, 40, &ref));
    CHECK_OK(NetPacketPrependCopy(context, &ref, a, sizeof(a)));
    CHECK_OK(NetPacketPrependCopy(context, &ref, b, sizeof(b)));
    CHECK(context->Packets[ref.Slot].SliceCount == 1);
    memcpy(expected, b, sizeof(b));
    memcpy(expected + sizeof(b), a, sizeof(a));
    CheckBytes(context, &ref, expected, sizeof(expected));
    CHECK_OK(NetPacketRelease(context, &ref));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestPrependClassFallback(void)
{
    NetPacketConfig_t config = {
        .MaxPackets = 16, .ControlPackets = 8, .MaxPacketBytes = 4096,
        .BlockPoolCount = 3, .BlockPools = { { 64, 3 }, { 256, 3 }, { 1024, 3 } },
        .ControlBlocks = { 1, 1, 1 }
    };
    uint8_t             bytes[1024];
    enum NetPacketClass packetClass;
    uint32_t            exhausted;

    FillPattern(bytes, sizeof(bytes), 23);
    for (packetClass = NET_PACKET_CLASS_DATA; packetClass <= NET_PACKET_CLASS_CONTROL; packetClass++) {
        for (exhausted = 1; exhausted <= config.BlockPoolCount; exhausted++) {
            NetPacketContext_t* context = NewContext(&config);
            NetPacketRef_t      held[6];
            NetPacketRef_t      header = NET_PACKET_REF_INVALID;
            NetPacketStats_t    before;
            NetPacketStats_t    after;
            uint32_t            count = 0;
            uint32_t            perClass = packetClass == NET_PACKET_CLASS_DATA ? 2 : 1;
            uint32_t            i;
            uint32_t            j;

            // Consume the blocks this packet class may use, leaving the other
            // class's blocks free in each exhausted block pool.
            for (i = 0; i < exhausted; i++) {
                for (j = 0; j < perClass; j++) {
                    held[count] = NET_PACKET_REF_INVALID;
                    CHECK_OK(NetPacketCreateWithClass(context, packetClass, 0, &held[count]));
                    CHECK_OK(NetPacketAppendCopy(context, &held[count], bytes, config.BlockPools[i].BlockSize));
                    count++;
                }
            }
            CHECK_OK(NetPacketCreateWithClass(context, packetClass, 32, &header));
            if (exhausted < config.BlockPoolCount) {
                NetPacket_t* packet;
                NetStorage_t* storage;

                CHECK_OK(NetPacketPrependCopy(context, &header, bytes, 14));
                packet = &context->Packets[header.Slot];
                storage = &context->Storage[packet->Slices[0].Storage];
                CHECK(storage->BlockPool == exhausted);
                CHECK(storage->Control == (packetClass == NET_PACKET_CLASS_CONTROL));
                CHECK(packet->Slices[0].Offset == 18);
                CheckBytes(context, &header, bytes, 14);
            } else {
                NetPacketGetStats(context, &before);
                CHECK_STATUS(OS_EBUSY, NetPacketPrependCopy(context, &header, bytes, 14));
                NetPacketGetStats(context, &after);
                CHECK(memcmp(&before, &after, sizeof(before)) == 0);
                CheckBytes(context, &header, bytes, 0);
            }
            CHECK_OK(NetPacketRelease(context, &header));
            for (i = 0; i < count; i++) {
                CHECK_OK(NetPacketRelease(context, &held[i]));
            }
            CheckPoolsFull(context);
            CHECK_OK(NetPacketContextDestroy(context));
        }
    }
}

static void
TestSharingAndWriteRules(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    NetPacketRef_t      frame = NET_PACKET_REF_INVALID;
    uint8_t             body[100];
    uint8_t             header[8];
    uint8_t             expected[108];
    uint8_t             patch[4] = { 1, 2, 3, 4 };
    NetPacketStats_t    before;
    NetPacketStats_t    after;
    NetStorage_t*       headerBlock;

    FillPattern(body, sizeof(body), 5);
    FillPattern(header, sizeof(header), 60);

    // A block is writable while its packet is built and read-only once the
    // packet is sealed.
    CHECK_OK(NetPacketCreate(context, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(context, &payload, body, sizeof(body)));
    CHECK(SliceStorage(context, &payload, 0)->State == NET_STORAGE_WRITABLE);
    CHECK_OK(NetPacketSeal(context, &payload));
    CHECK(SliceStorage(context, &payload, 0)->State == NET_STORAGE_READ_ONLY);

    // The frame is a private header plus the shared payload.
    CHECK_OK(NetPacketCreate(context, 16, &frame));
    CHECK_OK(NetPacketAppendRange(context, &frame, &payload, 0, sizeof(body)));
    CHECK_OK(NetPacketPrependCopy(context, &frame, header, sizeof(header)));
    memcpy(expected, header, sizeof(header));
    memcpy(expected + sizeof(header), body, sizeof(body));
    CheckBytes(context, &frame, expected, sizeof(expected));
    headerBlock = SliceStorage(context, &frame, 0);
    CHECK(headerBlock->State == NET_STORAGE_WRITABLE);
    CHECK(SliceStorage(context, &frame, 1)->State == NET_STORAGE_READ_ONLY);

    // The header is private and writable. The shared payload is not.
    CHECK_OK(NetPacketWrite(context, &frame, 0, patch, sizeof(patch)));
    memcpy(expected, patch, sizeof(patch));
    CheckBytes(context, &frame, expected, sizeof(expected));
    CHECK_STATUS(OS_EPERMISSIONS, NetPacketWrite(context, &frame, sizeof(header), patch, sizeof(patch)));
    // A write that starts in the header and ends in the payload is refused whole.
    CHECK_STATUS(OS_EPERMISSIONS, NetPacketWrite(context, &frame, 6, patch, sizeof(patch)));
    CheckBytes(context, &frame, expected, sizeof(expected));
    CHECK_STATUS(OS_EBUFFER, NetPacketWrite(context, &frame, sizeof(expected) - 2, patch, sizeof(patch)));

    // A builder is no source, and nothing is changed by trying.
    NetPacketGetStats(context, &before);
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketAppendRange(context, &frame, &frame, 0, 1));
    NetPacketGetStats(context, &after);
    CHECK(memcmp(&before, &after, sizeof(before)) == 0);

    // Sealing freezes the header, so no later write can reach it.
    CHECK_OK(NetPacketSeal(context, &frame));
    CHECK(headerBlock->State == NET_STORAGE_READ_ONLY);
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketWrite(context, &frame, 0, patch, sizeof(patch)));

    // Dropping the frame leaves the payload view intact.
    CHECK_OK(NetPacketRelease(context, &frame));
    CHECK(headerBlock->State == NET_STORAGE_FREE);
    CHECK(SliceStorage(context, &payload, 0)->State == NET_STORAGE_READ_ONLY);
    CheckBytes(context, &payload, body, sizeof(body));

    // Appended payload stays read-only, even if its only other user goes away.
    CHECK_OK(NetPacketCreate(context, 0, &frame));
    CHECK_OK(NetPacketAppendRange(context, &frame, &payload, 0, sizeof(body)));
    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_STATUS(OS_EPERMISSIONS, NetPacketWrite(context, &frame, 0, patch, sizeof(patch)));
    CHECK_OK(NetPacketRelease(context, &frame));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestCloneAndReleasePermutations(void)
{
    static const int orders[6][3] = {
        { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 }
    };
    uint8_t body[500];
    int     order;

    FillPattern(body, sizeof(body), 9);
    for (order = 0; order < 6; order++) {
        NetPacketConfig_t   config = SmallConfig();
        NetPacketContext_t* context = NewContext(&config);
        NetPacketRef_t      refs[3] = { NET_PACKET_REF_INVALID, NET_PACKET_REF_INVALID, NET_PACKET_REF_INVALID };
        NetPacketRef_t      original = NET_PACKET_REF_INVALID;
        int                 i;

        CHECK_OK(NetPacketCreate(context, 0, &original));
        CHECK_OK(NetPacketAppendCopy(context, &original, body, sizeof(body)));
        CHECK_OK(NetPacketSeal(context, &original));
        CHECK_OK(NetPacketCloneRange(context, &original, 0, sizeof(body), &refs[0]));
        CHECK_OK(NetPacketCloneRange(context, &original, 10, 300, &refs[1]));
        CHECK_OK(NetPacketCloneRange(context, &refs[1], 5, 100, &refs[2]));
        CheckBytes(context, &refs[0], body, sizeof(body));
        CheckBytes(context, &refs[1], body + 10, 300);
        CheckBytes(context, &refs[2], body + 15, 100);

        // Release the original first, the views keep the bytes alive.
        CHECK_OK(NetPacketRelease(context, &original));
        for (i = 0; i < 3; i++) {
            int index = orders[order][i];
            CHECK_OK(NetPacketRelease(context, &refs[index]));
            // The block lives until the last view is gone.
            CHECK((i < 2) == (context->Stats.InternalBlocksInUse != 0));
        }
        CheckPoolsFull(context);
        CHECK_OK(NetPacketContextDestroy(context));
    }
}

static void
TestRepeatedSlices(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    NetPacketRef_t      doubled = NET_PACKET_REF_INVALID;
    NetPacketRef_t      view = NET_PACKET_REF_INVALID;
    uint8_t             body[50];
    uint8_t             expected[150];
    NetStorage_t*       storage;

    FillPattern(body, sizeof(body), 21);
    CHECK_OK(NetPacketCreate(context, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(context, &payload, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &payload));

    // Three slices of one block, two of them overlapping the same bytes.
    CHECK_OK(NetPacketCreate(context, 0, &doubled));
    CHECK_OK(NetPacketAppendRange(context, &doubled, &payload, 0, 50));
    CHECK_OK(NetPacketAppendRange(context, &doubled, &payload, 0, 50));
    CHECK_OK(NetPacketAppendRange(context, &doubled, &payload, 25, 25));
    CHECK_OK(NetPacketSeal(context, &doubled));
    memcpy(expected, body, 50);
    memcpy(expected + 50, body, 50);
    memcpy(expected + 100, body + 25, 25);
    CheckBytes(context, &doubled, expected, 125);

    storage = &context->Storage[context->Packets[payload.Slot].Slices[0].Storage];
    CHECK(storage->References == 4);

    CHECK_OK(NetPacketCloneRange(context, &doubled, 40, 80, &view));
    CHECK(storage->References == 7);
    CHECK_OK(NetPacketRelease(context, &doubled));
    CHECK(storage->References == 4);
    CHECK_OK(NetPacketRelease(context, &view));
    CHECK_OK(NetPacketRelease(context, &payload));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestExternalStorage(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      imported = NET_PACKET_REF_INVALID;
    NetPacketRef_t      clone = NET_PACKET_REF_INVALID;
    NetPacketRef_t      builder = NET_PACKET_REF_INVALID;
    NetStorageReturn_t  ret;
    NetStorageReturn_t  second;
    NetStorage_t*       record;
    uint8_t             frame[128];
    uint8_t             patch = 1;
    uint64_t            deadline;

    FillPattern(frame, sizeof(frame), 40);

    CHECK_STATUS(OS_EINVALPARAMS, NetPacketImport(context, NULL, 10, 1, &imported));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketImport(context, frame, 0, 1, &imported));
    CHECK_STATUS(OS_EBUFFER, NetPacketImport(context, frame, config.MaxPacketBytes + 1, 1, &imported));
    CheckPoolsFull(context);

    CHECK_OK(NetPacketImport(context, frame, sizeof(frame), 0xABCD, &imported));
    record = SliceStorage(context, &imported, 0);
    CHECK(record->External && record->State == NET_STORAGE_READ_ONLY);
    CheckBytes(context, &imported, frame, sizeof(frame));
    CHECK_OK(NetPacketCloneRange(context, &imported, 10, 20, &clone));
    CheckBytes(context, &clone, frame + 10, 20);

    // External bytes are never writable, even through a builder.
    CHECK_OK(NetPacketCreate(context, 0, &builder));
    CHECK_OK(NetPacketAppendRange(context, &builder, &imported, 0, 16));
    CHECK_STATUS(OS_EPERMISSIONS, NetPacketWrite(context, &builder, 0, &patch, 1));
    CHECK_OK(NetPacketRelease(context, &builder));

    // Nothing is returned while a view exists. The record stays charged.
    CHECK_OK(NetPacketRelease(context, &imported));
    CHECK_STATUS(OS_ENOENT, NetStorageNextReturn(context, 0, &ret));
    CHECK_STATUS(OS_ENOENT, NetStorageGetReturnDeadline(context, &deadline));
    CHECK(context->Stats.ExternalInUse == 1);
    CHECK(record->State == NET_STORAGE_READ_ONLY);
    CHECK_STATUS(OS_EBUSY, NetPacketContextDestroy(context));

    // The last release queues the return, and release never calls the backend.
    CHECK_OK(NetPacketRelease(context, &clone));
    CHECK(record->State == NET_STORAGE_RETURN_PENDING);
    CHECK(context->Stats.ExternalReturnPending == 1);
    CHECK_OK(NetStorageGetReturnDeadline(context, &deadline));
    CHECK(deadline == 0);

    // A result cannot be reported for a return that was not handed out yet.
    second.Storage = (uint32_t)(record - context->Storage);
    second.Generation = record->Generation;
    CHECK_STATUS(OS_EINVALPARAMS, NetStorageCompleteReturn(context, &second));
    CHECK(record->State == NET_STORAGE_RETURN_PENDING);

    CHECK_OK(NetStorageNextReturn(context, 100, &ret));
    CHECK(ret.Key == 0xABCD && ret.Attempts == 0);
    CHECK(record->State == NET_STORAGE_RETURNING);

    // The record is handed out once and the outcome must be reported once.
    CHECK_STATUS(OS_ENOENT, NetStorageNextReturn(context, 100, &second));
    CHECK_OK(NetStorageRetryReturn(context, &ret, 500));
    CHECK(record->State == NET_STORAGE_RETURN_PENDING);
    CHECK_STATUS(OS_EINVALPARAMS, NetStorageRetryReturn(context, &ret, 500));
    CHECK_STATUS(OS_EINVALPARAMS, NetStorageCompleteReturn(context, &ret));
    CHECK_STATUS(OS_ENOENT, NetStorageNextReturn(context, 499, &ret));
    CHECK_OK(NetStorageGetReturnDeadline(context, &deadline));
    CHECK(deadline == 500);
    CHECK_OK(NetStorageNextReturn(context, 500, &ret));
    CHECK(ret.Attempts == 1);
    CHECK(record->State == NET_STORAGE_RETURNING);
    CHECK_OK(NetStorageCompleteReturn(context, &ret));
    CHECK(record->State == NET_STORAGE_FREE);
    CHECK_STATUS(OS_ENOENT, NetStorageCompleteReturn(context, &ret));
    CHECK(context->Stats.ExternalReturns == 1 && context->Stats.ExternalReturnRetries == 1);
    CheckPoolsFull(context);

    // A record that was returned is a new lifetime. The old key cannot reach it.
    CHECK_OK(NetPacketImport(context, frame, sizeof(frame), 7, &imported));
    CHECK_STATUS(OS_ENOENT, NetStorageCompleteReturn(context, &ret));
    CHECK_OK(NetPacketRelease(context, &imported));
    CHECK_OK(NetStorageNextReturn(context, 0, &ret));
    CHECK_OK(NetStorageFailReturn(context, &ret));
    CHECK(context->Storage[ret.Storage].State == NET_STORAGE_RETURN_FAILED);
    CHECK_STATUS(OS_ENOENT, NetStorageFailReturn(context, &ret));
    CHECK(context->Stats.ExternalReturnFailed == 1);

    // A faulted record stays charged and is never reused.
    CHECK(context->FreeExternals.Count == config.MaxExternal - 1);
    CHECK_STATUS(OS_EBUSY, NetPacketContextDestroy(context));
    CHECK_STATUS(OS_ENOENT, NetStorageNextReturn(context, UINT64_MAX, &ret));

    // The core never frees a faulted record. The test drops its charge only to
    // give the host memory back.
    context->Stats.ExternalInUse = 0;
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestExhaustion(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      refs[16];
    NetPacketRef_t      extra = NET_PACKET_REF_INVALID;
    uint8_t             data[1024];
    uint32_t            i;

    FillPattern(data, sizeof(data), 2);

    // Descriptors.
    for (i = 0; i < config.MaxPackets; i++) {
        refs[i] = NET_PACKET_REF_INVALID;
        CHECK_OK(NetPacketCreate(context, 0, &refs[i]));
    }
    CHECK_STATUS(OS_EBUSY, NetPacketCreate(context, 0, &extra));
    CHECK(!NetPacketRefIsValid(&extra));
    for (i = 0; i < config.MaxPackets; i++) {
        CHECK_OK(NetPacketRelease(context, &refs[i]));
    }
    CheckPoolsFull(context);

    // Headroom larger than any block cannot be satisfied.
    CHECK_STATUS(OS_EBUFFER, NetPacketCreate(context, 1024, &extra));

    CHECK_OK(NetPacketContextDestroy(context));

    // A packet limit, with the packet left unchanged by the refused append.
    config.MaxPacketBytes = 200;
    context = NewContext(&config);
    CHECK_OK(NetPacketCreate(context, 0, &refs[0]));
    CHECK_OK(NetPacketAppendCopy(context, &refs[0], data, 150));
    CHECK_STATUS(OS_EBUFFER, NetPacketAppendCopy(context, &refs[0], data, 51));
    CHECK_STATUS(OS_EBUFFER, NetPacketPrependCopy(context, &refs[0], data, 51));
    CheckBytes(context, &refs[0], data, 150);
    CHECK_OK(NetPacketAppendCopy(context, &refs[0], data + 150, 50));
    CHECK_OK(NetPacketRelease(context, &refs[0]));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// An append that needs three blocks is tried with every number of free blocks.
// Each shortfall must fail with OS_EBUSY and leave the packet unchanged.
static void
TestAllocationFailurePoints(void)
{
    uint32_t held;

    for (held = 0; held <= 5; held++) {
        NetPacketConfig_t   config = {
            .MaxPackets = 16,
            .MaxExternal = 1,
            .MaxPacketBytes = 4096,
            .BlockPoolCount = 1,
            .BlockPools = { { 64, 6 } }
        };
        NetPacketContext_t* context = NewContext(&config);
        NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
        NetPacketRef_t      blockers[5];
        uint8_t             data[256];
        uint8_t             seed[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
        uint8_t             expected[210];
        uint32_t            i;
        oserr_t             status;

        FillPattern(data, sizeof(data), 8);
        CHECK_OK(NetPacketCreate(context, 0, &ref));
        CHECK_OK(NetPacketAppendCopy(context, &ref, seed, sizeof(seed)));
        for (i = 0; i < held; i++) {
            blockers[i] = NET_PACKET_REF_INVALID;
            CHECK_OK(NetPacketCreate(context, 0, &blockers[i]));
            CHECK_OK(NetPacketAppendCopy(context, &blockers[i], data, 1));
        }

        // 54 bytes fit in the first block. The other 146 need three blocks.
        status = NetPacketAppendCopy(context, &ref, data, 200);
        if (5 - held >= 3) {
            CHECK_OK(status);
            memcpy(expected, seed, sizeof(seed));
            memcpy(expected + sizeof(seed), data, 200);
            CheckBytes(context, &ref, expected, 210);
        } else {
            CHECK_STATUS(OS_EBUSY, status);
            CheckBytes(context, &ref, seed, sizeof(seed));
            CHECK(context->FreeBlocks[0].Count == 5 - held);
        }

        CHECK_OK(NetPacketRelease(context, &ref));
        for (i = 0; i < held; i++) {
            CHECK_OK(NetPacketRelease(context, &blockers[i]));
        }
        CheckPoolsFull(context);
        CHECK_OK(NetPacketContextDestroy(context));
    }
}

static void
TestSliceLimit(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context;
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    NetPacketRef_t      builder = NET_PACKET_REF_INVALID;
    uint8_t             body[32];
    uint8_t             expected[32 * NET_PACKET_MAX_SLICES];
    uint32_t            i;

    config.MaxPackets = 4;
    context = NewContext(&config);
    FillPattern(body, sizeof(body), 1);
    CHECK_OK(NetPacketCreate(context, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(context, &payload, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &payload));

    CHECK_OK(NetPacketCreate(context, 0, &builder));
    for (i = 0; i < NET_PACKET_MAX_SLICES; i++) {
        CHECK_OK(NetPacketAppendRange(context, &builder, &payload, 0, sizeof(body)));
        memcpy(expected + i * sizeof(body), body, sizeof(body));
    }
    // The ninth slice is a resource limit and changes nothing.
    CHECK_STATUS(OS_EBUFFER, NetPacketAppendRange(context, &builder, &payload, 0, sizeof(body)));
    CHECK_STATUS(OS_EBUFFER, NetPacketPrependCopy(context, &builder, body, 4));
    CHECK_STATUS(OS_EBUFFER, NetPacketAppendCopy(context, &builder, body, 4));
    CheckBytes(context, &builder, expected, sizeof(expected));

    // A compact copy lowers the slice count again.
    CHECK_OK(NetPacketSeal(context, &builder));
    {
        NetPacketRef_t compact = NET_PACKET_REF_INVALID;
        CHECK_OK(NetPacketCopyRange(context, &builder, 0, sizeof(expected), 0, &compact));
        CHECK(context->Packets[compact.Slot].SliceCount == 1);
        CheckBytes(context, &compact, expected, sizeof(expected));
        CHECK_OK(NetPacketRelease(context, &compact));
    }
    CHECK_OK(NetPacketRelease(context, &builder));
    CHECK_OK(NetPacketRelease(context, &payload));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestGenerationAndCountExhaustion(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context;
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacketRef_t      other = NET_PACKET_REF_INVALID;
    NetPacketRef_t      clone = NET_PACKET_REF_INVALID;
    NetPacketRef_t      stale;
    NetPacketRef_t      again = NET_PACKET_REF_INVALID;
    NetStorage_t*       storage;
    uint8_t             body[16] = { 0 };
    uint32_t            slot;
    uint32_t            block;

    config.MaxPackets = 3;
    context = NewContext(&config);

    // A descriptor on its last generation is retired when released. The other
    // two take over, so the table has one descriptor fewer from then on.
    context->Packets[0].Generation = UINT64_MAX;
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK(ref.Slot == 0 && ref.Generation == UINT64_MAX);
    stale = ref;
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK(context->Packets[0].State == NET_PACKET_RETIRED);
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK(ref.Slot == 1);
    CHECK_OK(NetPacketCreate(context, 0, &other));
    CHECK_STATUS(OS_EBUSY, NetPacketCreate(context, 0, &again));
    CHECK_STATUS(OS_ENOENT, NetPacketRelease(context, &stale));
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketRelease(context, &other));

    // Storage reference counts are checked before they are incremented.
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &ref));
    slot = context->Packets[ref.Slot].Slices[0].Storage;
    storage = &context->Storage[slot];
    storage->References = UINT32_MAX;
    CHECK_STATUS(OS_EOVERFLOW, NetPacketCloneRange(context, &ref, 0, 8, &clone));
    CHECK(!NetPacketRefIsValid(&clone));
    CHECK(context->Stats.PacketsInUse == 1);
    storage->References = UINT32_MAX - 1;
    CHECK_OK(NetPacketCloneRange(context, &ref, 0, 8, &clone));
    CHECK(storage->References == UINT32_MAX);
    CHECK_OK(NetPacketRelease(context, &clone));
    storage->References = 1;

    // A block on its last generation is retired when it is freed.
    block = slot;
    context->Storage[block].Generation = UINT64_MAX;
    again = ref;
    context->Packets[ref.Slot].Slices[0].Generation = UINT64_MAX;
    CHECK_OK(NetPacketRelease(context, &again));
    CHECK(context->Storage[block].State == NET_STORAGE_RETIRED);
    CHECK(context->FreeBlocks[0].Count == config.BlockPools[0].BlockCount - 1);
    CHECK(context->Stats.InternalBlocksInUse == 0);

    // The retired block is gone, but the context keeps working with the rest.
    ref = NET_PACKET_REF_INVALID;
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK(context->Packets[ref.Slot].Slices[0].Storage != block);
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestInconsistencyFaultsContext(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacketRef_t      clone = NET_PACKET_REF_INVALID;
    uint8_t             body[16] = { 0 };
    uint32_t            slot;

    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &ref));
    slot = context->Packets[ref.Slot].Slices[0].Storage;

    // A count that is lower than the number of slices cannot be released.
    context->Storage[slot].References = 0;
    CHECK_STATUS(OS_EUNKNOWN, NetPacketRelease(context, &ref));
    CHECK(NetPacketRefIsValid(&ref));
    CHECK(NetPacketContextIsFaulted(context));
    CHECK(context->Stats.Faults == 1);
    context->Storage[slot].References = 1;

    // A faulted context takes no new packets, but still lets old ones go.
    CHECK_STATUS(OS_EUNKNOWN, NetPacketCloneRange(context, &ref, 0, 4, &clone));
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketContextDestroy(context));

    // A slice length sum that does not match the packet length faults on
    // NetPacketCheckCopy before any bytes are read.
    context = NewContext(&config);
    ref = NET_PACKET_REF_INVALID;
    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &ref));
    context->Packets[ref.Slot].Slices[0].Length = 4;
    CHECK_STATUS(OS_EUNKNOWN, NetPacketCheckCopy(context, &ref, 0, sizeof(body), body, sizeof(body)));
    CHECK(NetPacketContextIsFaulted(context));
    context->Packets[ref.Slot].Slices[0].Length = sizeof(body);
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestCopyOperations(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      source = NET_PACKET_REF_INVALID;
    NetPacketRef_t      copy = NET_PACKET_REF_INVALID;
    uint8_t             body[300];
    uint8_t             out[300];
    NetBindingRef_t     binding = { { 3, 9 }, 5 };

    FillPattern(body, sizeof(body), 17);
    CHECK_OK(NetPacketCreate(context, 0, &source));
    CHECK_OK(NetPacketAppendCopy(context, &source, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &source));
    CHECK_OK(NetPacketSetOrigin(context, &source, &binding, true, 1234, NET_LINK_FRAMING_ETHERNET));
    CHECK_OK(NetPacketSetLayer(context, &source, NET_PACKET_LAYER_LINK, 0, 300));

    // A copy is writable, has no parsing metadata and keeps the origin.
    CHECK_OK(NetPacketCopyRange(context, &source, 20, 100, 8, &copy));
    {
        NetPacketMetadata_t metadata;
        uint8_t             patch = 0xEE;
        CHECK_OK(NetPacketGetMetadata(context, &copy, &metadata));
        CHECK(metadata.Binding.Interface.Generation == 9 && metadata.Binding.Generation == 5 && metadata.HasReceiveTimestamp);
        CHECK(metadata.ReceiveTimestamp == 1234);
        CHECK(!metadata.Layers[NET_PACKET_LAYER_LINK].Valid);
        CHECK_OK(NetPacketWrite(context, &copy, 0, &patch, 1));
        CheckBytes(context, &source, body, sizeof(body));
    }
    CHECK_OK(NetPacketRelease(context, &copy));

    // CheckCopy validates range and non-overlap with a target region whose
    // size may be smaller than the packet range.
    CHECK_OK(NetPacketCheckCopy(context, &source, 0, 300, out, 64));
    CHECK_OK(NetPacketCheckCopy(context, &source, 0, 0, NULL, 0));
    CHECK_STATUS(OS_EBUFFER, NetPacketCheckCopy(context, &source, 1, 300, out, sizeof(out)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCheckCopy(context, &source, 0, 10, NULL, 10));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCheckCopy(context, &source, 0, 10, out, 0));
    {
        NetStorage_t* storage = &context->Storage[context->Packets[source.Slot].Slices[0].Storage];
        CHECK_STATUS(OS_EINVALPARAMS, NetPacketCheckCopy(context, &source, 0, 10, storage->Data - 4, 8));
    }

    // CopyTo checks capacity, range and overlap with packet memory.
    CHECK_STATUS(OS_EBUFFER, NetPacketCopyTo(context, &source, 0, 300, out, 299));
    CHECK_STATUS(OS_EBUFFER, NetPacketCopyTo(context, &source, 1, 300, out, sizeof(out)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCopyTo(context, &source, 0, 10, NULL, 10));
    {
        NetStorage_t* storage = &context->Storage[context->Packets[source.Slot].Slices[0].Storage];
        CHECK_STATUS(OS_EINVALPARAMS, NetPacketCopyTo(context, &source, 0, 10, storage->Data + 100, 10));
    }
    CHECK_OK(NetPacketCopyTo(context, &source, 0, 0, NULL, 0));
    CHECK_OK(NetPacketCopyTo(context, &source, 50, 200, out, sizeof(out)));
    CHECK(memcmp(out, body + 50, 200) == 0);

    // Raw input may not point into packet storage either.
    {
        NetPacketRef_t builder = NET_PACKET_REF_INVALID;
        NetStorage_t*  storage = &context->Storage[context->Packets[source.Slot].Slices[0].Storage];
        CHECK_OK(NetPacketCreate(context, 0, &builder));
        CHECK_STATUS(OS_EINVALPARAMS, NetPacketCheckCopy(context, &builder, 0, 0, out, sizeof(out)));
        CHECK_STATUS(OS_EINVALPARAMS, NetPacketAppendCopy(context, &builder, storage->Data, 4));
        CHECK_STATUS(OS_EINVALPARAMS, NetPacketAppendCopy(context, &builder, NULL, 4));
        CHECK_OK(NetPacketAppendCopy(context, &builder, NULL, 0));
        CHECK_OK(NetPacketRelease(context, &builder));
    }

    CHECK_OK(NetPacketRelease(context, &source));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestMetadataClone(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      source = NET_PACKET_REF_INVALID;
    NetPacketRef_t      full = NET_PACKET_REF_INVALID;
    NetPacketRef_t      part = NET_PACKET_REF_INVALID;
    NetBindingRef_t     binding = { { 1, 4 }, 6 };
    NetPacketMetadata_t metadata;
    uint8_t             body[60] = { 0 };

    CHECK_OK(NetPacketCreate(context, 0, &source));
    CHECK_OK(NetPacketAppendCopy(context, &source, body, sizeof(body)));
    CHECK_OK(NetPacketSeal(context, &source));
    CHECK_OK(NetPacketSetOrigin(context, &source, &binding, false, 99, NET_LINK_FRAMING_ETHERNET));
    CHECK_OK(NetPacketSetLayer(context, &source, NET_PACKET_LAYER_NETWORK, 14, 46));
    CHECK_OK(NetPacketSetChecksum(context, &source, NET_PACKET_LAYER_NETWORK, NET_CHECKSUM_GOOD, 14, 20, 4));
    CHECK_STATUS(OS_EBUFFER, NetPacketSetLayer(context, &source, NET_PACKET_LAYER_LINK, 50, 11));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketSetLayer(context, &source, NET_PACKET_LAYER_COUNT, 0, 1));

    CHECK_OK(NetPacketGetMetadata(context, &source, &metadata));
    CHECK(!metadata.HasReceiveTimestamp && metadata.ReceiveTimestamp == 0);

    CHECK_OK(NetPacketCloneRange(context, &source, 0, 60, &full));
    CHECK_OK(NetPacketGetMetadata(context, &full, &metadata));
    CHECK(metadata.Layers[NET_PACKET_LAYER_NETWORK].Valid);
    CHECK(metadata.Checksums[NET_PACKET_LAYER_NETWORK].Verdict == NET_CHECKSUM_GOOD);

    CHECK_OK(NetPacketCloneRange(context, &source, 14, 46, &part));
    CHECK_OK(NetPacketGetMetadata(context, &part, &metadata));
    CHECK(!metadata.Layers[NET_PACKET_LAYER_NETWORK].Valid);
    CHECK(metadata.Checksums[NET_PACKET_LAYER_NETWORK].Verdict == NET_CHECKSUM_UNKNOWN);
    CHECK(metadata.Binding.Interface.Generation == 4 && metadata.Binding.Generation == 6);
    CHECK(metadata.Framing == NET_LINK_FRAMING_ETHERNET);

    // The clone has its own metadata.
    CHECK_OK(NetPacketSetLayer(context, &full, NET_PACKET_LAYER_TRANSPORT, 34, 26));
    CHECK_OK(NetPacketGetMetadata(context, &source, &metadata));
    CHECK(!metadata.Layers[NET_PACKET_LAYER_TRANSPORT].Valid);

    CHECK_OK(NetPacketRelease(context, &part));
    CHECK_OK(NetPacketRelease(context, &full));
    CHECK_OK(NetPacketRelease(context, &source));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// Parsing results describe bytes, so a builder, whose bytes and layout can still
// change, cannot carry them. After sealing they stay valid.
static void
TestMetadataNeedsSealedPacket(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacketMetadata_t metadata;
    uint8_t             body[40] = { 0 };
    uint8_t             header[14] = { 0 };

    CHECK_OK(NetPacketCreate(context, 16, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketSetLayer(context, &ref, NET_PACKET_LAYER_NETWORK, 0, 20));
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetPacketSetChecksum(context, &ref, NET_PACKET_LAYER_NETWORK, NET_CHECKSUM_GOOD, 0, 20, 4));
    CHECK_OK(NetPacketWrite(context, &ref, 0, body, 4));
    CHECK_OK(NetPacketPrependCopy(context, &ref, header, sizeof(header)));
    CHECK_OK(NetPacketSeal(context, &ref));

    // Nothing was recorded, so nothing can refer to the old origin of the bytes.
    CHECK_OK(NetPacketGetMetadata(context, &ref, &metadata));
    CHECK(!metadata.Layers[NET_PACKET_LAYER_NETWORK].Valid);
    CHECK(metadata.Checksums[NET_PACKET_LAYER_NETWORK].Verdict == NET_CHECKSUM_UNKNOWN);
    CHECK_OK(NetPacketSetLayer(context, &ref, NET_PACKET_LAYER_NETWORK, 14, 20));
    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestUninitializedBytesAreNotExposed(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacket_t*        packet;
    uint8_t             body[10];
    uint8_t             out[64];
    uint32_t            i;
    const uint8_t*      data;
    uint32_t            span;

    // Fill every block with a marker, so reserved bytes are recognizable.
    for (i = 0; i < config.BlockPoolCount; i++) {
        memset(context->Arena[i], 0xA5, (size_t)config.BlockPools[i].BlockSize * config.BlockPools[i].BlockCount);
    }
    FillPattern(body, sizeof(body), 33);

    CHECK_OK(NetPacketCreate(context, 40, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    CHECK_OK(NetPacketResolve(context, &ref, &packet));
    CHECK_OK(NetPacketCopyOut(context, packet, 0, sizeof(body), out));
    CHECK(memcmp(out, body, sizeof(body)) == 0);

    // Spans stop at the initialized range.
    CHECK_OK(NetPacketSpanAt(context, packet, 0, sizeof(body), NULL, &data, &span));
    CHECK(span == sizeof(body));
    CHECK_STATUS(OS_EBUFFER, NetPacketSpanAt(context, packet, 0, sizeof(body) + 1, NULL, &data, &span));
    CHECK_STATUS(OS_EBUFFER, NetPacketSpanAt(context, packet, sizeof(body), sizeof(body), NULL, &data, &span));

    CHECK_OK(NetPacketRelease(context, &ref));
    CHECK_OK(NetPacketContextDestroy(context));
}

typedef struct ModelPacket {
    NetPacketRef_t Ref;
    bool           Sealed;
    uint32_t       Length;
    uint8_t        Bytes[MODEL_MAX];
} ModelPacket_t;

#define MODEL_SLOTS 6

static void
CheckModel(
    NetPacketContext_t* context,
    ModelPacket_t*      model)
{
    uint32_t i;
    for (i = 0; i < MODEL_SLOTS; i++) {
        if (NetPacketRefIsValid(&model[i].Ref)) {
            CheckBytes(context, &model[i].Ref, model[i].Bytes, model[i].Length);
        }
    }
}

// Runs random operations against a simple contiguous model. After every step
// each packet must match its model, and a failed step must change nothing.
static void
RunFuzz(
    uint64_t seed,
    uint32_t steps)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 10,
        .MaxExternal = 2,
        .MaxPacketBytes = 1200,
        .BlockPoolCount = 3,
        .BlockPools = { { 32, 6 }, { 128, 4 }, { 512, 2 } }
    };
    NetPacketContext_t* context = NewContext(&config);
    ModelPacket_t*      model = calloc(MODEL_SLOTS, sizeof(ModelPacket_t));
    uint8_t             scratch[700];
    uint64_t            state = seed;
    uint32_t            step;
    uint32_t            i;

    CHECK(model != NULL);
    for (i = 0; i < config.BlockPoolCount; i++) {
        memset(context->Arena[i], 0xA5, (size_t)config.BlockPools[i].BlockSize * config.BlockPools[i].BlockCount);
    }

    for (step = 0; step < steps; step++) {
        uint32_t       slot = NetTestRandom(&state) % MODEL_SLOTS;
        uint32_t       other = NetTestRandom(&state) % MODEL_SLOTS;
        ModelPacket_t* m = &model[slot];
        ModelPacket_t* o = &model[other];
        uint32_t       length = NetTestRandom(&state) % 300;
        uint32_t       offset;
        oserr_t        status;

        FillPattern(scratch, sizeof(scratch), (uint8_t)NetTestRandom(&state));
        switch (NetTestRandom(&state) % 9) {
            case 0: // create
                if (!NetPacketRefIsValid(&m->Ref)) {
                    status = NetPacketCreate(context, NetTestRandom(&state) % 100, &m->Ref);
                    if (status == OS_EOK) {
                        m->Sealed = false;
                        m->Length = 0;
                    } else {
                        CHECK(status == OS_EBUSY);
                    }
                }
                break;
            case 1: // append
                if (NetPacketRefIsValid(&m->Ref) && !m->Sealed) {
                    status = NetPacketAppendCopy(context, &m->Ref, scratch, length);
                    if (status == OS_EOK) {
                        memcpy(m->Bytes + m->Length, scratch, length);
                        m->Length += length;
                    } else {
                        CHECK(status == OS_EBUSY || status == OS_EBUFFER);
                    }
                }
                break;
            case 2: // prepend
                if (NetPacketRefIsValid(&m->Ref) && !m->Sealed) {
                    status = NetPacketPrependCopy(context, &m->Ref, scratch, length);
                    if (status == OS_EOK) {
                        memmove(m->Bytes + length, m->Bytes, m->Length);
                        memcpy(m->Bytes, scratch, length);
                        m->Length += length;
                    } else {
                        CHECK(status == OS_EBUSY || status == OS_EBUFFER);
                    }
                }
                break;
            case 3: // write
                if (NetPacketRefIsValid(&m->Ref) && !m->Sealed && m->Length != 0) {
                    offset = NetTestRandom(&state) % m->Length;
                    length = 1 + NetTestRandom(&state) % (m->Length - offset);
                    status = NetPacketWrite(context, &m->Ref, offset, scratch, length);
                    if (status == OS_EOK) {
                        memcpy(m->Bytes + offset, scratch, length);
                    } else {
                        CHECK(status == OS_EPERMISSIONS);
                    }
                }
                break;
            case 4: // seal
                if (NetPacketRefIsValid(&m->Ref) && !m->Sealed) {
                    CHECK_OK(NetPacketSeal(context, &m->Ref));
                    m->Sealed = true;
                }
                break;
            case 5: // clone a range of a sealed packet
                if (NetPacketRefIsValid(&o->Ref) && o->Sealed && !NetPacketRefIsValid(&m->Ref)) {
                    offset = NetTestRandom(&state) % (o->Length + 1);
                    length = NetTestRandom(&state) % (o->Length - offset + 1);
                    status = NetPacketCloneRange(context, &o->Ref, offset, length, &m->Ref);
                    if (status == OS_EOK) {
                        m->Sealed = true;
                        m->Length = length;
                        memcpy(m->Bytes, o->Bytes + offset, length);
                    } else {
                        CHECK(status == OS_EBUSY);
                    }
                }
                break;
            case 6: // append a range of a sealed packet by reference
                if (NetPacketRefIsValid(&m->Ref) && !m->Sealed &&
                    NetPacketRefIsValid(&o->Ref) && o->Sealed) {
                    offset = NetTestRandom(&state) % (o->Length + 1);
                    length = NetTestRandom(&state) % (o->Length - offset + 1);
                    status = NetPacketAppendRange(context, &m->Ref, &o->Ref, offset, length);
                    if (status == OS_EOK) {
                        memcpy(m->Bytes + m->Length, o->Bytes + offset, length);
                        m->Length += length;
                    } else {
                        CHECK(status == OS_EBUFFER);
                    }
                }
                break;
            case 7: // copy a range of a sealed packet into a new builder
                if (NetPacketRefIsValid(&o->Ref) && o->Sealed && !NetPacketRefIsValid(&m->Ref)) {
                    offset = NetTestRandom(&state) % (o->Length + 1);
                    length = NetTestRandom(&state) % (o->Length - offset + 1);
                    status = NetPacketCopyRange(context, &o->Ref, offset, length, NetTestRandom(&state) % 40, &m->Ref);
                    if (status == OS_EOK) {
                        m->Sealed = false;
                        m->Length = length;
                        memcpy(m->Bytes, o->Bytes + offset, length);
                    } else {
                        CHECK(status == OS_EBUSY || status == OS_EBUFFER);
                    }
                }
                break;
            default: // release
                if (NetPacketRefIsValid(&m->Ref)) {
                    CHECK_OK(NetPacketRelease(context, &m->Ref));
                    m->Length = 0;
                }
                break;
        }
        CheckModel(context, model);
        CHECK(!NetPacketContextIsFaulted(context));
    }

    for (i = 0; i < MODEL_SLOTS; i++) {
        if (NetPacketRefIsValid(&model[i].Ref)) {
            CHECK_OK(NetPacketRelease(context, &model[i].Ref));
        }
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
    free(model);
}

// Discarding gives up a packet like a release. A reference that cannot be
// released is only logged, and nothing else changes.
static void
TestDiscard(void)
{
    NetPacketConfig_t   config = SmallConfig();
    NetPacketContext_t* context = NewContext(&config);
    NetPacketRef_t      ref = NET_PACKET_REF_INVALID;
    NetPacketRef_t      held = NET_PACKET_REF_INVALID;
    NetPacketRef_t      stale;
    NetPacketStats_t    stats;
    uint8_t             body[16] = { 0 };

    CHECK_OK(NetPacketCreate(context, 0, &ref));
    CHECK_OK(NetPacketAppendCopy(context, &ref, body, sizeof(body)));
    stale = ref;
    NetPacketDiscard(context, &ref, "NET-TEST", "a test packet");
    CHECK(!NetPacketRefIsValid(&ref));
    CheckPoolsFull(context);

    // A stale and an invalid reference fail to release. Another packet that
    // is in use at that time is not touched.
    CHECK_OK(NetPacketCreate(context, 0, &held));
    NetPacketDiscard(context, &stale, "NET-TEST", "a stale test packet");
    NetPacketDiscard(context, &ref, "NET-TEST", "an invalid test packet");
    CHECK(!NetPacketContextIsFaulted(context));
    NetPacketGetStats(context, &stats);
    CHECK(stats.PacketsInUse == 1);

    CHECK_OK(NetPacketRelease(context, &held));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

int
main(void)
{
    uint64_t seed;

    TestConfigValidation();
    TestEmptyAndStaleReferences();
    TestDiscard();
    TestControlReserve();
    TestBuildReadAndHeaders();
    TestPrependIntoEmptyBuilder();
    TestPrependClassFallback();
    TestSharingAndWriteRules();
    TestCloneAndReleasePermutations();
    TestRepeatedSlices();
    TestExternalStorage();
    TestExhaustion();
    TestAllocationFailurePoints();
    TestSliceLimit();
    TestGenerationAndCountExhaustion();
    TestInconsistencyFaultsContext();
    TestCopyOperations();
    TestMetadataClone();
    TestMetadataNeedsSealedPacket();
    TestUninitializedBytesAreNotExposed();
    for (seed = 1; seed <= 40; seed++) {
        RunFuzz(seed, 3000);
    }
    printf("packet_test: ok\n");
    return 0;
}
