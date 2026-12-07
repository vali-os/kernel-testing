// Drives the SystemMemory operation region handler of the ACPICA OS layer
// (osvalikmem.c) with a stub default handler. The AArch64 build
// (memory-region-arm64) also stubs ArchFirmwareClassifyMemory, so a test can
// choose what the hook answers. The x86 build (memory-region-x86) links the
// real x86 hook, which never answers MAPPING_DEVICE, so nothing is refused.
#include <acpi.h>
#include <accommon.h>
#include <acevents.h>
#include <acinterp.h>
#include <acpiinterface.h>
#include <arch/mmu.h>
#include <machine.h>
#include <memoryspace.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// A result the stub default handler returns, so a test can tell that the
// handler passed it on unchanged.
#define TEST_DEFAULT_RESULT AE_AML_REGION_LIMIT

static int g_testHandlerContext;
static int g_testRegionContext;

// The handler AcpiOsInstallSystemMemoryHandler installed.
static ACPI_ADR_SPACE_HANDLER g_handler;
static ACPI_ADR_SPACE_SETUP   g_setup;
static ACPI_HANDLE            g_device;
static ACPI_ADR_SPACE_TYPE    g_space;
static ACPI_STATUS            g_installResult = AE_OK;

// Calls of the stub default handler.
static unsigned int          g_defaultCalls;
static UINT32                g_defaultFunction;
static ACPI_PHYSICAL_ADDRESS g_defaultAddress;
static UINT32                g_defaultWidth;
static UINT64*               g_defaultValue;
static void*                 g_defaultHandlerContext;
static void*                 g_defaultRegionContext;

static unsigned int g_warnings;
static unsigned int g_errors;

static SystemMachine_t g_machine;
SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return 4096; }

