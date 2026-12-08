// Exercise the platform-wide _OSC handshake and the _OSI strings in
// kernel/acpi/osl.c, or with TEST_DEVICED in the copy deviced runs when it
// runs the AML interpreter (services/deviced/firmware/acpi/osl.c).
#ifndef ACPI_OSL_SOURCE
#ifdef TEST_DEVICED
#define ACPI_OSL_SOURCE "../../services/deviced/firmware/acpi/osl.c"
#else
#define ACPI_OSL_SOURCE "../../kernel/acpi/osl.c"
#endif
#endif
#include ACPI_OSL_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CALLS 4

// Firmware reply for one _OSC call. Length is in bytes.
struct OscReply {
    ACPI_STATUS      Status;
    ACPI_OBJECT_TYPE Type;
    UINT32           Length;
    UINT32           Dwords[2];
    int              NoObject;
};

// Arguments the code under test passed to one _OSC call.
struct OscCall {
    char*  Uuid;
    UINT64 Revision;
    UINT64 DwordCount;
    UINT32 Length;
    UINT32 Dwords[2];
};

static struct OscReply g_replies[MAX_CALLS];
static struct OscCall  g_calls[MAX_CALLS];
static unsigned int    g_callCount;
static unsigned int    g_liveObjects;
static unsigned int    g_warnings;
static char*           g_lastUuidString;
static ACPI_STATUS     g_handleStatus;
static const char*     g_installed[8];
static unsigned int    g_installCount;
static unsigned int    g_installFailAt = ~0u;

void AcpiUtConvertStringToUuid(char* string, UINT8* uuid)
{
    g_lastUuidString = string;
    memset(uuid, 0xa5, 16);
}

ACPI_STATUS AcpiGetHandle(ACPI_HANDLE parent, const char* path, ACPI_HANDLE* handleOut)
{
    assert(parent == NULL && !strcmp(path, "\\_SB"));
    if (ACPI_FAILURE(g_handleStatus)) return g_handleStatus;
    *handleOut = (void*)1;
    return AE_OK;
}

ACPI_STATUS AcpiEvaluateObject(ACPI_HANDLE handle, ACPI_STRING name, ACPI_OBJECT_LIST* input, ACPI_BUFFER* output)
{
    struct OscCall*  call;
    struct OscReply* reply;
    ACPI_OBJECT*     object;
    ACPI_OBJECT*     arguments = input->Pointer;

    assert(handle == (void*)1 && !strcmp(name, "_OSC"));
    assert(g_callCount < MAX_CALLS);
    assert(output->Length == ACPI_ALLOCATE_BUFFER && output->Pointer == NULL);
    assert(input->Count == 4);
    assert(arguments[0].Type == ACPI_TYPE_BUFFER && arguments[0].Buffer.Length == 16);
    assert(arguments[1].Type == ACPI_TYPE_INTEGER && arguments[2].Type == ACPI_TYPE_INTEGER);
    assert(arguments[3].Type == ACPI_TYPE_BUFFER);

    call = &g_calls[g_callCount];
    reply = &g_replies[g_callCount];
    g_callCount++;

    call->Uuid = g_lastUuidString;
    call->Revision = arguments[1].Integer.Value;
    call->DwordCount = arguments[2].Integer.Value;
    call->Length = arguments[3].Buffer.Length;
    assert(call->Length <= sizeof(call->Dwords));
    memcpy(call->Dwords, arguments[3].Buffer.Pointer, call->Length);

    if (ACPI_FAILURE(reply->Status)) return reply->Status;
    if (reply->NoObject) {
        output->Length = 0;
        return AE_OK;
    }

    object = calloc(1, sizeof(ACPI_OBJECT) + reply->Length);
    assert(object != NULL);
    g_liveObjects++;
    object->Type = reply->Type;
    object->Buffer.Length = reply->Length;
    object->Buffer.Pointer = (UINT8*)(object + 1);
    memcpy(object->Buffer.Pointer, reply->Dwords,
           reply->Length < sizeof(reply->Dwords) ? reply->Length : sizeof(reply->Dwords));
    output->Length = sizeof(ACPI_OBJECT) + reply->Length;
    output->Pointer = object;
    return AE_OK;
}

void AcpiOsFree(void* memory)
{
    assert(memory != NULL && g_liveObjects > 0);
    g_liveObjects--;
    free(memory);
}

ACPI_STATUS AcpiInstallInterface(ACPI_STRING name)
{
    unsigned int index = g_installCount++;

    assert(index < 8);
    g_installed[index] = name;
    return index == g_installFailAt ? AE_NO_MEMORY : AE_OK;
}

