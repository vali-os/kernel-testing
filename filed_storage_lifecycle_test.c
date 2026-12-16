// Register, unregister and register again device-backed storage through
// filed's real sys_storage handlers, including unregister requests that
// arrive while registration is still mounting or parsing the disk. Also checks
// that partitions without a filesystem module stay registered and only get a
// debug line each.
//
// Production code compiled here: storage/storage.c, filesystem.c,
// storage/utils.c (filesystem identifiers) and the libds list, guid and
// mstring code. Doubles replace:
// - VFSStorageCreateDeviceBacked and VFSStorageQueryDeviceStats
//   (storage/storage_device.c). Same storage setup, and fixed values in place
//   of the ctt_storage stat IPC. The query can fail like a failed stat.
// - VFSStorageParse (storage/layouts/detect.c). Sets up two partitions
//   through the real VFSStorageRegisterAndSetupPartition. It can fail after
//   the first partition, and it can run a hook between the partitions, which
//   is where the real parse waits for disk reads. It can also set up
//   partitions from GPT type GUIDs, as layouts/gpt.c does.
// - The VFS node layer (vfs/). A flat table of directories that applies the
//   same rules as the real code, see __TestNode.
// - Filesystem interfaces (interfaces/modules.c). Each load allocates a new
//   interface, as VFSInterfaceLoadDriver does, and every release is counted.
// - mstring (libds/mstring). The real mstr_fmt passes va_list pointers in a
//   way gcc rejects on x86-64, so mstrings here are plain heap strings. Every
//   mstring is counted, so a leaked path shows as a test failure.
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef FILED_STORAGE_SOURCE
#define FILED_STORAGE_SOURCE "../services/filed/storage/storage.c"
#endif
#ifndef FILED_FILESYSTEM_SOURCE
#define FILED_FILESYSTEM_SOURCE "../services/filed/filesystem.c"
#endif
#ifndef FILED_IDENTIFIER_SOURCE
#define FILED_IDENTIFIER_SOURCE "../services/filed/storage/utils.c"
#endif
#ifndef FILED_SHUTDOWN_SOURCE
#define FILED_SHUTDOWN_SOURCE "../services/filed/shutdown.c"
#endif
#ifndef FILED_FILE_MOUNTS_SOURCE
#define FILED_FILE_MOUNTS_SOURCE "../services/filed/storage/file_mounts.c"
#endif
#include FILED_STORAGE_SOURCE
#include FILED_FILESYSTEM_SOURCE
#include FILED_IDENTIFIER_SOURCE
#include FILED_SHUTDOWN_SOURCE
#include FILED_FILE_MOUNTS_SOURCE

#define TEST_PARTITIONS  2
#define TEST_MAX_NODES   32
#define TEST_MAX_HANDLES 256

// The root scope is only compared by address.
static char         g_rootScopeMemory;
#define TEST_ROOT_SCOPE ((struct VFS*)&g_rootScopeMemory)

// One directory in the root scope. The rules follow the real VFS code:
// - VFSNodeNewDirectory fails with OS_EEXISTS for an existing directory and
//   with OS_ENOENT when the parent is missing (vfs/utils.c).
// - VFSNodeMkdir only gives a handle when it created the directory
//   (vfs/handlers/mkdir.c).
// - VFSNodeUnlink refuses directories with children, open handles or a
//   mounted filesystem (vfs/handlers/unlink.c).
struct __TestNode {
    bool        Used;
    char        Path[96];
    int         Handles;
    struct VFS* MountedVFS;
};

static struct VFSStorageOperations g_operations = { 0 };
static struct __TestNode g_nodes[TEST_MAX_NODES];
static int               g_handleNodes[TEST_MAX_HANDLES];
static uuid_t            g_nextHandle = 1;
static int               g_spinlockDepth;
static int               g_errors;
static int               g_unknownDeviceWarnings;
static int               g_interfacesCreated;
static int               g_interfacesDeleted;
static int               g_instancesCreated;
static int               g_instancesDestroyed;
static int               g_vfsCreated;
static int               g_vfsDestroyed;
static bool              g_failStat;

// The serial the stat answer reports for a device, or NULL for "disk-<id>".
static const char* (*g_statSerial)(uuid_t deviceID);

// The last debug line that names a storage by a fallback name.
static char g_nameLine[256];
static bool              g_failDeviceDirectory;
static bool              g_failParse;
static int               g_failMountPartition = -1;
static int               g_mountCount;

// A hook runs once, at the point the real code would wait, and then clears
// itself. g_hookDevice is the device the hook unregisters.
static void (*g_directoryHook)(void);
static void (*g_parseHook)(void);
static uuid_t g_hookDevice;
static bool   g_hookRan;

// How many times a shutdown started to unmount, from its log line.
static int g_shutdownRuns;

// The log lines of the partition type tests. Messages are formatted here,
// except those with %ms, which vsnprintf cannot print. g_warnings counts
// warnings, g_nullStrings counts formatted lines that printed a NULL string
// as "(null)". The debug lines of storage.c about partitions and the
// summary line are kept in order.
#define TEST_MAX_LOG_LINES 8
static int  g_warnings;
static int  g_nullStrings;
static int  g_partitionLineCount;
static char g_partitionLines[TEST_MAX_LOG_LINES][256];
static char g_summaryLine[256];

static bool
__StartsWith(
    _In_ const char* text,
    _In_ const char* prefix)
{
    return !strncmp(text, prefix, strlen(prefix));
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    text[512];
    va_list arguments;

    if (strstr(format, "%ms") == NULL) {
        va_start(arguments, format);
        vsnprintf(text, sizeof(text), format, arguments);
        va_end(arguments);
        if (strstr(text, "(null)") != NULL) {
            g_nullStrings++;
            printf("log line with a NULL string: %s\n", text);
        }
        if (level == OSSYSLOGLEVEL_DEBUG && __StartsWith(text, "VFSStorageRegisterAndSetupPartition storage ")) {
            assert(g_partitionLineCount < TEST_MAX_LOG_LINES);
            snprintf(g_partitionLines[g_partitionLineCount], sizeof(g_partitionLines[0]), "%s", text);
            g_partitionLineCount++;
        }
        if (level == OSSYSLOGLEVEL_DEBUG && __StartsWith(text, "sys_storage_register_invocation storage ")) {
            snprintf(g_summaryLine, sizeof(g_summaryLine), "%s", text);
        }
        if (level == OSSYSLOGLEVEL_DEBUG && strstr(text, " is named ") != NULL) {
            snprintf(g_nameLine, sizeof(g_nameLine), "%s", text);
        }
    }

    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    if (!strcmp(format, "VFSShutdown unmounting every filesystem")) {
        g_shutdownRuns++;
    }
    if (!strcmp(format, "sys_storage_unregister_invocation no storage registered for driver %u device %u")) {
        g_unknownDeviceWarnings++;
    }
    if (getenv("FILED_TEST_VERBOSE") != NULL && level >= OSSYSLOGLEVEL_WARNING) {
        printf("log(%i): %s\n", level, format);
    }
}

