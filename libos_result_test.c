// Calls the functions of libos and libusb that ask a service and wait for its
// answer, through the generated protocol code and the real libgracht client.
//
// Each function runs once with an answer that works, and once for each way in which
// a call can fail (enum AnswerKind). A failed call must return the error of that
// failure and never OS_EOK, must leave the output of the caller as it was, and must
// leave no request behind in the client. The runner builds the sources so that every
// variable without a start value is 0, which is OS_EOK, and once more with another
// start value. A result that was never set shows in at least one of the two.
#include <internal/_io.h>
#include <internal/_utils.h>
#include <os/device.h>
#include <os/handle.h>
#include <os/mutex.h>
#include <os/once.h>
#include <os/services/file.h>
#include <os/services/mount.h>
#include <os/services/net.h>
#include <os/services/path.h>
#include <os/services/process.h>
#include <os/services/sharedobject.h>
#include <os/syslog.h>
#include <os/unwind.h>
#include <usb/usb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libos_result.h"

// The headers of Vali do not have these two calls of the host.
int fork(void);
int waitpid(int, int*, int);

#define TEXT_LENGTH 64
#define FILL        0xA5
#define ASYNC       0x2

static int                  g_failures;
static int                  g_logs;
static int                  g_errno;
static oserr_t              g_lastError;
static struct gracht_client* g_client;
static stdio_handle_t       g_file = { .Signature = FILE_SIGNATURE, .OSHandle = { .ID = 300 } };
static struct { int Domain; int Type; } g_socketState = { AF_INET, SOCK_STREAM };
static OSHandle_t           g_socket = { .ID = 400, .Type = OSHANDLE_SOCKET, .Payload = &g_socketState };
static usb_device_context_t g_device = { .controller_device_id = 5, .controller_driver_id = 6 };
static _Alignas(16) uint8_t g_output[1024];

#define EXPECT(name, step, x) do { if (!(x)) { g_failures++;                              \
    printf("FAIL %s, %s: %s (line %d)\n", name, step, #x, __LINE__); } } while (0)

int* __errno(void) { return &g_errno; }
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)g_client; }
int __crt_is_phoenix(void) { return 0; }
uuid_t __crt_process_id(void) { return 77; }
uuid_t OSServiceGetFile(void) { return 1; }
uuid_t OSServiceGetNet(void) { return 2; }
uuid_t OSServiceGetProcess(void) { return 3; }
uuid_t OSServiceGetDevice(void) { return 4; }
stdio_handle_t* stdio_handle_acquire(int iod) { (void)iod; return &g_file; }
void stdio_handle_release(stdio_handle_t* handle) { (void)handle; }
unsigned int stdio_handle_signature(stdio_handle_t* handle) { return handle->Signature; }
oserr_t MutexLock(Mutex_t* mutex) { (void)mutex; return OS_EOK; }
oserr_t MutexUnlock(Mutex_t* mutex) { (void)mutex; return OS_EOK; }
void CallOnce(OnceFlag_t* flag, void (*function)(void)) { if (!flag->Value) { flag->Value = 1; function(); } }
void* dsalloc(size_t size) { return malloc(size); }
void dsfree(void* memory) { free(memory); }
int OsErrToErrNo(oserr_t code) { g_lastError = code; return code == OS_EOK ? 0 : -1; }
// The table behind tolower(). The names in this test have no capitals.
const char* __locale_ctype_ptr(void) { static const char table[257]; return table; }

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
    g_logs++;
}

