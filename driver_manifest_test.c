/**
 * Feeds files to the parser of driver manifests (services/deviced/core/configparser.c)
 * and prints what it makes of each: the log lines, the result and the parsed
 * fields. driver_manifest_test.py compares the output with
 * driver_manifest_record.txt.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CONFIGPARSER_SOURCE
#define CONFIGPARSER_SOURCE "../services/deviced/core/configparser.c"
#endif
#include CONFIGPARSER_SOURCE

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The byte that fills the output before a parse. A refused manifest must leave
// the output unchanged.
#define __UNTOUCHED 0xA5

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    CHECK(level == OSSYSLOGLEVEL_ERROR || level == OSSYSLOGLEVEL_WARNING);
    printf("  %s: ", level == OSSYSLOGLEVEL_ERROR ? "error" : "warning");
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

// The libds list takes a lock. This test has one thread.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// Vali's errno.h reaches the host's errno through this function.
extern int* __errno_location(void);
int* __errno(void) { return __errno_location(); }

static const char*
__StatusName(
    _In_ oserr_t status)
{
    switch (status) {
        case OS_EOK:           return "accepted";
        case OS_EINVALPARAMS:  return "refused, OS_EINVALPARAMS";
        case OS_EUNKNOWN:      return "refused, OS_EUNKNOWN";
        default:               return "refused, another error";
    }
}

static void
__PrintNames(
    _In_ const char* title,
    _In_ list_t*     names)
{
    foreach (element, names) {
        printf("  %s %s\n", title, ((struct DriverCompatible*)element->value)->Name);
    }
}

static void
__PrintConfiguration(
    _In_ struct DriverConfiguration* configuration)
{
    printf("  class 0x%x, subclass 0x%x, capabilities 0x%x\n", configuration->Class,
           configuration->Subclass, (unsigned int)configuration->Capabilities);
    __PrintNames("compatible", &configuration->Compatibles);
    __PrintNames("acpi-id", &configuration->AcpiIds);
    foreach (vendorElement, &configuration->Vendors) {
        struct DriverVendor* vendor = vendorElement->value;

        printf("  vendor 0x%x:", vendor->Id);
        foreach (productElement, &vendor->Products) {
            printf(" 0x%x", ((struct DriverProduct*)productElement->value)->Id);
        }
        printf("\n");
    }
    for (uint32_t i = 0; i < configuration->Controller.CompatibleCount; i++) {
        printf("  controller-compatible %s\n", &configuration->Controller.Compatibles[i][0]);
    }
    for (uint32_t i = 0; i < configuration->Controller.ClockRouteCount; i++) {
        const struct DriverClockRoute* route = &configuration->Controller.ClockRoutes[i];

        printf("  clock-route %s %u to %u\n", &route->Compatible[0], route->Clock, route->ControllerClock);
    }
    for (uint32_t i = 0; i < configuration->RegisterWindows.Count; i++) {
        const struct DriverRegisterWindow* window = &configuration->RegisterWindows.Windows[i];

        printf("  register-window 0x%llx, length 0x%llx\n", (unsigned long long)window->Address,
               (unsigned long long)window->Length);
    }
}

static void
__ParseFile(
    _In_ const char* path)
{
    struct DriverConfiguration* configuration;
    struct DriverConfiguration  untouched;
    uint8_t*                    data;
    long                        length;
    FILE*                       file;
    oserr_t                     status;

    file = fopen(path, "rb");
    CHECK(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length >= 0 && fseek(file, 0, SEEK_SET) == 0);

    // The buffer has the exact length, so the sanitizer sees a read past the
    // end. An empty file gets one byte, as malloc(0) may return NULL.
    data = malloc(length != 0 ? (size_t)length : 1);
    CHECK(data != NULL && fread(data, 1, (size_t)length, file) == (size_t)length);
    fclose(file);

    configuration = malloc(sizeof(*configuration));
    CHECK(configuration != NULL);
    memset(configuration, __UNTOUCHED, sizeof(*configuration));
    memset(&untouched, __UNTOUCHED, sizeof(untouched));

    status = DmDriverConfigParseYaml(data, (size_t)length, configuration);
    printf("  %s\n", __StatusName(status));
    if (status == OS_EOK) {
        __PrintConfiguration(configuration);
        DmDriverConfigDestroy(configuration);
    } else {
        CHECK(!memcmp(configuration, &untouched, sizeof(untouched)));
        free(configuration);
    }
    free(data);
}

// Parses each file named on the command line, and prints a line with "@"
// before the output of each.
int
main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        printf("@\n");
        __ParseFile(argv[i]);
    }
    return 0;
}
