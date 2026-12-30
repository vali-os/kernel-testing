/*
 * The firmware node request (OSIOCTLREQUEST_FIRMWARE_NODE): deviced's packed
 * node description through the real request path, the libddk wrapper that
 * reads it in chunks, the checks of DeviceFirmwareNodeParse against broken
 * descriptions, and the accessors. Uses described@6000 and huge@6100 of
 * platform_fixtures.py. The descriptions with the nodes below the device
 * (version 2, DeviceFirmwareTreeRead) use the nodes of firmware_subtrees in
 * the same file.
 */

#include <ddk/devices/firmware_node.h>

// Counted by the allocation fakes in platform_bus_test.c.
static int          g_liveAllocations;
static unsigned int g_nodeAnswerChunk;
static int          g_nodeAnswerMode;

enum __NodeAnswer {
    NodeAnswerUnchanged,
    NodeAnswerLengthChanges,
    NodeAnswerEmptyChunk,
    NodeAnswerOverlongChunk,
    NodeAnswerBadVersion,
    NodeAnswerLaterRequestRefused
};

// Damages the second chunk of an answer, or the header of the first, on its
// way back to the libddk wrapper.
static void
__AnswerNode(enum OSIOCtlRequest request, void* buffer, size_t length)
{
    struct DeviceFirmwareNodeRequest* body = buffer;

    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*body));
    g_nodeAnswerChunk++;

    // The next request comes from another principal, so deviced refuses it
    // after the description was allocated.
    if (g_nodeAnswerMode == NodeAnswerLaterRequestRefused && g_nodeAnswerChunk == 1) {
        g_ioctlPrincipal = 2;
    }
    if (g_nodeAnswerMode == NodeAnswerBadVersion && body->Offset == 0) {
        body->Data[0] ^= 0xff;
    }
    if (g_nodeAnswerChunk != 2) {
        return;
    }
    if (g_nodeAnswerMode == NodeAnswerLengthChanges) {
        body->Length += 4;
    } else if (g_nodeAnswerMode == NodeAnswerEmptyChunk) {
        body->Count = 0;
    } else if (g_nodeAnswerMode == NodeAnswerOverlongChunk) {
        body->Count = body->Length;
    }
}

static oserr_t
__NodeRaw(struct PlatformEntry* entry, struct DeviceFirmwareNodeRequest* request, size_t length)
{
    return DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE, request, length);
}

// What deviced accepts and refuses in a request, before any wrapper.
static void
__FirmwareNodeRequests(struct PlatformEntry* described, struct PlatformEntry* huge)
{
    struct DeviceFirmwareNodeRequest request = { 0 };
    uint32_t                         length;

    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EOK);
    CHECK(request.Length > 3000 && request.Length <= DEVICE_FIRMWARE_NODE_MAX_LENGTH);
    CHECK(request.Count == DEVICE_FIRMWARE_NODE_CHUNK_SIZE);
    length = request.Length;

    // The last chunk is short, the end itself is empty, and past it is refused.
    // What the driver left behind the last chunk is cleared.
    request = (struct DeviceFirmwareNodeRequest) { .Offset = length - 5 };
    memset(&request.Data[0], 0xa5, sizeof(request.Data));
    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EOK && request.Count == 5);
    CHECK(request.Data[5] == 0 && request.Data[DEVICE_FIRMWARE_NODE_CHUNK_SIZE - 1] == 0);
    request = (struct DeviceFirmwareNodeRequest) { .Offset = length };
    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EOK && request.Count == 0);
    request = (struct DeviceFirmwareNodeRequest) { .Offset = length + 1 };
    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EINVALPARAMS);

    // A wrong size or a depth above the limit is refused.
    request = (struct DeviceFirmwareNodeRequest) { .Depth = DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1 };
    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EINVALPARAMS);
    request = (struct DeviceFirmwareNodeRequest) { .Depth = 0xFFFFFFFFU };
    CHECK(__NodeRaw(described, &request, sizeof(request)) == OS_EINVALPARAMS);
    request = (struct DeviceFirmwareNodeRequest) { 0 };
    CHECK(__NodeRaw(described, &request, sizeof(request) - 1) == OS_EINVALPARAMS);
    CHECK(DmHandleIoctl(1, described->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE, NULL, 0) == OS_EINVALPARAMS);

    // Only the assigned driver may ask, before preparation like any driver.
    CHECK(DmHandleIoctl(2, described->DeviceId, OSIOCTLREQUEST_FIRMWARE_NODE,
        &request, sizeof(request)) == OS_EPERMISSIONS);

    // A node whose description is larger than the limit is never handed out.
    CHECK(__NodeRaw(huge, &request, sizeof(request)) == OS_ENOTSUPPORTED);
}

