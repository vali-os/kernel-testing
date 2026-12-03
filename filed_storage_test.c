// Exercise the real GPT and MBR parsing and the filesystem detection of filed
// (services/filed/storage/layouts) on disks with 512-byte and 4096-byte
// sectors. Every sector number in GPT and MBR counts sectors of the disk, so
// the same layout must give the same partitions at both sizes:
// - GPT: the header is LBA 1 and the entries start at PartitionTableLBA. One
//   sector holds 4 entries of 128 bytes at 512 bytes per sector, and 32 at
//   4096. The table ends at PartitionCount entries or at the first empty
//   entry, and entries can be larger than 128 bytes.
// - MBR: LBA 0, with partition starts in sectors of the disk.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <ddk/utils.h>
#include <os/handle.h>
#include <os/shm.h>
#include <vfs/gpt.h>
#include <vfs/mbr.h>

// VFSStorageParse rounds its transfer buffer up to whole pages, so the
// buffer is one page for both sector sizes.
#define TEST_PAGE_SIZE         4096
#define TEST_DISK_SECTORS      16
#define TEST_MAX_SECTOR_SIZE   4096
#define TEST_MAX_READS         64
#define TEST_MAX_PARTITIONS    64

static size_t        g_sectorSize;
static unsigned char g_disk[TEST_DISK_SECTORS][TEST_MAX_SECTOR_SIZE];
static unsigned char g_buffer[TEST_PAGE_SIZE];
static uint64_t      g_readSectors[TEST_MAX_READS];
static int           g_reads;
static int           g_failRead;
static int           g_releases;
static int           g_unknownWarnings;
static int           g_warnings;
static int           g_active;
static int           g_failCreate;

// One VFSStorageRegisterAndSetupPartition call.
struct __Registration {
    int         Index;
    uint64_t    Sector;
    const char* TypeHint;
};
static struct __Registration g_registrations[TEST_MAX_PARTITIONS];
static int                   g_registrationCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    if (!strcmp(format, "Unknown filesystem detected")) {
        g_unknownWarnings++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
}

size_t MemoryPageSize(void) { return TEST_PAGE_SIZE; }

oserr_t
SHMCreate(
    _In_  SHM_t*      request,
    _Out_ OSHandle_t* handle)
{
    assert(request->Size == sizeof(g_buffer));
    assert(!g_active);
    if (g_failCreate) {
        return OS_EOOM;
    }
    g_active = 1;
    *handle = (OSHandle_t){.ID = 7, .Payload = g_buffer};
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    assert(g_active && handle->ID == 7);
    return handle->Payload;
}

void
OSHandleDestroy(
    _In_ OSHandle_t* handle)
{
    assert(g_active && handle->ID == 7);
    g_active = 0;
    g_releases++;
}

// Reads one sector of g_sectorSize bytes, as the device storage does. The
// rest of the page buffer is filled with a pattern, so a parser that reads
// past the sector finds garbage.
static oserr_t
__Read(
    _In_  struct VFSStorage* storage,
    _In_  uuid_t             handle,
    _In_  size_t             offset,
    _In_  UInteger64_t*      sector,
    _In_  size_t             count,
    _Out_ size_t*            sectorsRead)
{
    assert(g_active && handle == 7 && offset == 0 && count == 1);
    assert(sector != NULL && sector->QuadPart < TEST_DISK_SECTORS);
    assert(g_reads < TEST_MAX_READS);
    g_readSectors[g_reads++] = sector->QuadPart;
    *sectorsRead = 0;
    if (g_reads == g_failRead) {
        return OS_EDEVFAULT;
    }
    memset(g_buffer, 0x5A, sizeof(g_buffer));
    memcpy(g_buffer, g_disk[sector->QuadPart], g_sectorSize);
    *sectorsRead = 1;
    return OS_EOK;
}

oserr_t
VFSStorageRegisterAndSetupPartition(
    _In_ struct VFSStorage* storage,
    _In_ int                partitionIndex,
    _In_ UInteger64_t*      sector,
    _In_ guid_t*            guid,
    _In_ const char*        typeHint,
    _In_ guid_t*            typeGuid,
    _In_ uuid_t             interfaceDriverID,
    _In_ mstring_t*         mountPoint)
{
    assert(g_active && sector != NULL);
    assert(g_registrationCount < TEST_MAX_PARTITIONS);
    g_registrations[g_registrationCount++] = (struct __Registration) {
        .Index = partitionIndex,
        .Sector = sector->QuadPart,
        .TypeHint = typeHint
    };
    return OS_EOK;
}