// Results filed sent. Every register and unregister request must get exactly
// one, which __Register and __Unregister check. A register request after a
// shutdown expects OS_EBUSY.
static int     g_registerResults;
static int     g_unregisterResults;
static oserr_t g_expectedRegisterResult = OS_EOK;

int
sys_storage_register_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    assert(result == g_expectedRegisterResult);
    g_registerResults++;
    return 0;
}

int
sys_storage_unregister_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    assert(result == OS_EOK);
    g_unregisterResults++;
    return 0;
}

// An mstring here is a heap allocated struct __TestString cast to mstring_t.
struct __TestString {
    char* Text;
};
static int g_stringsLive;

static mstring_t*
__NewString(
    _In_ const char* text)
{
    struct __TestString* string = malloc(sizeof(struct __TestString));

    assert(string != NULL);
    string->Text = strdup(text);
    assert(string->Text != NULL);
    g_stringsLive++;
    return (mstring_t*)string;
}

static const char*
__StringText(
    _In_ mstring_t* string)
{
    assert(string != NULL);
    return ((struct __TestString*)string)->Text;
}

mstring_t* mstr_new_u8(const char* text) { return __NewString(text); }
mstring_t* mstr_clone(mstring_t* string) { return __NewString(__StringText(string)); }
int        mstr_cmp(mstring_t* lh, mstring_t* rh) { return strcmp(__StringText(lh), __StringText(rh)); }
char*      mstr_u8(mstring_t* string) { return strdup(__StringText(string)); }

void
mstr_delete(
    _In_ mstring_t* string)
{
    if (string == NULL) {
        return;
    }
    assert(g_stringsLive-- > 0);
    free(((struct __TestString*)string)->Text);
    free(string);
}

// Supports the conversions filed uses in paths and labels: %s, %i, %u and %ms.
mstring_t*
mstr_fmt(
    _In_ const char* format,
    ...)
{
    char    buffer[128];
    size_t  length = 0;
    va_list arguments;

    va_start(arguments, format);
    for (const char* i = format; *i != '\0'; i++) {
        assert(length < sizeof(buffer) - 32);
        if (*i != '%') {
            buffer[length++] = *i;
            continue;
        }
        i++;
        if (i[0] == 'm' && i[1] == 's') {
            length += snprintf(&buffer[length], sizeof(buffer) - length, "%s",
                               __StringText(va_arg(arguments, mstring_t*)));
            i++;
        } else if (*i == 's') {
            length += snprintf(&buffer[length], sizeof(buffer) - length, "%s", va_arg(arguments, char*));
        } else if (*i == 'i') {
            length += snprintf(&buffer[length], sizeof(buffer) - length, "%i", va_arg(arguments, int));
        } else if (*i == 'u') {
            length += snprintf(&buffer[length], sizeof(buffer) - length, "%u", va_arg(arguments, unsigned int));
        } else {
            abort();
        }
    }
    va_end(arguments);
    assert(length < sizeof(buffer));
    buffer[length] = '\0';
    return __NewString(buffer);
}

// The list spinlock must never be held across code that can wait. A usched
// mutex can wait, so taking one under a spinlock is a test failure.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; g_spinlockDepth++; }
void spinlock_release(spinlock_t* lock) { (void)lock; assert(g_spinlockDepth-- > 0); }
void usched_mtx_init(struct usched_mtx* mutex, int type) { memset(mutex, 0, sizeof(*mutex)); }
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    assert(g_spinlockDepth == 0);
    assert(mutex->references++ == 0);
}
void usched_mtx_unlock(struct usched_mtx* mutex) { assert(--mutex->references == 0); }

gracht_server_t* __crt_get_service_server(void) { return NULL; }
int
sys_file_event_storage_ready_all(gracht_server_t* server, const char* path)
{
    // Only sent for bind mounts and explicit mount points, which this test
    // does not use.
    abort();
}

struct VFS* VFSScopeGet(uuid_t processId) { return TEST_ROOT_SCOPE; }

static int
__FindNode(
    _In_ const char* path)
{
    for (int i = 0; i < TEST_MAX_NODES; i++) {
        if (g_nodes[i].Used && !strcmp(g_nodes[i].Path, path)) {
            return i;
        }
    }
    return -1;
}

static int
__AddNode(
    _In_ const char* path)
{
    for (int i = 0; i < TEST_MAX_NODES; i++) {
        if (!g_nodes[i].Used) {
            memset(&g_nodes[i], 0, sizeof(struct __TestNode));
            g_nodes[i].Used = true;
            assert(strlen(path) < sizeof(g_nodes[i].Path));
            strcpy(g_nodes[i].Path, path);
            return i;
        }
    }
    abort();
}

static bool
__HasChildren(
    _In_ const char* path)
{
    size_t length = strlen(path);
    for (int i = 0; i < TEST_MAX_NODES; i++) {
        if (g_nodes[i].Used && !strncmp(g_nodes[i].Path, path, length) && g_nodes[i].Path[length] == '/') {
            return true;
        }
    }
    return false;
}

static int
__NodeCount(void)
{
    int count = 0;
    for (int i = 0; i < TEST_MAX_NODES; i++) {
        count += g_nodes[i].Used ? 1 : 0;
    }
    return count;
}

// /storage/<Serial> is a device directory, deeper paths are filesystem
// mount directories.
static bool
__IsDeviceDirectory(
    _In_ const char* path)
{
    return !strncmp(path, "/storage/", 9) && strchr(path + 9, '/') == NULL;
}

static int
__NodeOfHandle(
    _In_ uuid_t handle)
{
    assert(handle < TEST_MAX_HANDLES);
    return g_handleNodes[handle];
}