// One wrapper for each function. The output of the caller is g_output.
#define RUN(name, call) static oserr_t __Run##name(void) { return call; }
#define TEXT (char*)g_output, TEXT_LENGTH
RUN(MakeDirectory, OSMakeDirectory("/a", 0))
RUN(ReadDirectory, OSReadDirectory(300, (OSDirectoryEntry_t*)g_output))
RUN(SeekFile, OSSeekFile(300, &(UInteger64_t) { .QuadPart = 5 }))
RUN(UnlinkPath, OSUnlinkPath("/a"))
RUN(MoveFile, OSMoveFile("/a", "/b", false))
RUN(LinkPath, OSLinkPath("/a", "/b", true))
RUN(GetFilePosition, OSGetFilePosition(300, (UInteger64_t*)g_output))
RUN(GetFileSize, OSGetFileSize(300, (UInteger64_t*)g_output))
RUN(SetFileSize, OSSetFileSize(300, &(UInteger64_t) { .QuadPart = 5 }))
RUN(SetFileSizeFromFd, SetFileSizeFromFd(3, 5))
RUN(ChangeAccess, ChangeFileHandleAccessFromFd(3, 1))
RUN(GetFileLink, GetFileLink("/a", TEXT))
RUN(GetFilePath, GetFilePathFromFd(3, TEXT))
RUN(StorageFromPath, GetStorageInformationFromPath("/a", 1, (OSStorageDescriptor_t*)g_output))
RUN(StorageFromFd, GetStorageInformationFromFd(3, (OSStorageDescriptor_t*)g_output))
RUN(FileSystemFromPath, GetFileSystemInformationFromPath("/a", 1, (OSFileSystemDescriptor_t*)g_output))
RUN(FileSystemFromFd, GetFileSystemInformationFromFd(3, (OSFileSystemDescriptor_t*)g_output))
RUN(FileFromPath, GetFileInformationFromPath("/a", 1, (OSFileDescriptor_t*)g_output))
RUN(FileFromFd, GetFileInformationFromFd(3, (OSFileDescriptor_t*)g_output))
RUN(Mount, OSMount("/a", "/b", "mfs", 0))
RUN(Unmount, OSUnmount("/b"))
RUN(SocketPair, OSSocketPair(&g_socket, &g_socket))
RUN(SocketBind, OSSocketBind(&g_socket, (const struct sockaddr*)"0123456789abcdef", 16))
RUN(SocketConnect, OSSocketConnect(&g_socket, (const struct sockaddr*)"0123456789abcdef", 16))
RUN(SocketAddress, OSSocketAddress(&g_socket, 0, (struct sockaddr*)g_output, 16))
RUN(SocketListen, OSSocketListen(&g_socket, 4))
RUN(SocketSetOption, OSSocketSetOption(&g_socket, 1, 2, "abcd", 4))
RUN(FullPath, OSGetFullPath("/a", 1, TEXT))
RUN(ProcessJoin, OSProcessJoin(9, 0, (int*)g_output))
RUN(ProcessSignal, OSProcessSignal(9, 1))
RUN(ProcessTerminate, OSProcessTerminate(1))
RUN(ProcessTickBase, OSProcessTickBase((clock_t*)g_output))
RUN(ProcessName, OSProcessCurrentName(TEXT))
RUN(ProcessAssemblyDirectory, OSProcessAssemblyDirectory(9, TEXT))
RUN(ProcessWorkingDirectory, OSProcessWorkingDirectory(9, TEXT))
RUN(ProcessSetWorkingDirectory, OSProcessSetWorkingDirectory("/a"))
RUN(DeviceIOCtl2, OSDeviceIOCtl2(1, 6, OSIOCTLREQUEST_BUS_CONTROL, g_output, 16))
RUN(UsbResetPeriodic, UsbTransferResetPeriodic(&g_device, 7))
RUN(UsbDequeuePeriodic, UsbTransferDequeuePeriodic(&g_device, 7))
RUN(Unwind, UnwindGetSection((void*)g_output, (UnwindSection_t*)g_output))

// The length is only written when the call worked.
static oserr_t
__RunSocketOption(void)
{
    socklen_t length = 16;
    oserr_t   oserr  = OSSocketOption(&g_socket, 1, 2, g_output, &length);

    EXPECT("OSSocketOption", "length", length == (oserr == OS_EOK ? 0 : 16));
    return oserr;
}

// A name in a working directory. The directory and the file information are asked for
// first. The buffer of the caller holds the directory after that.
static oserr_t
__RunFullPathOfName(void)
{
    oserr_t oserr = OSGetFullPath("a", 1, TEXT);

    memset(g_output, FILL, TEXT_LENGTH);
    return oserr;
}

static oserr_t
__RunLibraryLookup(void)
{
    void* address = OSLibraryLookupFunction(HANDLE_GLOBAL, "main");

    EXPECT("OSLibraryLookupFunction", "address", address == NULL);
    return g_lastError;
}

