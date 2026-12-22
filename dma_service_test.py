# Copyright 2026, Philip Meulengracht
#
# This program is free software : you can redistribute it and / or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation ? , either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program. If not, see <http://www.gnu.org/licenses/>.
#
#
# Exercise deviced registration, binding and recovery against the native kernel.

"""Exercise deviced DMA lifecycle against the real kernel manager and binding code."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from handle_lifetime_test import SHIMS

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-dma-service-") as directory:
        output = Path(directory)
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/device.gr"), "--out", directory,
                        "--lang-c", "--server"], check=True)
        # requests.c holds deviced's table of the driver events.
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts/driver.gr"), "--out", directory,
                        "--lang-c", "--client"], check=True)
        # requests.c also holds deviced's table of the processd events.
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/process.gr"), "--out", directory,
                        "--lang-c", "--client"], check=True)
        shims = dict(SHIMS)
        # ERROR must use its arguments, since some kernel error paths compute
        # values only for the log line. The lines are not printed.
        shims["debug.h"] = "#pragma once\n" + shims["debug.h"] + """
__attribute__((format(printf, 1, 2))) static inline void TestIgnoreError(const char* format, ...)
{ (void)format; }
#undef ERROR
#define ERROR(...) TestIgnoreError(__VA_ARGS__)
#ifdef DMA_ATTACHMENT_LOG_TEST
void TestDmaError(const char*, ...) __attribute__((format(printf, 1, 2)));
#undef ERROR
#define ERROR(...) TestDmaError(__VA_ARGS__)
#endif
#ifdef DMA_ATTACHMENT_WARNING_TEST
void TestDmaWarning(const char*, ...) __attribute__((format(printf, 1, 2)));
#undef WARNING
#define WARNING(...) TestDmaWarning(__VA_ARGS__)
#endif
"""
        shims["memoryspace.h"] += """
#define MEMORY_SPACE_APPLICATION 2
#define MEMORY_SPACE_INHERIT 1
typedef struct MemorySpace {
    uuid_t GroupGlobalHandleID;
    unsigned int Flags;
} MemorySpace_t;
oserr_t MSContextAcquireSecurity(uint64_t, MSContextSecurity_t**);
"""
        shims["ioset.h"] = (ROOT / "librt/libc/include/ioset.h").read_text()
        shims["mutex.h"] = """#pragma once