// The wrapper reads all chunks, and the accessors find what the node holds.
static void
__FirmwareNodeRead(struct PlatformEntry* described, struct PlatformEntry* huge)
{
    DeviceFirmwareNode_t      node;
    DeviceFirmwareNode_t      saved;
    DeviceFirmwareNodeChild_t child;
    const uint8_t*            big;
    unsigned int              ioctls;
    uint32_t                  length;
    uint32_t                  value;
    uint32_t                  index;
    uint32_t                  count;
    int                       allocations;

    CHECK(DeviceFirmwareNodeRead(described->DeviceId, NULL) == OS_EINVALPARAMS);
    ioctls = g_ioctls;
    CHECK(DeviceFirmwareNodeRead(described->DeviceId, &node) == OS_EOK);
    CHECK(g_ioctls - ioctls == (node.Length + DEVICE_FIRMWARE_NODE_CHUNK_SIZE - 1) / DEVICE_FIRMWARE_NODE_CHUNK_SIZE);
    CHECK(g_ioctls - ioctls >= 4);
    CHECK(node.ParentAddressCells == 1 && node.ParentSizeCells == 1);
    CHECK(node.PropertyCount == 6 && node.ChildCount == 3);

    big = DeviceFirmwareNodeProperty(&node, "big", &length);
    CHECK(big != NULL && length == 3000);
    for (uint32_t i = 0; i < length; i++) {
        CHECK(big[i] == ((i * 7) & 0xff));
    }
    CHECK(DeviceFirmwareNodeProperty(&node, "compatible", NULL) != NULL);
    CHECK(DeviceFirmwareNodeProperty(&node, "missing", &length) == NULL);

    bool flag = false;
    CHECK(DeviceFirmwareNodeFlag(&node, "flag", &flag) == OS_EOK && flag);
    CHECK(DeviceFirmwareNodeFlag(&node, "missing", &flag) == OS_EOK && !flag);
    CHECK(DeviceFirmwareNodeFlag(&node, "number", &flag) == OS_EINVALPARAMS && !flag);
    CHECK(DeviceFirmwareNodeU32(&node, "number", &value) == OS_EOK && value == 7);
    CHECK(DeviceFirmwareNodeU32(&node, "missing", &value) == OS_ENOENT && value == 7);
    CHECK(DeviceFirmwareNodeU32(&node, "reg", &value) == OS_EINVALPARAMS && value == 7);
    CHECK(DeviceFirmwareNodeStringIndex(&node, "names", "two", &index, &count) == OS_EOK);
    CHECK(index == 1 && count == 2);
    CHECK(DeviceFirmwareNodeStringIndex(&node, "names", "three", &index, &count) == OS_ENOENT);
    CHECK(index == UINT32_MAX && count == 2);
    CHECK(DeviceFirmwareNodeStringIndex(&node, "big", "x", &index, &count) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeStringIndex(&node, "missing", "x", &index, &count) == OS_ENOENT);

    // Children in firmware order, with their state.
    CHECK(DeviceFirmwareNodeChild(&node, 0, &child) == OS_EOK && !strcmp(child.Name, "fn@1"));
    CHECK(child.Flags == (DEVICE_FIRMWARE_CHILD_ENABLED | DEVICE_FIRMWARE_CHILD_HAS_REG));
    CHECK(DeviceFirmwareNodeChild(&node, 1, &child) == OS_EOK && !strcmp(child.Name, "fn@2"));
    CHECK(child.Flags == DEVICE_FIRMWARE_CHILD_HAS_REG);
    CHECK(DeviceFirmwareNodeChild(&node, 2, &child) == OS_EOK && !strcmp(child.Name, "plain"));
    CHECK(child.Flags == DEVICE_FIRMWARE_CHILD_ENABLED);
    CHECK(DeviceFirmwareNodeChild(&node, 3, &child) == OS_ENOENT);
    DeviceFirmwareNodeDestroy(&node);
    CHECK(node.Data == NULL && node.Length == 0);
    DeviceFirmwareNodeDestroy(&node);
    DeviceFirmwareNodeDestroy(NULL);

    // Broken answers never reach the driver, and its output stays unchanged.
    // A request refused after the first chunk frees what was read so far.
    memset(&node, 0xa5, sizeof(node));
    saved = node;
    g_ioctlAnswer = __AnswerNode;
    for (int mode = NodeAnswerLengthChanges; mode <= NodeAnswerBadVersion; mode++) {
        g_nodeAnswerMode = mode;
        g_nodeAnswerChunk = 0;
        CHECK(DeviceFirmwareNodeRead(described->DeviceId, &node) == OS_EPROTOCOL);
        CHECK(!memcmp(&node, &saved, sizeof(node)));
    }
    g_nodeAnswerMode = NodeAnswerLaterRequestRefused;
    g_nodeAnswerChunk = 0;
    allocations = g_liveAllocations;
    CHECK(DeviceFirmwareNodeRead(described->DeviceId, &node) == OS_EPERMISSIONS);
    CHECK(g_nodeAnswerChunk == 1 && !memcmp(&node, &saved, sizeof(node)));
    CHECK(g_liveAllocations == allocations);
    g_ioctlPrincipal = 1;
    g_ioctlAnswer = NULL;

    // deviced's refusals pass through unchanged.
    CHECK(DeviceFirmwareNodeRead(huge->DeviceId, &node) == OS_ENOTSUPPORTED);
    g_ioctlPrincipal = 2;
    CHECK(DeviceFirmwareNodeRead(described->DeviceId, &node) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;
    CHECK(!memcmp(&node, &saved, sizeof(node)));
}

/**
 * @brief Builds descriptions by hand, so the parser can be fed broken ones.
 */
struct __NodeBuilder {
    uint8_t  Data[512];
    uint32_t Length;
};

static void
__BuildU32(struct __NodeBuilder* builder, uint32_t value)
{
    memcpy(&builder->Data[builder->Length], &value, sizeof(value));
    builder->Length += sizeof(value);
}

static void
__BuildBytes(struct __NodeBuilder* builder, const void* data, uint32_t length, uint32_t padded)
{
    memset(&builder->Data[builder->Length], 0, padded);
    memcpy(&builder->Data[builder->Length], data, length);
    builder->Length += padded;
}

// A valid description: header, property "a" = 0x01020304, child "c".
static void
__BuildValid(struct __NodeBuilder* builder, uint32_t version, uint32_t properties, uint32_t children)
{
    static const uint8_t value[] = { 1, 2, 3, 4 };

    memset(builder, 0, sizeof(*builder));
    __BuildU32(builder, version);
    __BuildU32(builder, 0);
    __BuildU32(builder, 1);
    __BuildU32(builder, 1);
    __BuildU32(builder, properties);
    __BuildU32(builder, children);
    __BuildU32(builder, 2);
    __BuildU32(builder, sizeof(value));
    __BuildBytes(builder, "a", 2, 4);
    __BuildBytes(builder, value, sizeof(value), 4);
    __BuildU32(builder, 2);
    __BuildU32(builder, DEVICE_FIRMWARE_CHILD_ENABLED);
    __BuildBytes(builder, "c", 2, 4);
    memcpy(&builder->Data[4], &builder->Length, sizeof(builder->Length));
}

static void
__FirmwareNodeParse(void)
{
    struct __NodeBuilder builder;
    DeviceFirmwareNode_t node;
    DeviceFirmwareNode_t saved;
    uint32_t             value;
    uint32_t             offset;

    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeU32(&node, "a", &value) == OS_EOK && value == 0x01020304);
    CHECK(DeviceFirmwareNodeParse(NULL, builder.Length, &node) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, NULL) == OS_EINVALPARAMS);

    memset(&node, 0xa5, sizeof(node));
    saved = node;

    // Version, length and counts.
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION + 1, 1, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length - 4, &node) == OS_EPROTOCOL);
    CHECK(DeviceFirmwareNodeParse(builder.Data, 8, &node) == OS_EPROTOCOL);
    CHECK(DeviceFirmwareNodeParse(builder.Data, DEVICE_FIRMWARE_NODE_MAX_LENGTH + 1, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 2, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 0);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 0x40000000, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);

    // A property name without its terminator, an empty name, and lengths
    // that point past the end.
    offset = sizeof(struct DeviceFirmwareNodeHeader);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    builder.Data[offset + 9] = 'x';
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    builder.Data[offset + 8] = 0;
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    value = 0xFFFFFFFFU;
    memcpy(&builder.Data[offset + 4], &value, sizeof(value));
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    memcpy(&builder.Data[offset], &value, sizeof(value));
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    value = 1;
    memcpy(&builder.Data[offset], &value, sizeof(value));
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);

    // Bytes after the last record.
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    __BuildU32(&builder, 0);
    memcpy(&builder.Data[4], &builder.Length, sizeof(builder.Length));
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);

    // A property name that appears twice: the child record is rewritten as a
    // second property "a" with an empty value.
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 2, 0);
    value = 0;
    memcpy(&builder.Data[offset + 16 + 4], &value, sizeof(value));
    builder.Data[offset + 16 + 8] = 'a';
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EPROTOCOL);
    builder.Data[offset + 16 + 8] = 'b';
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    {
        bool flag = false;
        CHECK(DeviceFirmwareNodeFlag(&node, "b", &flag) == OS_EOK && flag);
    }
    memset(&node, 0xa5, sizeof(node));
    CHECK(!memcmp(&node, &saved, sizeof(node)));
}

