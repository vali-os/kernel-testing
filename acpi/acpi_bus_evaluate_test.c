// The evaluation of an object of a device for its driver
// (OSIOCTLREQUEST_ACPI_EVALUATE), run by acpi_bus_test.c with the option
// evaluate=<case>. acpi_bus_evaluate.py describes the cases and checks what
// they print.
//
// The fake OSDeviceIOCtl below passes a request of libddk
// (librt/libddk/system/devices/acpi-evaluate.c) to the bus operations of the
// device, as the device manager does for the bound driver, so the libddk
// calls run end to end. Each request prints one line:
//   eval <label> <status> <result>
// where result is the value (i:<hex>, s:<text>, b:<hex bytes>,
// p[<element>,...], none) on success, and "unchanged" when a failed request
// left the caller's request as it was sent.
#include <bus/acpi/device.h>
#include <ddk/devices/acpi_evaluate.h>
#include <ddk/devices/connections.h>
#include <firmware/acpi/evaluate.h>
#include <os/device.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

// The device that is evaluated and a second device next to it.
#define TEST_EVL0 "\\_SB_.PRNT.EVL0"
#define TEST_EVL1 "\\_SB_.PRNT.EVL1"

// The process of the bound driver, as acpi_bus_test.c sends it.
#define TEST_PRINCIPAL 7

// How long SLOW sleeps, as acpi_bus_evaluate.py writes it into the DSDT.
#define TEST_SLOW_MS (__AML_EVALUATE_DEADLINE_MS * 5U / 2U)

// acpi_bus_test.c: the bus operations of a published device, found by its
// path or by its ID. Returns 0 when there is none.
int TestDeviceFind(const char* path, uuid_t id, uuid_t* idOut, const DmDeviceBusOperations_t** operationsOut,
                   void** contextOut);

// How the fake OSDeviceIOCtl changes an answer after the bus gave it, to
// check that libddk refuses a malformed answer.
enum __AnswerChange {
    __AnswerAsGiven,
    __AnswerTwoItems,
    __AnswerTrailingBytes,
    __AnswerOtherVersion
};

static enum __AnswerChange g_answerChange = __AnswerAsGiven;

// The requests the fake OSDeviceIOCtl passed on.
static uint32_t g_requestsSent;

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    const DmDeviceBusOperations_t*    operations;
    struct DeviceAcpiEvaluateRequest* answer = buffer;
    void*                             context;
    oserr_t                           status;

    if (!TestDeviceFind(NULL, deviceID, NULL, &operations, &context)) {
        return OS_ENOENT;
    }
    g_requestsSent++;
    status = operations->Control(context, TEST_PRINCIPAL, request, buffer, length);
    if (status != OS_EOK || request != OSIOCTLREQUEST_ACPI_EVALUATE) {
        return status;
    }

    switch (g_answerChange) {
        case __AnswerTwoItems:
            // The item twice, so the items fill Length.
            memcpy(&answer->Data[answer->Length], answer->Data, answer->Length);
            answer->Length *= 2;
            answer->Count = 2;
            break;
        case __AnswerTrailingBytes:
            answer->Length += 4;
            break;
        case __AnswerOtherVersion:
            answer->Version++;
            break;
        case __AnswerAsGiven:
            break;
    }
    return OS_EOK;
}

/******************************************************************************
 * Printing
 *****************************************************************************/

