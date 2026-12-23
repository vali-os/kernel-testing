// Exercise the program side of the library service: dlsym, dlopen and dlclose
// of the C library over OSLibraryLookupFunction, OSLibraryLoad and
// OSLibraryUnload of libos. dlfcn.c, shared_objects.c and error_codes.c are
// the production sources. The test answers the requests to processd.
//
// The defects that are covered:
// - A failed lookup must give NULL and errno, whatever address processd sent.
// - dlsym(RTLD_DEFAULT, ...) failed with EINVAL, as RTLD_DEFAULT is a null
//   pointer and libos takes that for an invalid handle.
// - dlsym with the handle of dlopen(NULL) failed with ENOSYS until the first
//   library had been loaded.
// - A failed dlopen returned the handle of the reply, which processd left
//   unset.
// - dlopen kept the library table locked, and the library loaded, when it
//   ran out of memory.
// - dlopen("") sent the empty path to processd and ran the program's entry
//   point as a library initializer.
// - dlclose left the library in the table, so the next dlopen of that path
//   returned the handle processd had dropped.
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The host errno.h has no EOK and no _set_errno.
#define EOK 0
#define _set_errno(value) (errno = (value))

// testing/include/crtdefs.h does not list this action yet. The value is the
// one of librt/libc/include/crtdefs.h.
#ifndef DLL_ACTION_TLSREGISTER
#define DLL_ACTION_TLSREGISTER 4
#endif

// The sanitizer runtime of the host calls the host's dlsym and dlopen, so
// the functions under test get other names here.
#define dlopen  __ValiDlOpen
#define dlclose __ValiDlClose
#define dlsym   __ValiDlSym
#define dlerror __ValiDlError

// The allocations of libos go through the test, which counts them and can
// make one fail.
static void* __TestMalloc(size_t);
static char* __TestStrdup(const char*);
static void  __TestFree(void*);
#define malloc __TestMalloc
#define strdup __TestStrdup
#define free   __TestFree
#ifndef LIBRARY_CLIENT_SOURCE
#define LIBRARY_CLIENT_SOURCE "../librt/libos/services/shared_objects.c"
#endif
#include LIBRARY_CLIENT_SOURCE
#undef malloc
#undef strdup
#undef free
#ifndef DLFCN_SOURCE
#define DLFCN_SOURCE "../librt/libc/dl/dlfcn.c"
#endif
#include DLFCN_SOURCE
#include "../librt/libos/error_codes.c"

#define TEST_PROCESS    77
#define LIBRARY_HANDLE  ((Handle_t)0x5000)
#define UNKNOWN_HANDLE  ((Handle_t)0x6000)
#define RELOADED_HANDLE ((Handle_t)0x8000)
#define MAIN_ADDRESS    ((uintptr_t)0x401200)
#define DRAW_ADDRESS    ((uintptr_t)0x7002340)
// processd used to send its error code as the address of a failed lookup.
// The test sends it with every failure, to show the address is not used.
#define BOGUS_ADDRESS   ((uintptr_t)OS_ENOENT)

// The answers of processd to the next requests.
static oserr_t   g_lookupStatus;
static uintptr_t g_lookupAddress;
static oserr_t   g_loadStatus;
static Handle_t  g_loadHandle;
static oserr_t   g_unloadStatus;

// What the requests carried.
static unsigned int g_lookupRequests;
static uintptr_t    g_lookupHandle;
static char         g_lookupName[32];
static unsigned int g_loadRequests;
static char         g_loadPath[32];
static unsigned int g_unloadRequests;
static uintptr_t    g_unloadHandle;

static int g_lockDepth;
static int g_libraryActions[8];
static int g_libraryActionCount;

// Allocations of libos that are not freed yet. With g_failAllocation at N,
// the Nth allocation from now fails (1 is the next one), 0 fails none.
static int g_allocations;
static int g_failAllocation;

static void*
__TestMalloc(
    _In_ size_t length)
{
    void* memory;

    if (g_failAllocation > 0 && --g_failAllocation == 0) {
        return NULL;
    }
    memory = malloc(length);
    assert(memory != NULL);
    g_allocations++;
    return memory;
}