// Leaves the library loaded when the call worked.
static oserr_t
__RunLibraryLoad(void)
{
    Handle_t handle = OSLibraryLoad("load.dll");

    EXPECT("OSLibraryLoad", "handle", (handle == HANDLE_INVALID) == (g_lastError != OS_EOK));
    return g_lastError;
}

static oserr_t
__RunLibraryUnload(void)
{
    Handle_t handle = OSLibraryLoad("unload.dll");

    EXPECT("OSLibraryUnload", "load", handle != HANDLE_INVALID);
    return OSLibraryUnload(handle);
}

struct Call {
    const char*  Name;
    oserr_t    (*Run)(void);
    unsigned int Before;     // Requests that are answered before the one under test.
    unsigned int Flags;      // The flags of the wait.
    oserr_t      SendError;
    oserr_t      Good;       // The result of an answer with OS_EOK.
    size_t       Zeroed;     // Output bytes that an answer of zeros sets to zero.
    bool         IsText;     // A refused call writes the empty text of the service.
    size_t       ResultAt;   // Offset of the result in the answer.
    int          Logs;       // Log lines of a failed call.
    oserr_t      CallError;  // The error of a failed call, when it is not OS_EUNKNOWN.
};

#define FILED(name, ...)    { #name, __Run##name, 0, ASYNC, OS_EPROTOCOL, OS_EOK, __VA_ARGS__ }
#define OTHERS(name, ...)   { #name, __Run##name, 0, ASYNC, OS_EUNKNOWN, OS_EOK, __VA_ARGS__ }

static const struct Call g_calls[] = {
    FILED(MakeDirectory, 0), FILED(ReadDirectory, 0), FILED(SeekFile, 0), FILED(UnlinkPath, 0),
    FILED(MoveFile, 0), FILED(LinkPath, 0), FILED(GetFilePosition, 8), FILED(GetFileSize, 8),
    FILED(SetFileSize, 0), FILED(SetFileSizeFromFd, 0), FILED(ChangeAccess, 0),
    FILED(GetFileLink, 1, true), FILED(GetFilePath, 1, true), FILED(StorageFromPath, 0),
    FILED(StorageFromFd, 0), FILED(FileSystemFromPath, 0), FILED(FileSystemFromFd, 0),
    FILED(FileFromPath, 0), FILED(FileFromFd, 0), FILED(Mount, 0), FILED(Unmount, 0),
    FILED(FullPath, 1, true),
    { "FullPathOfName", __RunFullPathOfName, 2, ASYNC, OS_EPROTOCOL, OS_EOK, 0 },
    FILED(DeviceIOCtl2, 0, false, sizeof(uint32_t)),
    OTHERS(SocketPair, 0), OTHERS(SocketBind, 0), OTHERS(SocketConnect, 0), OTHERS(SocketAddress, 0),
    OTHERS(SocketListen, 0), OTHERS(SocketSetOption, 0), OTHERS(SocketOption, 0),
    OTHERS(ProcessJoin, sizeof(int)), OTHERS(ProcessSignal, 0),
    { "ProcessTerminate", __RunProcessTerminate, 0, 0, OS_EUNKNOWN, OS_EOK, 0 },
    OTHERS(ProcessTickBase, sizeof(clock_t)), OTHERS(ProcessName, 1, true),
    OTHERS(ProcessAssemblyDirectory, 1, true), OTHERS(ProcessWorkingDirectory, 1, true),
    OTHERS(ProcessSetWorkingDirectory, 0), OTHERS(LibraryLookup, 0),
    // The wait with a time limit in libusb does not look at the status of the call. The
    // answer that cannot be read shows the failure.
    OTHERS(UsbResetPeriodic, 0, false, 0, 0, OS_EPROTOCOL),
    OTHERS(UsbDequeuePeriodic, 0, false, 0, 0, OS_EPROTOCOL), OTHERS(LibraryLoad, 0),
    { "LibraryUnload", __RunLibraryUnload, 1, ASYNC, OS_EUNKNOWN, OS_EOK, 0 },
    // An answer of zeros names no module.
    { "Unwind", __RunUnwind, 0, 0, OS_EUNKNOWN, OS_ENOENT, 0, false, 0, 1 },
};