static void
__BuildProperty(struct __NodeBuilder* builder, const char* name, const void* value, uint32_t length)
{
    uint32_t nameLength = (uint32_t)strlen(name) + 1;

    __BuildU32(builder, nameLength);
    __BuildU32(builder, length);
    __BuildBytes(builder, name, nameLength, (nameLength + 3U) & ~3U);
    __BuildBytes(builder, value, length, (length + 3U) & ~3U);
}

// A property of big-endian cells, as the tree holds them.
static void
__BuildCells(struct __NodeBuilder* builder, const char* name, const uint32_t* values, uint32_t count)
{
    uint8_t value[16];

    for (uint32_t i = 0; i < count; i++) {
        value[4 * i] = (uint8_t)(values[i] >> 24);
        value[4 * i + 1] = (uint8_t)(values[i] >> 16);
        value[4 * i + 2] = (uint8_t)(values[i] >> 8);
        value[4 * i + 3] = (uint8_t)values[i];
    }
    __BuildProperty(builder, name, value, count * 4);
}

static void
__BuildChildRecord(struct __NodeBuilder* builder, const char* name, uint32_t flags)
{
    uint32_t nameLength = (uint32_t)strlen(name) + 1;

    __BuildU32(builder, nameLength);
    __BuildU32(builder, flags);
    __BuildBytes(builder, name, nameLength, (nameLength + 3U) & ~3U);
}