oserr_t
VFSNodeNewDirectory(
    _In_  struct VFS*      vfs,
    _In_  mstring_t*       path,
    _In_  uint32_t         permissions,
    _Out_ struct VFSNode** nodeOut)
{
    char*   cpath = mstr_u8(path);
    char    parent[96];
    char*   separator;
    int     index;
    oserr_t oserr = OS_EOK;

    assert(vfs == TEST_ROOT_SCOPE && cpath != NULL);
    if (__IsDeviceDirectory(cpath) && g_directoryHook != NULL) {
        void (*hook)(void) = g_directoryHook;
        g_directoryHook = NULL;
        hook();
    }
    if (__IsDeviceDirectory(cpath) && g_failDeviceDirectory) {
        free(cpath);
        return OS_EOOM;
    }

    strcpy(parent, cpath);
    separator = strrchr(parent, '/');
    assert(separator != NULL && separator != parent);
    *separator = '\0';
    index = __FindNode(cpath);
    if (__FindNode(parent) < 0) {
        oserr = OS_ENOENT;
    } else if (index >= 0) {
        *nodeOut = (struct VFSNode*)&g_nodes[index];
        oserr = OS_EEXISTS;
    } else {
        *nodeOut = (struct VFSNode*)&g_nodes[__AddNode(cpath)];
    }
    free(cpath);
    return oserr;
}

oserr_t
VFSNodeMkdir(
    _In_  struct VFS* vfs,
    _In_  mstring_t*  path,
    _In_  uint32_t    access,
    _Out_ uuid_t*     handleOut)
{
    struct VFSNode* node;
    oserr_t         oserr;

    oserr = VFSNodeNewDirectory(vfs, path, access, &node);
    if (oserr != OS_EOK) {
        return oserr;
    }
    assert(g_nextHandle < TEST_MAX_HANDLES);
    g_handleNodes[g_nextHandle] = (int)((struct __TestNode*)node - &g_nodes[0]);
    g_nodes[g_handleNodes[g_nextHandle]].Handles++;
    *handleOut = g_nextHandle++;
    return OS_EOK;
}

oserr_t
VFSNodeMount(
    _In_ struct VFS* vfs,
    _In_ uuid_t      atID,
    _In_ struct VFS* what)
{
    int index = __NodeOfHandle(atID);

    assert(vfs == TEST_ROOT_SCOPE && index >= 0 && what != NULL);
    assert(g_nodes[index].MountedVFS == NULL);
    if (g_mountCount++ == g_failMountPartition) {
        return OS_EINVALPARAMS;
    }
    g_nodes[index].MountedVFS = what;
    return OS_EOK;
}

// The real VFSNodeUnmount and VFSNodeClose ignore the scope, so this is the
// only place a wrong scope shows.
oserr_t
VFSNodeUnmount(
    _In_ struct VFS* vfs,
    _In_ uuid_t      directoryHandleID)
{
    int index = __NodeOfHandle(directoryHandleID);

    assert(vfs == TEST_ROOT_SCOPE);
    if (index < 0 || g_nodes[index].MountedVFS == NULL) {
        return OS_EINVALPARAMS;
    }
    g_nodes[index].MountedVFS = NULL;
    return OS_EOK;
}

oserr_t
VFSNodeClose(
    _In_ struct VFS* vfs,
    _In_ uuid_t      handleID)
{
    int index = __NodeOfHandle(handleID);

    assert(vfs == TEST_ROOT_SCOPE);
    if (index < 0) {
        return OS_ENOENT;
    }
    g_nodes[index].Handles--;
    g_handleNodes[handleID] = -1;
    return OS_EOK;
}

oserr_t
VFSNodeUnlink(
    _In_ struct VFS* vfs,
    _In_ const char* cpath)
{
    int index = __FindNode(cpath);

    assert(vfs == TEST_ROOT_SCOPE);
    if (index < 0) {
        return OS_ENOENT;
    }
    if (__HasChildren(cpath)) {
        return OS_EDIRNOTEMPTY;
    }
    if (g_nodes[index].Handles != 0 || g_nodes[index].MountedVFS != NULL) {
        return OS_EBUSY;
    }
    g_nodes[index].Used = false;
    return OS_EOK;
}

// Bind mounts and mount point paths are only used for labels in the default
// mount list and explicit mount points. The labels here are p0 and p1.
// filed_storage_bind_test covers bind mounts with the real VFS code.
oserr_t VFSNodeBind(struct VFS* vfs, uuid_t fromID, uuid_t toID) { abort(); }
oserr_t VFSNodeUnbind(struct VFS* vfs, uuid_t directoryHandleID) { abort(); }
oserr_t VFSNodeOpen(struct VFS* vfs, const char* cpath, uint32_t options, uint32_t permissions, uuid_t* handleOut) { abort(); }
oserr_t VFSNodeGetPathHandle(uuid_t handleID, mstring_t** pathOut) { abort(); }

oserr_t
VFSNew(
    _In_  uuid_t               id,
    _In_  guid_t*              guid,
    _In_  struct VFSStorage*   storage,
    _In_  struct VFSInterface* interface,
    _In_  void*                data,
    _Out_ struct VFS**         vfsOut)
{
    *vfsOut = malloc(1);
    assert(*vfsOut != NULL);
    g_vfsCreated++;
    return OS_EOK;
}

// The real VFSDestroy closes open handles and can yield, so it must never
// run under a spinlock. This is checked even for a NULL VFS.
void
VFSDestroy(
    _In_ struct VFS* vfs)
{
    assert(g_spinlockDepth == 0);
    if (vfs == NULL) {
        return;
    }
    g_vfsDestroyed++;
    free(vfs);
}

static oserr_t
__TestInitialize(
    _In_  struct VFSInterface*         interface,
    _In_  struct VFSStorageParameters* storageParameters,
    _Out_ void**                       instanceData)
{
    assert(storageParameters->StorageType == VFSSTORAGE_TYPE_DEVICE ||
           storageParameters->StorageType == VFSSTORAGE_TYPE_FILE);
    *instanceData = malloc(1);
    assert(*instanceData != NULL);
    g_instancesCreated++;
    return OS_EOK;
}

// The driver instances destroyed with a normal unmount (flags 0) and with
// CTT_FS_DESTROY_FLAGS_STORAGE_GONE. No other flags are ever sent.
static int g_destroysFlushed;
static int g_destroysGone;

// The shutdown cases: the order the instances were destroyed in, an instance
// whose Destroy fails with g_failDestroyStatus, and a hook that runs in the
// first Destroy.
#define TEST_MAX_DESTROYS 16
static void*   g_destroyOrder[TEST_MAX_DESTROYS];
static int     g_destroyCount;
static void*   g_failDestroyOf;
static oserr_t g_failDestroyStatus;
static void  (*g_destroyHook)(void);