static char*
__TestStrdup(
    _In_ const char* string)
{
    char* copy = __TestMalloc(strlen(string) + 1);

    if (copy != NULL) {
        strcpy(copy, string);
    }
    return copy;
}

static void
__TestFree(
    _In_ void* memory)
{
    if (memory != NULL) {
        assert(g_allocations > 0);
        g_allocations--;
        free(memory);
    }
}

int
__crt_is_phoenix(void)
{
    return 0;
}

uuid_t
__crt_process_id(void)
{
    return TEST_PROCESS;
}

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)1;
}

uuid_t
OSServiceGetProcess(void)
{
    return 10;
}

// The memory functions of the library table's hashtable.
void*
dsalloc(
    _In_ size_t size)
{
    return malloc(size);
}

void
dsfree(
    _In_ void* memory)
{
    free(memory);
}

oserr_t
MutexLock(
    _In_ Mutex_t* mutex)
{
    assert(mutex != NULL && g_lockDepth == 0);
    g_lockDepth++;
    return OS_EOK;
}

oserr_t
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    assert(mutex != NULL && g_lockDepth == 1);
    g_lockDepth--;
    return OS_EOK;
}

void
CallOnce(
    _In_ OnceFlag_t* flag,
    _In_ void      (*function)(void))
{
    static bool called;

    assert(flag != NULL);
    if (!called) {
        called = true;
        function();
    }
}

int
gracht_client_await(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags)
{
    assert(flags == GRACHT_AWAIT_ASYNC);
    return 0;
}

// Every request in this test gets an answer. testing/libos_result_test.py fails them.
int
gracht_client_get_status(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    assert(!"a request was given up");
    return 0;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    assert(!"unexpected log line");
}

int
sys_library_get_function(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   processId,
    _In_ const uintptr_t                handle,
    _In_ const char*                    name)
{
    assert(processId == TEST_PROCESS && name != NULL);
    g_lookupRequests++;
    g_lookupHandle = handle;
    snprintf(g_lookupName, sizeof(g_lookupName), "%s", name);
    return 0;
}

int
sys_library_get_function_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut,
    _Out_ uintptr_t*                     addressOut)
{
    *resultOut  = g_lookupStatus;
    *addressOut = g_lookupAddress;
    return 0;
}

// The entry point of the test library. OSLibraryLoad and OSLibraryUnload
// call it with a DLL_ACTION_* value.
static void
__LibraryEntry(
    _In_ int action)
{
    assert(g_libraryActionCount < 8);
    g_libraryActions[g_libraryActionCount++] = action;
}

int
sys_library_load(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   processId,
    _In_ const char*                    path)
{
    assert(processId == TEST_PROCESS && path != NULL && path[0] != '\0');
    g_loadRequests++;
    snprintf(g_loadPath, sizeof(g_loadPath), "%s", path);
    return 0;
}

int
sys_library_load_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut,
    _Out_ uintptr_t*                     handleOut,
    _Out_ uintptr_t*                     entryOut)
{
    *resultOut = g_loadStatus;
    *handleOut = (uintptr_t)g_loadHandle;
    *entryOut  = (uintptr_t)__LibraryEntry;
    return 0;
}

int
sys_library_unload(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   processId,
    _In_ const uintptr_t                handle)
{
    assert(processId == TEST_PROCESS);
    g_unloadRequests++;
    g_unloadHandle = handle;
    return 0;
}

int
sys_library_unload_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut)
{
    *resultOut = g_unloadStatus;
    return 0;
}

// Runs dlsym with processd answering status and address. Returns what dlsym
// returned, with errno as dlsym left it.
static void*
__Lookup(
    _In_ void*       handle,
    _In_ const char* name,
    _In_ oserr_t     status,
    _In_ uintptr_t   address)
{
    g_lookupStatus  = status;
    g_lookupAddress = address;
    errno = 0;
    return dlsym(handle, name);
}

