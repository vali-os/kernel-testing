/**
 * The list of ranges to keep out of (bus/pci/kept-out-ranges.c), for host tests
 * of bus/pci that have no ACPI host with windows. PciFirmwareSetupRecord links
 * against it, but only asks for the list on such a host. The list is empty here.
 * kept_out_ranges_test.c and pci_firmware_setup_test.c test the real one.
 */

#include <bus/pci/kept-out-ranges.h>

enum PciKeptOutState
PciKeptOutRangesLoad(void)
{
    return PciKeptOutComplete;
}

const struct PciKeptOutRange*
PciKeptOutRangeGet(
    _In_ size_t index)
{
    (void)index;
    return NULL;
}

const char*
PciKeptOutSourceName(
    _In_ enum PciKeptOutSource source)
{
    (void)source;
    return "";
}

enum PciKeptOutMatch
PciKeptOutRangeMatch(
    _In_  const struct PciHost*          host,
    _In_  const struct PciAddressWindow* window,
    _In_  const struct PciKeptOutRange*  range,
    _Out_ uint64_t*                      baseOut,
    _Out_ uint64_t*                      limitOut)
{
    (void)host;
    (void)window;
    (void)range;
    (void)baseOut;
    (void)limitOut;
    return PciKeptOutOutside;
}
