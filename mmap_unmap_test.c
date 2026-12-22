// Exercise munmap of libc with the file views of libos (fileview.c). The shared
// memory below them is a small model of the kernel: it knows which pages of a
// region are mapped and whether its handle was released.
//
// munmap must unmap an anonymous mapping as shared memory and a file mapping as
// a file view, also when the file was descriptor 0. Nothing may stay mapped, and
// every handle must be released. Every call must give the lock of the mapping list
// back, also when it fails.
#ifndef MMAN_SOURCE
#define MMAN_SOURCE "../librt/libc/compat/mman.c"
#endif
#define __need_minmax
#define mmap __TestMmap
#define munmap __TestMunmap
#define msync __TestMsync
#include MMAN_SOURCE
#undef mmap
#undef munmap
#undef msync
#include "../librt/libos/services/fileview.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define PAGE_SIZE   4096
#define MAX_REGIONS 8
#define FILE_ID     500

// One shared memory region. Pages has a bit for each page that is still mapped.
struct __Region {
    char*        Base;
    size_t       Length;
    unsigned int Pages;
    bool         Released;
};

static struct __Region g_regions[MAX_REGIONS];
static int             g_regionCount;
static int             g_fileReferences;
static int             g_fileWrites;
static stdio_handle_t  g_file = { .Signature = FILE_SIGNATURE, .OSHandle = { .ID = FILE_ID } };

int*
__errno(void)
{
    static int error;

    return &error;
}

size_t
MemoryPageSize(void)
{
    return PAGE_SIZE;
}

oserr_t
SHMCreate(
    _In_  SHM_t*      options,
    _Out_ OSHandle_t* handle)
{
    struct __Region* region = &g_regions[g_regionCount];

    CHECK(g_regionCount < MAX_REGIONS && options->Size % PAGE_SIZE == 0);
    region->Base = aligned_alloc(PAGE_SIZE, options->Size);
    CHECK(region->Base != NULL);
    region->Length = options->Size;
    region->Pages = (1U << (options->Size / PAGE_SIZE)) - 1;
    region->Released = false;
    *handle = (OSHandle_t) { .ID = 1 + g_regionCount++, .Type = OSHANDLE_SHM, .Payload = region };
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    struct __Region* region = handle->Payload;

    return region != NULL ? region->Base : NULL;
}

// As in the kernel, a part of the region gives OS_EINCOMPLETE and the last part
// OS_EOK. A handle that is not shared memory has no payload and is refused.
oserr_t
SHMUnmap(
    _In_ OSHandle_t* handle,
    _In_ void*       address,
    _In_ size_t      length)
{
    struct __Region* region = handle->Payload;
    size_t           first;

    if (region == NULL) {
        return OS_EINVALPARAMS;
    }
    first = ((char*)address - region->Base) / PAGE_SIZE;
    for (size_t i = 0; i < length / PAGE_SIZE; i++) {
        region->Pages &= ~(1U << (first + i));
    }
    return region->Pages != 0 ? OS_EINCOMPLETE : OS_EOK;
}

oserr_t
OSHandlesAcquire(
    _In_ OSHandle_t* handle)
{
    CHECK(handle->ID == FILE_ID);
    g_fileReferences++;
    return OS_EOK;
}

void
OSHandleDestroy(
    _In_ OSHandle_t* handle)
{
    struct __Region* region = handle->Payload;

    if (region == NULL) {
        CHECK(handle->ID == FILE_ID && g_fileReferences > 0);
        g_fileReferences--;
        return;
    }
    CHECK(!region->Released);
    region->Released = true;
}

// The first page of every file view was written to.
oserr_t
MemoryQueryAttributes(
    _In_ void*         memory,
    _In_ size_t        length,
    _In_ unsigned int* attributes)
{
    memset(attributes, 0, (length / PAGE_SIZE) * sizeof(unsigned int));
    attributes[0] = MEMORY_DIRTY;
    return OS_EOK;
}

oserr_t
OSTransferFileAt(
    _In_  uuid_t              handle,
    _In_  const UInteger64_t* position,
    _In_  uuid_t              buffer,
    _In_  size_t              bufferOffset,
    _In_  bool                write,
    _In_  size_t              length,
    _Out_ size_t*             transferred)
{
    CHECK(handle == FILE_ID && write);
    g_fileWrites++;
    *transferred = length;
    return OS_EOK;
}

// Descriptors 0 and 5 are the file.
stdio_handle_t*
stdio_handle_acquire(
    _In_ int iod)
{
    return iod == 0 || iod == 5 ? &g_file : NULL;
}

void
stdio_handle_release(
    _In_ stdio_handle_t* handle)
{
}

unsigned int
stdio_handle_signature(
    _In_ stdio_handle_t* handle)
{
    return handle != NULL ? handle->Signature : 0;
}

int
OsErrToErrNo(
    _In_ oserr_t status)
{
    if (status == OS_EOK) {
        return 0;
    }
    errno = status == OS_EINVALPARAMS ? EINVAL : EIO;
    return -1;
}