static void
__PrintValue(
    _In_ const DeviceAcpiValue_t* value)
{
    DeviceAcpiValue_t element;
    const uint8_t*    bytes;
    const char*       text;
    uint64_t          integer;
    uint32_t          length;

    switch (value->Type) {
        case 0:
            printf("none");
            return;
        case DEVICE_ACPI_VALUE_INTEGER:
            assert(DeviceAcpiValueInteger(value, &integer) == OS_EOK);
            printf("i:0x%llx", (unsigned long long)integer);
            return;
        case DEVICE_ACPI_VALUE_STRING:
            assert(DeviceAcpiValueString(value, &text) == OS_EOK);
            printf("s:%s", text);
            return;
        case DEVICE_ACPI_VALUE_BUFFER:
            assert(DeviceAcpiValueBuffer(value, &bytes, &length) == OS_EOK);
            printf("b:");
            for (uint32_t i = 0; i < length; i++) {
                printf("%02x", bytes[i]);
            }
            return;
        case DEVICE_ACPI_VALUE_PACKAGE:
            printf("p[");
            for (uint32_t i = 0; i < value->Length; i++) {
                assert(DeviceAcpiValueElement(value, i, &element) == OS_EOK);
                printf(i == 0 ? "" : ",");
                __PrintValue(&element);
            }
            printf("]");
            return;
        default:
            printf("type-%u", value->Type);
            return;
    }
}

// Prints the line of one request. sent is the request as it was sent,
// answered the request after the answer.
static void
__PrintResult(
    _In_ const char*                             label,
    _In_ oserr_t                                 status,
    _In_ const struct DeviceAcpiEvaluateRequest* sent,
    _In_ const struct DeviceAcpiEvaluateRequest* answered,
    _In_ const DeviceAcpiValue_t*                result)
{
    printf("eval %s %u", label, status);
    if (status == OS_EOK && result != NULL) {
        printf(" ");
        __PrintValue(result);
    } else if (status != OS_EOK && !memcmp(sent, answered, sizeof(*sent))) {
        printf(" unchanged");
    }
    printf("\n");
    fflush(stdout);
}

/******************************************************************************
 * Requests
 *****************************************************************************/

static uuid_t
__DeviceId(
    _In_ const char* path)
{
    uuid_t id;

    assert(TestDeviceFind(path, UUID_INVALID, &id, NULL, NULL));
    return id;
}

// Evaluates a name without arguments through libddk.
static void
__EvaluateName(
    _In_ const char* label,
    _In_ const char* path,
    _In_ const char* name)
{
    DeviceAcpiCall_t                 call;
    struct DeviceAcpiEvaluateRequest sent;
    DeviceAcpiValue_t                result;
    oserr_t                          status;

    assert(DeviceAcpiCallInitialize(&call, name) == OS_EOK);
    sent = call.Request;
    status = DeviceAcpiEvaluate(__DeviceId(path), &call, &result);
    __PrintResult(label, status, &sent, &call.Request, &result);
}

// Sends a request as it is, past the checks of libddk, straight to the bus.
static void
__SendRaw(
    _In_ const char*                       label,
    _In_ struct DeviceAcpiEvaluateRequest* request,
    _In_ size_t                            length)
{
    struct DeviceAcpiEvaluateRequest sent = *request;
    DeviceAcpiValue_t                result;
    oserr_t                          status;

    status = OSDeviceIOCtl(__DeviceId(TEST_EVL0), OSIOCTLREQUEST_ACPI_EVALUATE, request, length);
    memset(&result, 0, sizeof(result));
    if (status == OS_EOK && request->Count == 1) {
        assert(DeviceAcpiValueParse(request->Data, request->Length, 1, &result) == OS_EOK);
    }
    __PrintResult(label, status, &sent, request, &result);
}

// ECHO(selector, ...) returns the argument the selector names. The other
// arguments are integers.
static void
__Echo(
    _In_ const char* label,
    _In_ uint32_t    selector,
    _In_ void        (*add)(DeviceAcpiCall_t*))
{
    DeviceAcpiCall_t                 call;
    struct DeviceAcpiEvaluateRequest sent;
    DeviceAcpiValue_t                result;
    oserr_t                          status;

    assert(DeviceAcpiCallInitialize(&call, "ECHO") == OS_EOK);
    assert(DeviceAcpiCallAddInteger(&call, selector) == OS_EOK);
    for (uint32_t i = 1; i < 4; i++) {
        if (i == selector) {
            add(&call);
        } else {
            assert(DeviceAcpiCallAddInteger(&call, i) == OS_EOK);
        }
    }
    sent = call.Request;
    status = DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &result);
    __PrintResult(label, status, &sent, &call.Request, &result);
}

