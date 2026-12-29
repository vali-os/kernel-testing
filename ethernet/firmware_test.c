// Host test of the Ethernet firmware reader (librt/libddk/eth/firmware.c).
//
// The node sets are packed by deviced's own code (firmware/tree/node.c)
// from real device trees, and read back with libddk's reader, as a driver
// gets them: the GENET of the Raspberry Pi 4, the RP1 GEM of the Raspberry
// Pi 5 and of the Compute Module 5, and the MACs of ethernet.dtb
// (firmware_fixtures.py), each of which is good or is refused for one
// reason. Every answer field is checked, and every refusal must leave one
// log line of the reader that names the property, and an untouched answer.
//
// Usage: firmware <ethernet.dtb> <bcm2711-rpi-4-b.dtb> <bcm2712-rpi-5-b.dtb>
//                 <bcm2712-rpi-cm5-cm5io.dtb>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "firmware/tree/decode-log.c"
#include "firmware/tree/reader.c"
#include "firmware/tree/tree.c"
#include "firmware/tree/resources.c"
#include "firmware/tree/node.c"
#include "libddk/system/devices/firmware-node.c"
#include "libddk/eth/firmware.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The lines the reader logged since the last __ClearLog, and the last one.
// Lines of libddk's own readers start differently and are not counted.
static unsigned g_readerLines;
static char     g_lastLine[512];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    line[512];
    va_list arguments;

    (void)level;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (!strncmp(line, "Ethernet ", 9)) {
        g_readerLines++;
        strcpy(g_lastLine, line);
    }
}

static void
__ClearLog(void)
{
    g_readerLines = 0;
    g_lastLine[0] = 0;
}

// The tree the fake request reads from, and the blob it was parsed from.
// The device ID is the node offset.
static struct FdtTree* g_tree;
static uint8_t*        g_blob;

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t             device,
    _In_ enum OSIOCtlRequest request,
    _In_ void*              buffer,
    _In_ size_t             length)
{
    struct DeviceFirmwareNodeRequest* body = buffer;

    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*body));
    return FdtNodeDescriptionRead(g_tree, device, body->Depth, body->Offset, &body->Data[0],
                                  sizeof(body->Data), &body->Length, &body->Count);
}