static oserr_t
__TestDestroy(
    _In_ struct VFSInterface* interface,
    _In_ void*                instanceData,
    _In_ unsigned int         unmountFlags)
{
    assert(instanceData != NULL);
    assert(unmountFlags == 0 || unmountFlags == CTT_FS_DESTROY_FLAGS_STORAGE_GONE);
    oserr_t status = instanceData == g_failDestroyOf ? g_failDestroyStatus : OS_EOK;

    if (unmountFlags == CTT_FS_DESTROY_FLAGS_STORAGE_GONE) {
        g_destroysGone++;
    } else {
        g_destroysFlushed++;
    }
    if (g_destroyCount < TEST_MAX_DESTROYS) {
        g_destroyOrder[g_destroyCount] = instanceData;
    }
    g_destroyCount++;
    if (g_destroyHook != NULL) {
        void (*hook)(void) = g_destroyHook;
        g_destroyHook = NULL;
        hook();
    }
    free(instanceData);
    g_instancesDestroyed++;
    return status;
}

// g_failModuleLoad makes the "mfs" module fail to start, as modules.c reports
// it with OS_EUNKNOWN. "fat" has no module, which modules.c reports with
// OS_ENOENT. No other type may arrive here, and never NULL.
static bool g_failModuleLoad;

oserr_t
VFSInterfaceLoadInternal(
    _In_  const char*           type,
    _Out_ struct VFSInterface** interfaceOut)
{
    struct VFSInterface* interface;

    assert(type != NULL);
    if (!strcmp(type, "fat")) {
        return OS_ENOENT;
    }
    assert(!strcmp(type, "mfs"));
    if (g_failModuleLoad) {
        return OS_EUNKNOWN;
    }
    interface = calloc(1, sizeof(struct VFSInterface));
    assert(interface != NULL);
    interface->Operations.Initialize = __TestInitialize;
    interface->Operations.Destroy = __TestDestroy;
    g_interfacesCreated++;
    *interfaceOut = interface;
    return OS_EOK;
}

oserr_t VFSInterfaceLoadDriver(uuid_t driverID, struct VFSInterface** interfaceOut) { abort(); }

void
VFSInterfaceDelete(
    _In_ struct VFSInterface* interface)
{
    if (interface == NULL) {
        return;
    }
    g_interfacesDeleted++;
    free(interface);
}

// Same storage setup as the real VFSStorageCreateDeviceBacked, which does not
// query the driver.
struct VFSStorage*
VFSStorageCreateDeviceBacked(
    _In_ uuid_t       deviceID,
    _In_ uuid_t       driverID,
    _In_ unsigned int flags)
{
    struct VFSStorage* storage = VFSStorageNew(&g_operations, flags);

    assert(storage != NULL);
    storage->Protocol.StorageType = VFSSTORAGE_TYPE_DEVICE;
    storage->Protocol.Storage.Device.DriverID = driverID;
    storage->Protocol.Storage.Device.DeviceID = deviceID;
    storage->Stats.Flags = flags;
    return storage;
}

// The stat IPC of the real VFSStorageQueryDeviceStats is replaced by fixed
// values. g_failStat makes it fail like a failed stat.
oserr_t
VFSStorageQueryDeviceStats(
    _In_ struct VFSStorage* storage)
{
    uuid_t deviceID = storage->Protocol.Storage.Device.DeviceID;

    if (g_failStat) {
        return OS_EUNKNOWN;
    }
    storage->Stats.DeviceID = deviceID;
    storage->Stats.SectorSize = 512;
    if (g_statSerial != NULL && g_statSerial(deviceID) != NULL) {
        snprintf(&storage->Stats.Serial[0], sizeof(storage->Stats.Serial), "%s", g_statSerial(deviceID));
    } else {
        snprintf(&storage->Stats.Serial[0], sizeof(storage->Stats.Serial), "disk-%u", deviceID);
    }
    return OS_EOK;
}

// When g_gptTypeGuids is set, VFSStorageParse sets up g_gptPartitionCount
// partitions the way the GPT parser (layouts/gpt.c) does: no type hint, only
// the type GUID, and the result of one partition does not stop the next one.
// g_gptResults receives the result of each partition.
#define TEST_MAX_GPT_PARTITIONS 4
static const char* const* g_gptTypeGuids;
static int                g_gptPartitionCount;
static oserr_t            g_gptResults[TEST_MAX_GPT_PARTITIONS];

static void
__ParseGptPartitions(
    _In_ struct VFSStorage* storage)
{
    guid_t uniqueGuid;
    guid_t typeGuid;

    // The unique GUID differs from every type GUID, so a debug line that
    // shows it instead of the type GUID is found.
    guid_parse_string(&uniqueGuid, "11111111-2222-3333-4444-555555555555");
    assert(g_gptPartitionCount <= TEST_MAX_GPT_PARTITIONS);
    for (int i = 0; i < g_gptPartitionCount; i++) {
        UInteger64_t sector = { .QuadPart = 2048 * (uint64_t)(i + 1) };

        guid_parse_string(&typeGuid, g_gptTypeGuids[i]);
        g_gptResults[i] = VFSStorageRegisterAndSetupPartition(
            storage, i, &sector, &uniqueGuid, NULL, &typeGuid, UUID_INVALID, NULL);
    }
}