static void
__AddString(DeviceAcpiCall_t* call)
{
    assert(DeviceAcpiCallAddString(call, "vali") == OS_EOK);
}

static void
__AddBuffer(DeviceAcpiCall_t* call)
{
    static const uint8_t bytes[] = { 0xDE, 0xAD, 0xBE, 0xEF };

    assert(DeviceAcpiCallAddBuffer(call, bytes, sizeof(bytes)) == OS_EOK);
}

// Package { 1, Package { 2, "x" }, Buffer { 9 }, "" }
static void
__AddPackage(DeviceAcpiCall_t* call)
{
    static const uint8_t nine = 9;

    assert(DeviceAcpiCallAddPackage(call, 4) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(call, 1) == OS_EOK);
    assert(DeviceAcpiCallAddPackage(call, 2) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(call, 2) == OS_EOK);
    assert(DeviceAcpiCallAddString(call, "x") == OS_EOK);
    assert(DeviceAcpiCallAddBuffer(call, &nine, 1) == OS_EOK);
    assert(DeviceAcpiCallAddString(call, "") == OS_EOK);
    assert(call->OpenCount == 0);
}

static void
__AddEmptyPackage(DeviceAcpiCall_t* call)
{
    assert(DeviceAcpiCallAddPackage(call, 0) == OS_EOK);
}

static const uint8_t g_hidDsmUuid[16] = {
    0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45, 0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE
};

static void
__Dsm(
    _In_ const char*    label,
    _In_ const uint8_t* uuid,
    _In_ uint64_t       function)
{
    DeviceAcpiCall_t  call;
    DeviceAcpiValue_t result;
    oserr_t           status;

    status = DeviceAcpiEvaluateDsm(__DeviceId(TEST_EVL0), uuid, 1, function, &call, &result);
    __PrintResult(label, status, &call.Request, &call.Request, &result);
}

/******************************************************************************
 * The cases
 *****************************************************************************/

static void
__CaseValues(void)
{
    static const uint8_t otherUuid[16] = { 1 };

    __EvaluateName("VINT", TEST_EVL0, "VINT");
    __EvaluateName("VSTR", TEST_EVL0, "VSTR");
    __EvaluateName("VBUF", TEST_EVL0, "VBUF");
    __EvaluateName("NOTH", TEST_EVL0, "NOTH");
    __EvaluateName("CLKD", TEST_EVL0, "CLKD");
    __Dsm("dsm-1", g_hidDsmUuid, 1);
    __Dsm("dsm-0", g_hidDsmUuid, 0);
    __Dsm("dsm-other-uuid", otherUuid, 1);
    __Echo("echo-string", 1, __AddString);
    __Echo("echo-buffer", 2, __AddBuffer);
    __Echo("echo-package", 3, __AddPackage);
    __Echo("echo-empty-package", 3, __AddEmptyPackage);
}

static void
__CaseNames(void)
{
    static const char* names[] = {
        "MISS", "_PS0", "_PS3", "_STA", "_INI", "_CRS", "_SRS", "_ON_", "_EJ0", "PONL", "PMTH", "SONL", "ALMT",
        "ALDT", "SUBD", "FAIL"
    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        __EvaluateName(names[i], TEST_EVL0, names[i]);
    }
}

static void
__CaseLimits(void)
{
    static const char* names[] = {
        "MAXB", "BIGB", "MAXS", "BIGS", "MAXP", "BIGP", "FITS", "OVER", "DEEP", "REFS"
    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        __EvaluateName(names[i], TEST_EVL0, names[i]);
    }
}

// Writes one raw item into request at its Length.
static void
__RawItem(
    _InOut_ struct DeviceAcpiEvaluateRequest* request,
    _In_    uint32_t                          type,
    _In_    uint32_t                          length,
    _In_    const void*                       payload,
    _In_    uint32_t                          payloadBytes)
{
    struct DeviceAcpiValueHeader header = { .Type = type, .Length = length };

    memcpy(&request->Data[request->Length], &header, sizeof(header));
    if (payloadBytes != 0) {
        memcpy(&request->Data[request->Length + sizeof(header)], payload, payloadBytes);
    }
    request->Length += sizeof(header) + ((payloadBytes + 3U) & ~3U);
}