// Depth 0 answers the version 1 description, byte for byte as before the
// depth was added: mac-direct@6200 is built here by hand and compared.
static void
__FirmwareNodeDepthZeroBytes(struct PlatformEntry* mac)
{
    static const uint32_t     reg[] = { 0x6200, 0x40 };
    static const uint32_t     one[] = { 1 };
    static const uint32_t     zero[] = { 0 };
    static const uint32_t     phy[] = { 240 };
    static const uint8_t      address[] = { 2, 0, 0, 0, 0, 1 };
    struct DeviceFirmwareNodeRequest request = { 0 };
    struct __NodeBuilder      expected;

    memset(&expected, 0, sizeof(expected));
    __BuildU32(&expected, DEVICE_FIRMWARE_NODE_VERSION);
    __BuildU32(&expected, 0);
    __BuildU32(&expected, 1);
    __BuildU32(&expected, 1);
    __BuildU32(&expected, 7);
    __BuildU32(&expected, 2);
    __BuildProperty(&expected, "compatible", "test,mac-direct", 16);
    __BuildCells(&expected, "reg", reg, 2);
    __BuildCells(&expected, "#address-cells", one, 1);
    __BuildCells(&expected, "#size-cells", zero, 1);
    __BuildProperty(&expected, "phy-mode", "rgmii-id", 9);
    __BuildCells(&expected, "phy-handle", phy, 1);
    __BuildProperty(&expected, "local-mac-address", address, sizeof(address));
    __BuildChildRecord(&expected, "ethernet-phy@1", DEVICE_FIRMWARE_CHILD_ENABLED | DEVICE_FIRMWARE_CHILD_HAS_REG);
    __BuildChildRecord(&expected, "ethernet-phy@3", DEVICE_FIRMWARE_CHILD_HAS_REG);
    memcpy(&expected.Data[4], &expected.Length, sizeof(expected.Length));

    CHECK(__NodeRaw(mac, &request, sizeof(request)) == OS_EOK);
    CHECK(request.Length == expected.Length && request.Count == expected.Length);
    CHECK(!memcmp(&request.Data[0], &expected.Data[0], expected.Length));
}

/**
 * @brief One node a version 2 description must hold, in order.
 */
struct __ExpectedNode {
    const char* Name;
    uint32_t    Parent;
    uint32_t    Depth;
    uint32_t    Flags;
};

#define __ENABLED_REG (DEVICE_FIRMWARE_NODE_ENABLED | DEVICE_FIRMWARE_NODE_HAS_REG)
#define __NO_PARENT   DEVICE_FIRMWARE_NODE_NO_PARENT

// Reads the description of entry at depth and checks every node of it.
static void
__CheckTree(struct PlatformEntry* entry, uint32_t depth, const struct __ExpectedNode* expected, uint32_t count,
            DeviceFirmwareTree_t* tree)
{
    DeviceFirmwareTreeNode_t node;

    CHECK(DeviceFirmwareTreeRead(entry->DeviceId, depth, tree) == OS_EOK);
    CHECK(tree->Depth == depth && tree->NodeCount == count);
    for (uint32_t i = 0; i < count; i++) {
        CHECK(DeviceFirmwareTreeNodeAt(tree, i, &node) == OS_EOK);
        CHECK(!strcmp(node.Name, expected[i].Name) && node.Index == i);
        CHECK(node.Parent == expected[i].Parent && node.Depth == expected[i].Depth);
        CHECK(node.Flags == expected[i].Flags);
    }
    CHECK(DeviceFirmwareTreeNodeAt(tree, count, &node) == OS_ENOENT);
}

