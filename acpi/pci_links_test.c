// Build the real x86 link cache, free its _PRT buffer, then query the copied key.
#ifndef ACPI_PCI_IRQ_SOURCE
#define ACPI_PCI_IRQ_SOURCE "../../kernel/acpi/irq.c"
#endif
#include ACPI_PCI_IRQ_SOURCE
#include "../../kernel/arch/x86/components/acpi-pci.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned int g_allocations;
static int g_failAfter = -1;
static int g_failResources;
static int g_emptyCurrent;
static int g_failSet;
static unsigned int g_setCalls;
static AcpiDevice_t g_device = { .Handle = (void*)1 };
void* kmalloc(size_t length)
{
    if (g_failAfter == 0) return NULL;
    if (g_failAfter > 0) g_failAfter--;
    g_allocations++; return calloc(1, length);
}
void kfree(void* pointer) { if (pointer) { assert(g_allocations); g_allocations--; free(pointer); } }
void AcpiOsFree(void* pointer) { free(pointer); }
void SpinlockConstruct(Spinlock_t* lock) { memset(lock,0,sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { (void)lock; }
void SpinlockReleaseIrq(Spinlock_t* lock) { (void)lock; }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
oserr_t InterruptIncreasePenalty(int irq) { assert(irq == 11); return OS_EOK; }
int InterruptGetLeastLoaded(int* irqs, int count) { return count ? irqs[0] : INTERRUPT_NONE; }
AcpiDevice_t* AcpiDeviceLookupHandle(ACPI_HANDLE handle) { return &g_device; }
ACPI_STATUS AcpiDeviceQueryStatus(ACPI_HANDLE handle, unsigned int* out) { *out = 15; return AE_OK; }
ACPI_STATUS AcpiGetHandle(ACPI_HANDLE parent, const char* path, ACPI_HANDLE* out)
{
    assert(!strcmp(path,"LNKA")); *out = (void*)2; return AE_OK;
}
// Check the _SRS buffer the way ACPICA walks it: by each descriptor's Length,
// up to the end tag, without reading past buffer->Length.
ACPI_STATUS AcpiSetCurrentResources(ACPI_HANDLE handle, ACPI_BUFFER* buffer)
{
    ACPI_RESOURCE* resource = buffer->Pointer;
    ACPI_RESOURCE* end;
    UINT8*         bufferEnd = (UINT8*)buffer->Pointer + buffer->Length;
    assert(handle == (void*)2 && resource);
    assert(buffer->Length >= ACPI_RS_SIZE(ACPI_RESOURCE_IRQ));
    assert(resource->Type == ACPI_RESOURCE_TYPE_IRQ);
    assert(resource->Length >= ACPI_RS_SIZE(ACPI_RESOURCE_IRQ));
    assert(resource->Data.Irq.InterruptCount == 1 && resource->Data.Irq.Interrupts[0] == 11);
    assert(resource->Data.Irq.Triggering == ACPI_LEVEL_SENSITIVE);
    assert(resource->Data.Irq.Polarity == ACPI_ACTIVE_LOW && resource->Data.Irq.Shareable == 1);
    end = ACPI_NEXT_RESOURCE(resource);
    assert((UINT8*)end + ACPI_RS_SIZE_NO_DATA <= bufferEnd);
    assert(end->Type == ACPI_RESOURCE_TYPE_END_TAG && end->Length);
    g_setCalls++;
    return g_failSet ? AE_ERROR : AE_OK;
}
ACPI_STATUS AcpiWalkResources(ACPI_HANDLE handle, ACPI_STRING name, ACPI_WALK_RESOURCE_CALLBACK callback, void* context)
{
    ACPI_RESOURCE resource = { .Type = ACPI_RESOURCE_TYPE_IRQ };
    if (g_failResources && !strcmp(name,"_CRS")) return AE_ERROR;
    if (g_emptyCurrent && !strcmp(name,"_CRS")) return AE_OK;
    resource.Data.Irq.InterruptCount = 1; resource.Data.Irq.Interrupts[0] = 11;
    resource.Data.Irq.Triggering = ACPI_LEVEL_SENSITIVE;
    resource.Data.Irq.Polarity = ACPI_ACTIVE_LOW; resource.Data.Irq.Shareable = 1;
    return callback(&resource,context);
}
ACPI_STATUS AcpiGetIrqRoutingTable(ACPI_HANDLE handle, ACPI_BUFFER* buffer)
{
    ACPI_PCI_ROUTING_TABLE* entry;
    buffer->Pointer = calloc(1,40); buffer->Length = 40;
    entry = buffer->Pointer; entry->Length = 32;
    entry->Address = (3 << 16) | 0xffff; entry->Pin = 0;
    strcpy(entry->Source,"LNKA"); return AE_OK;
}
int main(void)
{
    struct AcpiPciQuery query = { .Address = {3,1}, .Pin = 1 };
    struct AcpiPciInterrupt route;
    assert(AcpiDeviceGetIrqRoutings(&g_device) == AE_OK);
    assert(g_allocations == 3);
    assert(AcpiPciRoute((void*)1,&query,&route) == OS_EOK && route.Line == 11);
    __DestroyRoutings(g_device.Routings); g_device.Routings = NULL;
    assert(g_allocations == 0);
    for (g_failAfter = 0; g_failAfter < 3; ) {
        int failure = g_failAfter;
        assert(ACPI_FAILURE(AcpiDeviceGetIrqRoutings(&g_device)));
        assert(!g_device.Routings && !g_allocations);
        g_failAfter = failure + 1;
    }
    g_failAfter = -1; g_failResources = 1;
    assert(ACPI_FAILURE(AcpiDeviceGetIrqRoutings(&g_device)));
    assert(!g_device.Routings && !g_allocations);

    // An empty _CRS makes the kernel pick an IRQ and program it with _SRS.
    // The _SRS buffer must be freed on success and on failure.
    g_failResources = 0; g_emptyCurrent = 1;
    assert(AcpiDeviceGetIrqRoutings(&g_device) == AE_OK);
    assert(g_setCalls == 1 && g_allocations == 3);
    assert(AcpiPciRoute((void*)1,&query,&route) == OS_EOK && route.Line == 11);
    __DestroyRoutings(g_device.Routings); g_device.Routings = NULL;
    assert(g_allocations == 0);
    g_failSet = 1;
    assert(ACPI_FAILURE(AcpiDeviceGetIrqRoutings(&g_device)));
    assert(g_setCalls == 2 && !g_device.Routings && !g_allocations);
    puts("x86 _PRT links: copied name lifetime, _SRS buffer and allocation/resource failure cleanup: PASS");
    return 0;
}