static void
__RawStart(
    _Out_ struct DeviceAcpiEvaluateRequest* request,
    _In_  const char*                       name)
{
    memset(request, 0, sizeof(*request));
    request->Version = DEVICE_ACPI_EVALUATE_VERSION;
    memcpy(request->Name, name, DEVICE_ACPI_NAME_LENGTH);
}

static void
__CaseMalformed(void)
{
    struct DeviceAcpiEvaluateRequest request;
    uint64_t                         value;

    __RawStart(&request, "VINT");
    __SendRaw("short-buffer", &request, sizeof(request) - 1);

    __RawStart(&request, "VINT");
    request.Version = 2;
    __SendRaw("version", &request, sizeof(request));

    __RawStart(&request, "vint");
    __SendRaw("name-lower", &request, sizeof(request));
    __RawStart(&request, "1INT");
    __SendRaw("name-digit-first", &request, sizeof(request));
    __RawStart(&request, "VI\0T");
    __SendRaw("name-zero", &request, sizeof(request));

    // ECHO with four integers returns the fourth. A fifth is refused.
    __RawStart(&request, "ECHO");
    for (value = 3; value < 7; value++) {
        __RawItem(&request, DEVICE_ACPI_VALUE_INTEGER, 8, &value, 8);
    }
    request.Count = 4;
    __SendRaw("four-arguments", &request, sizeof(request));

    __RawStart(&request, "ECHO");
    for (value = 0; value < 5; value++) {
        __RawItem(&request, DEVICE_ACPI_VALUE_INTEGER, 8, &value, 8);
    }
    request.Count = 5;
    __SendRaw("five-arguments", &request, sizeof(request));

    __RawStart(&request, "ECHO");
    value = 1;
    __RawItem(&request, 9, 8, &value, 8);
    request.Count = 1;
    __SendRaw("bad-type", &request, sizeof(request));

    __RawStart(&request, "ECHO");
    __RawItem(&request, DEVICE_ACPI_VALUE_INTEGER, 8, &value, 8);
    request.Count = 1;
    request.Length += 4;
    __SendRaw("trailing-bytes", &request, sizeof(request));

    __RawStart(&request, "ECHO");
    __RawItem(&request, DEVICE_ACPI_VALUE_STRING, 4, "abcd", 4);
    request.Count = 1;
    __SendRaw("string-without-zero", &request, sizeof(request));

    // Package { Package { Package { } } } is one level too deep.
    __RawStart(&request, "ECHO");
    __RawItem(&request, DEVICE_ACPI_VALUE_PACKAGE, 1, NULL, 0);
    __RawItem(&request, DEVICE_ACPI_VALUE_PACKAGE, 1, NULL, 0);
    __RawItem(&request, DEVICE_ACPI_VALUE_PACKAGE, 0, NULL, 0);
    request.Count = 1;
    __SendRaw("deep-argument", &request, sizeof(request));

    __RawStart(&request, "ECHO");
    request.Length = DEVICE_ACPI_EVALUATE_DATA_SIZE + 4;
    __SendRaw("long-length", &request, sizeof(request));
}

// A request whose handle its path does not name, straight to the AML thread:
// the handle of EVL1 with the path of EVL0. Then the handle of EVL1 with its
// own path.
static void
__CaseStale(void)
{
    struct DeviceAcpiEvaluateRequest request;
    struct DeviceAcpiEvaluateRequest sent;
    const struct AcpiBusDevice*      other;
    DeviceAcpiValue_t                result;
    void*                            context;
    oserr_t                          status;

    assert(TestDeviceFind(TEST_EVL1, UUID_INVALID, NULL, NULL, &context));
    other = context;

    __RawStart(&request, "VINT");
    sent = request;
    status = AcpiNamespaceEvaluate(other->Node->Handle, TEST_EVL0, &request);
    __PrintResult("stale-handle", status, &sent, &request, NULL);

    __RawStart(&request, "VINT");
    sent = request;
    status = AcpiNamespaceEvaluate(other->Node->Handle, TEST_EVL1, &request);
    assert(status != OS_EOK || DeviceAcpiValueParse(request.Data, request.Length, 1, &result) == OS_EOK);
    __PrintResult("other-device", status, &sent, &request, &result);
}