oserr_t
VFSStorageParse(
    _In_ struct VFSStorage* storage)
{
    guid_t  guid = { 0 };
    oserr_t oserr;

    if (g_gptTypeGuids != NULL) {
        __ParseGptPartitions(storage);
        return OS_EOK;
    }

    for (int i = 0; i < TEST_PARTITIONS; i++) {
        UInteger64_t sector = { .QuadPart = 2048 * (uint64_t)(i + 1) };

        if (i == 1 && g_parseHook != NULL) {
            void (*hook)(void) = g_parseHook;
            g_parseHook = NULL;
            hook();
        }
        if (i == 1 && g_failParse) {
            return OS_EUNKNOWN;
        }
        oserr = VFSStorageRegisterAndSetupPartition(
            storage, i, &sector, &guid, "mfs", &guid, UUID_INVALID, NULL);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

static struct VFSStorage*
__FindDisk(
    _In_ uuid_t deviceID)
{
    return __FindRegisteredDisk(1, deviceID);
}

static void
__Register(
    _In_ uuid_t deviceID)
{
    int resultsBefore = g_registerResults;

    sys_storage_register_invocation(NULL, 1, deviceID, SYS_STORAGE_FLAGS_REMOVABLE);
    assert(g_registerResults == resultsBefore + 1);
}

// The reason __Unregister sends. The tests of the reasons change it.
static enum sys_storage_unregister_reason g_unregisterReason = SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;

static void
__Unregister(
    _In_ uuid_t deviceID)
{
    int resultsBefore = g_unregisterResults;

    sys_storage_unregister_invocation(NULL, 1, deviceID, g_unregisterReason);
    assert(g_unregisterResults == resultsBefore + 1);
}

// Runs in place of the unregister job while registration waits.
static void
__UnregisterHook(void)
{
    g_hookRan = true;
    __Unregister(g_hookDevice);
}

// Checks that nothing from any registration is left: no disks, only the
// /storage directory, no open handles, and every interface, driver instance,
// VFS and filesystem identifier released.
static void
__CheckNothingLeft(void)
{
    int storageIndex = __FindNode("/storage");

    assert(list_count(&g_disks) == 0);
    assert(storageIndex >= 0 && __NodeCount() == 1);
    assert(g_nodes[storageIndex].Handles == 0);
    assert(g_interfacesCreated == g_interfacesDeleted);
    assert(g_instancesCreated == g_instancesDestroyed);
    assert(g_vfsCreated == g_vfsDestroyed);
    assert(g_stringsLive == 0);
    for (int i = 0; i < __FILEMANAGER_MAXDISKS; i++) {
        assert(g_diskTable[i] == 0);
    }
}

// Checks a fully registered disk: connected, its directory present, and every
// partition mounted at /storage/<Serial>/p<index>.
static void
__CheckRegistered(
    _In_ uuid_t deviceID)
{
    struct VFSStorage* storage = __FindDisk(deviceID);
    char               path[96];
    int                index;

    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_CONNECTED);
    assert(list_count(&storage->Filesystems) == TEST_PARTITIONS);
    snprintf(path, sizeof(path), "/storage/disk-%u", deviceID);
    assert(__FindNode(path) >= 0);
    for (int i = 0; i < TEST_PARTITIONS; i++) {
        snprintf(path, sizeof(path), "/storage/disk-%u/p%i", deviceID, i);
        index = __FindNode(path);
        assert(index >= 0 && g_nodes[index].MountedVFS != NULL && g_nodes[index].Handles == 1);
    }
}

// Checks that a disk is registered under /storage/<name> with every
// partition mounted below it.
static void
__CheckRegisteredAs(
    _In_ uuid_t      deviceID,
    _In_ const char* name)
{
    struct VFSStorage* storage = __FindDisk(deviceID);
    char               path[96];
    int                index;

    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_CONNECTED);
    assert(!strcmp(&storage->Stats.Serial[0], name));
    assert(list_count(&storage->Filesystems) == TEST_PARTITIONS);
    snprintf(path, sizeof(path), "/storage/%s", name);
    assert(__FindNode(path) >= 0);
    for (int i = 0; i < TEST_PARTITIONS; i++) {
        snprintf(path, sizeof(path), "/storage/%s/p%i", name, i);
        index = __FindNode(path);
        assert(index >= 0 && g_nodes[index].MountedVFS != NULL);
    }
}

// Serials of the devices in __TestStorageNames. Devices 5 and 6 have none
// (a cheap USB stick), 7 has one with a '/', 8 and 9 report the same one,
// and 10 has one padded with spaces.
static const char*
__NameTestSerial(
    _In_ uuid_t deviceID)
{
    switch (deviceID) {
        case 5:  return "";
        case 6:  return "   ";
        case 7:  return "a/b";
        case 8:  return "SAME";
        case 9:  return "SAME";
        case 10: return "  PADDED  ";
        default: return NULL;
    }
}

// A storage whose serial cannot name a directory, or whose serial another
// storage already uses, is named disk-<driver>-<device>. It mounts, its
// partitions are parsed, and one debug line says why. No warning or error is
// printed. A usable serial is used without its padding spaces.
static void
__TestStorageNames(void)
{
    g_statSerial = __NameTestSerial;
    g_errors = 0;
    g_warnings = 0;

    __Register(5);
    __CheckRegisteredAs(5, "disk-1-5");
    assert(strstr(g_nameLine, "driver 1 device 5 is named disk-1-5, as its serial cannot name a directory"));
    __Register(6);
    __CheckRegisteredAs(6, "disk-1-6");
    __Register(7);
    __CheckRegisteredAs(7, "disk-1-7");
    __Register(8);
    __CheckRegisteredAs(8, "SAME");
    g_nameLine[0] = '\0';
    __Register(9);
    __CheckRegisteredAs(9, "disk-1-9");
    assert(strstr(g_nameLine, "as another storage has the same serial"));
    __Register(10);
    __CheckRegisteredAs(10, "PADDED");
    assert(g_errors == 0 && g_warnings == 0);

    for (uuid_t deviceID = 5; deviceID <= 10; deviceID++) {
        __Unregister(deviceID);
    }
    __CheckNothingLeft();
    g_statSerial = NULL;
    puts("filed storage lifecycle: storages without a usable or unique serial get disk-<driver>-<device> passed");
}

static void
__TestRegisterAgain(void)
{
    uuid_t     firstIDs[TEST_PARTITIONS];
    int        i;
    element_t* header;

    // A card that is taken out and put back in gets the same serial. Each
    // round must mount it again and reuse the same filesystem identifiers.
    for (int round = 0; round < 3; round++) {
        __Register(4);
        __CheckRegistered(4);
        i = 0;
        _foreach(header, &__FindDisk(4)->Filesystems) {
            FileSystem_t* fileSystem = header->value;
            if (round == 0) {
                firstIDs[i] = fileSystem->ID;
            }
            assert(fileSystem->ID == firstIDs[i]);
            i++;
        }
        __Unregister(4);
        __CheckNothingLeft();
    }
    assert(g_interfacesCreated == 3 * TEST_PARTITIONS);
    assert(g_vfsCreated == 3 * TEST_PARTITIONS);
    assert(g_errors == 0);
    puts("filed storage lifecycle: register, unregister and register again passed");
}

static void
__TestUnregisterDuringMount(void)
{
    // The unregister arrives while __StorageMount waits. Registration still
    // uses the storage, so it must not be freed, and the disk must end up
    // torn down once registration finishes.
    g_hookDevice = 5;
    g_hookRan = false;
    g_directoryHook = __UnregisterHook;
    __Register(5);
    assert(g_hookRan);
    assert(__FindDisk(5) == NULL);
    __CheckNothingLeft();

    // And the disk can be registered again afterwards.
    __Register(5);
    __CheckRegistered(5);
    __Unregister(5);
    __CheckNothingLeft();
    assert(g_errors == 0 && g_unknownDeviceWarnings == 0);
    puts("filed storage lifecycle: unregister while mounting passed");
}