// The MAC with its PHY as a direct child, as on the RP1: every depth holds
// the same three nodes, the PHY is found through phy-handle, and its "reg" is
// one address cell without a size. The device's own node carries the same
// version 1 description as depth 0.
static void
__FirmwareTreeDirect(struct PlatformEntry* mac)
{
    static const struct __ExpectedNode nodes[] = {
        { "mac-direct@6200", __NO_PARENT, 0, __ENABLED_REG },
        { "ethernet-phy@1", 0, 1, __ENABLED_REG },
        { "ethernet-phy@3", 0, 1, DEVICE_FIRMWARE_NODE_HAS_REG }
    };
    DeviceFirmwareNode_t     alone;
    DeviceFirmwareTree_t     tree;
    DeviceFirmwareTreeNode_t own;
    DeviceFirmwareTreeNode_t phy;
    uint64_t                 address;
    uint64_t                 size;
    uint32_t                 phandle;

    CHECK(DeviceFirmwareNodeRead(mac->DeviceId, &alone) == OS_EOK);
    for (uint32_t depth = 1; depth <= DEVICE_FIRMWARE_NODE_MAX_DEPTH; depth++) {
        __CheckTree(mac, depth, nodes, 3, &tree);
        CHECK(DeviceFirmwareTreeNodeAt(&tree, 0, &own) == OS_EOK);
        CHECK(own.Node.Length == alone.Length && !memcmp(own.Node.Data, alone.Data, alone.Length));
        CHECK(DeviceFirmwareNodeReg(&own.Node, 0, &address, &size) == OS_EOK && address == 0x6200 && size == 0x40);

        CHECK(DeviceFirmwareNodeU32(&own.Node, "phy-handle", &phandle) == OS_EOK && phandle == 240);
        CHECK(DeviceFirmwareTreeFindPhandle(&tree, phandle, &phy) == OS_EOK);
        CHECK(phy.Index == 1 && !strcmp(phy.Name, "ethernet-phy@1") && phy.Parent == 0);
        CHECK(phy.Node.ParentAddressCells == 1 && phy.Node.ParentSizeCells == 0);
        CHECK(DeviceFirmwareNodeReg(&phy.Node, 0, &address, &size) == OS_EOK && address == 1 && size == 0);
        CHECK(DeviceFirmwareNodeReg(&phy.Node, 1, &address, &size) == OS_ENOENT && address == 1);
        CHECK(DeviceFirmwareNodeU32(&phy.Node, "max-speed", &phandle) == OS_EOK && phandle == 100);

        // The GIC's phandle is outside the MAC's subtree and is not found.
        // 0 and 0xFFFFFFFF name no node.
        CHECK(DeviceFirmwareTreeFindPhandle(&tree, 1, &phy) == OS_ENOENT && phy.Index == 1);
        CHECK(DeviceFirmwareTreeFindPhandle(&tree, 0, &phy) == OS_EINVALPARAMS);
        CHECK(DeviceFirmwareTreeFindPhandle(&tree, 0xFFFFFFFFU, &phy) == OS_EINVALPARAMS);
        CHECK(DeviceFirmwareTreeFindPhandle(NULL, 240, &phy) == OS_EINVALPARAMS);
        CHECK(DeviceFirmwareTreeFindPhandle(&tree, 240, NULL) == OS_EINVALPARAMS);
        DeviceFirmwareTreeDestroy(&tree);
        CHECK(tree.Data == NULL && tree.NodeCount == 0);
    }
    DeviceFirmwareTreeDestroy(&tree);
    DeviceFirmwareTreeDestroy(NULL);
    DeviceFirmwareNodeDestroy(&alone);
}

// The MAC with its PHY below an MDIO child, as the GENET: each depth adds a
// level, depth 3 stops before led@0, the PHY is found only once it is in the
// set, and a node below a disabled node counts as disabled.
static void
__FirmwareTreeMdio(struct PlatformEntry* mac)
{
    static const struct __ExpectedNode depthOne[] = {
        { "mac-mdio@6300", __NO_PARENT, 0, __ENABLED_REG },
        { "mdio@14", 0, 1, __ENABLED_REG },
        { "off", 0, 1, 0 }
    };
    static const struct __ExpectedNode depthTwo[] = {
        { "mac-mdio@6300", __NO_PARENT, 0, __ENABLED_REG },
        { "mdio@14", 0, 1, __ENABLED_REG },
        { "ethernet-phy@1", 1, 2, __ENABLED_REG },
        { "off", 0, 1, 0 },
        { "inner", 3, 2, 0 }
    };
    static const struct __ExpectedNode depthThree[] = {
        { "mac-mdio@6300", __NO_PARENT, 0, __ENABLED_REG },
        { "mdio@14", 0, 1, __ENABLED_REG },
        { "ethernet-phy@1", 1, 2, __ENABLED_REG },
        { "leds", 2, 3, DEVICE_FIRMWARE_NODE_ENABLED },
        { "off", 0, 1, 0 },
        { "inner", 4, 2, 0 }
    };
    DeviceFirmwareTree_t     tree;
    DeviceFirmwareTreeNode_t node;
    uint64_t                 address;
    uint64_t                 size;

    __CheckTree(mac, 1, depthOne, 3, &tree);
    CHECK(DeviceFirmwareTreeFindPhandle(&tree, 241, &node) == OS_ENOENT);
    CHECK(DeviceFirmwareTreeNodeAt(&tree, 1, &node) == OS_EOK);
    CHECK(node.Node.ParentAddressCells == 1 && node.Node.ParentSizeCells == 1);
    CHECK(DeviceFirmwareNodeReg(&node.Node, 0, &address, &size) == OS_EOK && address == 0x14 && size == 8);
    DeviceFirmwareTreeDestroy(&tree);

    // The PHY names itself with "linux,phandle".
    __CheckTree(mac, 2, depthTwo, 5, &tree);
    CHECK(DeviceFirmwareTreeFindPhandle(&tree, 241, &node) == OS_EOK && node.Index == 2);
    CHECK(DeviceFirmwareTreeNodeAt(&tree, node.Parent, &node) == OS_EOK && !strcmp(node.Name, "mdio@14"));
    CHECK(DeviceFirmwareTreeNodeAt(&tree, 2, &node) == OS_EOK);
    CHECK(node.Node.ParentAddressCells == 1 && node.Node.ParentSizeCells == 0);
    CHECK(node.Node.ChildCount == 1);
    DeviceFirmwareTreeDestroy(&tree);

    __CheckTree(mac, 3, depthThree, 6, &tree);
    CHECK(DeviceFirmwareTreeNodeAt(&tree, 3, &node) == OS_EOK && node.Node.ChildCount == 1);
    CHECK(DeviceFirmwareNodeReg(&node.Node, 0, &address, &size) == OS_ENOENT);
    DeviceFirmwareTreeDestroy(&tree);
}