oserr_t MutexLock(Mutex_t* mutex) { return OS_EOK; }
oserr_t MutexUnlock(Mutex_t* mutex) { return OS_EOK; }
void    usched_mtx_init(struct usched_mtx* mutex, int type) { }
void    spinlock_init(spinlock_t* lock) { }
void    spinlock_acquire(spinlock_t* lock) { }
void    spinlock_release(spinlock_t* lock) { }

// The test has one thread, so a second lock would wait forever. It fails instead.
void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex->references == 0);
    mutex->references++;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex->references == 1);
    mutex->references--;
}

// The test maps no private file views, and does not fill or invalidate any.
oserr_t SHMCommit(OSHandle_t* handle, vaddr_t address, size_t length) { abort(); }
oserr_t SHMAttach(uuid_t id, OSHandle_t* handle) { abort(); }
oserr_t SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int access) { abort(); }
oserr_t OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* token) { abort(); }
oserr_t OSGrantTokenRevoke(uuid_t control) { abort(); }
oserr_t FlushHardwareCache(int cache, void* start, size_t length) { abort(); }

oserr_t
OSTransferFileBufferAt(
    _In_  uuid_t               handle,
    _In_  const UInteger64_t*  position,
    _In_  const SHMTransfer_t* transfer,
    _In_  bool                 write,
    _Out_ size_t*              transferred)
{
    abort();
}

// Says what an munmap left behind, so a failure shows the whole state.
static void
__CheckUnmapped(
    _In_ const char* name,
    _In_ int         result)
{
    struct __Region* region = &g_regions[g_regionCount - 1];

    if (result != 0 || region->Pages != 0 || !region->Released || g_mmaps.count != 0 ||
        g_fileViews.count != 0 || g_fileReferences != 0) {
        printf("%s: munmap %i errno %i, pages still mapped 0x%x, memory %s, "
               "%i mappings and %i file views listed, %i file references, %i writes to the file\n",
               name, result, result != 0 ? errno : 0, region->Pages, region->Released ? "released" : "leaked",
               (int)g_mmaps.count, (int)g_fileViews.count, g_fileReferences, g_fileWrites);
        exit(1);
    }
    free(region->Base);
}

static void
__TestAnonymous(void)
{
    char* memory;

    g_fileWrites = 0;
    memory = __TestMmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    CHECK(memory != NULL);
    __CheckUnmapped("anonymous", __TestMunmap(memory, 2 * PAGE_SIZE));

    // The mapping stays known until its last part is gone.
    memory = __TestMmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    CHECK(memory != NULL);
    CHECK(__TestMunmap(memory, PAGE_SIZE) == 0);
    CHECK(g_mmaps.count == 1 && !g_regions[g_regionCount - 1].Released);
    CHECK(__TestMsync(memory + PAGE_SIZE, PAGE_SIZE, 0) == 0);
    __CheckUnmapped("anonymous in parts", __TestMunmap(memory + PAGE_SIZE, PAGE_SIZE));

    // It is not known any more after that.
    errno = 0;
    CHECK(__TestMunmap(memory, PAGE_SIZE) == -1 && errno == EINVAL);
    CHECK(g_fileWrites == 0);
}

// msync of an address without a mapping fails, and the mappings can be used after it.
static void
__TestUnknownAddress(void)
{
    static char unknown[PAGE_SIZE];
    char*       memory;

    errno = 0;
    CHECK(__TestMsync(&unknown[0], PAGE_SIZE, MS_SYNC) == -1 && errno == ENOENT);
    memory = __TestMmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    CHECK(memory != NULL);
    __CheckUnmapped("after an unknown address", __TestMunmap(memory, PAGE_SIZE));
}

static void
__TestFile(
    _In_ const char* name,
    _In_ int         iod)
{
    char* memory;

    g_fileWrites = 0;
    memory = __TestMmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, iod, 0);
    CHECK(memory != NULL && g_fileReferences == 1);
    __CheckUnmapped(name, __TestMunmap(memory, 2 * PAGE_SIZE));

    // The written page went to the file.
    CHECK(g_fileWrites == 1);
}

// An argument selects one test, to see each result on its own.
int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    const char* only = argc > 1 ? argv[1] : NULL;

    StdMmapInitialize();
    if (only == NULL || strcmp(only, "file") == 0) {
        __TestFile("file on descriptor 5", 5);
    }
    if (only == NULL || strcmp(only, "zero") == 0) {
        __TestFile("file on descriptor 0", 0);
    }
    if (only == NULL || strcmp(only, "anonymous") == 0) {
        __TestAnonymous();
    }
    if (only == NULL || strcmp(only, "unknown") == 0) {
        __TestUnknownAddress();
    }
    puts("munmap: anonymous mappings, parts of them, files on descriptor 0 and 5, and msync of an unknown address passed");
    return 0;
}
