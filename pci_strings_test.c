/**
 * Host test of the names of PCI class codes (services/deviced/bus/pci/strings.c).
 * See pci_strings_test.py.
 *
 * The list below has one class code for every name, the fallbacks included.
 * The checksum covers the name of every possible class code, so a code that
 * is not in the list cannot change its name either. The names are part of the
 * boot log and of the device records. Some hold old spelling mistakes, which
 * the test keeps.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PCI_STRINGS_SOURCE
#define PCI_STRINGS_SOURCE "../services/deviced/bus/pci/strings.c"
#endif
#include PCI_STRINGS_SOURCE

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

struct __Expected {
    uint8_t     Class;
    uint8_t     SubClass;
    uint8_t     Interface;
    const char* Name;
};

// Interface 0x7E, subclass 0x7F and class 0x12 are used by no name, so an
// entry with one of them checks a fallback.
static const struct __Expected g_expected[] = {
    { 0x00, 0x00, 0x7E, "Non-VGA-Compatible devices" },
    { 0x00, 0x01, 0x7E, "VGA-Compatible Device" },
    { 0x00, 0x7F, 0x7E, "Unclassified Device" },
    { 0x01, 0x00, 0x7E, "SCSI Bus Controller" },
    { 0x01, 0x01, 0x7E, "IDE Controller" },
    { 0x01, 0x02, 0x7E, "Floppy Disk Controller" },
    { 0x01, 0x03, 0x7E, "IPI Bus Controller" },
    { 0x01, 0x04, 0x7E, "RAID Controller" },
    { 0x01, 0x05, 0x20, "ATA Controller (Single DMA)" },
    { 0x01, 0x05, 0x7E, "ATA Controller (Chained DMA)" },
    { 0x01, 0x06, 0x00, "Serial ATA (Vendor Specific Interface)" },
    { 0x01, 0x06, 0x7E, "Serial ATA (AHCI 1.0)" },
    { 0x01, 0x07, 0x7E, "Serial Attached SCSI (SAS)" },
    { 0x01, 0x80, 0x7E, "Other Mass Storage Controller" },
    { 0x01, 0x7F, 0x7E, "Unclassified Mass Storage Controller" },
    { 0x02, 0x00, 0x7E, "Ethernet Controller" },
    { 0x02, 0x01, 0x7E, "Token Ring Controller" },
    { 0x02, 0x02, 0x7E, "FDDI Controller" },
    { 0x02, 0x03, 0x7E, "ATM Controller" },
    { 0x02, 0x04, 0x7E, "ISDN Controller" },
    { 0x02, 0x05, 0x7E, "WorldFip Controller" },
    { 0x02, 0x06, 0x7E, "PICMG 2.14 Multi Computing" },
    { 0x02, 0x80, 0x7E, "Other Network Controller" },
    { 0x02, 0x7F, 0x7E, "Unclassified Network Controller" },
    { 0x03, 0x00, 0x00, "VGA-Compatible Controller" },
    { 0x03, 0x00, 0x7E, "8512-Compatible Controller" },
    { 0x03, 0x01, 0x7E, "XGA Controller" },
    { 0x03, 0x02, 0x7E, "3D Controller (Not VGA-Compatible)" },
    { 0x03, 0x80, 0x7E, "Other Display Controller" },
    { 0x03, 0x7F, 0x7E, "Unclassified Display Controller" },
    { 0x04, 0x00, 0x7E, "Video Device" },
    { 0x04, 0x01, 0x7E, "Audio Device" },
    { 0x04, 0x02, 0x7E, "Computer Telephony Device" },
    { 0x04, 0x03, 0x7E, "Flash Card Controller" },
    { 0x04, 0x80, 0x7E, "Other Multimedia Device" },
    { 0x04, 0x7F, 0x7E, "Unclassified Multimedia Device" },
    { 0x05, 0x00, 0x7E, "RAM Controller" },
    { 0x05, 0x01, 0x7E, "Flash Controller" },
    { 0x05, 0x80, 0x7E, "Other Memory Controller" },
    { 0x05, 0x7F, 0x7E, "Unclassified Memory Controller" },
    { 0x06, 0x00, 0x7E, "Host Bridge" },
    { 0x06, 0x01, 0x7E, "ISA Bridge" },
    { 0x06, 0x02, 0x7E, "EISA Bridge" },
    { 0x06, 0x03, 0x7E, "MCA Bridge" },
    { 0x06, 0x04, 0x00, "PCI-to-PCI Bridge" },
    { 0x06, 0x04, 0x7E, "PCI-to-PCI Bridge (Subtractive Decode)" },
    { 0x06, 0x05, 0x7E, "PCMCIA Bridge" },
    { 0x06, 0x06, 0x7E, "NuBus Bridge" },
    { 0x06, 0x07, 0x7E, "CardBus Bridge" },
    { 0x06, 0x08, 0x7E, "RACEway Bridge" },
    { 0x06, 0x09, 0x40, "PCI-to-PCI Bridge (Semi-Transparent, Primary)" },
    { 0x06, 0x09, 0x7E, "PCI-to-PCI Bridge (Semi-Transparent, Secondary)" },
    { 0x06, 0x0A, 0x7E, "InfiniBrand-to-PCI Host Bridge" },
    { 0x06, 0x80, 0x7E, "Other Bridge Device" },
    { 0x06, 0x7F, 0x7E, "Unclassified Bridge Device" },
    { 0x07, 0x00, 0x00, "Generic XT-Compatible Serial Controller" },
    { 0x07, 0x00, 0x01, "16450-Compatible Serial Controller" },
    { 0x07, 0x00, 0x02, "16550-Compatible Serial Controller" },
    { 0x07, 0x00, 0x03, "16650-Compatible Serial Controller" },
    { 0x07, 0x00, 0x04, "16750-Compatible Serial Controller" },
    { 0x07, 0x00, 0x05, "16850-Compatible Serial Controller" },
    { 0x07, 0x00, 0x06, "16950-Compatible Serial Controller" },
    { 0x07, 0x00, 0x7E, "Generic Serial Controller" },
    { 0x07, 0x01, 0x00, "Parallel Port" },
    { 0x07, 0x01, 0x01, "Bi-Directional Parallel Port" },
    { 0x07, 0x01, 0x02, "ECP 1.X Compliant Parallel Port" },
    { 0x07, 0x01, 0x03, "IEEE 1284 Controller" },
    { 0x07, 0x01, 0xFE, "IEEE 1284 Target Device" },
    { 0x07, 0x01, 0x7E, "Unclassified Port" },
    { 0x07, 0x02, 0x7E, "Multiport Serial Controller" },
    { 0x07, 0x03, 0x00, "Generic Modem" },
    { 0x07, 0x03, 0x01, "Hayes Compatible Modem (16450-Compatible Interface)" },
    { 0x07, 0x03, 0x02, "Hayes Compatible Modem (16550-Compatible Interface)" },
    { 0x07, 0x03, 0x03, "Hayes Compatible Modem (16650-Compatible Interface)" },
    { 0x07, 0x03, 0x04, "Hayes Compatible Modem (16750-Compatible Interface)" },
    { 0x07, 0x03, 0x7E, "Unclassified Modem" },
    { 0x07, 0x04, 0x7E, "IEEE 488.1/2 (GPIB) Controller" },
    { 0x07, 0x05, 0x7E, "Smart Card" },
    { 0x07, 0x80, 0x7E, "Other Communications Device" },
    { 0x07, 0x7F, 0x7E, "Unclassified Communications Device" },
    { 0x08, 0x00, 0x00, "Generic 8259 PIC" },
    { 0x08, 0x00, 0x01, "ISA PIC" },
    { 0x08, 0x00, 0x02, "EISA PIC" },
    { 0x08, 0x00, 0x10, "I/O APIC Interrupt Controller" },
    { 0x08, 0x00, 0x20, "I/O(x) APIC Interrupt Controller" },
    { 0x08, 0x00, 0x7E, "Unclassified ISA Device" },
    { 0x08, 0x01, 0x00, "Generic 8237 DMA Controller" },
    { 0x08, 0x01, 0x01, "ISA DMA Controller" },
    { 0x08, 0x01, 0x02, "EISA DMA Controller" },
    { 0x08, 0x01, 0x7E, "Unclassified DMA Controller" },
    { 0x08, 0x02, 0x00, "Generic 8254 System Timer" },
    { 0x08, 0x02, 0x01, "ISA System Timer" },
    { 0x08, 0x02, 0x02, "EISA System Timer" },
    { 0x08, 0x02, 0x7E, "Unclassified System Timer" },
    { 0x08, 0x03, 0x00, "Generic RTC Controller" },
    { 0x08, 0x03, 0x7E, "ISA RTC Controller" },
    { 0x08, 0x04, 0x7E, "Generic PCI Hot-Plug Controller" },
    { 0x08, 0x80, 0x7E, "Other System Peripheral" },
    { 0x08, 0x7F, 0x7E, "Unclassified System Peripheral" },
    { 0x09, 0x00, 0x7E, "Keyboard Controller" },
    { 0x09, 0x01, 0x7E, "Digitizer" },
    { 0x09, 0x02, 0x7E, "Mouse Controller" },
    { 0x09, 0x03, 0x7E, "Scanner Controller" },
    { 0x09, 0x04, 0x00, "Gameport Controller (Generic)" },
    { 0x09, 0x04, 0x7E, "Gameport Contrlller (Legacy)" },
    { 0x09, 0x80, 0x7E, "Other Input Controller" },
    { 0x09, 0x7F, 0x7E, "Unclassified Input Controller" },
    { 0x0A, 0x00, 0x7E, "Generic Docking Station" },
    { 0x0A, 0x7F, 0x7E, "Other Docking Station" },
    { 0x0B, 0x00, 0x7E, "386 Processor" },
    { 0x0B, 0x01, 0x7E, "486 Processor" },
    { 0x0B, 0x02, 0x7E, "Pentium Processor" },
    { 0x0B, 0x10, 0x7E, "Alpha Processor" },
    { 0x0B, 0x20, 0x7E, "PowerPC Processor" },
    { 0x0B, 0x30, 0x7E, "MIPS Processor" },
    { 0x0B, 0x40, 0x7E, "Co-Processor" },
    { 0x0B, 0x7F, 0x7E, "Unclassified Processor" },
    { 0x0C, 0x00, 0x00, "IEEE 1394 Controller (FireWire)" },
    { 0x0C, 0x00, 0x7E, "IEEE 1394 Controller (1394 OpenHCI Spec)" },
    { 0x0C, 0x01, 0x7E, "ACCESS.bus" },
    { 0x0C, 0x02, 0x7E, "SSA" },
    { 0x0C, 0x03, 0x00, "USB UHCI (Universal Host Controller)" },
    { 0x0C, 0x03, 0x10, "USB OHCI (Open Host Controller)" },
    { 0x0C, 0x03, 0x20, "USB EHCI (Intel Enhanced Host Controller)" },
    { 0x0C, 0x03, 0x30, "USB XHCI (Intel xHanced Host Controller)" },
    { 0x0C, 0x03, 0x80, "Other USB Controller" },
    { 0x0C, 0x03, 0xFE, "USB (Not Host Controller)" },
    { 0x0C, 0x03, 0x7E, "Unclassified USB Controller" },
    { 0x0C, 0x04, 0x7E, "Fibre Channel" },
    { 0x0C, 0x05, 0x7E, "SMBus" },
    { 0x0C, 0x06, 0x7E, "InfiniBand" },
    { 0x0C, 0x07, 0x00, "IPMI SMIC Interface" },
    { 0x0C, 0x07, 0x01, "IPMI Kybd Controller Style Interface" },
    { 0x0C, 0x07, 0x02, "IPMI Block Transfer Interface" },
    { 0x0C, 0x07, 0x7E, "Unclassified IPMI Controller" },
    { 0x0C, 0x08, 0x7E, "SERCOS Interface Standard (IEC 61491)" },
    { 0x0C, 0x09, 0x7E, "CANbus" },
    { 0x0C, 0x80, 0x7E, "Other Serial Bus Controllers" },
    { 0x0C, 0x7F, 0x7E, "Unclassified Serial Bus Controllers" },
    { 0x0D, 0x00, 0x7E, "iRDA Compatible Controller" },
    { 0x0D, 0x01, 0x7E, "Consumer IR Controller" },
    { 0x0D, 0x10, 0x7E, "RF Controller" },
    { 0x0D, 0x11, 0x7E, "Bluetooth Controller" },
    { 0x0D, 0x12, 0x7E, "Broadband Controller" },
    { 0x0D, 0x20, 0x7E, "Ethernet Controller (802.11a)" },
    { 0x0D, 0x21, 0x7E, "Ethernet Controller (802.11b)" },
    { 0x0D, 0x80, 0x7E, "Other Wireless Controller" },
    { 0x0D, 0x7F, 0x7E, "Unclassified Wireless Controller" },
    { 0x0E, 0x00, 0x00, "Message FIFO" },
    { 0x0E, 0x00, 0x7E, "I20 Architecture" },
    { 0x0E, 0x80, 0x7E, "Other Intelligent I/O Controllers" },
    { 0x0E, 0x7F, 0x7E, "Unclassified Intelligent I/O Controllers" },
    { 0x0F, 0x01, 0x7E, "TV Controller" },
    { 0x0F, 0x02, 0x7E, "Audio Controller" },
    { 0x0F, 0x03, 0x7E, "Voice Controller" },
    { 0x0F, 0x04, 0x7E, "Data Controller" },
    { 0x0F, 0x80, 0x7E, "Other Communication Controller" },
    { 0x0F, 0x7F, 0x7E, "Unclassified Communication Controller" },
    { 0x10, 0x00, 0x7E, "Network and Computing Encryption/Decryption" },
    { 0x10, 0x10, 0x7E, "Entertainment Encryption/Decryption" },
    { 0x10, 0x80, 0x7E, "Other Encryption/Decryption" },
    { 0x10, 0x7F, 0x7E, "Unclassified Encryption/Decryption" },
    { 0x11, 0x00, 0x7E, "DPIO Modules" },
    { 0x11, 0x01, 0x7E, "Performance Counters" },
    { 0x11, 0x10, 0x7E, "Communications Synchronization Plus Time and Frequency Test/Measurment" },
    { 0x11, 0x20, 0x7E, "Management Card" },
    { 0x11, 0x80, 0x7E, "Other Data Acquisition/Signal Processing Controller" },
    { 0x11, 0x7F, 0x7E, "Unclassified Data Acquisition/Signal Processing Controller" },
    { 0x12, 0x7F, 0x7E, "Unclassified Device" },
};

// The checksum of the names of all 2^24 class codes in rising order, each with
// its terminating zero (64-bit FNV-1a).
#define __ALL_NAMES_CHECKSUM 0xD447450A3408F241ULL

static void
__TestListedNames(void)
{
    for (size_t i = 0; i < sizeof(g_expected) / sizeof(g_expected[0]); i++) {
        const struct __Expected* expected = &g_expected[i];
        const char*              name;

        name = PciToString(expected->Class, expected->SubClass, expected->Interface);
        if (name == NULL || strcmp(name, expected->Name) != 0) {
            printf("class code %02x:%02x:%02x is \"%s\", expected \"%s\"\n", expected->Class,
                   expected->SubClass, expected->Interface, name != NULL ? name : "(null)", expected->Name);
        }
        CHECK(name != NULL && !strcmp(name, expected->Name));
    }
}

static void
__TestAllNames(void)
{
    uint64_t checksum = 0xCBF29CE484222325ULL;

    for (uint32_t code = 0; code < (1U << 24); code++) {
        const char* name = PciToString((uint8_t)(code >> 16), (uint8_t)(code >> 8), (uint8_t)code);

        CHECK(name != NULL);
        do {
            checksum = (checksum ^ (uint8_t)*name) * 0x100000001B3ULL;
        } while (*name++ != '\0');
    }
    if (checksum != __ALL_NAMES_CHECKSUM) {
        printf("checksum 0x%016llX\n", (unsigned long long)checksum);
    }
    CHECK(checksum == __ALL_NAMES_CHECKSUM);
}

int
main(void)
{
    __TestListedNames();
    __TestAllNames();
    printf("PCI class names: %u listed names and every class code passed\n",
           (unsigned int)(sizeof(g_expected) / sizeof(g_expected[0])));
    return 0;
}
