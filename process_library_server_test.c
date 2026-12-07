// Exercise the library service of processd: how it loads a library for a
// running process (PmLoadLibrary, PEImageLoadLibrary, PEImageLoad and
// PEResolvePath) and how it looks up a function that a loaded image exports
// (PmGetLibraryFunction and PEImageFindExport), with the load and
// get_function requests. loader.c, resolver.c, imports.c, module.c, process.c
// and requests.c are the production sources. The fixtures of the startup
// server test are reused. Reading and mapping the image file is replaced by
// MapperLoadModule below.
//
// PEImageFindExport used to return the address and its error codes through
// the same value. A lookup of a missing export answered OS_EOK with OS_ENOENT
// (3) as the address, and dlsym handed that to the program as a pointer. The
// status is now separate, and the address is 0 whenever the lookup fails.
//
// The load had three defects. A file name that no load path holds resolved
// with OS_EOK and no path, so the loader went on with a pointer that was never
// set. A loaded library was answered with the key and the entry point of the
// program image. A failed load sent whatever the handle and entry point
// variables held.
#define main __StartupServerTestMain
#include "process_startup_server_test.c"
#undef main

#include <module.h>
#include <os/services/file.h>
#include <os/services/path.h>
#include <os/spinlock.h>
#include "../services/processd/pe/private.h"

#define TEST_PROCESS      77
#define PROGRAM_NAME      "program.run"
#define PROGRAM_BASE      0x400000
#define PROGRAM_MAIN_RVA  0x1200
#define LIBRARY_NAME      "library.dll"
#define LIBRARY_BASE      0x7000000
#define LIBRARY_DRAW_RVA  0x2340
// The library the test loads. It is found in the load path LOAD_PATH, the
// other file names of the test are in no load path.
#define LOAD_PATH         "/lib"
#define SECOND_NAME       "second.dll"
#define SECOND_PATH       LOAD_PATH "/" SECOND_NAME
#define SECOND_BASE       0x9000000
#define SECOND_ENTRY_RVA  0x1000
#define SECOND_PAINT_RVA  0x4560
// A value no lookup returns. The address outputs start with it, so the test
// sees whether a failed lookup wrote 0.
#define STALE_ADDRESS     ((uintptr_t)0xDEADBEEF)
#define STALE_HANDLE      ((Handle_t)0xDEADBEEF)

static oserr_t      g_lookupResponse;
static uintptr_t    g_lookupAddress;
static unsigned int g_lookupResponses;

static oserr_t      g_loadResponse;
static uintptr_t    g_loadHandle;
static uintptr_t    g_loadEntry;
static unsigned int g_loadResponses;

// How often the loader asked for an image file to be mapped.
static unsigned int   g_mapRequests;
static struct Module* g_secondModule;

int
sys_library_get_function_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result,
    _In_ uintptr_t              address)
{
    g_lookupResponse = result;
    g_lookupAddress  = address;
    g_lookupResponses++;
    return 0;
}

int
sys_library_load_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result,
    _In_ uintptr_t              handle,
    _In_ uintptr_t              entry)
{
    g_loadResponse = result;
    g_loadHandle   = handle;
    g_loadEntry    = entry;
    g_loadResponses++;
    return 0;
}

// The test's mstrings are plain C strings, as in the startup server test.
// These are the mstring functions the load path uses.
mstring_t*
mstr_new_u8(
    _In_ const char* string)
{
    return (mstring_t*)strdup(string);
}

mstring_t*
mstr_clone(
    _In_ mstring_t* string)
{
    return (mstring_t*)strdup((const char*)string);
}

char*
mstr_u8(
    _In_ mstring_t* string)
{
    return strdup((const char*)string);
}

mchar_t
mstr_at(
    _In_ mstring_t* string,
    _In_ int        index)
{
    return (mchar_t)((const char*)string)[index];
}

mstring_t*
mstr_path_basename(
    _In_ mstring_t* path)
{
    const char* separator = strrchr((const char*)path, '/');
    return (mstring_t*)strdup(separator != NULL ? separator + 1 : (const char*)path);
}

// The ramdisk is only searched for load paths under /initfs/, which this
// test does not use.
mstring_t*
mstr_fmt(
    _In_ const char* format,
    _In_ ...)
{
    assert(0 && "No ramdisk path is expected");
    return NULL;
}