static void
__LoadTree(
    _In_ const char* path)
{
    FILE*    file = fopen(path, "rb");
    long     length;
    uint8_t* blob;

    CHECK(file != NULL);
    CHECK(fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    CHECK(FdtTreeCreate(blob, (size_t)length, &g_tree) == OS_EOK);
    g_blob = blob;
}

static void
__ReleaseTree(void)
{
    FdtTreeRelease(g_tree);
    free(g_blob);
    g_tree = NULL;
    g_blob = NULL;
}

static uuid_t
__Node(
    _In_ const char* path)
{
    const struct FdtResources* node = FdtTreeFindPath(g_tree, path, strlen(path));

    CHECK(node != NULL);
    return node->NodeOffset;
}

// Reads the MAC at path through the real request, with the given rules.
static oserr_t
__Read(
    _In_  const char*         path,
    _In_  uint32_t            depth,
    _In_  const char*         mdio,
    _Out_ EthernetFirmware_t* firmware)
{
    EthernetFirmwareRules_t rules = { .Depth = depth, .MdioCompatible = mdio };

    __ClearLog();
    return EthernetFirmwareRead(__Node(path), &rules, firmware);
}

static int
__MacIs(
    _In_ const EthernetFirmware_t* firmware,
    _In_ const uint8_t*            mac)
{
    return firmware->MacPresent && !memcmp(firmware->Mac, mac, 6);
}

static void
__Pi4(
    _In_ const char* path)
{
    EthernetFirmware_t firmware;
    uuid_t             mac;

    __LoadTree(path);
    mac = __Node("/scb/ethernet@7d580000");
    CHECK(__Read("/scb/ethernet@7d580000", 2, "brcm,genet-mdio-v5", &firmware) == OS_EOK);
    CHECK(g_readerLines == 0);
    CHECK(firmware.Mode == EthernetPhyModeRgmiiRxId && firmware.PhyAddress == 1 && firmware.MaxSpeed == 0);
    CHECK(firmware.PhyNode == 2 && firmware.MdioNode == 1);
    CHECK(firmware.MdioOffset == 0xe14 && firmware.MdioLength == 8);
    CHECK(firmware.MacPresent == 0);
    CHECK(firmware.Reset.Source == EthernetResetNone && firmware.Reset.AssertUs == 0 && firmware.Reset.DeassertUs == 0);

    // One level is not enough to reach the PHY below mdio@e14, and the MDIO
    // node must have the compatible GENET gives.
    CHECK(__Read("/scb/ethernet@7d580000", 1, "brcm,genet-mdio-v5", &firmware) == OS_ENOENT);
    CHECK(g_readerLines == 1 && strstr(g_lastLine, "phy-handle") != NULL);
    CHECK(__Read("/scb/ethernet@7d580000", 2, "brcm,genet-mdio-v4", &firmware) == OS_ENOTSUPPORTED);
    CHECK(g_readerLines == 1 && strstr(g_lastLine, "compatible") != NULL);

    // A depth deviced refuses fails the read.
    CHECK(__Read("/scb/ethernet@7d580000", 4, "brcm,genet-mdio-v5", &firmware) == OS_EINVALPARAMS);
    CHECK(g_readerLines == 1);
    (void)mac;
    __ReleaseTree();
}

// The RP1 GEM: the PHY is a direct child, and phy-reset-gpios of the MAC
// names line 32 of the RP1 GPIO block for 5 ms (phy-reset-duration 5).
static void
__Rp1Gem(
    _In_ const char* path,
    _In_ uint32_t    phyAddress)
{
    static const char* const gem = "/axi/pcie@1000120000/rp1/ethernet@100000";
    EthernetFirmware_t       firmware;

    __LoadTree(path);
    CHECK(__Read(gem, 1, NULL, &firmware) == OS_EOK);
    CHECK(g_readerLines == 0);
    CHECK(firmware.Mode == EthernetPhyModeRgmiiId && firmware.PhyAddress == phyAddress && firmware.MaxSpeed == 0);
    CHECK(firmware.PhyNode == 1 && firmware.MdioNode == 0);
    CHECK(firmware.MdioOffset == 0 && firmware.MdioLength == 0);
    CHECK(firmware.Reset.Source == EthernetResetMacNode);
    CHECK(firmware.Reset.Line.Device == __Node(gem) && firmware.Reset.Line.Depth == 1);
    CHECK(firmware.Reset.Line.NodeIndex == 0 && firmware.Reset.Line.Entry == 0);
    CHECK(!strcmp(firmware.Reset.Line.Property, "phy-reset-gpios"));
    CHECK(firmware.Reset.AssertUs == 5000 && firmware.Reset.DeassertUs == 0);
    __ReleaseTree();
}

// One refused MAC of ethernet.dtb: the status, one line of the reader that
// names the property, and the answer left as it was.
struct __Refusal {
    const char* Path;
    uint32_t    Depth;
    const char* Mdio;
    oserr_t     Status;
    const char* Property;
};

static const struct __Refusal g_refusals[] = {
    { "/macs/ethernet@4000", 1, NULL, OS_ENOTSUPPORTED, "fixed-link" },
    { "/macs/ethernet@4100", 1, NULL, OS_ENOTSUPPORTED, "managed" },
    { "/macs/ethernet@4200", 1, NULL, OS_ENOTSUPPORTED, "fixed-link" },
    { "/macs/ethernet@4300", 1, NULL, OS_ENOENT, "phy-handle" },
    { "/macs/ethernet@4400", 1, NULL, OS_EINVALPARAMS, "phy-handle" },
    { "/macs/ethernet@4500", 1, NULL, OS_ENOENT, "phy-handle" },
    { "/macs/ethernet@4600", 1, NULL, OS_EINVALPARAMS, "phy-handle" },
    { "/macs/ethernet@4700", 1, NULL, OS_ENOENT, "disabled" },
    { "/macs/ethernet@4800", 1, NULL, OS_EINVALPARAMS, "#size-cells" },
    { "/macs/ethernet@4900", 1, NULL, OS_EINVALPARAMS, "reg" },
    { "/macs/ethernet@4a00", 1, NULL, OS_EINVALPARAMS, "reg" },
    { "/macs/ethernet@4b00", 1, NULL, OS_ENOTSUPPORTED, "compatible" },
    { "/macs/ethernet@4b10", 1, NULL, OS_ENOTSUPPORTED, "clocks" },
    { "/macs/ethernet@4b20", 1, NULL, OS_ENOTSUPPORTED, "resets" },
    { "/macs/ethernet@4b30", 1, NULL, OS_ENOTSUPPORTED, "power-domains" },
    { "/macs/ethernet@4b40", 1, NULL, OS_ENOTSUPPORTED, "vddio-supply" },
    { "/macs/ethernet@4b50", 2, "test,mdio", OS_ENOTSUPPORTED, "clocks" },
    { "/macs/ethernet@4c00", 3, "test,mdio", OS_ENOTSUPPORTED, "phy-handle" },
    { "/macs/ethernet@4d00", 2, "test,mdio", OS_ENOTSUPPORTED, "compatible" },
    { "/macs/ethernet@4e00", 2, "test,mdio", OS_EINVALPARAMS, "reg" },
    { "/macs/ethernet@4f00", 2, "test,mdio", OS_EINVALPARAMS, "reg" },
    { "/macs/ethernet@2000", 2, NULL, OS_ENOTSUPPORTED, "compatible" },
    { "/macs/ethernet@5000", 1, NULL, OS_EINVALPARAMS, "phy-mode" },
    { "/macs/ethernet@5100", 1, NULL, OS_EINVALPARAMS, "phy-connection-type" },
    { "/macs/ethernet@5200", 1, NULL, OS_EINVALPARAMS, "phy-mode" },
    { "/macs/ethernet@5300", 1, NULL, OS_ENOTSUPPORTED, "phy-mode" },
    { "/macs/ethernet@5400", 1, NULL, OS_ENOTSUPPORTED, "phy-mode" },
    { "/macs/ethernet@5500", 1, NULL, OS_EINVALPARAMS, "mac-address" },
    { "/macs/ethernet@5600", 1, NULL, OS_ENOTSUPPORTED, "max-speed" },
    { "/macs/ethernet@5700", 1, NULL, OS_EINVALPARAMS, "max-speed" },
    { "/macs/ethernet@6000", 1, NULL, OS_ENOTSUPPORTED, "phy-reset-gpios" },
    { "/macs/ethernet@6100", 1, NULL, OS_ENOTSUPPORTED, "reset-gpios" },
    { "/macs/ethernet@6200", 1, NULL, OS_ENOTSUPPORTED, "reset-gpios" },
    { "/macs/ethernet@6300", 1, NULL, OS_ENOTSUPPORTED, "reset-assert-us" },
    { "/macs/ethernet@6400", 1, NULL, OS_EINVALPARAMS, "phy-reset-duration" },
    { "/macs/ethernet@6500", 1, NULL, OS_EINVALPARAMS, "phy-reset-post-delay" },
    { "/macs/ethernet@6600", 1, NULL, OS_EINVALPARAMS, "reset-assert-us" },
    { "/macs/ethernet@6700", 1, NULL, OS_EINVALPARAMS, "phy-reset-duration" },
    { "/macs/ethernet@6800", 1, NULL, OS_ENOTSUPPORTED, "phy-reset-gpios" }
};

static void
__Fixtures(
    _In_ const char* path)
{
    static const uint8_t address[6] = { 2, 0, 0, 0, 0, 5 };
    static const uint8_t third[6] = { 6, 0, 0, 0, 0, 1 };
    EthernetFirmware_t   firmware;
    EthernetFirmware_t   untouched;

    __LoadTree(path);

    // A PHY directly below the MAC with a reset line of its own. The zero
    // mac-address and the group local-mac-address are passed over for
    // address, and the PHY's lower max-speed wins. The disabled second PHY is
    // in the set too.
    CHECK(__Read("/macs/ethernet@1000", 1, NULL, &firmware) == OS_EOK && g_readerLines == 0);
    CHECK(firmware.Mode == EthernetPhyModeRgmiiId && firmware.PhyAddress == 3 && firmware.MaxSpeed == 100);
    CHECK(__MacIs(&firmware, address));
    CHECK(firmware.PhyNode == 1 && firmware.MdioNode == 0 && firmware.MdioOffset == 0 && firmware.MdioLength == 0);
    CHECK(firmware.Reset.Source == EthernetResetPhyNode && firmware.Reset.Line.NodeIndex == 1);
    CHECK(firmware.Reset.Line.Depth == 1 && firmware.Reset.Line.Entry == 0);
    CHECK(firmware.Reset.Line.Device == __Node("/macs/ethernet@1000"));
    CHECK(!strcmp(firmware.Reset.Line.Property, "reset-gpios"));
    CHECK(firmware.Reset.AssertUs == 10 && firmware.Reset.DeassertUs == 20);

    // A PHY below an MDIO child with the legacy reset line on the MAC: 3 ms
    // asserted and 4 ms after the release. A depth of 3 reads the same.
    for (uint32_t depth = 2; depth <= 3; depth++) {
        CHECK(__Read("/macs/ethernet@2000", depth, "test,mdio", &firmware) == OS_EOK && g_readerLines == 0);
        CHECK(firmware.Mode == EthernetPhyModeRgmiiRxId && firmware.PhyAddress == 1 && !firmware.MacPresent);
        CHECK(firmware.PhyNode == 2 && firmware.MdioNode == 1);
        CHECK(firmware.MdioOffset == 0xe14 && firmware.MdioLength == 8);
        CHECK(firmware.Reset.Source == EthernetResetMacNode && firmware.Reset.Line.NodeIndex == 0);
        CHECK(firmware.Reset.Line.Depth == depth && !strcmp(firmware.Reset.Line.Property, "phy-reset-gpios"));
        CHECK(firmware.Reset.AssertUs == 3000 && firmware.Reset.DeassertUs == 4000);
    }

    // The legacy line without times asserts for 1 ms. A zero address is
    // passed over.
    CHECK(__Read("/macs/ethernet@3000", 1, NULL, &firmware) == OS_EOK && g_readerLines == 0);
    CHECK(firmware.Mode == EthernetPhyModeMii && !firmware.MacPresent);
    CHECK(firmware.Reset.Source == EthernetResetMacNode && firmware.Reset.AssertUs == 1000);
    CHECK(firmware.Reset.DeassertUs == 0);

    // phy-connection-type alone gives the mode, and no reset line is none.
    CHECK(__Read("/macs/ethernet@3100", 1, NULL, &firmware) == OS_EOK && g_readerLines == 0);
    CHECK(firmware.Mode == EthernetPhyModeRgmiiTxId && __MacIs(&firmware, third));
    CHECK(firmware.Reset.Source == EthernetResetNone && firmware.Reset.AssertUs == 0);

    // Each refusal leaves the answer as it was.
    for (size_t i = 0; i < sizeof(g_refusals) / sizeof(g_refusals[0]); i++) {
        const struct __Refusal* refusal = &g_refusals[i];

        memset(&untouched, 0xa5, sizeof(untouched));
        firmware = untouched;
        if (__Read(refusal->Path, refusal->Depth, refusal->Mdio, &firmware) != refusal->Status ||
            g_readerLines != 1 || strstr(g_lastLine, refusal->Property) == NULL) {
            printf("refusal %s: %u lines, last \"%s\"\n", refusal->Path, g_readerLines, g_lastLine);
            CHECK(0);
        }
        CHECK(!memcmp(&firmware, &untouched, sizeof(firmware)));
    }

    // Missing pointers.
    __ClearLog();
    CHECK(EthernetFirmwareRead(__Node("/macs/ethernet@1000"), NULL, &firmware) == OS_EINVALPARAMS);
    CHECK(g_readerLines == 1);
    __ReleaseTree();
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    CHECK(argc == 5);
    __Fixtures(argv[1]);
    __Pi4(argv[2]);
    __Rp1Gem(argv[3], 1);
    __Rp1Gem(argv[4], 0);
    puts("Ethernet firmware reader tests passed");
    return 0;
}