// Lookups in the program's own image, before any library was loaded.
static void
__TestGlobalLookup(void)
{
    void* global;
    void* function;

    // RTLD_DEFAULT is a null pointer. It must reach processd as the global
    // handle and not be refused as an invalid handle.
    function = __Lookup(RTLD_DEFAULT, "main", OS_EOK, MAIN_ADDRESS);
    assert(function == (void*)MAIN_ADDRESS);
    assert(g_lookupRequests == 1 && g_lookupHandle == (uintptr_t)HANDLE_GLOBAL);
    assert(strcmp(g_lookupName, "main") == 0);

    // dlopen(NULL) gives the global handle without a request to processd.
    // The handle must work although no library was loaded.
    global = dlopen(NULL, RTLD_NOW);
    assert(global == HANDLE_GLOBAL && g_loadRequests == 0);
    function = __Lookup(global, "main", OS_EOK, MAIN_ADDRESS);
    assert(function == (void*)MAIN_ADDRESS);
    assert(g_lookupRequests == 2 && g_lookupHandle == (uintptr_t)HANDLE_GLOBAL);

    // A name the program does not export.
    function = __Lookup(RTLD_DEFAULT, "missing", OS_ENOENT, BOGUS_ADDRESS);
    assert(function == NULL && errno == ENOENT && g_lookupRequests == 3);
    function = __Lookup(global, "missing", OS_ENOENT, BOGUS_ADDRESS);
    assert(function == NULL && errno == ENOENT && g_lookupRequests == 4);

    // No request is made without a name, or with a library handle while no
    // library is loaded.
    function = __Lookup(global, NULL, OS_EOK, MAIN_ADDRESS);
    assert(function == NULL && errno == EINVAL && g_lookupRequests == 4);
    function = __Lookup(LIBRARY_HANDLE, "draw", OS_EOK, DRAW_ADDRESS);
    assert(function == NULL && errno == ENOSYS && g_lookupRequests == 4);

    // Closing the global handle unloads nothing.
    assert(dlclose(global) == 0 && g_unloadRequests == 0);
}

// Runs dlopen with processd answering status and handle. Returns what dlopen
// returned, with errno as dlopen left it.
static void*
__Load(
    _In_ const char* path,
    _In_ oserr_t     status,
    _In_ Handle_t    handle)
{
    g_loadStatus = status;
    g_loadHandle = handle;
    errno = 0;
    return dlopen(path, RTLD_NOW);
}

// Loads that fail. Each must give NULL and errno, leave the library table
// unlocked, keep no memory and run no initializer.
static void
__TestLoadFailure(void)
{
    void* library;

    // An empty path is the program's own image, like NULL.
    library = __Load("", OS_EOK, LIBRARY_HANDLE);
    assert(library == HANDLE_GLOBAL && g_loadRequests == 0);

    // processd cannot load the library. The handle of its reply must not
    // come back, however valid it looks.
    library = __Load("missing.dll", OS_ENOENT, LIBRARY_HANDLE);
    assert(library == NULL && errno == ENOENT);
    assert(g_loadRequests == 1 && strcmp(g_loadPath, "missing.dll") == 0);
    assert(g_lockDepth == 0 && g_allocations == 0 && g_libraryActionCount == 0);

    // The failure is not remembered. The next dlopen asks processd again.
    library = __Load("missing.dll", OS_ENOENT, LIBRARY_HANDLE);
    assert(library == NULL && errno == ENOENT && g_loadRequests == 2);
    assert(g_lockDepth == 0 && g_allocations == 0 && g_libraryActionCount == 0);

    // A reply that claims success without a handle.
    library = __Load("missing.dll", OS_EOK, HANDLE_INVALID);
    assert(library == NULL && errno == EINVAL && g_loadRequests == 3);
    assert(g_lockDepth == 0 && g_allocations == 0 && g_libraryActionCount == 0);

    // Out of memory, for each of the two allocations of a table entry.
    // processd is not asked to load anything.
    g_failAllocation = 1;
    library = __Load("library.dll", OS_EOK, LIBRARY_HANDLE);
    assert(library == NULL && errno == ENOMEM && g_loadRequests == 3);
    assert(g_lockDepth == 0 && g_allocations == 0 && g_failAllocation == 0);
    g_failAllocation = 2;
    library = __Load("library.dll", OS_EOK, LIBRARY_HANDLE);
    assert(library == NULL && errno == ENOMEM && g_loadRequests == 3);
    assert(g_lockDepth == 0 && g_allocations == 0 && g_failAllocation == 0);
    assert(g_libraryActionCount == 0);
}

