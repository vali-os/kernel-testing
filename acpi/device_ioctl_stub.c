// Stands in for OSDeviceIOCtl of libos in host builds that link
// services/deviced/firmware/acpi/evaluate.c. evaluate.c checks the packed
// arguments of a driver's request with the readers of
// librt/libddk/system/devices/acpi-evaluate.c, which also holds the call a driver
// sends with. That call needs OSDeviceIOCtl, and no request is sent here.
// acpi_bus_test.py tests the evaluation, with its own OSDeviceIOCtl in
// acpi_bus_evaluate_test.c.
#include <os/device.h>

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    (void)deviceID;
    (void)request;
    (void)buffer;
    (void)length;
    return OS_ENOTSUPPORTED;
}