#ifdef TEST_DEVICED
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
#else
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
#endif
{
    (void)format;
    if (level == OSSYSLOGLEVEL_WARNING) g_warnings++;
}

static void reset(void)
{
    memset(g_replies, 0, sizeof(g_replies));
    memset(g_calls, 0, sizeof(g_calls));
    g_callCount = 0;
    g_warnings = 0;
    g_lastUuidString = NULL;
    g_handleStatus = AE_OK;
    g_installCount = 0;
    g_installFailAt = ~0u;
}

static void set_reply(unsigned int index, UINT32 status, UINT32 support)
{
    g_replies[index] = (struct OscReply){
        .Status = AE_OK, .Type = ACPI_TYPE_BUFFER, .Length = 8, .Dwords = { status, support }
    };
}

static void check_call(unsigned int index, UINT32 query, UINT32 support)
{
    struct OscCall* call = &g_calls[index];

    assert(call->Uuid == g_platformOscUuid);
    assert(!strcmp(call->Uuid, "0811B06E-4A27-44F9-8D60-3CBBC22E7B48"));
    assert(call->Revision == 1);
    assert(call->DwordCount == 2);
    assert(call->Length == 8);
    assert(call->Dwords[0] == query);
    assert(call->Dwords[1] == support);
}

static ACPI_STATUS handshake(UINT32 supported, UINT32* agreed)
{
    ACPI_STATUS status = __OscPlatformHandshake((void*)1, supported, agreed);
    assert(g_liveObjects == 0);
    return status;
}

// The query call reports the accepted bits, and the real call sends only those.
static void test_query_then_real_call(void)
{
    UINT32 agreed = 0xffffffff;

    reset();
    set_reply(0, ACPI_OSC_CAPABILITIES_MASKED, ACPI_OSC_SB_PR3);
    set_reply(1, 0, ACPI_OSC_SB_PR3);
    assert(handshake(ACPI_OSC_SB_PR3 | ACPI_OSC_SB_APEI, &agreed) == AE_OK);
    assert(agreed == ACPI_OSC_SB_PR3);
    assert(g_callCount == 2 && g_warnings == 0);
    check_call(0, ACPI_OSC_QUERY_ENABLE, ACPI_OSC_SB_PR3 | ACPI_OSC_SB_APEI);
    check_call(1, 0, ACPI_OSC_SB_PR3);
}

// The real call is made even when the firmware accepts no bit.
static void test_real_call_without_bits(void)
{
    UINT32 agreed = 0xffffffff;

    reset();
    set_reply(0, ACPI_OSC_CAPABILITIES_MASKED, 0);
    set_reply(1, 0, 0);
    assert(handshake(ACPI_OSC_SB_PR3, &agreed) == AE_OK);
    assert(agreed == 0 && g_callCount == 2 && g_warnings == 0);
    check_call(1, 0, 0);
}

static void test_query_rejected(void)
{
    UINT32 agreed = 0xffffffff;

    reset();
    set_reply(0, ACPI_OSC_REQUEST_ERROR, ACPI_OSC_SB_PR3);
    assert(handshake(ACPI_OSC_SB_PR3, &agreed) == AE_ERROR);
    assert(agreed == 0 && g_callCount == 1 && g_warnings > 0);
}

// Some firmware sets the masked bit in the real call although it kept every bit.
static void test_real_call_masked_without_cleared_bits(void)
{
    UINT32 agreed = 0;

    reset();
    set_reply(0, 0, ACPI_OSC_SB_PR3);
    set_reply(1, ACPI_OSC_CAPABILITIES_MASKED, ACPI_OSC_SB_PR3);
    assert(handshake(ACPI_OSC_SB_PR3, &agreed) == AE_OK);
    assert(agreed == ACPI_OSC_SB_PR3 && g_warnings == 0);
}

// Bits the firmware clears in the real call are not agreed, and the change is logged.
static void test_real_call_clears_bits(void)
{
    UINT32 agreed = 0xffffffff;

    reset();
    set_reply(0, 0, ACPI_OSC_SB_PR3 | ACPI_OSC_SB_APEI);
    set_reply(1, ACPI_OSC_CAPABILITIES_MASKED, ACPI_OSC_SB_APEI);
    assert(handshake(ACPI_OSC_SB_PR3 | ACPI_OSC_SB_APEI, &agreed) == AE_OK);
    assert(agreed == ACPI_OSC_SB_APEI && g_warnings > 0);
}