static void
__TestUnregisterDuringParse(void)
{
    // The unregister arrives after the first partition is mounted, while the
    // parse waits for the next disk read.
    g_hookDevice = 6;
    g_hookRan = false;
    g_parseHook = __UnregisterHook;
    __Register(6);
    assert(g_hookRan);
    assert(__FindDisk(6) == NULL);
    __CheckNothingLeft();

    // Same while a second disk stays registered: only the unregistered one goes.
    __Register(7);
    g_hookDevice = 6;
    g_hookRan = false;
    g_parseHook = __UnregisterHook;
    __Register(6);
    assert(g_hookRan && __FindDisk(6) == NULL);
    __CheckRegistered(7);
    __Unregister(7);
    __CheckNothingLeft();

    // A parse that fails after the unregister arrived is torn down too.
    g_hookDevice = 6;
    g_parseHook = __UnregisterHook;
    g_failParse = true;
    __Register(6);
    g_failParse = false;
    assert(__FindDisk(6) == NULL);
    __CheckNothingLeft();
    g_errors = 0;

    __Register(6);
    __CheckRegistered(6);
    __Unregister(6);
    __CheckNothingLeft();
    assert(g_errors == 0 && g_unknownDeviceWarnings == 0);
    puts("filed storage lifecycle: unregister while parsing passed");
}

static void
__TestRegistrationFailures(void)
{
    struct VFSStorage* storage;

    // Stat failure: the storage is never listed and nothing is created.
    g_failStat = true;
    __Register(8);
    g_failStat = false;
    assert(__FindDisk(8) == NULL);
    __CheckNothingLeft();
    assert(g_errors == 1);
    g_errors = 0;

    // Mount failure: the device directory is not created. The disk stays
    // listed as disconnected until its unregister.
    g_failDeviceDirectory = true;
    __Register(8);
    g_failDeviceDirectory = false;
    storage = __FindDisk(8);
    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_DISCONNECTED);
    assert(list_count(&storage->Filesystems) == 0 && __NodeCount() == 1);
    __Unregister(8);
    __CheckNothingLeft();
    g_errors = 0;
    __Register(8);
    __CheckRegistered(8);
    __Unregister(8);
    __CheckNothingLeft();

    // Parse failure after the first partition was mounted.
    g_failParse = true;
    __Register(8);
    g_failParse = false;
    storage = __FindDisk(8);
    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_DISCONNECTED);
    assert(list_count(&storage->Filesystems) == 1);
    __Unregister(8);
    __CheckNothingLeft();
    g_errors = 0;
    __Register(8);
    __CheckRegistered(8);
    __Unregister(8);
    __CheckNothingLeft();

    // Mounting the second partition fails. Its directory must be removed at
    // once, as nothing else refers to it.
    g_mountCount = 0;
    g_failMountPartition = 1;
    __Register(8);
    g_failMountPartition = -1;
    storage = __FindDisk(8);
    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_DISCONNECTED);
    assert(__FindNode("/storage/disk-8/p0") >= 0 && __FindNode("/storage/disk-8/p1") < 0);
    __Unregister(8);
    __CheckNothingLeft();
    g_errors = 0;
    __Register(8);
    __CheckRegistered(8);
    __Unregister(8);
    __CheckNothingLeft();
    assert(g_errors == 0);
    puts("filed storage lifecycle: stat, mount and parse failures passed");
}

// The reason of the unregister decides how the filesystems are destroyed: a
// disk that is gone gets CTT_FS_DESTROY_FLAGS_STORAGE_GONE, a driver that
// stops gets the normal unmount. A deferred unregister keeps its reason
// until registration tears the disk down.
static void
__TestUnregisterReasons(void)
{
    g_destroysFlushed = 0;
    g_destroysGone = 0;

    g_unregisterReason = SYS_STORAGE_UNREGISTER_REASON_DISK_GONE;
    __Register(9);
    __CheckRegistered(9);
    __Unregister(9);
    __CheckNothingLeft();
    assert(g_destroysGone == TEST_PARTITIONS && g_destroysFlushed == 0);

    g_unregisterReason = SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;
    __Register(9);
    __Unregister(9);
    __CheckNothingLeft();
    assert(g_destroysGone == TEST_PARTITIONS && g_destroysFlushed == TEST_PARTITIONS);

    // Deferred during the parse, after the first partition was mounted. The
    // parse goes on, and the teardown at its end destroys every partition.
    g_unregisterReason = SYS_STORAGE_UNREGISTER_REASON_DISK_GONE;
    g_hookDevice = 9;
    g_hookRan = false;
    g_parseHook = __UnregisterHook;
    __Register(9);
    assert(g_hookRan && __FindDisk(9) == NULL);
    __CheckNothingLeft();
    assert(g_destroysGone == 2 * TEST_PARTITIONS && g_destroysFlushed == TEST_PARTITIONS);

    g_unregisterReason = SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;
    g_hookRan = false;
    g_parseHook = __UnregisterHook;
    __Register(9);
    assert(g_hookRan && __FindDisk(9) == NULL);
    __CheckNothingLeft();
    assert(g_destroysGone == 2 * TEST_PARTITIONS && g_destroysFlushed == 2 * TEST_PARTITIONS);
    assert(g_errors == 0 && g_unknownDeviceWarnings == 0);
    puts("filed storage lifecycle: destroy flags from the unregister reason, also when deferred passed");
}

/////////////////////////////////////////////////////////////////////////////
// Shutdown (services/filed/shutdown.c and storage/file_mounts.c).

static const struct gracht_security_context g_powerCaller = {
    .source = GRACHT_SECURITY_KERNEL, .principal = 7, .capabilities = CAPABILITY_POWER_CONTROL
};
static const struct gracht_security_context g_otherCaller = {
    .source = GRACHT_SECURITY_KERNEL, .principal = 8, .capabilities = CAPABILITY_ALL & ~CAPABILITY_POWER_CONTROL
};

// A file-backed mount like __MountFile makes: an image file at /images/<n>,
// a filesystem on it mounted on /mnt/<n>. Returns the filesystem's driver
// instance.
struct __TestFileMount {
    uuid_t FileHandle;
    uuid_t AtHandle;
    int    FileNode;
    int    AtNode;
    int    StorageNode;
    void*  Instance;
};

