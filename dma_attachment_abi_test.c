/**
 * Copyright, Philip Meulengracht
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
 */

// The shared structures are passed by pointer even on the 32-bit syscall ABI.
#include <stddef.h>
#include <ddk/dma/manager.h>

_Static_assert(sizeof(OSDmaAttachmentParameters_t) == 1584, "registration size");
_Static_assert(offsetof(OSDmaAttachmentParameters_t, RequesterGroup) == 16, "requester offset");
_Static_assert(offsetof(OSDmaAttachmentParameters_t, ResetGroup) == 24, "reset offset");
_Static_assert(offsetof(OSDmaAttachmentParameters_t, AddressLimit) == 32, "limit offset");
_Static_assert(offsetof(OSDmaAttachmentParameters_t, Ranges) == 48, "range offset");
_Static_assert(sizeof(OSDmaAttachmentId_t) == 8, "attachment ID size");

// Translated domains. Every 64-bit field sits on an 8-byte offset by
// explicit layout, so the 32-bit and 64-bit ABIs need no hidden padding.
_Static_assert(sizeof(OSDmaRequester_t) == 24, "requester size");
_Static_assert(offsetof(OSDmaRequester_t, Segment) == 4, "requester segment offset");
_Static_assert(offsetof(OSDmaRequester_t, Id) == 8, "requester ID offset");
_Static_assert(offsetof(OSDmaRequester_t, RootBus) == 12, "requester root bus offset");
_Static_assert(offsetof(OSDmaRequester_t, PathLength) == 13, "requester path length offset");
_Static_assert(offsetof(OSDmaRequester_t, Reserved) == 14, "requester reserved offset");
_Static_assert(offsetof(OSDmaRequester_t, Path) == 16, "requester path offset");
_Static_assert(DMA_PCI_PATH_MAX == 8, "requester path limit");
_Static_assert(sizeof(OSDmaDomainParameters_t) == 2080, "domain request size");
_Static_assert(offsetof(OSDmaDomainParameters_t, Host) == 8, "domain host offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, RequesterCount) == 12, "domain requester count offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, DeviceCount) == 16, "domain device count offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, WindowCount) == 20, "domain window count offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, AddressLimit) == 24, "domain limit offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, Requesters) == 32, "domain requesters offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, Devices) == 800, "domain devices offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, Windows) == 928, "domain windows offset");
_Static_assert(offsetof(OSDmaDomainParameters_t, AcpiPath) == 1952, "domain ACPI path offset");
_Static_assert(DMA_ACPI_PATH_MAX == 128, "ACPI path limit");
_Static_assert(DMA_DOMAIN_MAX_WINDOWS == 32, "domain window limit");
_Static_assert(sizeof(struct PciAddressWindow) == 32, "window size");
_Static_assert(offsetof(struct PciAddressWindow, Attributes) == 4, "window attributes offset");
_Static_assert(offsetof(struct PciAddressWindow, BusBase) == 8, "window bus offset");
_Static_assert(offsetof(struct PciAddressWindow, PhysicalBase) == 16, "window CPU offset");
_Static_assert(offsetof(struct PciAddressWindow, Length) == 24, "window length offset");
_Static_assert(sizeof(OSDmaDomainId_t) == 8, "domain ID size");
_Static_assert(sizeof(OSDmaTranslatedAttachmentParameters_t) == 32, "translated registration size");
_Static_assert(offsetof(OSDmaTranslatedAttachmentParameters_t, Device) == 4, "translated device offset");
_Static_assert(offsetof(OSDmaTranslatedAttachmentParameters_t, Domain) == 8, "translated domain offset");
_Static_assert(offsetof(OSDmaTranslatedAttachmentParameters_t, ResetGroup) == 16, "translated reset offset");
_Static_assert(offsetof(OSDmaTranslatedAttachmentParameters_t, AddressLimit) == 24, "translated limit offset");
_Static_assert(sizeof(OSDmaAttachmentEvent_t) == 32, "event size");
_Static_assert(offsetof(OSDmaAttachmentEvent_t, Reasons) == 24, "reason offset");
_Static_assert(offsetof(OSDmaAttachmentEvent_t, Reserved) == 28, "reserved offset");

_Static_assert(sizeof(OSDmaBindParameters_t) == 24, "binding request size");
_Static_assert(offsetof(OSDmaBindParameters_t, Principal) == 8, "principal offset");
_Static_assert(offsetof(OSDmaBindParameters_t, RequestId) == 16, "request offset");
_Static_assert(sizeof(OSDmaBindingResult_t) == 16, "binding result size");
_Static_assert(offsetof(OSDmaBindingResult_t, Reserved) == 4, "binding reserved offset");
_Static_assert(offsetof(OSDmaBindingResult_t, Generation) == 8, "generation offset");

_Static_assert(sizeof(OSDmaBoundOpenParameters_t) == 16, "bound open size");
_Static_assert(offsetof(OSDmaBoundOpenParameters_t, AddressLimit) == 8, "bound limit offset");
_Static_assert(sizeof(OSDmaStopTicket_t) == 16, "stop ticket size");
_Static_assert(offsetof(OSDmaStopTicket_t, Epoch) == 8, "stop epoch offset");