static void
__Reset(void)
{
    assert(!g_active);
    memset(g_disk, 0, sizeof(g_disk));
    memset(g_buffer, 0, sizeof(g_buffer));
    memset(g_readSectors, 0, sizeof(g_readSectors));
    memset(g_registrations, 0, sizeof(g_registrations));
    g_reads = g_failRead = g_registrationCount = g_releases = 0;
    g_unknownWarnings = g_warnings = g_failCreate = 0;
}

static void
__ExpectReads(
    _In_ int             count,
    _In_ const uint64_t* sectors)
{
    if (g_reads != count) {
        printf("%zu-byte sectors: %i reads, expected %i\n", g_sectorSize, g_reads, count);
        fflush(stdout);
        assert(g_reads == count);
    }
    for (int i = 0; i < count; i++) {
        assert(g_readSectors[i] == sectors[i]);
    }
}

// Partition i of the GPT tests starts at sector 100 + i.
static void
__ExpectGptPartitions(
    _In_ int count)
{
    if (g_registrationCount != count) {
        printf("%zu-byte sectors: %i partitions, expected %i\n", g_sectorSize, g_registrationCount, count);
        fflush(stdout);
        assert(g_registrationCount == count);
    }
    for (int i = 0; i < count; i++) {
        assert(g_registrations[i].Index == i);
        assert(g_registrations[i].Sector == 100U + (uint64_t)i);
        assert(g_registrations[i].TypeHint == NULL);
    }
}

// Writes a GPT header at LBA 1 and count entries of entrySize bytes from
// LBA 2 on. Entry i starts at sector 100 + i.
static void
__WriteGpt(
    _In_ uint32_t partitionCount,
    _In_ uint32_t entrySize,
    _In_ int      count)
{
    GptHeader_t header = { 0 };

    memcpy(&header.Signature[0], GPT_SIGNATURE, 8);
    header.Revision = GPT_REVISION;
    header.HeaderSize = 92;
    header.CurrentHeaderLBA = 1;
    header.PartitionTableLBA = 2;
    header.PartitionCount = partitionCount;
    header.PartitionEntrySize = entrySize;
    memcpy(g_disk[1], &header, sizeof(header));

    for (int i = 0; i < count; i++) {
        size_t               byteOffset = (size_t)i * entrySize;
        size_t               sector = 2 + byteOffset / g_sectorSize;
        GptPartitionEntry_t* entry;

        assert(sector < TEST_DISK_SECTORS);
        entry = (GptPartitionEntry_t*)&g_disk[sector][byteOffset % g_sectorSize];
        memset(&entry->PartitionTypeGUID[0], 0x11, sizeof(entry->PartitionTypeGUID));
        memset(&entry->PartitionGUID[0], 0x20 + i, sizeof(entry->PartitionGUID));
        entry->StartLBA = 100U + (uint64_t)i;
        entry->EndLBA = 100U + (uint64_t)i;
    }
}

static void
__TestMbrAndDetection(
    _In_ struct VFSStorage* storage)
{
    MasterBootRecord_t mbr = { 0 };

    __Reset();
    assert(VFSStorageParse(storage) == OS_EUNKNOWN);
    __ExpectReads(3, (const uint64_t[]) { 1, 0, 0 });
    assert(g_registrationCount == 0 && g_unknownWarnings == 1);
    assert(g_releases == 1 && !g_active);

    // A disk without a partition table can still contain a filesystem at LBA 0.
    __Reset();
    memcpy(&g_disk[0][3], "MFS1", 4);
    assert(VFSStorageParse(storage) == OS_EOK);
    __ExpectReads(3, (const uint64_t[]) { 1, 0, 0 });
    assert(g_registrationCount == 1 && g_unknownWarnings == 0);
    assert(g_registrations[0].Index == 0 && g_registrations[0].Sector == 0);
    assert(!strcmp(g_registrations[0].TypeHint, "mfs"));
    assert(g_releases == 1 && !g_active);

    // A valid partition must keep its start sector, counted in sectors of
    // the disk, and skip whole-disk detection.
    __Reset();
    mbr.Partitions[0].Type = 0x61;
    mbr.Partitions[0].LbaSector = 32;
    mbr.Partitions[0].LbaSize = 64;
    mbr.BootSignature[0] = 0x55;
    mbr.BootSignature[1] = 0xAA;
    memcpy(g_disk[0], &mbr, sizeof(mbr));
    assert(VFSStorageParse(storage) == OS_EOK);
    __ExpectReads(2, (const uint64_t[]) { 1, 0 });
    assert(g_registrationCount == 1 && g_registrations[0].Sector == 32);
    assert(!strcmp(g_registrations[0].TypeHint, "mfs"));
    assert(g_releases == 1 && !g_active);

    __Reset();
    g_failRead = 3;
    assert(VFSStorageParse(storage) == OS_EDEVFAULT);
    assert(g_reads == 3 && g_registrationCount == 0);
    assert(g_releases == 1 && !g_active);

    __Reset();
    g_failCreate = 1;
    assert(VFSStorageParse(storage) == OS_EOOM);
    assert(g_reads == 0 && g_releases == 0 && !g_active);
}