// After the real call the firmware may already act on the kept bits, so they stay agreed.
static void test_real_call_request_error(void)
{
    UINT32 agreed = 0;

    reset();
    set_reply(0, 0, ACPI_OSC_SB_PR3);
    set_reply(1, ACPI_OSC_REQUEST_ERROR, ACPI_OSC_SB_PR3);
    assert(handshake(ACPI_OSC_SB_PR3, &agreed) == AE_OK);
    assert(agreed == ACPI_OSC_SB_PR3 && g_warnings > 0);
}

static void test_real_call_invalid_uuid(void)
{
    UINT32 agreed = 0xffffffff;

    reset();
    set_reply(0, 0, ACPI_OSC_SB_PR3);
    set_reply(1, ACPI_OSC_INVALID_UUID, ACPI_OSC_SB_PR3);
    assert(handshake(ACPI_OSC_SB_PR3, &agreed) == AE_ERROR);
    assert(agreed == 0 && g_warnings > 0);
}

static void test_invalid_replies(void)
{
    UINT32 agreed;

    reset();
    set_reply(0, 0, 0);
    g_replies[0].Type = ACPI_TYPE_INTEGER;
    assert(handshake(0, &agreed) == AE_TYPE);
    assert(g_callCount == 1 && g_warnings > 0);

    reset();
    set_reply(0, 0, 0);
    g_replies[0].Length = 12;
    assert(handshake(0, &agreed) == AE_TYPE);
    assert(g_callCount == 1);

    reset();
    set_reply(0, 0, 0);
    g_replies[0].Length = 4;
    assert(handshake(0, &agreed) == AE_TYPE);
    assert(g_callCount == 1);

    reset();
    g_replies[0].NoObject = 1;
    assert(handshake(0, &agreed) == AE_NULL_OBJECT);
    assert(g_callCount == 1);

    reset();
    set_reply(0, 0, 0);
    g_replies[1].Status = AE_AML_INTERNAL;
    assert(handshake(0, &agreed) == AE_AML_INTERNAL);
    assert(g_callCount == 2 && agreed == 0 && g_warnings > 0);
}

// A missing \_SB._OSC is normal and is not reported as a warning.
static void test_initialize_without_osc(void)
{
    reset();
    g_replies[0].Status = AE_NOT_FOUND;
    AcpiInitializeOsc();
    assert(g_callCount == 1 && g_warnings == 0 && g_liveObjects == 0);
}

static void test_initialize(void)
{
    reset();
    set_reply(0, 0, 0);
    set_reply(1, 0, 0);
    AcpiInitializeOsc();
    assert(g_callCount == 2 && g_warnings == 0 && g_liveObjects == 0);
    check_call(0, ACPI_OSC_QUERY_ENABLE, ACPI_OSC_SB_SUPPORTED);
    check_call(1, 0, ACPI_OSC_SB_SUPPORTED);
}

static void test_initialize_without_sb(void)
{
    reset();
    g_handleStatus = AE_NOT_FOUND;
    AcpiInitializeOsc();
    assert(g_callCount == 0 && g_warnings == 1);
}

static int installed(const char* name)
{
    for (unsigned int i = 0; i < g_installCount; i++) {
        if (!strcmp(g_installed[i], name)) return 1;
    }
    return 0;
}

// Only strings for features Vali handles, or safe firmware workarounds, are installed.
static void test_osi_install(void)
{
    reset();
    AcpiOsiInstall();
    assert(g_installCount == 5 && g_warnings == 0);
    assert(installed("Module Device") && installed("Processor Device"));
    assert(installed("Linux-Dell-Video") && installed("Linux-Lenovo-NV-HDMI-Audio"));
    assert(installed("Linux-HPI-Hybrid-Graphics"));
    assert(!installed("Processor Aggregator Device") && !installed("3.0 _SCP Extensions"));
    assert(!installed("Darwin"));
}

// A failed install is logged, and the remaining strings are still installed.
static void test_osi_install_failure(void)
{
    reset();
    g_installFailAt = 1;
    AcpiOsiInstall();
    assert(g_installCount == 5 && g_warnings == 1);
}

int main(void)
{
    test_query_then_real_call();
    test_real_call_without_bits();
    test_query_rejected();
    test_real_call_masked_without_cleared_bits();
    test_real_call_clears_bits();
    test_real_call_request_error();
    test_real_call_invalid_uuid();
    test_invalid_replies();
    test_initialize_without_osc();
    test_initialize();
    test_initialize_without_sb();
    test_osi_install();
    test_osi_install_failure();
    printf("ACPI _OSC and _OSI tests passed\n");
    return 0;
}
