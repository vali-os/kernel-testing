/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * UEFI test program that replaces the DMAR table of the firmware.
 *
 * QEMU builds its own DMAR table and can't add a reserved memory entry to it. A
 * second table from -acpitable is listed behind it, and the kernel reads the
 * first one. So this program runs before the Vali loader:
 * 1. Reads the test table (testing/dmar_swap.py) from the boot partition.
 * 2. Removes the DMAR table of the firmware and installs the test table.
 * 3. Checks that the firmware now lists the test table and no other DMAR table.
 * 4. Starts the Vali loader from the same partition.
 *
 * Each step prints one line. If a step fails the program prints why and returns
 * to the firmware. It never starts the loader then, so a system that boots
 * always has the test table. testing/virtio_boot.py (--vtd-case reserved-memory)
 * puts the files in place and reads the lines.
 */

#include <Uefi.h>
#include <Protocol/AcpiSystemDescriptionTable.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

// The files on the boot partition. The firmware starts this program as
// \EFI\BOOT\BOOTX64.EFI, so the loader has another name.
#define TABLE_PATH  L"\\EFI\\BOOT\\DMAR.BIN"
#define LOADER_PATH L"\\EFI\\BOOT\\LOADER.EFI"

#define DMAR_SIGNATURE SIGNATURE_32('D', 'M', 'A', 'R')

// Room for the test table. A file that fills it is refused, as there may be more.
#define TABLE_CAPACITY 4096

static EFI_SYSTEM_TABLE*  gSystemTable = NULL;
static EFI_BOOT_SERVICES* gBootServices = NULL;

static EFI_GUID gLoadedImageGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID gFileSystemGuid  = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static EFI_GUID gDevicePathGuid  = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID gTableListGuid   = EFI_ACPI_SDT_PROTOCOL_GUID;
static EFI_GUID gTableEditGuid   = EFI_ACPI_TABLE_PROTOCOL_GUID;

// The console is the only output, so there is nowhere to report its failure.
static void __Print(
    IN CHAR16* Text)
{
    (void)gSystemTable->ConOut->OutputString(gSystemTable->ConOut, Text);
}

static void __PrintDecimal(
    IN UINTN Value)
{
    CHAR16 Buffer[21];
    UINTN  Position = ARRAY_SIZE(Buffer) - 1;

    Buffer[Position] = 0;
    do {
        Buffer[--Position] = (CHAR16)(L'0' + Value % 10);
        Value /= 10;
    } while (Value != 0);
    __Print(&Buffer[Position]);
}

// Prints the line about a step that was done on a table.
static void __PrintTableStep(
    IN CHAR16* Step,
    IN UINTN   TableLength)
{
    __Print(L"DMAR swap: ");
    __Print(Step);
    __Print(L", ");
    __PrintDecimal(TableLength);
    __Print(L" bytes\r\n");
}

// Prints the line about a failed step and gives the status back. The error bit is
// the top bit of a status, so the line has the number of the error without it.
// testing/virtio_boot.py ends the run at this line.
static EFI_STATUS __Fail(
    IN CHAR16*    Step,
    IN EFI_STATUS Status)
{
    __Print(L"DMAR swap: FAILED, ");
    __Print(Step);
    __Print(L", error ");
    __PrintDecimal(Status & ~MAX_BIT);
    __Print(L"\r\n");
    return Status;
}

static UINT8 __Checksum(
    IN const UINT8* Data,
    IN UINTN        Length)
{
    UINT8 Sum = 0;

    for (UINTN i = 0; i < Length; i++) {
        Sum = (UINT8)(Sum + Data[i]);
    }
    return Sum;
}