oserr_t
PmBootstrapFindRamdiskFile(
    _In_      mstring_t* path,
    _Out_Opt_ void**     bufferOut,
    _Out_Opt_ size_t*    bufferSizeOut)
{
    assert(0 && "No ramdisk lookup is expected");
    return OS_ENOENT;
}

char*
OSPathJoin(
    _In_ const char* path1,
    _In_ const char* path2)
{
    size_t length = strlen(path1) + strlen(path2) + 2;
    char*  joined = malloc(length);

    assert(joined != NULL);
    snprintf(joined, length, "%s/%s", path1, path2);
    return joined;
}

// The file system of the test holds one file, SECOND_PATH.
oserr_t
GetFileInformationFromPath(
    _In_ const char*         path,
    _In_ int                 followLinks,
    _In_ OSFileDescriptor_t* descriptor)
{
    return strcmp(path, SECOND_PATH) == 0 ? OS_EOK : OS_ENOENT;
}

// Stands in for reading and mapping an image file. Only SECOND_PATH can be
// mapped. The path must be one the resolver produced.
oserr_t
MapperLoadModule(
    _In_  struct PEImageLoadContext* loadContext,
    _In_  mstring_t*                 path,
    _Out_ struct ModuleMapping**     moduleMappingOut)
{
    struct ModuleMapping* mapping;

    assert(loadContext != NULL && path != NULL);
    g_mapRequests++;
    if (strcmp((const char*)path, SECOND_PATH) != 0) {
        return OS_ENOENT;
    }

    mapping = calloc(1, sizeof(*mapping));
    assert(mapping != NULL);
    mapping->MappingBase = SECOND_BASE;
    mapping->Module      = g_secondModule;
    *moduleMappingOut = mapping;
    return OS_EOK;
}

void
ModuleMappingDelete(
    _In_ struct ModuleMapping* moduleMapping)
{
    free(moduleMapping);
}

oserr_t
PERuntimeRelocationsProcess(
    _In_ struct ModuleMapping* moduleMapping)
{
    assert(moduleMapping != NULL);
    return OS_EOK;
}

// processd answers an empty path with the entry point of the program image.
// The C library never sends an empty path, and this test does not either.
oserr_t
PEImageLoadContextModuleEntryPoint(
    _In_  struct PEImageLoadContext* loadContext,
    _In_  mstring_t*                 moduleName,
    _Out_ uintptr_t*                 moduleEntryPointOut)
{
    assert(0 && "No load of an empty path is expected");
    return OS_ENOTSUPPORTED;
}

// The lock of the import list of a module map entry.
static int g_spinlockDepth;

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    assert(lock != NULL);
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    assert(lock != NULL && g_spinlockDepth == 0);
    g_spinlockDepth++;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    assert(lock != NULL && g_spinlockDepth == 1);
    g_spinlockDepth--;
}

// The loader takes the next free module ID and gives it back, to learn which
// ID the image it is about to load gets. IDs 0 and 1 belong to the program
// and the library that __AddProcess lists.
static int g_nextModuleID = 2;

int
PEImageLoadContextGetID(
    _In_ struct PEImageLoadContext* loadContext)
{
    assert(loadContext != NULL);
    return g_nextModuleID++;
}

void
PEImageLoadContextPutID(
    _In_ struct PEImageLoadContext* loadContext,
    _In_ int                        id)
{
    assert(loadContext != NULL && id == g_nextModuleID - 1);
    g_nextModuleID--;
}

// The module map of a load context is keyed by image name. The test's
// mstrings are plain C strings, so the names are hashed and compared as such.
static uint64_t
__ImageNameHash(
    _In_ const void* element)
{
    const struct ModuleMapEntry* entry = element;
    const char*                  name  = (const char*)entry->Name;
    uint64_t                     hash  = 5381;

    while (*name != '\0') {
        hash = (hash * 33) + (unsigned char)*name;
        name++;
    }
    return hash;
}

static int
__ImageNameCompare(
    _In_ const void* element1,
    _In_ const void* element2)
{
    const struct ModuleMapEntry* entry1 = element1;
    const struct ModuleMapEntry* entry2 = element2;
    return strcmp((const char*)entry1->Name, (const char*)entry2->Name);
}

