// Exercise the USB client pool and a control request on ordinary SHM.
#define __need_minmax
#define PRIuIN "zu"
#define PRIxIN "zx"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "../librt/libddk/system/third_party/bget/bytepool.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); abort(); } } while (0)

static bool g_failPool;
oserr_t __RealPoolCreate(void* buffer, long length, struct bytepool** pool);
#define bpool __RealPoolCreate
#include "../librt/libddk/system/third_party/bget/bytepool.c"
#undef bpool

oserr_t
bpool(
    _In_ void* buffer,
    _In_ long length,
    _Out_ struct bytepool** pool)
{
    return g_failPool ? OS_EOOM : __RealPoolCreate(buffer, length, pool);
}

#include "../librt/libddk/system/utils/bufferpool.c"
#ifndef USB_SOURCE
#define USB_SOURCE "../librt/libusb/functions.c"
#endif
#include USB_SOURCE

static _Alignas(4096) unsigned char g_bytes[8192];
static bool g_attached;
static bool g_mapped;
static bool g_failCreate;
static unsigned g_releases;

#include "usb_initial_descriptor_test.inc"
#include "usb_config_parse_test.inc"
#include "usb_config_read_test.inc"
#include "usb_pipe_client_test.inc"

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    // Failed control transfers are logged by the client. Nothing checks them.
    (void)level;
    (void)format;
}

oserr_t
OSSystemQuery(
    _In_ enum OSSystemQueryRequest request,
    _Out_ void* buffer,
    _In_ size_t size,
    _Out_ size_t* queried)
{
    CHECK(request == OSSYSTEMQUERY_CPUINFO && size == sizeof(OSSystemCPUInfo_t));
    ((OSSystemCPUInfo_t*)buffer)->DataCacheLineSizeBytes = 64;
    *queried = size;
    return OS_EOK;
}

oserr_t
SHMCreate(
    _In_ SHM_t* request,
    _Out_ OSHandle_t* handle)
{
    CHECK(request->Flags == SHM_COMMIT);
    CHECK(request->Size == sizeof(g_bytes));
    if (g_failCreate) {
        return OS_EOOM;
    }
    CHECK(!g_attached);
    g_attached = g_mapped = true;
    *handle = (OSHandle_t){.ID = 7, .Payload = g_bytes};
    return OS_EOK;
}

size_t
SHMBufferCapacity(
    _In_ OSHandle_t* handle)
{
    CHECK(handle->ID == 7 && g_attached);
    return sizeof(g_bytes);
}

size_t
SHMBufferLength(
    _In_ OSHandle_t* handle)
{
    CHECK(g_mapped);
    return SHMBufferCapacity(handle);
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    CHECK(handle->ID == 7 && g_attached && g_mapped);
    return g_bytes;
}

void
OSHandleDestroy(
    _InOut_ OSHandle_t* handle)
{
    CHECK(handle->ID == 7 && g_attached);
    g_releases++;
    g_attached = g_mapped = false;
    memset(handle, 0, sizeof(*handle));
}

oserr_t
SHMGetSGTable(
    _In_ OSHandle_t* handle,
    _Out_ SHMSGTable_t* table,
    _In_ int count)
{
    // Suballocating CPU memory must not issue either physical-metrics syscall.
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

static void
__TestUsbPool(
    void)
{
    void* allocation;
    unsigned releases = g_releases;

    g_failCreate = true;
    CHECK(UsbInitialize() == OS_EOOM && !g_attached);
    g_failCreate = false;
    g_failPool = true;
    CHECK(UsbInitialize() == OS_EOOM && !g_attached);
    CHECK(g_releases == releases + 1);
    g_failPool = false;

    CHECK(UsbInitialize() == OS_EOK);
    CHECK(BufferPoolAllocate(UsbRetrievePool(), 128, &allocation) == OS_EOK);
    memset(allocation, 0x4c, 128);
    CHECK(BufferPoolHandle(UsbRetrievePool()) == 7);
    CHECK(g_bytes[BufferPoolOffset(UsbRetrievePool(), allocation)] == 0x4c);
    CHECK(BufferPoolFree(UsbRetrievePool(), allocation) == OS_EOK);
    UsbCleanup();
    CHECK(!g_attached && !UsbRetrievePool());
    CHECK(g_releases == releases + 2);
    UsbCleanup();
    CHECK(g_releases == releases + 2);
}

int
main(
    void)
{
    __TestUsbPool();
    __TestInitialDescriptor();
    __TestSuperSpeedConfiguration();
    __TestDescriptorWalk();
    __TestEcmConfiguration();
    __TestBrokenConfigurations();
    __TestConfigurationRead();
    __TestPipeClient();
    puts("Client SHM: ordinary USB pool, no SG query, control request and failure cleanup passed");
    return 0;
}