void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    if (strstr(format, "ACPI SystemMemory:") != format) {
        return;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

ACPI_STATUS
AcpiInstallAddressSpaceHandler(ACPI_HANDLE device, ACPI_ADR_SPACE_TYPE space,
                               ACPI_ADR_SPACE_HANDLER handler, ACPI_ADR_SPACE_SETUP setup, void* context)
{
    assert(context == NULL);
    g_device = device;
    g_space = space;
    g_handler = handler;
    g_setup = setup;
    return g_installResult;
}

ACPI_STATUS
AcpiEvSystemMemoryRegionSetup(ACPI_HANDLE handle, UINT32 function, void* handlerContext, void** regionContext)
{
    assert(0 && "the region setup is only installed, never called here");
    return AE_ERROR;
}

ACPI_STATUS
AcpiExSystemMemorySpaceHandler(UINT32 function, ACPI_PHYSICAL_ADDRESS address, UINT32 width,
                               UINT64* value, void* handlerContext, void* regionContext)
{
    g_defaultCalls++;
    g_defaultFunction = function;
    g_defaultAddress = address;
    g_defaultWidth = width;
    g_defaultValue = value;
    g_defaultHandlerContext = handlerContext;
    g_defaultRegionContext = regionContext;
    return TEST_DEFAULT_RESULT;
}

#ifdef TEST_ARM64
// The stub hook. It writes g_hookFlags even when it fails, so a handler that
// uses the flags of a failed call is caught.
static unsigned int g_hookCalls;
static uint64_t     g_hookPhysical;
static size_t       g_hookLength;
static unsigned int g_hookFlags;
static oserr_t      g_hookResult = OS_EOK;

oserr_t
ArchFirmwareClassifyMemory(uint64_t physical, size_t length, struct FirmwareMemoryClassification* classificationOut)
{
    g_hookCalls++;
    g_hookPhysical = physical;
    g_hookLength = length;
    classificationOut->Class = FirmwareMemoryClassDevice;
    classificationOut->MappingFlags = g_hookFlags;
    return g_hookResult;
}
#endif

// Runs one access through the installed handler and checks that it reached
// the default handler unchanged, and that its result came back.
static void
__CheckPassedOn(UINT32 function, ACPI_PHYSICAL_ADDRESS address, UINT32 width)
{
    unsigned int calls = g_defaultCalls;
    unsigned int warnings = g_warnings;
    UINT64       value = 0x1122334455667788ULL;

    assert(g_handler(function, address, width, &value, &g_testHandlerContext, &g_testRegionContext) ==
           TEST_DEFAULT_RESULT);
    assert(g_defaultCalls == calls + 1);
    assert(g_defaultFunction == function && g_defaultAddress == address && g_defaultWidth == width);
    assert(g_defaultValue == &value);
    assert(g_defaultHandlerContext == &g_testHandlerContext);
    assert(g_defaultRegionContext == &g_testRegionContext);
    assert(g_warnings == warnings);
}

// Installs the handler at the root for SystemMemory, with the setup function
// of the default handler. A failed install is logged and returned.
static void
__TestInstall(void)
{
    g_installResult = AE_NO_MEMORY;
    assert(AcpiOsInstallSystemMemoryHandler() == AE_NO_MEMORY);
    assert(g_errors == 1);

    g_installResult = AE_OK;
    assert(AcpiOsInstallSystemMemoryHandler() == AE_OK);
    assert(g_errors == 1);
    assert(g_device == ACPI_ROOT_OBJECT);
    assert(g_space == ACPI_ADR_SPACE_SYSTEM_MEMORY);
    assert(g_setup == AcpiEvSystemMemoryRegionSetup);
    assert(g_handler != NULL && g_handler != AcpiExSystemMemorySpaceHandler);
}

// Aligned accesses of every width go to the default handler.
static void
__TestAligned(void)
{
    __CheckPassedOn(ACPI_READ, 0x9070000, 8);
    __CheckPassedOn(ACPI_READ, 0x9070001, 8);
    __CheckPassedOn(ACPI_WRITE, 0x9070002, 16);
    __CheckPassedOn(ACPI_READ, 0x9070004, 32);
    __CheckPassedOn(ACPI_WRITE, 0x9070008, 64);
    __CheckPassedOn(ACPI_READ, 0x9070FF8, 64);
}

#ifdef TEST_ARM64
// The hook is only asked about unaligned accesses.
static void
__TestArm64(void)
{
    unsigned int calls;
    UINT64       value = 0;

    g_hookFlags = MAPPING_DEVICE | MAPPING_NOCACHE;
    __TestAligned();
    assert(g_hookCalls == 0);

    // Unaligned on Device memory: refused with one warning, and the default
    // handler is not called.
    calls = g_defaultCalls;
    assert(g_handler(ACPI_READ, 0x9070002, 32, &value, NULL, &g_testRegionContext) == AE_AML_ALIGNMENT);
    assert(g_hookCalls == 1 && g_hookPhysical == 0x9070000 && g_hookLength == 4096);
    assert(g_warnings == 1);
    assert(g_handler(ACPI_WRITE, 0x9070001, 16, &value, NULL, &g_testRegionContext) == AE_AML_ALIGNMENT);
    assert(g_handler(ACPI_READ, 0x9070004, 64, &value, NULL, &g_testRegionContext) == AE_AML_ALIGNMENT);
    assert(g_warnings == 3);
    assert(g_defaultCalls == calls);

    // An unaligned access that crosses into the next page asks about both
    // pages.
    assert(g_handler(ACPI_READ, 0x9070FFE, 32, &value, NULL, &g_testRegionContext) == AE_AML_ALIGNMENT);
    assert(g_hookPhysical == 0x9070000 && g_hookLength == 8192);
    assert(g_warnings == 4);

    // Unaligned on Normal memory, cached or not, is passed on.
    g_hookFlags = 0;
    __CheckPassedOn(ACPI_READ, 0x81D20012, 32);
    assert(g_hookPhysical == 0x81D20000 && g_hookLength == 4096);
    g_hookFlags = MAPPING_NOCACHE;
    __CheckPassedOn(ACPI_WRITE, 0x81D20FFC, 64);
    assert(g_hookPhysical == 0x81D20000 && g_hookLength == 8192);

    // A failed hook is passed on. The default handler then fails to map the
    // range itself.
    g_hookFlags = MAPPING_DEVICE | MAPPING_NOCACHE;
    g_hookResult = OS_ENOTSUPPORTED;
    __CheckPassedOn(ACPI_READ, 0x9070002, 32);
    g_hookResult = OS_EOK;
}
#else
// The x86 hook never answers MAPPING_DEVICE, so unaligned accesses are
// passed on as well.
static void
__TestX86(void)
{
    __TestAligned();
    __CheckPassedOn(ACPI_READ, 0xFED00002, 32);
    __CheckPassedOn(ACPI_WRITE, 0xFED00001, 16);
    __CheckPassedOn(ACPI_READ, 0xFED00FFC, 64);
    assert(g_warnings == 0);
}
#endif

int
main(void)
{
    __TestInstall();
#ifdef TEST_ARM64
    __TestArm64();
#else
    __TestX86();
#endif
    puts("ACPI SystemMemory region handler: PASS");
    return 0;
}