// Adds an image to the load context the way PEImageLoad does, without
// reading a file. Returns the image key, which is the name in the module map.
static void*
__AddImage(
    _In_ struct PEImageLoadContext* loadContext,
    _In_ const char*                name,
    _In_ int                        id,
    _In_ uintptr_t                  base,
    _In_ struct Module*             module)
{
    struct ModuleMapEntry  entry = { 0 };
    struct ModuleMapEntry* stored;

    entry.Name        = (mstring_t*)name;
    entry.ID          = id;
    entry.Module      = module;
    entry.BaseMapping = base;
    hashtable_set(&loadContext->ModuleMap, &entry);

    stored = hashtable_get(&loadContext->ModuleMap, &entry);
    assert(stored != NULL);
    return stored->Name;
}

static struct Module*
__NewModule(void)
{
    struct Module* module = ModuleNew(NULL, 0);
    assert(module != NULL);
    return module;
}

static void
__AddExport(
    _In_ struct Module* module,
    _In_ const char*    name,
    _In_ const char*    forwardName,
    _In_ int            ordinal,
    _In_ uintptr_t      rva)
{
    hashtable_set(&module->ExportedNames, &(struct ExportedFunction) {
        .Name        = name,
        .ForwardName = forwardName,
        .Ordinal     = ordinal,
        .RVA         = rva
    });
}

// Lists process TEST_PROCESS with a program image and one loaded library.
// The program exports "main", the library exports "draw" and forwards
// "forwarded" to another library.
static Process_t*
__AddProcess(
    _Out_ void** libraryKeyOut)
{
    Process_t*     process = calloc(1, sizeof(*process));
    struct Module* program = __NewModule();
    struct Module* library = __NewModule();
    int            status;

    assert(process != NULL);
    process->handle.ID         = TEST_PROCESS;
    process->primary_thread_id = TEST_PROCESS + 11;
    process->references        = 1;
    process->state             = ProcessState_RUNNING;
    process->load_context      = calloc(1, sizeof(*process->load_context));
    assert(process->load_context != NULL);
    process->load_context->Paths = strdup("LDPATH=" LOAD_PATH);
    assert(process->load_context->Paths != NULL);

    status = hashtable_construct(
        &process->load_context->ModuleMap,
        0,
        sizeof(struct ModuleMapEntry),
        __ImageNameHash,
        __ImageNameCompare
    );
    assert(status == 0);

    __AddExport(program, "main", NULL, 1, PROGRAM_MAIN_RVA);
    __AddExport(library, "draw", NULL, 1, LIBRARY_DRAW_RVA);
    __AddExport(library, "forwarded", "other.draw", 2, 0);

    // The image MapperLoadModule hands out for SECOND_PATH.
    g_secondModule = __NewModule();
    g_secondModule->EntryPointRVA = SECOND_ENTRY_RVA;
    __AddExport(g_secondModule, "paint", NULL, 1, SECOND_PAINT_RVA);

    process->load_context->RootModule = __AddImage(
        process->load_context,
        PROGRAM_NAME,
        0,
        PROGRAM_BASE,
        program
    );
    *libraryKeyOut = __AddImage(
        process->load_context,
        LIBRARY_NAME,
        1,
        LIBRARY_BASE,
        library
    );
    hashtable_set(&g_processes, &(struct process_entry) { TEST_PROCESS, process });
    return process;
}

// PEImageFindExport itself: the status and the address for each outcome.
static void
__TestFindExport(
    _In_ struct PEImageLoadContext* loadContext,
    _In_ void*                      libraryKey)
{
    uintptr_t address;
    oserr_t   oserr;

    // An export that is present, in the library and in the program image.
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, libraryKey, "draw", &address);
    assert(oserr == OS_EOK && address == LIBRARY_BASE + LIBRARY_DRAW_RVA);
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, loadContext->RootModule, "main", &address);
    assert(oserr == OS_EOK && address == PROGRAM_BASE + PROGRAM_MAIN_RVA);

    // A name the image does not export. "main" exists, but in another image.
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, libraryKey, "missing", &address);
    assert(oserr == OS_ENOENT && address == 0);
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, libraryKey, "main", &address);
    assert(oserr == OS_ENOENT && address == 0);

    // An image that is not loaded in this load context.
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, "unknown.dll", "draw", &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);

    // A forwarded export has no address inside this image. It must not be
    // answered with the image base.
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, libraryKey, "forwarded", &address);
    assert(oserr == OS_ENOTSUPPORTED && address == 0);

    // Missing parameters.
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(NULL, libraryKey, "draw", &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, NULL, "draw", &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);
    address = STALE_ADDRESS;
    oserr = PEImageFindExport(loadContext, libraryKey, NULL, &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);
    oserr = PEImageFindExport(loadContext, libraryKey, "draw", NULL);
    assert(oserr == OS_EINVALPARAMS);
}