static uuid_t
__OpenTestHandle(
    _In_ int index)
{
    assert(g_nextHandle < TEST_MAX_HANDLES);
    g_handleNodes[g_nextHandle] = index;
    g_nodes[index].Handles++;
    return g_nextHandle++;
}

static void
__AddFileMount(
    _In_  int                     number,
    _Out_ struct __TestFileMount* mount)
{
    struct VFSStorage*   storage;
    struct VFSInterface* interface;
    FileSystem_t*        fileSystem;
    UInteger64_t         sector = { .QuadPart = 0 };
    guid_t               guid = { 0 };
    char                 path[64];

    snprintf(path, sizeof(path), "/images/%d", number);
    mount->FileNode = __AddNode(path);
    snprintf(path, sizeof(path), "/mnt/%d", number);
    mount->AtNode = __AddNode(path);
    mount->FileHandle = __OpenTestHandle(mount->FileNode);
    mount->AtHandle = __OpenTestHandle(mount->AtNode);

    // __SetupFileBackedStorage creates /storage/file-<handle>, and the
    // filesystem is mounted below it like a disk partition.
    storage = VFSStorageNew(&g_operations, 0);
    assert(storage != NULL);
    storage->Protocol.StorageType = VFSSTORAGE_TYPE_FILE;
    storage->Protocol.Storage.File.HandleID = mount->FileHandle;
    storage->Stats.SectorSize = 512;
    snprintf(&storage->Stats.Serial[0], sizeof(storage->Stats.Serial), "file-%u", mount->FileHandle);
    snprintf(path, sizeof(path), "/storage/file-%u", mount->FileHandle);
    mount->StorageNode = __AddNode(path);
    assert(VFSStorageRegisterPartition(storage, 0, &sector, &guid, &fileSystem) == OS_EOK);
    assert(VFSInterfaceLoadInternal("mfs", &interface) == OS_EOK);
    assert(VFSFileSystemConnectInterface(fileSystem, interface) == OS_EOK);
    mount->Instance = fileSystem->Data;
    assert(VFSNodeMount(TEST_ROOT_SCOPE, mount->AtHandle, fileSystem->VFS) == OS_EOK);
    assert(VFSFileMountAdd(TEST_ROOT_SCOPE, mount->AtHandle, mount->FileHandle, storage) == OS_EOK);
}

// The file mount is gone: its directory is unmounted, both handles are
// closed, and the filesystem's mount directory is removed. The test's own
// nodes are removed too, so the next case starts clean. /storage/file-<n>
// stays, as the real code does not remove it either.
static void
__CheckFileMountGone(
    _In_ struct __TestFileMount* mount)
{
    char path[96];

    assert(g_nodes[mount->AtNode].MountedVFS == NULL);
    assert(g_nodes[mount->AtNode].Handles == 0 && g_nodes[mount->FileNode].Handles == 0);
    snprintf(path, sizeof(path), "/storage/file-%u/p0", mount->FileHandle);
    assert(__FindNode(path) < 0);
    g_nodes[mount->AtNode].Used = false;
    g_nodes[mount->FileNode].Used = false;
    g_nodes[mount->StorageNode].Used = false;
}

static int
__DestroyIndex(
    _In_ void* instance)
{
    for (int i = 0; i < g_destroyCount && i < TEST_MAX_DESTROYS; i++) {
        if (g_destroyOrder[i] == instance) {
            return i;
        }
    }
    return -1;
}

static void
__ResetShutdown(void)
{
    g_shutdownState = VFSShutdownNone;
    g_destroyCount = 0;
    g_destroysFlushed = 0;
    g_destroysGone = 0;
    g_failDestroyOf = NULL;
    g_destroyHook = NULL;
}

// A second request while the first one runs.
static void
__ShutdownAgain(void)
{
    assert(VFSShutdown(&g_powerCaller) == OS_EBUSY);
    assert(VFSShutdownGetState() == VFSShutdownRunning);
}

static void
__TestShutdown(void)
{
    struct __TestFileMount older;
    struct __TestFileMount newer;
    int                    unregisterResults;

    // Two disks and two file-backed mounts, the newer one on the older one.
    __ResetShutdown();
    __Register(10);
    __Register(11);
    __AddFileMount(1, &older);
    __AddFileMount(2, &newer);

    // A caller without the capability changes nothing.
    assert(VFSShutdown(&g_otherCaller) == OS_EPERMISSIONS);
    assert(VFSShutdown(NULL) == OS_EPERMISSIONS);
    assert(VFSShutdownGetState() == VFSShutdownNone && g_destroyCount == 0);

    // The shutdown: the file mounts first, newest first, then every
    // filesystem of the disks. All of them flush (flags 0). A second request
    // during the shutdown is busy.
    g_destroyHook = __ShutdownAgain;
    g_shutdownRuns = 0;
    assert(VFSShutdown(&g_powerCaller) == OS_EOK);
    assert(VFSShutdownGetState() == VFSShutdownDone);
    assert(g_destroyCount == 2 + 2 * TEST_PARTITIONS);
    assert(__DestroyIndex(newer.Instance) == 0 && __DestroyIndex(older.Instance) == 1);
    assert(g_destroysFlushed == g_destroyCount && g_destroysGone == 0);
    __CheckFileMountGone(&older);
    __CheckFileMountGone(&newer);
    __CheckNothingLeft();

    // After it finished: another request is answered at once, nothing new is
    // mounted or listed, and a driver that stops now finds nothing left.
    assert(VFSShutdown(&g_powerCaller) == OS_EOK && g_destroyCount == 2 + 2 * TEST_PARTITIONS);
    assert(g_shutdownRuns == 1);
    g_expectedRegisterResult = OS_EBUSY;
    __Register(12);
    g_expectedRegisterResult = OS_EOK;
    assert(__FindDisk(12) == NULL);
    assert(VFSFileMountAdd(TEST_ROOT_SCOPE, 1, 2, NULL) == OS_EBUSY);
    unregisterResults = g_unregisterResults;
    __Unregister(10);
    assert(g_unregisterResults == unregisterResults + 1 && g_unknownDeviceWarnings == 0);
    __CheckNothingLeft();
    assert(g_errors == 0);
    puts("filed shutdown: caller check, file mounts first, every filesystem flushed, busy and finished requests, "
         "refused disks and mounts, unregister after the shutdown passed");
}