static void
__PrintStatus(
    _In_ const char* label,
    _In_ oserr_t     status)
{
    printf("eval %s %u\n", label, status);
    fflush(stdout);
}

// The builders and readers of libddk, and answers that libddk refuses.
static void
__CaseDdk(void)
{
    DeviceAcpiCall_t  call;
    DeviceAcpiCall_t  before;
    DeviceAcpiValue_t value;
    DeviceAcpiValue_t element;
    char              text[DEVICE_ACPI_MAX_STRING + 2];
    const char*       textOut;
    uint8_t           bytes[DEVICE_ACPI_MAX_BUFFER + 1] = { 0 };
    uint8_t           raw[64];
    uint64_t          integer = 0;
    uint32_t          header[2];
    uint32_t          sent;
    oserr_t           status;

    __PrintStatus("ddk-name-short", DeviceAcpiCallInitialize(&call, "ABC"));
    __PrintStatus("ddk-name-long", DeviceAcpiCallInitialize(&call, "ABCDE"));

    assert(DeviceAcpiCallInitialize(&call, "ECHO") == OS_EOK);
    for (int i = 0; i < 4; i++) {
        assert(DeviceAcpiCallAddInteger(&call, 1) == OS_EOK);
    }
    __PrintStatus("ddk-fifth-argument", DeviceAcpiCallAddInteger(&call, 1));

    // A package in a package may not hold a package.
    assert(DeviceAcpiCallInitialize(&call, "ECHO") == OS_EOK);
    assert(DeviceAcpiCallAddPackage(&call, 1) == OS_EOK);
    assert(DeviceAcpiCallAddPackage(&call, 1) == OS_EOK);
    __PrintStatus("ddk-deep-package", DeviceAcpiCallAddPackage(&call, 0));

    // A package that still waits for its elements is not sent. Its elements
    // count in the package, not as arguments.
    sent = g_requestsSent;
    status = DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value);
    printf("eval ddk-open-package %u %s\n", status, sent == g_requestsSent ? "not-sent" : "sent");
    assert(DeviceAcpiCallInitialize(&call, "ECHO") == OS_EOK);
    assert(DeviceAcpiCallAddPackage(&call, 2) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(&call, 1) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(&call, 2) == OS_EOK);
    assert(call.Request.Count == 1 && call.OpenCount == 0);

    assert(DeviceAcpiCallInitialize(&call, "ECHO") == OS_EOK);
    __PrintStatus("ddk-many-elements", DeviceAcpiCallAddPackage(&call, DEVICE_ACPI_MAX_ELEMENTS + 1));
    memset(text, 's', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    __PrintStatus("ddk-long-string", DeviceAcpiCallAddString(&call, text));
    __PrintStatus("ddk-long-buffer", DeviceAcpiCallAddBuffer(&call, bytes, sizeof(bytes)));

    // Four buffers of 256 bytes take 4 * 264 bytes, more than the data area.
    assert(DeviceAcpiCallAddBuffer(&call, bytes, DEVICE_ACPI_MAX_BUFFER) == OS_EOK);
    assert(DeviceAcpiCallAddBuffer(&call, bytes, DEVICE_ACPI_MAX_BUFFER) == OS_EOK);
    assert(DeviceAcpiCallAddBuffer(&call, bytes, DEVICE_ACPI_MAX_BUFFER) == OS_EOK);
    before = call;
    __PrintStatus("ddk-full", DeviceAcpiCallAddBuffer(&call, bytes, DEVICE_ACPI_MAX_BUFFER));
    __PrintStatus("ddk-unchanged-on-failure", memcmp(&before, &call, sizeof(call)) ? OS_EUNKNOWN : OS_EOK);

    // The HID over I2C _DSM call takes the 64 bytes of the example in the
    // header.
    assert(DeviceAcpiCallInitialize(&call, "_DSM") == OS_EOK);
    assert(DeviceAcpiCallAddBuffer(&call, g_hidDsmUuid, 16) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(&call, 1) == OS_EOK);
    assert(DeviceAcpiCallAddInteger(&call, 1) == OS_EOK);
    assert(DeviceAcpiCallAddPackage(&call, 0) == OS_EOK);
    printf("eval ddk-call-bytes %u %u\n", OS_EOK, call.Request.Length);

    // Readers of the wrong type, and an element past the end.
    status = DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value);
    assert(status == OS_EOK && value.Type == DEVICE_ACPI_VALUE_INTEGER);
    __PrintStatus("ddk-wrong-type", DeviceAcpiValueString(&value, &textOut));
    assert(DeviceAcpiCallInitialize(&call, "CLKD") == OS_EOK);
    assert(DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value) == OS_EOK);
    assert(DeviceAcpiValueElement(&value, 3, &element) == OS_EOK);
    __PrintStatus("ddk-element-past-end", DeviceAcpiValueElement(&value, 4, &element));

    // Answers that libddk refuses.
    g_answerChange = __AnswerTwoItems;
    assert(DeviceAcpiCallInitialize(&call, "VINT") == OS_EOK);
    __PrintStatus("ddk-answer-two-items", DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value));
    g_answerChange = __AnswerTrailingBytes;
    assert(DeviceAcpiCallInitialize(&call, "VINT") == OS_EOK);
    __PrintStatus("ddk-answer-trailing", DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value));
    g_answerChange = __AnswerOtherVersion;
    assert(DeviceAcpiCallInitialize(&call, "VINT") == OS_EOK);
    __PrintStatus("ddk-answer-version", DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &value));
    g_answerChange = __AnswerAsGiven;

    // Items that DeviceAcpiValueParse refuses.
    memset(raw, 0, sizeof(raw));
    header[0] = DEVICE_ACPI_VALUE_INTEGER;
    header[1] = 8;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-truncated", DeviceAcpiValueParse(raw, 12, 1, &value));
    header[0] = 7;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-type", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    header[0] = DEVICE_ACPI_VALUE_INTEGER;
    header[1] = 4;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-integer-length", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    header[0] = DEVICE_ACPI_VALUE_STRING;
    header[1] = 4;
    memcpy(raw, header, sizeof(header));
    memcpy(&raw[8], "abcd", 4);
    __PrintStatus("parse-string-no-zero", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    memcpy(&raw[8], "a\0c\0", 4);
    __PrintStatus("parse-string-early-zero", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    header[0] = DEVICE_ACPI_VALUE_BUFFER;
    header[1] = DEVICE_ACPI_MAX_BUFFER + 1;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-buffer-long", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    header[0] = DEVICE_ACPI_VALUE_PACKAGE;
    header[1] = DEVICE_ACPI_MAX_ELEMENTS + 1;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-package-many", DeviceAcpiValueParse(raw, sizeof(raw), 1, &value));
    header[1] = 0;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-package-deep", DeviceAcpiValueParse(raw, sizeof(raw), DEVICE_ACPI_MAX_DEPTH + 1, &value));
    header[0] = DEVICE_ACPI_VALUE_INTEGER;
    header[1] = 8;
    memcpy(raw, header, sizeof(header));
    __PrintStatus("parse-deepest-integer", DeviceAcpiValueParse(raw, sizeof(raw), DEVICE_ACPI_MAX_DEPTH + 1,
                                                                &value));
    // A package of one integer whose payload is cut off.
    header[0] = DEVICE_ACPI_VALUE_PACKAGE;
    header[1] = 1;
    memcpy(raw, header, sizeof(header));
    header[0] = DEVICE_ACPI_VALUE_INTEGER;
    header[1] = 8;
    memcpy(&raw[8], header, sizeof(header));
    __PrintStatus("parse-element-truncated", DeviceAcpiValueParse(raw, 20, 1, &value));
    memcpy(raw, header, sizeof(header));
    memcpy(&raw[8], &integer, sizeof(integer));
    __PrintStatus("check-trailing", DeviceAcpiValuesCheck(raw, 20, 1));
    __PrintStatus("check-missing", DeviceAcpiValuesCheck(raw, 16, 2));
}

/******************************************************************************
 * Two requests at once, and deadlines
 *****************************************************************************/

static void
__Sleep(
    _In_ uint32_t milliseconds)
{
    struct timespec duration = {
        .tv_sec = milliseconds / 1000U, .tv_nsec = (long)(milliseconds % 1000U) * 1000000L
    };

    thrd_sleep(&duration, NULL);
}

// The request of the second thread of the busy case and what it got.
struct __Second {
    oserr_t EvaluateStatus;
    int     EvaluateUnchanged;
    oserr_t ConnectionsStatus;
};

// Runs while SLOW runs on the AML thread for the first thread: a second
// evaluation of the same device, then a connections request of the device,
// which takes the device lock.
static int
__SecondThread(
    _In_ void* argument)
{
    struct __Second*                 second = argument;
    struct DeviceConnectionsRequest  connections = { .Version = DEVICE_CONNECTIONS_VERSION };
    struct DeviceAcpiEvaluateRequest sent;
    const DmDeviceBusOperations_t*   operations;
    DeviceAcpiCall_t                 call;
    DeviceAcpiValue_t                result;
    void*                            context;

    __Sleep(__AML_EVALUATE_DEADLINE_MS / 3U);
    assert(DeviceAcpiCallInitialize(&call, "VINT") == OS_EOK);
    sent = call.Request;
    second->EvaluateStatus = DeviceAcpiEvaluate(__DeviceId(TEST_EVL0), &call, &result);
    second->EvaluateUnchanged = !memcmp(&sent, &call.Request, sizeof(sent));

    assert(TestDeviceFind(TEST_EVL0, UUID_INVALID, NULL, &operations, &context));
    connections.Index = DEVICE_CONNECTIONS_DEVICE;
    second->ConnectionsStatus = operations->Control(context, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_CONNECTIONS,
                                                    &connections, sizeof(connections));
    return 0;
}

static void
__CaseBusy(void)
{
    struct __Second second = { 0 };
    thrd_t          thread;

    assert(thrd_create(&thread, __SecondThread, &second) == thrd_success);
    __EvaluateName("slow", TEST_EVL0, "SLOW");
    assert(thrd_join(thread, NULL) == thrd_success);
    printf("eval second %u%s\n", second.EvaluateStatus, second.EvaluateUnchanged ? " unchanged" : "");
    __PrintStatus("connections", second.ConnectionsStatus);

    // SLOW still runs on the AML thread. Once it is done, the device
    // evaluates again.
    __Sleep(TEST_SLOW_MS);
    __EvaluateName("after", TEST_EVL0, "VINT");
}

static void
__CaseTimeout(void)
{
    __EvaluateName("slow", TEST_EVL0, "SLOW");
    // Queued behind SLOW, which runs longer than this deadline too.
    __EvaluateName("queued", TEST_EVL0, "VINT");
    __Sleep(TEST_SLOW_MS);
    __EvaluateName("later", TEST_EVL0, "VINT");
}

void
TestEvaluate(
    _In_ const char* name)
{
    if (!strcmp(name, "values")) {
        __CaseValues();
    } else if (!strcmp(name, "names")) {
        __CaseNames();
    } else if (!strcmp(name, "limits")) {
        __CaseLimits();
    } else if (!strcmp(name, "malformed")) {
        __CaseMalformed();
    } else if (!strcmp(name, "stale")) {
        __CaseStale();
    } else if (!strcmp(name, "ddk")) {
        __CaseDdk();
    } else if (!strcmp(name, "busy")) {
        __CaseBusy();
    } else if (!strcmp(name, "timeout")) {
        __CaseTimeout();
    } else {
        fprintf(stderr, "unknown evaluate case %s\n", name);
        abort();
    }
}