// The answer to a library load: the result, the handle and the entry point.
static const uint8_t*
__LibraryAnswer(size_t* lengthOut)
{
    static uint8_t answer[sizeof(oserr_t) + 2 * sizeof(uintptr_t)];
    uintptr_t      handle = 0x7000;
    oserr_t        result = OS_EOK;

    memcpy(answer, &result, sizeof(result));
    memcpy(answer + sizeof(result), &handle, sizeof(handle));
    *lengthOut = sizeof(answer);
    return answer;
}

// Runs a call with one kind of answer to the request under test. The other requests
// get an answer that works. Returns the result of the call.
static oserr_t
__Run(const struct Call* call, enum AnswerKind kind, const void* payload, size_t length)
{
    static const uint8_t zeros[256];
    const uint8_t*       libraryAnswer;
    size_t               libraryLength;

    libraryAnswer = __LibraryAnswer(&libraryLength);
    memset(g_output, FILL, sizeof(g_output));
    g_logs      = 0;
    g_lastError = OS_EOK;
    ResultHostReset();
    for (unsigned int i = 0; i < call->Before; i++) {
        if (call->Run == __RunLibraryUnload) {
            ResultHostAdd(ANSWER_READ, libraryAnswer, libraryLength);
        } else {
            ResultHostAdd(ANSWER_READ, zeros, sizeof(zeros));
        }
    }
    ResultHostAdd(kind, payload, length);
    return call->Run();
}

static bool
__OutputIs(size_t offset, size_t length, uint8_t value)
{
    for (size_t i = 0; i < length; i++) {
        if (g_output[offset + i] != value) {
            return false;
        }
    }
    return true;
}

static void
__TestFailures(const struct Call* call)
{
    static const struct { enum AnswerKind Kind; const char* Name; } kinds[] = {
        { ANSWER_SEND_FAILS, "failed send" }, { ANSWER_WAIT_FAILS, "failed wait" },
        { ANSWER_CALL_FAILS, "failed call" }, { ANSWER_SHORT, "unreadable answer" },
    };
    static uint8_t refused[256];
    oserr_t        error = OS_EPERMISSIONS;
    oserr_t        expected;
    oserr_t        oserr;

    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        oserr = __Run(call, kinds[i].Kind, NULL, 0);
        if (kinds[i].Kind == ANSWER_SEND_FAILS) {
            expected = call->SendError;
        } else if (kinds[i].Kind == ANSWER_CALL_FAILS && call->CallError != OS_EOK) {
            expected = call->CallError;
        } else {
            expected = kinds[i].Kind == ANSWER_SHORT ? OS_EPROTOCOL : OS_EUNKNOWN;
        }
        if (oserr != expected) {
            g_failures++;
            printf("FAIL %s, %s: returned %u, expected %u\n", call->Name, kinds[i].Name, oserr, expected);
        }
        EXPECT(call->Name, kinds[i].Name, __OutputIs(0, sizeof(g_output), FILL));
        EXPECT(call->Name, kinds[i].Name, ResultHostStored() == 0);
        EXPECT(call->Name, kinds[i].Name, ResultHostSends() == (int)call->Before + 1);
        EXPECT(call->Name, kinds[i].Name, g_logs == call->Logs);
        if (kinds[i].Kind != ANSWER_SEND_FAILS) {
            EXPECT(call->Name, kinds[i].Name, ResultHostFlags() == call->Flags);
        }
    }

    // processd has no error to give in its answer about the modules.
    if (call->Run == __RunUnwind) {
        return;
    }
    memcpy(refused + call->ResultAt, &error, sizeof(error));
    oserr = __Run(call, ANSWER_READ, refused, sizeof(refused));
    memset(refused, 0, sizeof(refused));
    EXPECT(call->Name, "refused", oserr == OS_EPERMISSIONS);
    EXPECT(call->Name, "refused", ResultHostStored() == 0);
    if (call->IsText) {
        EXPECT(call->Name, "refused", g_output[0] == 0);
    } else {
        EXPECT(call->Name, "refused", __OutputIs(0, sizeof(g_output), FILL));
    }
}

