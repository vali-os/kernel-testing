#include "../services/processd/include/discover.h"
#include "../services/deviced/include/drivers.h"
#include "../services/deviced/core/configparser.h"
#include <ddk/utils.h>
#include <internal/_syscalls.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

// CapabilityParse shares an object with OS helpers. None may run in this test.
SCTYPE
syscall1(
    _In_ SCTYPE function,
    _In_ SCTYPE arg0)
{
    (void)function;
    (void)arg0;
    CHECK(0);
    return 0;
}

SCTYPE
syscall2(
    _In_ SCTYPE function,
    _In_ SCTYPE arg0,
    _In_ SCTYPE arg1)
{
    (void)function;
    (void)arg0;
    (void)arg1;
    CHECK(0);
    return 0;
}

oserr_t
OSSystemQuery(
    _In_ enum OSSystemQueryRequest request,
    _In_ void*                     buffer,
    _In_ size_t                    maxSize,
    _In_ size_t*                   bytesQueriedOut)
{
    (void)request;
    (void)buffer;
    (void)maxSize;
    (void)bytesQueriedOut;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    (void)level;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    puts("");
}

// Vali's errno.h reads errno through __errno(). The parsers call the host C
// library's strto* functions, which set the host's errno, so return the
// host's errno storage. Otherwise an overflow error would never be seen.
#if defined(_WIN32)
extern int* _errno(void);

errno_t*
__errno(void)
{
    return _errno();
}
#else
extern int* __errno_location(void);

errno_t*
__errno(void)
{
    return __errno_location();
}
#endif

static void
__FreeDependency(
    _In_ element_t* entry,
    _In_ void*      context)
{
    (void)context;
    mstr_delete(entry->value);
    free(entry);
}

static void
__CheckService(
    _In_ const char*    yaml,
    _In_ Capabilities_t expected,
    _In_ int            dependencies)
{
    struct SystemService service = {0};
    char*                path;
    char*                dependency;

    CHECK(PSParseServiceYAML(&service, (const uint8_t*)yaml, strlen(yaml)) == OS_EOK);
    CHECK(service.Capabilities == expected);
    path = mstr_u8(service.APIPath);
    CHECK(path != NULL);
    CHECK(strcmp(path, "/service/test") == 0);
    CHECK(list_count(&service.Dependencies) == dependencies);
    if (dependencies) {
        dependency = mstr_u8(service.Dependencies.head->value);
        CHECK(dependency != NULL);
        CHECK(strcmp(dependency, "filed") == 0);
        free(dependency);
    }

    free(path);
    mstr_delete(service.APIPath);
    list_clear(&service.Dependencies, __FreeDependency, NULL);
}