#include <assert.h>
typedef struct { int held; } Mutex_t;
#define MUTEX_FLAG_PLAIN 0
#define OS_MUTEX_INIT(flags) {0}
static inline void MutexConstruct(Mutex_t* m, unsigned int flags) { (void)flags; m->held=0; }
static inline void MutexDestruct(Mutex_t* m) { assert(!m->held); }
static inline void MutexLock(Mutex_t* m) { assert(!m->held); m->held=1; }
static inline void MutexUnlock(Mutex_t* m) { assert(m->held); m->held=0; }
"""
        shims["ddk/ddkdefs.h"] = '#pragma once\n#include <os/osdefs.h>\n#define DDKDECL(ty, decl) ty decl\n'
        shims["internal/_tls.h"] = "#pragma once\n#include <os/types/async.h>\nstruct ServiceTestTls { OSAsyncContext_t* async_context; };\nstatic struct ServiceTestTls g_serviceTls;\nstatic inline struct ServiceTestTls* __tls_current(void) { return &g_serviceTls; }\n"
        shims["internal/_syscalls.h"] = "#pragma once\n#include <os/osdefs.h>\noserr_t Syscall_HandleDestroy(uuid_t);\n"
        # Non-DMA registration codecs are outside this combined service/kernel fixture.
        shims["ddk/convert.h"] = "#pragma once\n#include <ddk/devices/device.h>\nstruct sys_device;\nDevice_t* from_sys_device(const struct sys_device*);\n"
        shims["ddk/utils.h"] = "#pragma once\n#include <debug.h>\n"
        for name, source in shims.items():
            path = output / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
                 "-DVALI", "-DMOLLENOS", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=",
                 "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror",
                 # Route WARNING and ERROR to counters in the test, so it can
                 # check that deviced logs a failure exactly once.
                 "-DDMA_ATTACHMENT_WARNING_TEST", "-DDMA_ATTACHMENT_LOG_TEST",
                 "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-unused-function",
                 "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in (
            "testing/include", "kernel", "kernel/include", "librt/libos/include",
            "librt/libds/include", "librt/libddk/include", "services/deviced", "services/deviced/include", "librt/libgracht/include",
            "librt/libfdt/include")]
        flags += ["-idirafter", str(ROOT / "librt/libc/include")]
        # The kernel manager, binding and recovery code reach the address-space,
        # domain and IOMMU unit checks, so those sources are linked as well.
        sources = [str(ROOT / path) for path in (
            "testing/dma_service_test.c", "kernel/memory/dma/domain.c", "kernel/memory/dma/connection.c",
            "kernel/memory/dma/address.c", "kernel/memory/dma/iommu/unit.c",
            "kernel/memory/dma/translated.c", "kernel/memory/dma/iova.c",
            "librt/libds/hashtable.c",
            "librt/libds/queue.c", "librt/libds/list.c", "librt/libds/rbtree.c")]
        binary = output / "native"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        subprocess.run(flags + sources + ["-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=environment, timeout=20)
        if args.mutation_check:
            mutations = [
                # The driver check itself lives in devices.c. platform-test.sh
                # truncates its principal.
                ("skip live-binding admission", "dma.c", "DMA_SERVICE_SOURCE",
                 "        return status;\n    }\n\n    entry = __FindDmaDevice(device);\n    if (g_dmDmaState.ManagerState",
                 "        return status;\n    }\n    return OS_EOK;\n\n    entry = __FindDmaDevice(device);\n"
                 "    if (g_dmDmaState.ManagerState"),
                ("skip the driver check of a binding check", "dma.c", "DMA_SERVICE_SOURCE",
                 "    status = DmDeviceCheckDriver(device, principal);\n    if (status != OS_EOK) {\n        return status;",
                 "    status = OS_EOK;\n    if (status != OS_EOK) {\n        return status;"),
                # The DMA step of the cleanup after a driver's exit.
                ("forget the binding while the lease is held", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry->Binding.Lease != NULL) {\n        status = entry->Host != NULL",
                 "    if (false) {\n        status = entry->Host != NULL"),
                ("keep the binding of an ended driver after a late release", "dma-recovery.c",
                 "DMA_SERVICE_RECOVERY_SOURCE",
                 "        if (entry->Binding.Principal != 0 && __BindingDriverGone(entry)) {",
                 "        if (false) {"),
                ("forget the binding of a driver that is still bound", "dma-recovery.c",
                 "DMA_SERVICE_RECOVERY_SOURCE",
                 "    gone = device == NULL || device->DriverPrincipal != entry->Binding.Principal;",
                 "    gone = device == NULL || device->DriverPrincipal != 0;"),
                ("wait for a host that cannot stop", "dma.c", "DMA_SERVICE_SOURCE",
                 "            OS_ENOTSUPPORTED : OS_EBUSY;", "            OS_EBUSY : OS_EBUSY;"),
                ("forget the binding of another driver", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry->Binding.Principal == principal) {", "    if (true) {"),
                ("forget without reading the events", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry != NULL && entry->Binding.Lease != NULL) {\n        status = DmDmaDrainEventsLocked();",
                 "    if (false) {\n        status = DmDmaDrainEventsLocked();"),
                ("keep the request ID of an ended driver", "dma.c", "DMA_SERVICE_SOURCE",
                 "        entry->Binding.RequestId = 0;\n        entry->Binding.Result = (OSDmaBindingResult_t) { 0 };",
                 "        entry->Binding.Result = (OSDmaBindingResult_t) { 0 };"),
                ("forget retired request", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "entry->Binding.Idle = false;", "entry->Binding.Idle = false; entry->Binding.RequestId = 0;"),
                ("release idle before stop", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "entry->Host->State != DmDmaHostReady && entry->Host->State != DmDmaHostStopped", "false"),
                # One recovery group per PCI function (__TestFunctionGroups
                # and __TestRp1Group).
                ("release idle while the stop is pending", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "entry->Host->State != DmDmaHostReady && entry->Host->State != DmDmaHostStopped",
                 "entry->Host->State != DmDmaHostReady && entry->Host->State != DmDmaHostStopped &&\n"
                 "             entry->Host->State != DmDmaHostStopPending && entry->Host->State != DmDmaHostStopPrepared"),
                ("bind a stopped host", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (host->State != DmDmaHostReady) {\n        return false;",
                 "    if (host->State != DmDmaHostReady && host->State != DmDmaHostStopped) {\n        return false;"),
                ("skip removal admission", "dma.c", "DMA_SERVICE_SOURCE",
                 "registered == NULL || registered->State != DmDeviceRemoving", "registered == NULL"),
                ("split host grouping", "dma.c", "DMA_SERVICE_SOURCE",
                 "parameters.RequesterGroup = description->HostId;\n    parameters.ResetGroup = description->HostId;",
                 "parameters.RequesterGroup = entry->Device;\n    parameters.ResetGroup = entry->Device;"),
                ("drop trusted route limit", "dma.c", "DMA_SERVICE_SOURCE",
                 "parameters.AddressLimit = description->AddressLimit;\n    parameters.CachePolicy",
                 "parameters.AddressLimit = UINT64_MAX;\n    parameters.CachePolicy"),
                ("skip repeated-event sleep", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "if (eventsRead) {", "if (eventsRead && false) {"),
                ("accept stale idle", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "events[i].Generation == entry->Binding.Result.Generation", "true"),
                ("confirm before physical stop", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "if (host->State == DmDmaHostStopPrepared) {", "if (false) {"),
                ("repeat successful physical stop", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "if (host->State == DmDmaHostStopPrepared) {", "if (true) {"),
                ("restart stop on duplicate event", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "if (entry->Host->State == DmDmaHostReady) {", "if (true) {"),
                ("retry unsupported physical stop", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "host->State = DmDmaHostStopUnsupported;", "host->State = DmDmaHostStopPrepared;"),
                ("reopen stopped host", "dma-recovery.c", "DMA_SERVICE_RECOVERY_SOURCE",
                 "host->State = DmDmaHostStopped;", "host->State = DmDmaHostReady;"),
                ("flag a direct route", "dma.c", "DMA_SERVICE_SOURCE",
                 "        return DMA_CONTEXT_TRANSLATED;\n    }\n    return 0;",
                 "        return DMA_CONTEXT_TRANSLATED;\n    }\n    return 0x2;"),
                ("leave a translated route unflagged", "dma.c", "DMA_SERVICE_SOURCE",
                 "        return DMA_CONTEXT_TRANSLATED;", "        return 0;"),
                # Translated routes (B6 in docs/iommu-patch-4b.md).
                ("register a translated route as direct", "dma.c", "DMA_SERVICE_SOURCE",
                 "if (entry->Description.RouteKind == DmDmaRouteKindTranslated) {\n        return __RegisterTranslatedRoute",
                 "if (false) {\n        return __RegisterTranslatedRoute"),
                ("create a domain on every retry", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry->Domain->State == DmDmaDomainNotCreated) {\n        status = __CreateDmaDomain(entry);",
                 "    if (true) {\n        status = __CreateDmaDomain(entry);"),
                ("forget the domain ID", "dma.c", "DMA_SERVICE_SOURCE",
                 "    entry->Domain->Id = domain;", "    (void)domain;"),
                ("domain without requester kind", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Requesters[0].Kind = description->RequesterKind == DmDmaRequesterDeviceTree ?\n"
                 "                                    DMA_REQUESTER_DEVICE_TREE : DMA_REQUESTER_PCI;\n", ""),
                ("domain requester segment", "dma.c", "DMA_SERVICE_SOURCE",
                 "parameters.Requesters[0].Segment = description->Segment;",
                 "parameters.Requesters[0].Segment = 0;"),
                ("domain requester ID", "dma.c", "DMA_SERVICE_SOURCE",
                 "parameters.Requesters[0].Id = description->RequesterId;",
                 "parameters.Requesters[0].Id = entry->Device;"),
                ("domain host", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Host = description->HostId;\n    parameters.RequesterCount = 1;",
                 "    parameters.Host = entry->Device;\n    parameters.RequesterCount = 1;"),
                ("domain address limit", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.AddressLimit = description->AddressLimit;\n    parameters.Requesters[0].Kind",
                 "    parameters.AddressLimit = UINT64_MAX;\n    parameters.Requesters[0].Kind"),
                ("domain without device", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Devices[0] = entry->Device;\n", ""),
                ("translated reset group", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Domain = entry->Domain->Id;\n    parameters.ResetGroup = description->HostId;",
                 "    parameters.Domain = entry->Domain->Id;\n    parameters.ResetGroup = entry->Device;"),
                ("translated address limit", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.AddressLimit = description->AddressLimit;\n\n    status = DMAAttachmentRegisterTranslated(",
                 "    parameters.AddressLimit = UINT64_MAX;\n\n    status = DMAAttachmentRegisterTranslated("),
                ("return a domain refusal", "dma.c", "DMA_SERVICE_SOURCE",
                 "                __DropTranslatedRoute(entry, status);\n                return OS_EOK;",
                 "                __DropTranslatedRoute(entry, status);\n                return status;"),
                ("unsupported is an error", "dma.c", "DMA_SERVICE_SOURCE",
                 "            case OS_ENOTSUPPORTED:\n            case OS_ENOENT:", "            case OS_ENOENT:"),
                ("no unit is an error", "dma.c", "DMA_SERVICE_SOURCE",
                 "            case OS_ENOENT:\n            case OS_ETIMEOUT:", "            case OS_ETIMEOUT:"),
                ("start timeout is an error", "dma.c", "DMA_SERVICE_SOURCE",
                 "            case OS_ETIMEOUT:\n            case OS_EBUSY:", "            case OS_EBUSY:"),
                ("taken requester is an error", "dma.c", "DMA_SERVICE_SOURCE",
                 "            case OS_EBUSY:\n                entry->Domain->State = DmDmaDomainRefused;",
                 "                entry->Domain->State = DmDmaDomainRefused;"),
                ("drop the route on any error", "dma.c", "DMA_SERVICE_SOURCE",
                 "                        entry->Device, status);\n                return status;",
                 "                        entry->Device, status);\n                __DropTranslatedRoute(entry, status);\n"
                 "                return OS_EOK;"),
                ("keep a refused route ready", "dma.c", "DMA_SERVICE_SOURCE",
                 "    entry->RouteState = DmDmaRouteUnavailable;\n    __LeaveDmaHost(entry);", "    __LeaveDmaHost(entry);"),
                ("keep a refused route in its host", "dma.c", "DMA_SERVICE_SOURCE",
                 "    entry->RouteState = DmDmaRouteUnavailable;\n    __LeaveDmaHost(entry);",
                 "    entry->RouteState = DmDmaRouteUnavailable;"),
                ("silent domain refusal", "dma.c", "DMA_SERVICE_SOURCE",
                 '    WARNING("__DropTranslatedRoute: device %u gets no DMA',
                 '    if (0) WARNING("__DropTranslatedRoute: device %u gets no DMA'),
                ("never free an empty host", "dma.c", "DMA_SERVICE_SOURCE",
                 "if (host == NULL || --host->Devices != 0) {", "if (host == NULL || --host->Devices != 0 || true) {"),
                ("keep the domain on removal", "dma.c", "DMA_SERVICE_SOURCE",
                 "        __DestroyDmaDomain(entry);", "        (void)0;"),
                ("destroy before removing the attachment", "dma.c", "DMA_SERVICE_SOURCE",
                 "        status = DMAAttachmentRemove(g_dmDmaState.Manager, &entry->Id);",
                 "        __LeaveDmaDomain(entry);\n        status = DMAAttachmentRemove(g_dmDmaState.Manager, &entry->Id);"),
                ("destroy only with an attachment", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (domain->State == DmDmaDomainCreated) {",
                 "        if (domain->State == DmDmaDomainCreated && entry->Id.Value != 0) {"),
                ("silent failed destroy", "dma.c", "DMA_SERVICE_SOURCE",
                 '    if (status != OS_EOK) {\n        ERROR("__DestroyDmaDomain: device %u domain',
                 '    if (false) {\n        ERROR("__DestroyDmaDomain: device %u domain'),
                # The domain record of a translated route (docs/iommu-patch-5d.md).
                ("translated route without a domain record", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (description.RouteKind == DmDmaRouteKindTranslated) {\n            // __AddDmaDomain",
                 "        if (false) {\n            // __AddDmaDomain"),
                ("direct route with a domain record", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (description.RouteKind == DmDmaRouteKindTranslated) {\n            // __AddDmaDomain",
                 "        if (true) {\n            // __AddDmaDomain"),
                ("domain record without its member", "dma.c", "DMA_SERVICE_SOURCE",
                 "    domain->Members = 1;\n", ""),
                ("created domain not marked", "dma.c", "DMA_SERVICE_SOURCE",
                 "    entry->Domain->State = DmDmaDomainCreated;\n", ""),
                ("refused domain not marked", "dma.c", "DMA_SERVICE_SOURCE",
                 "                entry->Domain->State = DmDmaDomainRefused;\n", ""),
                ("any error marks the domain refused", "dma.c", "DMA_SERVICE_SOURCE",
                 "                        entry->Device, status);\n                return status;",
                 "                        entry->Device, status);\n"
                 "                entry->Domain->State = DmDmaDomainRefused;\n                return status;"),
                ("drop the record of a refused domain", "dma.c", "DMA_SERVICE_SOURCE",
                 "    entry->RouteState = DmDmaRouteUnavailable;\n    __LeaveDmaHost(entry);",
                 "    entry->RouteState = DmDmaRouteUnavailable;\n    __LeaveDmaHost(entry);\n"
                 "    __LeaveDmaDomain(entry);"),
                ("destroy a refused domain", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (domain->State == DmDmaDomainCreated) {",
                 "        if (domain->State != DmDmaDomainNotCreated) {"),
                ("destroy a domain that was not created", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (domain->State == DmDmaDomainCreated) {",
                 "        if (domain->State != DmDmaDomainRefused) {"),
                ("keep the member count on removal", "dma.c", "DMA_SERVICE_SOURCE",
                 "    domain->Members--;\n", ""),
                ("destroy a domain that still has a member", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (domain->Members == 0) {", "    if (true) {"),
                ("never free the domain record", "dma.c", "DMA_SERVICE_SOURCE",
                 "        free(domain);\n", ""),
                ("destroy a domain without a manager", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry->Domain != NULL && entry->Domain->State == DmDmaDomainCreated &&\n"
                 "        g_dmDmaState.ManagerState != DmDmaManagerReady) {", "    if (false) {"),
                ("ask for a manager without a created domain", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (entry->Domain != NULL && entry->Domain->State == DmDmaDomainCreated &&\n",
                 "    if (entry->Domain != NULL &&\n"),
                ("accept translated ranges", "dma.c", "DMA_SERVICE_SOURCE",
                 "            if (description->RequesterKind != DmDmaRequesterPci) {\n"
                 "                return false;\n            }\n"
                 "            return description->Map.Count == 0 &&\n",
                 "            if (description->RequesterKind != DmDmaRequesterPci) {\n"
                 "                return false;\n            }\n"
                 "            return\n"),
                ("accept a non-coherent translated route", "dma.c", "DMA_SERVICE_SOURCE",
                 "                description->CachePolicy == DmDmaCacheCoherent &&\n                description->RequesterId",
                 "                description->RequesterId"),
                ("accept a wide requester ID", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RequesterId <= DM_DMA_REQUESTER_ID_MAX", "true"),
                ("same kind ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "        left->RouteKind != right->RouteKind ||\n", ""),
                ("same segment ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "left->Segment != right->Segment || left->RequesterId != right->RequesterId ||",
                 "left->RequesterId != right->RequesterId ||"),
                ("same requester ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "left->Segment != right->Segment || left->RequesterId != right->RequesterId ||",
                 "left->Segment != right->Segment ||"),
                # The PCI path of a translated route.
                ("domain without root bus", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Requesters[0].RootBus = description->RootBus;\n", ""),
                ("domain without path length", "dma.c", "DMA_SERVICE_SOURCE",
                 "    parameters.Requesters[0].PathLength = description->PathLength;\n", ""),
                ("domain without path steps", "dma.c", "DMA_SERVICE_SOURCE",
                 "    memcpy(&parameters.Requesters[0].Path[0], &description->Path[0], sizeof(description->Path));\n", ""),
                ("accept any PCI path", "dma.c", "DMA_SERVICE_SOURCE",
                 " &&\n                __PciPathIsValid(description);", ";"),
                # The length checks answer true instead of going away, as the
                # code below them would read outside Path.
                ("accept a PCI route without a path", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (description->PathLength == 0 || description->PathLength > DMA_PCI_PATH_MAX ||",
                 "    if (description->PathLength == 0) {\n        return true;\n    }\n"
                 "    if (description->PathLength > DMA_PCI_PATH_MAX ||"),
                ("accept a path that is too long", "dma.c", "DMA_SERVICE_SOURCE",
                 "    if (description->PathLength == 0 || description->PathLength > DMA_PCI_PATH_MAX ||",
                 "    if (description->PathLength > DMA_PCI_PATH_MAX) {\n        return true;\n    }\n"
                 "    if (description->PathLength == 0 ||"),
                ("refuse the longest path", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->PathLength > DMA_PCI_PATH_MAX", "description->PathLength >= DMA_PCI_PATH_MAX"),
                ("accept unused path steps", "dma.c", "DMA_SERVICE_SOURCE",
                 "        !__PathIsZeroFrom(description, description->PathLength) ||\n", ""),
                ("miss the last unused path step", "dma.c", "DMA_SERVICE_SOURCE",
                 "for (uint32_t i = first; i < DMA_PCI_PATH_MAX; i++) {",
                 "for (uint32_t i = first; i < DMA_PCI_PATH_MAX - 1; i++) {"),
                ("accept a path to another function", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->Path[description->PathLength - 1] != function",
                 "(description->Path[description->PathLength - 1] != function && false)"),
                ("accept a single step from another bus", "dma.c", "DMA_SERVICE_SOURCE",
                 "        return description->RootBus == bus;", "        return true;"),
                ("accept a bridge path from the bus of the function", "dma.c", "DMA_SERVICE_SOURCE",
                 "    return description->RootBus != bus;", "    return true;"),
                ("ignore the root bus of an empty path", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RootBus == 0 && description->PathLength == 0 &&", "description->PathLength == 0 &&"),
                ("ignore the length of an empty path", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RootBus == 0 && description->PathLength == 0 &&", "description->RootBus == 0 &&"),
                ("ignore the steps of an empty path", "dma.c", "DMA_SERVICE_SOURCE",
                 "        __PathIsZeroFrom(description, 0);", "        true;"),
                ("accept a direct route with a path", "dma.c", "DMA_SERVICE_SOURCE",
                 "                description->RootWindowCount == 0 &&\n                __PciPathIsEmpty(description) &&\n",
                 "                description->RootWindowCount == 0 &&\n"),
                ("accept DT route with a path", "dma.c", "DMA_SERVICE_SOURCE",
                 "                    __PciPathIsEmpty(description) &&\n", ""),
                ("same root bus ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "        left->RootBus != right->RootBus || ", "        "),
                ("same path length ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "left->PathLength != right->PathLength ||", "false ||"),
                ("same path steps ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "memcmp(&left->Path[0], &right->Path[0], left->PathLength) != 0", "false"),
                ("unused path steps compared", "dma.c", "DMA_SERVICE_SOURCE",
                 "memcmp(&left->Path[0], &right->Path[0], left->PathLength) != 0",
                 "memcmp(&left->Path[0], &right->Path[0], DMA_PCI_PATH_MAX) != 0"),
                ("leave the binding flags unset", "dma.c", "DMA_SERVICE_SOURCE",
                 "*flagsOut = __DmaBindingFlags(entry);", "(void)__DmaBindingFlags(entry);"),
                # The memory windows of the PCI roots in a domain request.
                ("domain without windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "    status = DmDmaGatherDomainWindows(description, 1, &parameters);", "    status = OS_EOK;"),
                ("gather repeated windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "                if (__SameWindow(&parameters->Windows[k], window)) {", "                if (false) {"),
                ("gather windows that differ in the CPU address only once", "dma.c", "DMA_SERVICE_SOURCE",
                 "left->BusBase == right->BusBase && left->PhysicalBase == right->PhysicalBase &&",
                 "left->BusBase == right->BusBase &&"),
                ("accept too many windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "                status = OS_ENOTSUPPORTED;\n                break;",
                 "                status = OS_EOK;\n                break;"),
                ("pass a refused list in parts", "dma.c", "DMA_SERVICE_SOURCE",
                 "        memset(&parameters->Windows[0], 0, count * sizeof(struct PciAddressWindow));\n", ""),
                ("gather from a direct route", "dma.c", "DMA_SERVICE_SOURCE",
                 "if (route->RouteKind != DmDmaRouteKindTranslated || ", "if ("),
                ("gather into a request with windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "parameters == NULL || parameters->WindowCount != 0) {", "parameters == NULL) {"),
                ("accept a direct route with windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "return description->Map.Count != 0 && description->Map.Count <= DMA_MAX_RANGES &&\n"
                 "                description->RootWindowCount == 0 &&\n",
                 "return description->Map.Count != 0 && description->Map.Count <= DMA_MAX_RANGES &&\n"),
                ("accept a translated route with too many windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "                description->RootWindowCount <= DM_DMA_MAX_ROOT_WINDOWS &&\n", ""),
                ("same window count ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "        left->RootWindowCount != right->RootWindowCount || ", "        "),
                ("create DT domain as PCI", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RequesterKind == DmDmaRequesterDeviceTree ?\n"
                 "                                    DMA_REQUESTER_DEVICE_TREE : DMA_REQUESTER_PCI;",
                 "DMA_REQUESTER_PCI;"),
                ("accept DT route with windows", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RootWindowCount == 0 &&\n                    description->Segment == 0",
                 "description->Segment == 0"),
                ("accept DT route with segment", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->Segment == 0 &&\n                    description->RequesterId != 0",
                 "description->RequesterId != 0"),
                ("accept DT route with phandle 0", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RequesterId != 0 &&\n                    description->RequesterId != UINT32_MAX",
                 "description->RequesterId != UINT32_MAX"),
                ("accept DT route with invalid phandle", "dma.c", "DMA_SERVICE_SOURCE",
                 "description->RequesterId != UINT32_MAX &&", "true &&"),
                ("requester kind ignored in SameDmaDescription", "dma.c", "DMA_SERVICE_SOURCE",
                 "        left->RequesterKind != right->RequesterKind ||\n", ""),
                # A device without a DMA route warned once per ACPI device.
                ("no route warns", "dma-device.c", "DMA_SERVICE_DEVICE_SOURCE",
                 "    if (status == OS_ENOTSUPPORTED) {\n        TRACE(", "    if (false) {\n        TRACE("),
                # Every other DescribeDma failure must still warn.
                ("every failure silent", "dma-device.c", "DMA_SERVICE_DEVICE_SOURCE",
                 "    if (status == OS_ENOTSUPPORTED) {\n        TRACE(", "    if (status != OS_EOK) {\n        TRACE("),
                ("same window entries ignored", "dma.c", "DMA_SERVICE_SOURCE",
                 "        if (!__SameWindow(&left->RootWindows[i], &right->RootWindows[i])) {", "        if (false) {"),
            ]
            for name, filename, define, before, after in mutations:
                source = (ROOT / "services/deviced/core" / filename).read_text()
                if source.count(before) != 1:
                    raise RuntimeError(f"mutation anchor changed: {name}")
                mutant = output / "dma-mutant.c"
                mutant.write_text(source.replace(before, after))
                mutation_flags = ["-I" + str(ROOT / "services/deviced/core"), f'-D{define}="{mutant}"']
                subprocess.run(flags + mutation_flags + sources + ["-o", str(binary)], check=True)
                result = subprocess.run([str(binary)], env=environment, capture_output=True, text=True, timeout=20)
                if result.returncode == 0 or "Assertion" not in result.stderr:
                    raise RuntimeError(f"mutation was not rejected by an assertion: {name}\n{result.stderr}")
                print(f"DMA service mutation rejected: {name}")



if __name__ == "__main__":
    main()