// PmGetLibraryFunction: the process lookup, the global handle and the lock.
static void
__TestProcessLookup(
    _In_ Process_t* process,
    _In_ void*      libraryKey)
{
    uintptr_t address;
    oserr_t   oserr;

    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, libraryKey, "draw", &address);
    assert(oserr == OS_EOK && address == LIBRARY_BASE + LIBRARY_DRAW_RVA);

    // HANDLE_GLOBAL is the image the process was started from.
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, HANDLE_GLOBAL, "main", &address);
    assert(oserr == OS_EOK && address == PROGRAM_BASE + PROGRAM_MAIN_RVA);
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, HANDLE_GLOBAL, "draw", &address);
    assert(oserr == OS_ENOENT && address == 0);

    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, libraryKey, "missing", &address);
    assert(oserr == OS_ENOENT && address == 0);
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, "unknown.dll", "draw", &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, HANDLE_INVALID, "draw", &address);
    assert(oserr == OS_EINVALPARAMS && address == 0);

    // A process processd does not know.
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS + 1, libraryKey, "draw", &address);
    assert(oserr == OS_ENOENT && address == 0);

    // The fixture's lock asserts on a second lock, so a lookup that returned
    // with the process locked would have failed above.
    assert(process->mutex.references == 0);
}

// The get_function request: what the program's C library receives.
static void
__TestRequest(
    _In_ void* libraryKey)
{
    g_lookupResponses = 0;

    g_lookupAddress = STALE_ADDRESS;
    sys_library_get_function_invocation(NULL, TEST_PROCESS, (uintptr_t)libraryKey, "draw");
    assert(g_lookupResponses == 1 && g_lookupResponse == OS_EOK);
    assert(g_lookupAddress == LIBRARY_BASE + LIBRARY_DRAW_RVA);

    g_lookupAddress = STALE_ADDRESS;
    sys_library_get_function_invocation(NULL, TEST_PROCESS, (uintptr_t)HANDLE_GLOBAL, "main");
    assert(g_lookupResponses == 2 && g_lookupResponse == OS_EOK);
    assert(g_lookupAddress == PROGRAM_BASE + PROGRAM_MAIN_RVA);

    g_lookupAddress = STALE_ADDRESS;
    sys_library_get_function_invocation(NULL, TEST_PROCESS, (uintptr_t)libraryKey, "missing");
    assert(g_lookupResponses == 3 && g_lookupResponse == OS_ENOENT && g_lookupAddress == 0);

    g_lookupAddress = STALE_ADDRESS;
    sys_library_get_function_invocation(NULL, TEST_PROCESS, (uintptr_t)"unknown.dll", "draw");
    assert(g_lookupResponses == 4 && g_lookupResponse == OS_EINVALPARAMS && g_lookupAddress == 0);

    g_lookupAddress = STALE_ADDRESS;
    sys_library_get_function_invocation(NULL, TEST_PROCESS + 1, (uintptr_t)libraryKey, "draw");
    assert(g_lookupResponses == 5 && g_lookupResponse == OS_ENOENT && g_lookupAddress == 0);
}