static void
__ServiceCases(void)
{
    __CheckService(
        "service:\n  capabilities: [deviceio-access, interrupt-control]\n"
        "  path: /service/test\n",
        CAPABILITY_DEVICEIO_ACCESS | CAPABILITY_INTERRUPT_CONTROL,
        0
    );
    __CheckService(
        "service:\n  path: /service/test\n  capabilities: [ramdisk-access]\n",
        CAPABILITY_RAMDISK_ACCESS,
        0
    );
    __CheckService(
        "service:\n  capabilities: [grant-control]\n"
        "  depends:\n    services: [filed]\n  path: /service/test\n",
        CAPABILITY_GRANT_CAPABILITY,
        1
    );
    __CheckService(
        "service:\n  depends:\n    services: [filed]\n"
        "  capabilities: []\n  path: /service/test\n",
        0,
        1
    );
    __CheckService("service:\n  path: /service/test\n", 0, 0);
    __CheckService(
        "service:\n  capabilities:\n    - power-control\n  path: /service/test\n",
        CAPABILITY_POWER_CONTROL,
        0
    );
    // interrupt-host is bit 0x400 and includes interrupt-control, so its
    // holder can also manage its own groups. processd refuses unknown bits.
    CHECK(CAPABILITY_INTERRUPT_HOST == (0x400U | CAPABILITY_INTERRUPT_CONTROL));
    CHECK((CAPABILITY_ALL & CAPABILITY_INTERRUPT_HOST) == CAPABILITY_INTERRUPT_HOST);
    __CheckService(
        "service:\n  capabilities: [interrupt-host]\n  path: /service/test\n",
        CAPABILITY_INTERRUPT_HOST,
        0
    );
    // display-control is bit 0x800 alone and is a known bit, so processd
    // lets a granting parent give it. No manifest holds it yet.
    CHECK(CAPABILITY_DISPLAY_CONTROL == 0x800U);
    CHECK((CAPABILITY_ALL & CAPABILITY_DISPLAY_CONTROL) == CAPABILITY_DISPLAY_CONTROL);
    __CheckService(
        "service:\n  capabilities: [display-control]\n  path: /service/test\n",
        CAPABILITY_DISPLAY_CONTROL,
        0
    );
    // display-console is bit 0x1000 alone. It includes no display-control, as its
    // holder must not control the screen. Only syslogd holds it.
    CHECK(CAPABILITY_DISPLAY_CONSOLE == 0x1000U);
    CHECK((CAPABILITY_ALL & CAPABILITY_DISPLAY_CONSOLE) == CAPABILITY_DISPLAY_CONSOLE);
    __CheckService(
        "service:\n  capabilities: [display-console]\n  path: /service/test\n",
        CAPABILITY_DISPLAY_CONSOLE,
        0
    );
    // console-inhibit is bit 0x2000 alone. Only the display module holds it.
    CHECK(CAPABILITY_CONSOLE_INHIBIT == 0x2000U);
    CHECK((CAPABILITY_ALL & CAPABILITY_CONSOLE_INHIBIT) == CAPABILITY_CONSOLE_INHIBIT);
    __CheckService(
        "service:\n  capabilities: [console-inhibit]\n  path: /service/test\n",
        CAPABILITY_CONSOLE_INHIBIT,
        0
    );
    puts("Service capability lists: following path, end of mapping, dependencies, empty, absent, "
         "power-control, interrupt-host, display-control, display-console and console-inhibit passed");
}

// Reads a whole manifest file. The caller frees the text.
static char*
__ReadFile(
    _In_  const char* path,
    _Out_ size_t*     lengthOut)
{
    FILE* file;
    char* text;
    long  length;

    file = fopen(path, "rb");
    CHECK(file != NULL);
    CHECK(fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0);
    CHECK(fseek(file, 0, SEEK_SET) == 0);
    text = malloc((size_t)length);
    CHECK(text != NULL);
    CHECK(fread(text, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *lengthOut = (size_t)length;
    return text;
}

// Parses a service manifest from a file and checks its capabilities.
static int
__CheckServiceFile(
    _In_ const char*    path,
    _In_ Capabilities_t expected)
{
    struct SystemService service = {0};
    size_t               length;
    char*                yaml;

    yaml = __ReadFile(path, &length);
    CHECK(PSParseServiceYAML(&service, (const uint8_t*)yaml, length) == OS_EOK);
    CHECK(service.Capabilities == expected);
    mstr_delete(service.APIPath);
    list_clear(&service.Dependencies, __FreeDependency, NULL);
    free(yaml);
    printf("%s: capabilities=0x%x\n", path, expected);
    return 0;
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    struct DriverConfiguration* driver;
    Capabilities_t              expected;
    char*                       yaml;
    size_t                      length;

    if (argc == 1) {
        __ServiceCases();
        return 0;
    }

    // "--service <file> <mask>" checks a service manifest, "<file> <mask>"
    // a driver manifest.
    if (argc == 4 && strcmp(argv[1], "--service") == 0) {
        return __CheckServiceFile(argv[2], (Capabilities_t)strtoul(argv[3], NULL, 0));
    }

    CHECK(argc == 3);
    expected = (Capabilities_t)strtoul(argv[2], NULL, 0);
    yaml = __ReadFile(argv[1], &length);

    driver = calloc(1, sizeof(*driver));
    CHECK(driver != NULL);
    CHECK(DmDriverConfigParseYaml((const uint8_t*)yaml, length, driver) == OS_EOK);
    CHECK(driver->Capabilities == expected);
    DmDriverConfigDestroy(driver);
    free(yaml);
    printf("%s: capabilities=0x%x\n", argv[1], expected);
    return 0;
}