// Lookups in a library the program loaded.
static void
__TestLibraryLookup(void)
{
    void* library;
    void* function;

    library = __Load("library.dll", OS_EOK, LIBRARY_HANDLE);
    assert(library == LIBRARY_HANDLE && g_loadRequests == 4);
    assert(strcmp(g_loadPath, "library.dll") == 0 && g_allocations == 2);
    assert(g_libraryActionCount == 2);
    assert(g_libraryActions[0] == DLL_ACTION_TLSREGISTER);
    assert(g_libraryActions[1] == DLL_ACTION_INITIALIZE);

    // An export that is present.
    function = __Lookup(library, "draw", OS_EOK, DRAW_ADDRESS);
    assert(function == (void*)DRAW_ADDRESS);
    assert(g_lookupRequests == 5 && g_lookupHandle == (uintptr_t)LIBRARY_HANDLE);
    assert(strcmp(g_lookupName, "draw") == 0);

    // An export that is missing gives NULL and ENOENT. The address processd
    // sent along is ignored.
    function = __Lookup(library, "missing", OS_ENOENT, BOGUS_ADDRESS);
    assert(function == NULL && errno == ENOENT && g_lookupRequests == 6);

    // A handle processd knows no image for.
    function = __Lookup(UNKNOWN_HANDLE, "draw", OS_EINVALPARAMS, BOGUS_ADDRESS);
    assert(function == NULL && errno == EINVAL && g_lookupRequests == 7);
    assert(g_lookupHandle == (uintptr_t)UNKNOWN_HANDLE);

    // An export that is forwarded to another library.
    function = __Lookup(library, "forwarded", OS_ENOTSUPPORTED, BOGUS_ADDRESS);
    assert(function == NULL && errno == ENOTSUP && g_lookupRequests == 8);

    // The global handle still means the program's own image.
    function = __Lookup(RTLD_DEFAULT, "main", OS_EOK, MAIN_ADDRESS);
    assert(function == (void*)MAIN_ADDRESS);
    assert(g_lookupRequests == 9 && g_lookupHandle == (uintptr_t)HANDLE_GLOBAL);

    // A second dlopen of the path is answered from the library table. The
    // library stays loaded until both are closed.
    assert(__Load("library.dll", OS_EOK, RELOADED_HANDLE) == LIBRARY_HANDLE);
    assert(g_loadRequests == 4 && g_libraryActionCount == 2);
    g_unloadStatus = OS_EOK;
    assert(dlclose(library) == 0);
    assert(g_unloadRequests == 0 && g_libraryActionCount == 2);

    assert(dlclose(library) == 0);
    assert(g_unloadRequests == 1 && g_unloadHandle == (uintptr_t)LIBRARY_HANDLE);
    assert(g_libraryActionCount == 3 && g_libraryActions[2] == DLL_ACTION_FINALIZE);
    assert(g_allocations == 0);

    // processd dropped the handle at the unload. A new dlopen of the path
    // must load the library again and return the new handle.
    library = __Load("library.dll", OS_EOK, RELOADED_HANDLE);
    assert(library == RELOADED_HANDLE && g_loadRequests == 5);
    assert(g_libraryActionCount == 5);
    assert(g_libraryActions[3] == DLL_ACTION_TLSREGISTER);
    assert(g_libraryActions[4] == DLL_ACTION_INITIALIZE);
    assert(dlclose(library) == 0);
    assert(g_unloadRequests == 2 && g_unloadHandle == (uintptr_t)RELOADED_HANDLE);
    assert(g_libraryActionCount == 6 && g_allocations == 0);
}

int
main(void)
{
    __TestGlobalLookup();
    __TestLoadFailure();
    __TestLibraryLookup();
    assert(g_lockDepth == 0);
    puts("Library client: failed and repeated loads, default and global handles, missing exports and unknown handles passed");
    return 0;
}