// What deviced refuses for a set, and how the wrapper reads and refuses one.
static void
__FirmwareTreeRequests(struct PlatformBus* bus, struct PlatformEntry* described)
{
    static const struct __ExpectedNode nodes[] = {
        { "described@6000", __NO_PARENT, 0, __ENABLED_REG },
        { "fn@1", 0, 1, __ENABLED_REG },
        { "fn@2", 0, 1, DEVICE_FIRMWARE_NODE_HAS_REG },
        { "plain", 0, 1, DEVICE_FIRMWARE_NODE_ENABLED }
    };
    struct PlatformEntry*            wide = __FindCompatible(bus, "test,wide");
    struct PlatformEntry*            broken = __FindCompatible(bus, "test,bad-cells");
    struct PlatformEntry*            twins = __FindCompatible(bus, "test,twins");
    struct DeviceFirmwareNodeRequest request;
    DeviceFirmwareTree_t             tree;
    DeviceFirmwareTree_t             saved;
    DeviceFirmwareTreeNode_t         node;
    unsigned int                     ioctls;
    int                              allocations;

    CHECK(wide != NULL && broken != NULL && twins != NULL);

    // A set larger than one chunk is read in chunks, and checked as a whole.
    ioctls = g_ioctls;
    __CheckTree(described, 1, nodes, 4, &tree);
    CHECK(tree.Length > 3000);
    CHECK(g_ioctls - ioctls == (tree.Length + DEVICE_FIRMWARE_NODE_CHUNK_SIZE - 1) / DEVICE_FIRMWARE_NODE_CHUNK_SIZE);
    DeviceFirmwareTreeDestroy(&tree);

    // Alone wide@6400 fits, with its children it does not, and none of it
    // is handed out. A malformed node below the device refuses the set too.
    request = (struct DeviceFirmwareNodeRequest) { 0 };
    CHECK(__NodeRaw(wide, &request, sizeof(request)) == OS_EOK);
    request = (struct DeviceFirmwareNodeRequest) { .Depth = 1 };
    CHECK(__NodeRaw(wide, &request, sizeof(request)) == OS_ENOTSUPPORTED && request.Count == 0);
    request = (struct DeviceFirmwareNodeRequest) { 0 };
    CHECK(__NodeRaw(broken, &request, sizeof(request)) == OS_EOK);
    request = (struct DeviceFirmwareNodeRequest) { .Depth = 1 };
    CHECK(__NodeRaw(broken, &request, sizeof(request)) == OS_EINVALPARAMS);

    // Refusals reach the driver, and its output stays unchanged.
    memset(&tree, 0xa5, sizeof(tree));
    saved = tree;
    CHECK(DeviceFirmwareTreeRead(wide->DeviceId, 1, &tree) == OS_ENOTSUPPORTED);
    CHECK(DeviceFirmwareTreeRead(broken->DeviceId, 1, &tree) == OS_EINVALPARAMS);
    ioctls = g_ioctls;
    CHECK(DeviceFirmwareTreeRead(described->DeviceId, 0, &tree) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareTreeRead(described->DeviceId, DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1, &tree) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareTreeRead(described->DeviceId, 1, NULL) == OS_EINVALPARAMS);
    CHECK(g_ioctls == ioctls && !memcmp(&tree, &saved, sizeof(tree)));
    g_ioctlPrincipal = 2;
    CHECK(DeviceFirmwareTreeRead(described->DeviceId, 1, &tree) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;

    // Broken chunks are refused, and nothing is left allocated.
    g_ioctlAnswer = __AnswerNode;
    allocations = g_liveAllocations;
    for (int mode = NodeAnswerLengthChanges; mode <= NodeAnswerBadVersion; mode++) {
        g_nodeAnswerMode = mode;
        g_nodeAnswerChunk = 0;
        CHECK(DeviceFirmwareTreeRead(described->DeviceId, 1, &tree) == OS_EPROTOCOL);
    }
    g_ioctlAnswer = NULL;
    CHECK(g_liveAllocations == allocations && !memcmp(&tree, &saved, sizeof(tree)));

    // A phandle that two nodes of the set hold names no single node.
    CHECK(DeviceFirmwareTreeRead(twins->DeviceId, 1, &tree) == OS_EOK && tree.NodeCount == 3);
    memset(&node, 0xa5, sizeof(node));
    CHECK(DeviceFirmwareTreeFindPhandle(&tree, 242, &node) == OS_EPROTOCOL && node.Index == 0xa5a5a5a5U);
    DeviceFirmwareTreeDestroy(&tree);
}

// Offset of node index in a version 2 description, from the records.
static uint32_t
__TreeNodeOffset(const uint8_t* data, uint32_t index)
{
    struct DeviceFirmwareTreeNodeHeader record;
    uint32_t                            offset = sizeof(struct DeviceFirmwareTreeHeader);

    for (uint32_t i = 0; i < index; i++) {
        memcpy(&record, data + offset, sizeof(record));
        offset += (uint32_t)sizeof(record) + ((record.NameLength + 3U) & ~3U) + record.Length;
    }
    return offset;
}

// Writes one 32-bit field of the copy at offset, and parses the copy.
static oserr_t
__ParsePatched(const uint8_t* good, uint32_t length, uint32_t offset, uint32_t value, DeviceFirmwareTree_t* tree)
{
    static uint8_t copy[1024];

    memcpy(copy, good, length);
    memcpy(&copy[offset], &value, sizeof(value));
    return DeviceFirmwareTreeParse(copy, length, tree);
}

// The checks of DeviceFirmwareTreeParse against broken descriptions, made
// from the good description of mac-direct@6200 at depth 1.
static void
__FirmwareTreeParse(struct PlatformEntry* mac)
{
    static uint8_t        copy[1024];
    DeviceFirmwareTree_t  read;
    DeviceFirmwareTree_t  tree;
    DeviceFirmwareTree_t  saved;
    const uint8_t*        good;
    uint32_t              length;
    uint32_t              second;
    uint32_t              third;
    uint32_t              nameByte;

    CHECK(DeviceFirmwareTreeRead(mac->DeviceId, 1, &read) == OS_EOK && read.Length <= sizeof(copy) - 4);
    good = read.Data;
    length = read.Length;
    second = __TreeNodeOffset(good, 1);
    third = __TreeNodeOffset(good, 2);
    CHECK(DeviceFirmwareTreeParse(good, length, &tree) == OS_EOK && tree.NodeCount == 3);
    CHECK(DeviceFirmwareTreeParse(NULL, length, &tree) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareTreeParse(good, length, NULL) == OS_EINVALPARAMS);

    memset(&tree, 0xa5, sizeof(tree));
    saved = tree;

    // The header: version, length, depth and node count.
    CHECK(__ParsePatched(good, length, 0, DEVICE_FIRMWARE_TREE_VERSION + 1, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 0, DEVICE_FIRMWARE_NODE_VERSION, &tree) == OS_EPROTOCOL);
    CHECK(DeviceFirmwareTreeParse(good, length - 4, &tree) == OS_EPROTOCOL);
    CHECK(DeviceFirmwareTreeParse(good, 8, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 8, 0, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 8, DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 12, 0, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 12, 2, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 12, 4, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 12, 0x40000000, &tree) == OS_EPROTOCOL);

    // The place of a node: the first node has no parent and depth 0, the
    // second names the first, and the third may not be deeper than asked or
    // name the second, which is not one level up from it.
    CHECK(__ParsePatched(good, length, 16, 0, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, 20, 1, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second, 2, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second, __NO_PARENT, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, third, 1, &tree) == OS_EPROTOCOL);
    memcpy(copy, good, length);
    memcpy(&copy[third], &(uint32_t){ 1 }, 4);
    memcpy(&copy[third + 4], &(uint32_t){ 2 }, 4);
    CHECK(DeviceFirmwareTreeParse(copy, length, &tree) == OS_EPROTOCOL);
    memcpy(&copy[third + 8], &(uint32_t){ 0 }, 4);
    memcpy(&copy[third], &(uint32_t){ 0 }, 4);
    memcpy(&copy[third + 4], &(uint32_t){ 1 }, 4);
    CHECK(DeviceFirmwareTreeParse(copy, length, &tree) == OS_EOK);
    tree = saved;

    // The name and the length of a node record, and its own description.
    nameByte = second + (uint32_t)sizeof(struct DeviceFirmwareTreeNodeHeader) + 13;
    memcpy(copy, good, length);
    CHECK(copy[nameByte] == '1' && copy[nameByte + 1] == 0);
    copy[nameByte + 1] = 'x';
    CHECK(DeviceFirmwareTreeParse(copy, length, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second + 12, 1, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second + 12, 0xFFFFFFF0U, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second + 16, 0xFFFFFFF0U, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second + 16, 8, &tree) == OS_EPROTOCOL);
    CHECK(__ParsePatched(good, length, second + 20 + 16, DEVICE_FIRMWARE_NODE_VERSION + 1, &tree) == OS_EPROTOCOL);

    // Bytes after the last node.
    memcpy(copy, good, length);
    memset(&copy[length], 0, 4);
    memcpy(&copy[4], &(uint32_t){ length + 4 }, 4);
    CHECK(DeviceFirmwareTreeParse(copy, length + 4, &tree) == OS_EPROTOCOL);
    CHECK(!memcmp(&tree, &saved, sizeof(tree)));
    DeviceFirmwareTreeDestroy(&read);
}

// A node closes the deeper levels of the branch before it. In mac-mdio@6300
// at depth 3, "inner" may not hang below the PHY (node 2) at depth 3 once
// "off" has started a new branch at depth 1.
static void
__FirmwareTreeBranches(struct PlatformEntry* mac)
{
    static uint8_t           copy[1024];
    DeviceFirmwareTree_t     read;
    DeviceFirmwareTree_t     tree;
    DeviceFirmwareTreeNode_t node;
    uint32_t                 inner;

    CHECK(DeviceFirmwareTreeRead(mac->DeviceId, 3, &read) == OS_EOK && read.Length <= sizeof(copy));
    CHECK(DeviceFirmwareTreeNodeAt(&read, 5, &node) == OS_EOK && !strcmp(node.Name, "inner"));
    inner = __TreeNodeOffset(read.Data, 5);
    memcpy(copy, read.Data, read.Length);
    CHECK(DeviceFirmwareTreeParse(copy, read.Length, &tree) == OS_EOK);
    memcpy(&copy[inner], &(uint32_t){ 2 }, 4);
    memcpy(&copy[inner + 4], &(uint32_t){ 3 }, 4);
    CHECK(DeviceFirmwareTreeParse(copy, read.Length, &tree) == OS_EPROTOCOL);
    DeviceFirmwareTreeDestroy(&read);
}

// A node with one "reg" property, for parent cell counts the fixture tree
// does not have.
static void
__BuildRegNode(struct __NodeBuilder* builder, uint32_t addressCells, uint32_t sizeCells,
               const uint32_t* values, uint32_t count)
{
    memset(builder, 0, sizeof(*builder));
    __BuildU32(builder, DEVICE_FIRMWARE_NODE_VERSION);
    __BuildU32(builder, 0);
    __BuildU32(builder, addressCells);
    __BuildU32(builder, sizeCells);
    __BuildU32(builder, 1);
    __BuildU32(builder, 0);
    __BuildCells(builder, "reg", values, count);
    memcpy(&builder->Data[4], &builder->Length, sizeof(builder->Length));
}

static void
__FirmwareNodeReg(void)
{
    static const uint32_t wide[] = { 1, 2, 0, 0x40 };
    struct __NodeBuilder  builder;
    DeviceFirmwareNode_t  node;
    uint64_t              address = 7;
    uint64_t              size = 7;

    // Two cells make one 64-bit value, the first cell the high half.
    __BuildRegNode(&builder, 2, 2, wide, 4);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_EOK);
    CHECK(address == 0x100000002ULL && size == 0x40);
    CHECK(DeviceFirmwareNodeReg(&node, 1, &address, &size) == OS_ENOENT);
    CHECK(DeviceFirmwareNodeReg(NULL, 0, &address, &size) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeReg(&node, 0, NULL, &size) == OS_EINVALPARAMS);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, NULL) == OS_EINVALPARAMS);

    // A length that is no whole number of entries, and cell counts that do
    // not fit 64 bits or leave no address. The outputs stay unchanged.
    __BuildRegNode(&builder, 2, 2, wide, 3);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_EINVALPARAMS);
    __BuildRegNode(&builder, 3, 1, wide, 4);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_ENOTSUPPORTED);
    __BuildRegNode(&builder, 1, 3, wide, 4);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_ENOTSUPPORTED);
    __BuildRegNode(&builder, 0, 2, wide, 4);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_ENOTSUPPORTED);
    CHECK(address == 0x100000002ULL && size == 0x40);

    // A node without "reg".
    __BuildValid(&builder, DEVICE_FIRMWARE_NODE_VERSION, 1, 1);
    CHECK(DeviceFirmwareNodeParse(builder.Data, builder.Length, &node) == OS_EOK);
    CHECK(DeviceFirmwareNodeReg(&node, 0, &address, &size) == OS_ENOENT);
}

static void
__FirmwareNodeSynthetic(struct PlatformBus* bus)
{
    struct PlatformEntry* described = __FindCompatible(bus, "test,described");
    struct PlatformEntry* huge = __FindCompatible(bus, "test,huge");
    struct PlatformEntry* direct = __FindCompatible(bus, "test,mac-direct");
    struct PlatformEntry* mdio = __FindCompatible(bus, "test,mac-mdio");

    CHECK(described != NULL && huge != NULL && described->Consumer.Preparation == NULL);
    CHECK(direct != NULL && mdio != NULL);
    __FirmwareNodeRequests(described, huge);
    __FirmwareNodeRead(described, huge);
    __FirmwareNodeParse();
    __FirmwareNodeDepthZeroBytes(direct);
    __FirmwareTreeDirect(direct);
    __FirmwareTreeMdio(mdio);
    __FirmwareTreeRequests(bus, described);
    __FirmwareTreeParse(direct);
    __FirmwareTreeBranches(mdio);
    __FirmwareNodeReg();
}