static BOOLEAN __IsEqual(
    IN const UINT8* First,
    IN const UINT8* Second,
    IN UINTN        Length)
{
    for (UINTN i = 0; i < Length; i++) {
        if (First[i] != Second[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

// Reads the test table into a new buffer and checks its header. Nothing is closed
// or freed, on failure either. The program ends or hands over soon after.
static EFI_STATUS __ReadTable(
    IN  EFI_HANDLE            BootDevice,
    OUT EFI_ACPI_SDT_HEADER** TableOut)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* FileSystem;
    EFI_FILE_PROTOCOL*               Volume;
    EFI_FILE_PROTOCOL*               File;
    EFI_ACPI_SDT_HEADER*             Table;
    UINTN                            Length = TABLE_CAPACITY;
    EFI_STATUS                       Status;

    Status = gBootServices->HandleProtocol(BootDevice, &gFileSystemGuid, (VOID**)&FileSystem);
    if (EFI_ERROR(Status)) {
        return __Fail(L"the boot device has no file system", Status);
    }

    Status = FileSystem->OpenVolume(FileSystem, &Volume);
    if (EFI_ERROR(Status)) {
        return __Fail(L"opening the boot partition", Status);
    }

    Status = Volume->Open(Volume, &File, TABLE_PATH, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(Status)) {
        return __Fail(L"opening " TABLE_PATH, Status);
    }

    Status = gBootServices->AllocatePool(EfiLoaderData, TABLE_CAPACITY, (VOID**)&Table);
    if (EFI_ERROR(Status)) {
        return __Fail(L"allocating memory for the test table", Status);
    }

    Status = File->Read(File, &Length, Table);
    if (EFI_ERROR(Status)) {
        return __Fail(L"reading " TABLE_PATH, Status);
    }

    if (Length < sizeof(EFI_ACPI_SDT_HEADER) || Length == TABLE_CAPACITY) {
        return __Fail(L"the test table is too short or too long", EFI_BAD_BUFFER_SIZE);
    }
    if (Table->Signature != DMAR_SIGNATURE || Table->Length != Length ||
        __Checksum((UINT8*)Table, Length) != 0) {
        return __Fail(L"the test table has a wrong signature, length or checksum", EFI_COMPROMISED_DATA);
    }

    *TableOut = Table;
    return EFI_SUCCESS;
}

// Finds the DMAR table that the firmware lists. There must be exactly one, or it
// is not known which one the kernel reads.
static EFI_STATUS __FindTable(
    IN  EFI_ACPI_SDT_PROTOCOL* TableList,
    OUT EFI_ACPI_SDT_HEADER**  TableOut,
    OUT UINTN*                 KeyOut)
{
    EFI_ACPI_SDT_HEADER*   Table;
    EFI_ACPI_TABLE_VERSION Version;
    UINTN                  Key;
    UINTN                  Found = 0;
    EFI_STATUS             Status;

    for (UINTN i = 0;; i++) {
        Status = TableList->GetAcpiTable(i, &Table, &Version, &Key);
        if (Status == EFI_NOT_FOUND) {
            // The end of the list.
            break;
        }
        if (EFI_ERROR(Status)) {
            return __Fail(L"reading the list of ACPI tables", Status);
        }

        if (Table->Signature == DMAR_SIGNATURE) {
            *TableOut = Table;
            *KeyOut = Key;
            Found++;
        }
    }

    if (Found == 0) {
        return __Fail(L"the firmware lists no DMAR table", EFI_NOT_FOUND);
    }
    if (Found != 1) {
        return __Fail(L"the firmware lists more than one DMAR table", EFI_UNSUPPORTED);
    }
    return EFI_SUCCESS;
}

static EFI_STATUS __SwapTable(
    IN EFI_ACPI_SDT_HEADER* TestTable)
{
    EFI_ACPI_SDT_PROTOCOL*   TableList;
    EFI_ACPI_TABLE_PROTOCOL* TableEdit;
    EFI_ACPI_SDT_HEADER*     Table;
    UINTN                    Length;
    UINTN                    Key;
    EFI_STATUS               Status;

    Status = gBootServices->LocateProtocol(&gTableListGuid, NULL, (VOID**)&TableList);
    if (EFI_ERROR(Status)) {
        return __Fail(L"the firmware can't list its ACPI tables", Status);
    }

    Status = gBootServices->LocateProtocol(&gTableEditGuid, NULL, (VOID**)&TableEdit);
    if (EFI_ERROR(Status)) {
        return __Fail(L"the firmware can't change its ACPI tables", Status);
    }

    // __FindTable prints why it failed.
    Status = __FindTable(TableList, &Table, &Key);
    if (EFI_ERROR(Status)) {
        return Status;
    }

    // The table is freed when it is removed.
    Length = Table->Length;
    Status = TableEdit->UninstallAcpiTable(TableEdit, Key);
    if (EFI_ERROR(Status)) {
        return __Fail(L"removing the DMAR table of the firmware", Status);
    }
    __PrintTableStep(L"removed the table of the firmware", Length);

    Status = TableEdit->InstallAcpiTable(TableEdit, TestTable, TestTable->Length, &Key);
    if (EFI_ERROR(Status)) {
        return __Fail(L"installing the test table", Status);
    }

    // The firmware installs a copy. Look it up again, as the kernel will.
    Status = __FindTable(TableList, &Table, &Key);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    if (Table->Length != TestTable->Length ||
        !__IsEqual((UINT8*)Table, (UINT8*)TestTable, TestTable->Length)) {
        return __Fail(L"the firmware lists another table than the test table", EFI_COMPROMISED_DATA);
    }
    __PrintTableStep(L"installed the test table", Table->Length);
    return EFI_SUCCESS;
}

static void __SetNodeHeader(
    OUT EFI_DEVICE_PATH_PROTOCOL* Node,
    IN  UINT8                     Type,
    IN  UINT8                     SubType,
    IN  UINTN                     Length)
{
    Node->Type = Type;
    Node->SubType = SubType;
    Node->Length[0] = (UINT8)Length;
    Node->Length[1] = (UINT8)(Length >> 8);
}

// Length in bytes of a device path up to the node that ends it.
static UINTN __GetPathLength(
    IN const EFI_DEVICE_PATH_PROTOCOL* Path)
{
    const UINT8* Start = (const UINT8*)Path;
    const UINT8* Position = Start;

    while (Path->Type != END_DEVICE_PATH_TYPE || Path->SubType != END_ENTIRE_DEVICE_PATH_SUBTYPE) {
        Position += (UINTN)Path->Length[0] | ((UINTN)Path->Length[1] << 8);
        Path = (const EFI_DEVICE_PATH_PROTOCOL*)Position;
    }
    return (UINTN)(Position - Start);
}

// Builds the device path of the loader: the path of the boot partition, a node
// with the name of the file, and the end node. The firmware tells the loader its
// boot device from this path, and the loader reads the kernel from there.
static EFI_STATUS __BuildLoaderPath(
    IN  EFI_HANDLE                 BootDevice,
    OUT EFI_DEVICE_PATH_PROTOCOL** PathOut)
{
    static const CHAR16       FileName[] = LOADER_PATH;
    const UINTN               FileLength = SIZE_OF_FILEPATH_DEVICE_PATH + sizeof(FileName);
    EFI_DEVICE_PATH_PROTOCOL* DevicePath;
    UINT8*                    Path;
    UINTN                     DeviceLength;
    EFI_STATUS                Status;

    Status = gBootServices->HandleProtocol(BootDevice, &gDevicePathGuid, (VOID**)&DevicePath);
    if (EFI_ERROR(Status)) {
        return __Fail(L"the boot device has no device path", Status);
    }

    DeviceLength = __GetPathLength(DevicePath);
    Status = gBootServices->AllocatePool(
        EfiLoaderData,
        DeviceLength + FileLength + sizeof(EFI_DEVICE_PATH_PROTOCOL),
        (VOID**)&Path
    );
    if (EFI_ERROR(Status)) {
        return __Fail(L"allocating memory for the path of the loader", Status);
    }

    gBootServices->CopyMem(Path, DevicePath, DeviceLength);
    __SetNodeHeader(
        (EFI_DEVICE_PATH_PROTOCOL*)&Path[DeviceLength],
        MEDIA_DEVICE_PATH,
        MEDIA_FILEPATH_DP,
        FileLength
    );
    gBootServices->CopyMem(
        &Path[DeviceLength + SIZE_OF_FILEPATH_DEVICE_PATH],
        (VOID*)&FileName[0],
        sizeof(FileName)
    );
    __SetNodeHeader(
        (EFI_DEVICE_PATH_PROTOCOL*)&Path[DeviceLength + FileLength],
        END_DEVICE_PATH_TYPE,
        END_ENTIRE_DEVICE_PATH_SUBTYPE,
        sizeof(EFI_DEVICE_PATH_PROTOCOL)
    );
    *PathOut = (EFI_DEVICE_PATH_PROTOCOL*)Path;
    return EFI_SUCCESS;
}

// Starts the loader. It only returns when it failed.
static EFI_STATUS __StartLoader(
    IN EFI_HANDLE ImageHandle,
    IN EFI_HANDLE BootDevice)
{
    EFI_DEVICE_PATH_PROTOCOL* Path;
    EFI_HANDLE                Loader = NULL;
    EFI_STATUS                Status;

    // __BuildLoaderPath prints why it failed.
    Status = __BuildLoaderPath(BootDevice, &Path);
    if (EFI_ERROR(Status)) {
        return Status;
    }

    Status = gBootServices->LoadImage(FALSE, ImageHandle, Path, NULL, 0, &Loader);
    if (EFI_ERROR(Status)) {
        return __Fail(L"loading " LOADER_PATH, Status);
    }

    __Print(L"DMAR swap: starting the loader\r\n");
    Status = gBootServices->StartImage(Loader, NULL, NULL);
    if (EFI_ERROR(Status)) {
        return __Fail(L"the loader returned", Status);
    }
    return __Fail(L"the loader returned without an error", EFI_ABORTED);
}

EFI_STATUS EFIAPI DmarSwapMain(
    IN EFI_HANDLE        ImageHandle,
    IN EFI_SYSTEM_TABLE* SystemTable)
{
    EFI_LOADED_IMAGE_PROTOCOL* Image;
    EFI_ACPI_SDT_HEADER*       TestTable;
    EFI_STATUS                 Status;

    gSystemTable = SystemTable;
    gBootServices = SystemTable->BootServices;

    Status = gBootServices->HandleProtocol(ImageHandle, &gLoadedImageGuid, (VOID**)&Image);
    if (EFI_ERROR(Status)) {
        return __Fail(L"finding the boot device", Status);
    }

    // The three steps print why they failed.
    Status = __ReadTable(Image->DeviceHandle, &TestTable);
    if (EFI_ERROR(Status)) {
        return Status;
    }

    Status = __SwapTable(TestTable);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    return __StartLoader(ImageHandle, Image->DeviceHandle);
}