static void
__TestGpt(
    _In_ struct VFSStorage* storage)
{
    // Six partitions in a table of 128 entries. At 512 bytes per sector the
    // entries fill sector 2 and go on in sector 3. At 4096 they all fit in
    // sector 2. The first empty entry ends the table.
    __Reset();
    __WriteGpt(128, 128, 6);
    assert(VFSStorageParse(storage) == OS_EOK);
    if (g_sectorSize == 512) {
        __ExpectReads(3, (const uint64_t[]) { 1, 2, 3 });
    } else {
        __ExpectReads(2, (const uint64_t[]) { 1, 2 });
    }
    __ExpectGptPartitions(6);
    assert(g_releases == 1 && !g_active);

    // A full table: 40 entries are more than one 4096-byte sector holds, and
    // every one of them is used.
    __Reset();
    __WriteGpt(40, 128, 40);
    assert(VFSStorageParse(storage) == OS_EOK);
    if (g_sectorSize == 512) {
        __ExpectReads(11, (const uint64_t[]) { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 });
    } else {
        __ExpectReads(3, (const uint64_t[]) { 1, 2, 3 });
    }
    __ExpectGptPartitions(40);

    // PartitionCount ends the table, even when the sector holds more.
    __Reset();
    __WriteGpt(2, 128, 3);
    assert(VFSStorageParse(storage) == OS_EOK);
    __ExpectReads(2, (const uint64_t[]) { 1, 2 });
    __ExpectGptPartitions(2);

    // Entries of 256 bytes: each one is found at its own offset.
    __Reset();
    __WriteGpt(128, 256, 5);
    assert(VFSStorageParse(storage) == OS_EOK);
    __ExpectGptPartitions(5);

    // Entries smaller than 128 bytes, or not 128 times a power of two, are
    // refused before any entry is read.
    __Reset();
    __WriteGpt(128, 96, 1);
    assert(VFSStorageParse(storage) == OS_EUNKNOWN);
    __ExpectReads(1, (const uint64_t[]) { 1 });
    assert(g_registrationCount == 0 && g_warnings == 1);
    __Reset();
    __WriteGpt(128, 384, 1);
    assert(VFSStorageParse(storage) == OS_EUNKNOWN);
    assert(g_registrationCount == 0 && g_warnings == 1);

    // Entries larger than a sector are refused, as the table is read one
    // sector at a time: 1024 bytes on a 512-byte disk. A 4096-byte disk
    // holds four of them per sector and reads them.
    __Reset();
    __WriteGpt(128, 1024, 2);
    if (g_sectorSize == 512) {
        assert(VFSStorageParse(storage) == OS_EUNKNOWN);
        __ExpectReads(1, (const uint64_t[]) { 1 });
        assert(g_registrationCount == 0 && g_warnings == 1);
    } else {
        assert(VFSStorageParse(storage) == OS_EOK);
        __ExpectGptPartitions(2);
    }

    // A failed read of the table.
    __Reset();
    __WriteGpt(128, 128, 6);
    g_failRead = 2;
    assert(VFSStorageParse(storage) == OS_EUNKNOWN);
    assert(g_registrationCount == 0 && g_releases == 1 && !g_active);
}

int
main(void)
{
    static const size_t sectorSizes[] = { 512, 4096 };

    for (size_t i = 0; i < sizeof(sectorSizes) / sizeof(sectorSizes[0]); i++) {
        struct VFSStorage storage = {0};

        g_sectorSize = sectorSizes[i];
        storage.Stats.SectorSize = g_sectorSize;
        storage.Operations.Read = __Read;
        __TestMbrAndDetection(&storage);
        __TestGpt(&storage);
        printf("filed storage: %zu-byte sectors passed\n", g_sectorSize);
    }
    puts("filed storage: blank disk, whole-disk filesystem, MBR, GPT and cleanup passed");
    return 0;
}