static void
__TestGood(const struct Call* call)
{
    static const uint8_t zeros[256];
    const uint8_t*       answer = zeros;
    size_t               length = sizeof(zeros);
    oserr_t              oserr;

    if (call->Run == __RunLibraryLoad) {
        answer = __LibraryAnswer(&length);
    }
    oserr = __Run(call, ANSWER_READ, answer, length);
    EXPECT(call->Name, "good answer", oserr == call->Good);
    EXPECT(call->Name, "good answer", ResultHostFlags() == call->Flags);
    EXPECT(call->Name, "good answer", ResultHostStored() == 0 && g_logs == 0);
    if (call->Zeroed != 0) {
        EXPECT(call->Name, "good answer", __OutputIs(0, call->Zeroed, 0));
        EXPECT(call->Name, "good answer", __OutputIs(call->Zeroed, sizeof(g_output) - call->Zeroed, FILL));
    }
}

// A text that is longer than the buffer is an error of its own. The buffer holds the
// first part, with the terminator.
static void
__TestLongText(const struct Call* call)
{
    static uint8_t answer[256];
    uint32_t       length = 200;
    oserr_t        oserr;

    memset(answer, 0, sizeof(answer));
    memcpy(answer + sizeof(oserr_t), &length, sizeof(length));
    memset(answer + sizeof(oserr_t) + sizeof(length), 'a', length);
    oserr = __Run(call, ANSWER_READ, answer, sizeof(oserr_t) + sizeof(length) + length + 1);
    EXPECT(call->Name, "long text", oserr == OS_EBUFFER);
    EXPECT(call->Name, "long text", __OutputIs(0, TEXT_LENGTH - 1, 'a') && g_output[TEXT_LENGTH - 1] == 0);
    EXPECT(call->Name, "long text", g_output[TEXT_LENGTH] == FILL && ResultHostStored() == 0);
}

static const struct Call*
__FindCall(const char* name)
{
    for (size_t i = 0; i < sizeof(g_calls) / sizeof(g_calls[0]); i++) {
        if (!strcmp(g_calls[i].Name, name)) {
            return &g_calls[i];
        }
    }
    printf("no call %s\n", name);
    exit(1);
}

// getsockname and getpeername cut an address off that is longer than the buffer, and
// that is no error. A cut off socket option is one.
static void
__TestLongArrays(const struct Call* call)
{
    uint8_t  answer[sizeof(oserr_t) + sizeof(uint32_t) + 28 + sizeof(int)] = { 0 };
    uint32_t count = 28;

    memcpy(answer + sizeof(oserr_t), &count, sizeof(count));
    memset(answer + sizeof(oserr_t) + sizeof(count), 0x11, count);
    EXPECT("SocketAddress", "long address",
           __Run(__FindCall("SocketAddress"), ANSWER_READ, answer, sizeof(answer)) == OS_EOK);
    EXPECT("SocketAddress", "long address", __OutputIs(0, 16, 0x11) && g_output[16] == FILL);
    EXPECT("SocketOption", "long option",
           __Run(__FindCall("SocketOption"), ANSWER_READ, answer, sizeof(answer)) == OS_EPROTOCOL);
}

// Unloads a library with one kind of answer and loads it again. Returns how many
// requests the second load sent.
static int
__ReloadAfter(enum AnswerKind kind, const void* payload, size_t payloadLength)
{
    static const uint8_t zeros[256];
    const struct Call*   call = __FindCall("LibraryUnload");
    const uint8_t*       answer;
    size_t               length;
    Handle_t             handle;
    int                  sends;

    (void)__Run(call, kind, payload, payloadLength);
    answer = __LibraryAnswer(&length);
    ResultHostReset();
    ResultHostAdd(ANSWER_READ, answer, length);
    handle = OSLibraryLoad("unload.dll");
    EXPECT(call->Name, "load again", handle != HANDLE_INVALID);
    sends = ResultHostSends();

    ResultHostReset();
    ResultHostAdd(ANSWER_READ, zeros, sizeof(zeros));
    EXPECT(call->Name, "unload again", OSLibraryUnload(handle) == OS_EOK);
    return sends;
}

