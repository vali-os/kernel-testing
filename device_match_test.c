/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of deviced's driver matching (services/deviced/core/match.c).
 * One driver may list PCI classes, Device Tree compatibles and ACPI IDs.
 * Each kind of device is matched by its own identity only, and the score is
 * the position of the first firmware name the manifest lists, so an ACPI
 * _HID always beats a _CID. Run by device_match_test.py.
 */

#ifndef MATCH_SOURCE
#define MATCH_SOURCE "../services/deviced/core/match.c"
#endif
#include MATCH_SOURCE
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }

static void
__Append(list_t* list, struct DriverCompatible* entry, const char* name)
{
    entry->Name = (char*)name;
    ELEMENT_INIT(&entry->ListHeader, 0, entry);
    if (list->tail == NULL) {
        list->head = &entry->ListHeader;
    } else {
        list->tail->next = &entry->ListHeader;
        entry->ListHeader.previous = list->tail;
    }
    list->tail = &entry->ListHeader;
    list->count++;
}

// PCI class and Device Tree compatible strings, as before the ACPI kind.
static void
__TestBusAndPlatform(void)
{
    struct DriverConfiguration  driver = { .Class = 0xc0003, .Subclass = 0x300000 };
    struct DriverCompatible     compatible;
    struct DriverIdentification device = { .Class = 0xc0003, .Subclass = 0x300000 };

    __Append(&driver.Compatibles, &compatible, "generic-xhci");
    CHECK(DmDriverMatchScore(&driver, &device) == 2);
    device.Kind = DriverIdentityPlatform;
    device.FirmwareIds = "generic-xhci";
    device.FirmwareIdLength = sizeof("generic-xhci");
    CHECK(DmDriverMatchScore(&driver, &device) == 1);
    device.FirmwareIdLength--;
    CHECK(DmDriverMatchScore(&driver, &device) == 0);
    compatible.Name = "snps,dwc3";
    device.FirmwareIds = "test,specific-usb\0snps,dwc3";
    device.FirmwareIdLength = sizeof("test,specific-usb\0snps,dwc3");
    CHECK(DmDriverMatchScore(&driver, &device) == 2);
    // A list longer than a PlatformDevice_t can hold is refused.
    device.FirmwareIdLength = PLATFORM_DEVICE_MAX_COMPATIBLES + 1;
    CHECK(DmDriverMatchScore(&driver, &device) == 0);
    device.Kind = DriverIdentityBus;
    device.Class = device.Subclass = 0;
    CHECK(DmDriverMatchScore(&driver, &device) == 0);
    driver.Class = driver.Subclass = 0;
    CHECK(DmDriverMatchScore(&driver, &device) == 0);
    puts("Device matching: one driver supports explicit PCI and firmware identities without zero-field fallback");
}

// ACPI: "acpi-ids" against the _HID and _CID list of an AcpiDevice_t.
static void
__TestAcpi(void)
{
    static const char           usb3[] = "QCOM0FEE\0PNP0D15";
    static char                 longList[ACPI_DEVICE_MAX_IDS + 1];
    struct DriverConfiguration  qualcomm = { 0 };
    struct DriverConfiguration  generic = { 0 };
    struct DriverConfiguration  both = { 0 };
    struct DriverCompatible     entries[5];
    struct DriverIdentification device = { .Kind = DriverIdentityAcpi };

    __Append(&qualcomm.AcpiIds, &entries[0], "QCOM0FEE");
    __Append(&generic.AcpiIds, &entries[1], "PNP0D15");
    // A driver that lists the _CID before the _HID still matches by the
    // device's order.
    __Append(&both.AcpiIds, &entries[2], "PNP0D15");
    __Append(&both.AcpiIds, &entries[3], "QCOM0FEE");
    // The same names as Device Tree compatibles never match an ACPI device.
    __Append(&generic.Compatibles, &entries[4], "QCOM0FEE");

    device.FirmwareIds = usb3;
    device.FirmwareIdLength = sizeof(usb3);
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 1);
    CHECK(DmDriverMatchScore(&generic, &device) == 2);
    CHECK(DmDriverMatchScore(&both, &device) == 1);

    // Only a _CID in the device: the generic driver matches at position 2.
    device.FirmwareIds = "QCOM0FEF\0PNP0D15";
    device.FirmwareIdLength = sizeof("QCOM0FEF\0PNP0D15");
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    CHECK(DmDriverMatchScore(&generic, &device) == 2);

    // Malformed lists: no end NUL, an empty entry, absent, too long.
    device.FirmwareIds = usb3;
    device.FirmwareIdLength = sizeof(usb3) - 1;
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    device.FirmwareIds = "QCOM0FEE\0\0PNP0D15";
    device.FirmwareIdLength = sizeof("QCOM0FEE\0\0PNP0D15");
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    device.FirmwareIds = NULL;
    device.FirmwareIdLength = sizeof(usb3);
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    memset(longList, 'A', sizeof(longList));
    memcpy(longList, "QCOM0FEE", sizeof("QCOM0FEE"));
    longList[sizeof(longList) - 1] = '\0';
    device.FirmwareIds = longList;
    device.FirmwareIdLength = sizeof(longList);
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    device.FirmwareIdLength = ACPI_DEVICE_MAX_IDS;
    longList[ACPI_DEVICE_MAX_IDS - 1] = '\0';
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 1);

    // A prefix is not a match, and case counts.
    device.FirmwareIds = "QCOM0FE\0";
    device.FirmwareIdLength = sizeof("QCOM0FE");
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    device.FirmwareIds = "qcom0fee";
    device.FirmwareIdLength = sizeof("qcom0fee");
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);

    // The numeric fields of an ACPI device are never a fallback, even when a
    // driver's class matches them.
    device.FirmwareIds = "QCOM0FEF";
    device.FirmwareIdLength = sizeof("QCOM0FEF");
    device.Class = generic.Class = 0xc0003;
    device.Subclass = generic.Subclass = 0x300000;
    CHECK(DmDriverMatchScore(&generic, &device) == 0);

    // A Device Tree device with the same names does not match "acpi-ids".
    device.Kind = DriverIdentityPlatform;
    device.FirmwareIds = usb3;
    device.FirmwareIdLength = sizeof(usb3);
    CHECK(DmDriverMatchScore(&qualcomm, &device) == 0);
    CHECK(DmDriverMatchScore(&generic, &device) == 1);
    puts("Device matching: ACPI IDs, _HID over _CID, malformed lists and kind separation passed");
}

int main(void)
{
    __TestBusAndPlatform();
    __TestAcpi();
    return 0;
}