// Loads that fail: no handle and no entry point may come back, and the
// module map stays as it was.
static void
__TestLoadFailure(
    _In_ Process_t* process)
{
    size_t    images = process->load_context->ModuleMap.element_count;
    Handle_t  handle;
    uintptr_t entry;
    oserr_t   oserr;

    // A file name that no load path holds. The loader must stop before it
    // maps anything.
    handle = STALE_HANDLE;
    entry  = STALE_ADDRESS;
    oserr = PmLoadLibrary(TEST_PROCESS, "missing.dll", &handle, &entry);
    assert(oserr == OS_ENOENT && handle == HANDLE_INVALID && entry == 0);
    assert(g_mapRequests == 0);

    // A full path to a file that does not exist. The path needs no load
    // path, so the mapper is asked and fails.
    handle = STALE_HANDLE;
    entry  = STALE_ADDRESS;
    oserr = PmLoadLibrary(TEST_PROCESS, "/data/missing.dll", &handle, &entry);
    assert(oserr == OS_ENOENT && handle == HANDLE_INVALID && entry == 0);
    assert(g_mapRequests == 1);

    // A process processd does not know.
    handle = STALE_HANDLE;
    entry  = STALE_ADDRESS;
    oserr = PmLoadLibrary(TEST_PROCESS + 1, SECOND_NAME, &handle, &entry);
    assert(oserr == OS_ENOENT && handle == HANDLE_INVALID && entry == 0);
    assert(g_mapRequests == 1);

    // The load request sends the same to the program's C library.
    g_loadHandle = (uintptr_t)STALE_HANDLE;
    g_loadEntry  = STALE_ADDRESS;
    sys_library_load_invocation(NULL, TEST_PROCESS, "missing.dll");
    assert(g_loadResponses == 1 && g_loadResponse == OS_ENOENT);
    assert(g_loadHandle == (uintptr_t)HANDLE_INVALID && g_loadEntry == 0);

    assert(process->load_context->ModuleMap.element_count == images);
}

// A load that works: the handle and the entry point are the library's own.
static void
__TestLoad(
    _In_ Process_t* process)
{
    struct PEImageLoadContext* loadContext = process->load_context;
    struct ModuleMapEntry*     root;
    size_t                     images = loadContext->ModuleMap.element_count;
    uintptr_t                  address;
    oserr_t                    oserr;

    g_loadHandle = (uintptr_t)STALE_HANDLE;
    g_loadEntry  = STALE_ADDRESS;
    sys_library_load_invocation(NULL, TEST_PROCESS, SECOND_NAME);
    assert(g_loadResponses == 2 && g_loadResponse == OS_EOK);
    assert(g_mapRequests == 2);
    assert(loadContext->ModuleMap.element_count == images + 1);

    // The handle names the new library and not the program image. The entry
    // point is the one the program runs as the library's initializer.
    assert(g_loadHandle != (uintptr_t)HANDLE_INVALID);
    assert(g_loadHandle != (uintptr_t)loadContext->RootModule);
    assert(strcmp((const char*)g_loadHandle, SECOND_NAME) == 0);
    assert(g_loadEntry == SECOND_BASE + SECOND_ENTRY_RVA);

    // The handle finds the exports of the new library.
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, (Handle_t)g_loadHandle, "paint", &address);
    assert(oserr == OS_EOK && address == SECOND_BASE + SECOND_PAINT_RVA);
    address = STALE_ADDRESS;
    oserr = PmGetLibraryFunction(TEST_PROCESS, (Handle_t)g_loadHandle, "main", &address);
    assert(oserr == OS_ENOENT && address == 0);

    // The library is unloaded with the program, as one of its dependencies.
    root = hashtable_get(
        &loadContext->ModuleMap,
        &(struct ModuleMapEntry) { .Name = loadContext->RootModule }
    );
    assert(root != NULL && list_count(&root->Imports) == 1);
    assert(strcmp((const char*)list_front(&root->Imports)->value, SECOND_NAME) == 0);

    // A second load of the same file name is refused. The program's C
    // library answers a repeated path from its own table, so only another
    // path to the same file name gets here.
    g_loadHandle = (uintptr_t)STALE_HANDLE;
    g_loadEntry  = STALE_ADDRESS;
    sys_library_load_invocation(NULL, TEST_PROCESS, SECOND_NAME);
    assert(g_loadResponses == 3 && g_loadResponse == OS_EEXISTS);
    assert(g_loadHandle == (uintptr_t)HANDLE_INVALID && g_loadEntry == 0);
    assert(g_mapRequests == 2);
    assert(loadContext->ModuleMap.element_count == images + 1);
}

int
main(void)
{
    Process_t* process;
    void*      libraryKey;

    PmInitialize();
    process = __AddProcess(&libraryKey);
    __TestFindExport(process->load_context, libraryKey);
    __TestProcessLookup(process, libraryKey);
    __TestRequest(libraryKey);
    __TestLoadFailure(process);
    __TestLoad(process);
    puts("Library server: loads, exports that are present, missing or forwarded, unknown images and processes passed");
    return 0;
}