// A name is looked up in the working directory first. Without that directory the
// lookup must end, and not use what the buffer of the caller held before.
static void
__TestNoWorkingDirectory(const struct Call* call)
{
    static const struct { enum AnswerKind Kind; const char* Name; oserr_t Expected; } kinds[] = {
        { ANSWER_SEND_FAILS, "directory: failed send", OS_EUNKNOWN },
        { ANSWER_WAIT_FAILS, "directory: failed wait", OS_EUNKNOWN },
        { ANSWER_CALL_FAILS, "directory: failed call", OS_EUNKNOWN },
        { ANSWER_SHORT, "directory: unreadable answer", OS_EPROTOCOL },
        { ANSWER_READ, "directory: refused", OS_EPERMISSIONS },
    };
    static const uint8_t zeros[256];
    static uint8_t       refused[256];
    oserr_t              error = OS_EPERMISSIONS;
    oserr_t              oserr;

    memcpy(refused, &error, sizeof(error));
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        memcpy(g_output, "/old", 5);
        ResultHostReset();
        ResultHostAdd(kinds[i].Kind, refused, sizeof(refused));
        // The file information and the full path, which must not be asked for.
        ResultHostAdd(ANSWER_READ, zeros, sizeof(zeros));
        ResultHostAdd(ANSWER_READ, zeros, sizeof(zeros));
        oserr = OSGetFullPath("a", 1, TEXT);
        EXPECT("FullPathOfName", kinds[i].Name, oserr == kinds[i].Expected);
        EXPECT("FullPathOfName", kinds[i].Name, ResultHostSends() == 1 && ResultHostStored() == 0);
    }
}

// The old handle is only used again when the process service refused the unload.
static void
__TestReload(const struct Call* call)
{
    uint8_t refused[sizeof(oserr_t)];
    oserr_t error = OS_EPERMISSIONS;

    memcpy(refused, &error, sizeof(error));
    EXPECT("LibraryUnload", "reload after a failed send", __ReloadAfter(ANSWER_SEND_FAILS, NULL, 0) == 1);
    EXPECT("LibraryUnload", "reload after a failed wait", __ReloadAfter(ANSWER_WAIT_FAILS, NULL, 0) == 1);
    EXPECT("LibraryUnload", "reload after a failed call", __ReloadAfter(ANSWER_CALL_FAILS, NULL, 0) == 1);
    EXPECT("LibraryUnload", "reload after a short answer", __ReloadAfter(ANSWER_SHORT, NULL, 0) == 1);
    EXPECT("LibraryUnload", "reload after a refusal", __ReloadAfter(ANSWER_READ, refused, sizeof(refused)) == 0);
}

static void
__TestParameters(const struct Call* call)
{
    ResultHostReset();
    EXPECT("ProcessJoin", "no exit code", OSProcessJoin(9, 0, NULL) == OS_EINVALPARAMS);
    EXPECT("ProcessName", "no buffer", OSProcessCurrentName(NULL, 8) == OS_EINVALPARAMS);
    EXPECT("ProcessName", "no length", OSProcessCurrentName((char*)g_output, 0) == OS_EINVALPARAMS);
}

static void
__TestCall(const struct Call* call)
{
    // A library that is loaded needs no second request, so the failures come first.
    __TestFailures(call);
    __TestGood(call);
    if (call->IsText) {
        __TestLongText(call);
    }
}

// Runs a test in a process of its own, as a function that goes on with an answer that
// it never got can crash.
static void
__InChild(const char* name, void (*test)(const struct Call*), const struct Call* call)
{
    int status = -1;
    int child;

    fflush(NULL);
    child = fork();
    if (child == 0) {
        test(call);
        fflush(NULL);
        _Exit(g_failures != 0 ? 1 : 0);
    }
    EXPECT(name, "start of the test", child > 0 && waitpid(child, &status, 0) == child);
    if (status != 0) {
        g_failures++;
        // A crash can lose the lines of the child.
        printf("FAIL %s: exit status 0x%x\n", name, status);
    }
}

int
main(void)
{
    size_t count = sizeof(g_calls) / sizeof(g_calls[0]);

    setenv("PATH", "", 1);
    g_client = ResultHostStart();
    for (size_t i = 0; i < count; i++) {
        __InChild(g_calls[i].Name, __TestCall, &g_calls[i]);
    }
    __InChild("long arrays", __TestLongArrays, NULL);
    __InChild("no working directory", __TestNoWorkingDirectory, NULL);
    __InChild("library reload", __TestReload, NULL);
    __InChild("parameters", __TestParameters, NULL);

    if (g_failures != 0) {
        printf("%d of the tests failed\n", g_failures);
        return 1;
    }
    printf("libos results: %zu functions passed\n", count);
    return 0;
}
