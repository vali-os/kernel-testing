// The boot framebuffer as a step of device startup: which answers of the kernel give a
// device, that the step asks once, and what a failure leaves and logs.
#include "../../services/deviced/bus/legacy/framebuffer.c"
#include <stdarg.h>
#include <stdio.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static OSBootVideoDescriptor_t g_video;
static oserr_t                 g_queryStatus;
static unsigned int            g_queries;
static oserr_t                 g_createStatus;
static unsigned int            g_creates;
static Device_t*               g_registered;
static unsigned int            g_errors;
static unsigned int            g_warnings;
static int                     g_hasBusDisplay;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)format;
    g_errors += level == OSSYSLOGLEVEL_ERROR;
    g_warnings += level == OSSYSLOGLEVEL_WARNING;
}

// As the kernel does, a query that fails leaves the descriptor alone.
oserr_t
BootVideoQuery(OSBootVideoDescriptor_t* descriptor)
{
    g_queries++;
    if (g_queryStatus == OS_EOK) {
        *descriptor = g_video;
    }
    return g_queryStatus;
}

int
DmDeviceHasBusDisplayDriver(void)
{
    return g_hasBusDisplay;
}

oserr_t
DmDeviceCreate(Device_t* device, unsigned int flags, const struct DmDeviceRegistrant* registrant, uuid_t* idOut)
{
    BusDevice_t* bus = (BusDevice_t*)device;

    // The device is worth nothing without its driver, which the manifest of
    // modules/graphics/fb-display finds by these two numbers.
    CHECK(flags == DEVICE_REGISTER_FLAG_LOADDRIVER);
    CHECK(device->VendorId == 0xFFEF && device->ProductId == 0x0040);

    // deviced publishes the device itself, so no process may remove it.
    CHECK(registrant == NULL && device->ParentId == UUID_INVALID);
    CHECK(device->Length == sizeof(BusDevice_t));
    CHECK(device->Class == 0xFF0F && device->Subclass == 0xFF0F);
    CHECK(strcmp(device->Identification.Description, "Boot framebuffer") == 0);
    CHECK(bus->InterruptLine == INTERRUPT_NONE && bus->InterruptPin == INTERRUPT_NONE);
    g_creates++;
    if (g_createStatus != OS_EOK) {
        *idOut = UUID_INVALID;
        return g_createStatus;
    }

    // The registry owns the description from here on. The test frees it.
    CHECK(g_registered == NULL);
    g_registered = device;
    *idOut = 5;
    return OS_EOK;
}

// Runs the step for the first time with this answer of the kernel. It is complete
// whatever the answer is, so it never makes the startup try again. Tells whether a
// device was registered.
static bool
__Enumerate(oserr_t queryStatus, enum OSBootVideoType type)
{
    struct DmStartupResult result = { .Status = OS_EUNKNOWN, .Outcome = DmStartupRetry };
    unsigned int           queries = g_queries;
    bool                   registered;

    g_framebufferStartup = __FramebufferStartupPending;
    g_queryStatus = queryStatus;
    g_video = (OSBootVideoDescriptor_t) { .Type = type, .Width = 1024, .Height = 768 };
    g_errors = 0;
    g_warnings = 0;
    g_creates = 0;
    BootFramebufferEnumerate(&result);
    CHECK(result.Status == OS_EOK && result.Outcome == DmStartupComplete);
    CHECK(g_queries == queries + 1);

    // A later attempt of the startup asks nothing and registers nothing, also when the
    // answer would be another one.
    g_queryStatus = OS_EOK;
    g_video.Type = OSBOOTVIDEO_FRAMEBUFFER;
    queries = g_creates;
    result = (struct DmStartupResult) { .Status = OS_EUNKNOWN, .Outcome = DmStartupRetry };
    BootFramebufferEnumerate(&result);
    CHECK(result.Status == OS_EOK && result.Outcome == DmStartupComplete);
    CHECK(g_creates == queries && g_framebufferStartup == __FramebufferStartupDone);

    registered = g_registered != NULL;
    if (registered) {
        free(g_registered->Identification.Description);
        free(g_registered);
        g_registered = NULL;
    }
    return registered;
}

int
main(void)
{
    CHECK(__Enumerate(OS_EOK, OSBOOTVIDEO_FRAMEBUFFER));
    CHECK(g_creates == 1 && g_errors == 0 && g_warnings == 0);

    // No framebuffer, and the text mode of a PC. Both are normal and worth no line.
    CHECK(!__Enumerate(OS_EOK, OSBOOTVIDEO_NONE));
    CHECK(g_creates == 0 && g_errors == 0 && g_warnings == 0);
    CHECK(!__Enumerate(OS_EOK, OSBOOTVIDEO_TTY));
    CHECK(g_creates == 0 && g_errors == 0 && g_warnings == 0);

    // A failed query says nothing about the framebuffer.
    CHECK(!__Enumerate(OS_EUNKNOWN, OSBOOTVIDEO_FRAMEBUFFER));
    CHECK(g_creates == 0 && g_errors == 1);

    // A bus display driver replaces the boot framebuffer cleanly.
    g_hasBusDisplay = 1;
    CHECK(!__Enumerate(OS_EOK, OSBOOTVIDEO_FRAMEBUFFER));
    CHECK(g_creates == 0 && g_errors == 0 && g_warnings == 0);
    g_hasBusDisplay = 0;

    // A failed registration is logged. The leak check sees that the description is freed.
    g_createStatus = OS_EOOM;
    CHECK(!__Enumerate(OS_EOK, OSBOOTVIDEO_FRAMEBUFFER));
    CHECK(g_creates == 1 && g_errors == 1 && g_warnings == 1);
    g_createStatus = OS_EOK;
    puts("Boot framebuffer: one device for a framebuffer, none without one, a single run and logged failures passed");
    return 0;
}