static void
__TestShutdownFailure(void)
{
    struct __TestFileMount mount;
    struct VFSStorage*     disk;
    void*                  failing;

    // The first filesystem of disk 20 fails its Destroy. The others are still
    // unmounted, and the answer is that error.
    __ResetShutdown();
    __Register(20);
    __Register(21);
    __AddFileMount(3, &mount);
    disk = __FindDisk(20);
    failing = ((FileSystem_t*)list_front(&disk->Filesystems)->value)->Data;
    g_failDestroyOf = failing;
    g_failDestroyStatus = OS_EDEVFAULT;
    assert(VFSShutdown(&g_powerCaller) == OS_EDEVFAULT);
    assert(g_destroyCount == 1 + 2 * TEST_PARTITIONS && g_destroysFlushed == g_destroyCount);
    __CheckFileMountGone(&mount);
    __CheckNothingLeft();
    g_errors = 0;

    // A failing file mount does not stop the disks either, and its error is
    // the answer.
    __ResetShutdown();
    __Register(22);
    __AddFileMount(4, &mount);
    g_failDestroyOf = mount.Instance;
    g_failDestroyStatus = OS_ETIMEOUT;
    assert(VFSShutdown(&g_powerCaller) == OS_ETIMEOUT);
    assert(g_destroyCount == 1 + TEST_PARTITIONS);
    __CheckFileMountGone(&mount);
    __CheckNothingLeft();
    g_errors = 0;
    puts("filed shutdown: a failing filesystem does not stop the others, and its error is the answer passed");
}

// Runs the shutdown while disk 30 still registers.
static void
__ShutdownHook(void)
{
    g_hookRan = true;
    assert(VFSShutdown(&g_powerCaller) == OS_EOK);
}

static void
__TestShutdownDuringRegistration(void)
{
    // The shutdown comes while the disk parses its partitions. The disk is
    // only marked, and its registration unmounts it with flags 0 when it
    // finishes.
    __ResetShutdown();
    g_hookRan = false;
    g_parseHook = __ShutdownHook;
    __Register(30);
    assert(g_hookRan && __FindDisk(30) == NULL);
    assert(g_destroyCount == TEST_PARTITIONS && g_destroysFlushed == TEST_PARTITIONS);
    __CheckNothingLeft();
    g_errors = 0;
    puts("filed shutdown: a disk that still registers is unmounted when it finishes passed");
}

// Resets the log counters of the partition type tests.
static void
__ResetPartitionLog(void)
{
    g_warnings = 0;
    g_errors = 0;
    g_nullStrings = 0;
    g_partitionLineCount = 0;
    g_summaryLine[0] = '\0';
}

// A GPT disk of another operating system, set up the way the GPT parser does
// it. Partition 0 has a type GUID that filed does not know (Microsoft
// reserved), partition 1 is an EFI system partition, whose type "fat" has no
// module, and partition 2 is an MFS system partition.
static const char* const g_otherSystemTypes[] = {
    "E3C9E316-0B5C-4DB8-817D-F92DF00215AE",
    "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "C4483A10-E3A0-4D3F-B7CC-C04A6E16612B",
};

static void
__TestPartitionTypes(void)
{
    struct VFSStorage* storage;

    g_gptTypeGuids = g_otherSystemTypes;
    g_gptPartitionCount = 3;

    // The partitions without a module stay registered and get one debug line
    // each. Nothing is logged as a warning or an error, and no NULL type
    // reaches the module loader (VFSInterfaceLoadInternal asserts) or the log.
    __ResetPartitionLog();
    __Register(9);
    storage = __FindDisk(9);
    assert(storage != NULL && storage->State == VFSSTORAGE_STATE_CONNECTED);
    assert(list_count(&storage->Filesystems) == 3);
    for (int i = 0; i < 3; i++) {
        assert(g_gptResults[i] == OS_EOK);
    }
    assert(__FindNode("/storage/disk-9/p0") < 0 && __FindNode("/storage/disk-9/p1") < 0);
    assert(__FindNode("/storage/disk-9/p2") >= 0);
    assert(g_warnings == 0 && g_errors == 0 && g_nullStrings == 0);
    assert(g_partitionLineCount == 2);
    assert(!strcmp(g_partitionLines[0],
                   "VFSStorageRegisterAndSetupPartition storage disk-9 partition 0 at sector 2048: "
                   "unknown type E3C9E316-0B5C-4DB8-817D-F92DF00215AE, not mounted"));
    assert(!strcmp(g_partitionLines[1],
                   "VFSStorageRegisterAndSetupPartition storage disk-9 partition 1 at sector 4096: "
                   "no module for type fat, not mounted"));
    assert(!strcmp(g_summaryLine,
                   "sys_storage_register_invocation storage disk-9: 3 partitions, 1 mounted, 2 not mounted"));
    __Unregister(9);
    __CheckNothingLeft();

    // A module that exists but fails to start is a fault. It gets a warning,
    // its partition reports the error and stays registered, and the other
    // partitions are set up as before.
    __ResetPartitionLog();
    g_failModuleLoad = true;
    __Register(10);
    g_failModuleLoad = false;
    storage = __FindDisk(10);
    assert(storage != NULL && list_count(&storage->Filesystems) == 3);
    assert(g_gptResults[0] == OS_EOK && g_gptResults[1] == OS_EOK);
    assert(g_gptResults[2] == OS_EUNKNOWN);
    assert(g_warnings == 1 && g_errors == 0 && g_nullStrings == 0);
    assert(g_partitionLineCount == 2);
    assert(!strcmp(g_summaryLine,
                   "sys_storage_register_invocation storage disk-10: 3 partitions, 0 mounted, 3 not mounted"));
    __Unregister(10);
    __CheckNothingLeft();

    g_gptTypeGuids = NULL;
    g_gptPartitionCount = 0;
    __ResetPartitionLog();
    puts("filed storage lifecycle: partitions without a module passed");
}

int
main(void)
{
    memset(g_handleNodes, 0xff, sizeof(g_handleNodes));
    __AddNode("/storage");
    VFSStorageStartup();
    VFSFileSystemStartup();
    VFSFileMountsStartup();
    VFSShutdownStartup();

    __TestRegisterAgain();
    __TestStorageNames();
    __TestUnregisterDuringMount();
    __TestUnregisterDuringParse();
    __TestRegistrationFailures();
    __TestUnregisterReasons();
    __TestPartitionTypes();
    __TestShutdown();
    __TestShutdownFailure();
    __TestShutdownDuringRegistration();
    return 0;
}
