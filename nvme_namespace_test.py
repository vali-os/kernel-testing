"""Check the NVMe namespace scan: format checks, skipped namespaces, serial names, write protection, device IDs
and the registration with filed, with ASan/UBSan."""
import argparse

import nvme_runner

# Each mutation puts a plausible mistake into namespace.c and must make the
# test fail: (file, define that names the source, reason, text, replacement).
MUTATIONS = (
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace of size 0 accepted',
     '    if (data->Size == 0) {', '    if (false) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the high bits of the FLBAS index ignored',
     '    uint32_t               index = NVME_FLBAS_INDEX(data->FormattedSize);',
     '    uint32_t               index = data->FormattedSize & 0xFU;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'an FLBAS index above NLBAF accepted',
     '    if (index > data->FormatCount || index', '    if (index'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a format with metadata accepted',
     '    if (format->MetadataSize != 0) {', '    if (false) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'end-to-end protection accepted',
     '    if (data->Protection != 0) {', '    if (false) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'sector sizes other than 512 and 4096 accepted',
     '    if (format->DataShift != 9 && format->DataShift != 12) {', '    if (format->DataShift < 9) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the serial name without the namespace ID',
     '"%s-n%u", controller->Identity.Serial, namespaceId);', '"%s", controller->Identity.Serial);'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the device ID taken from the namespace ID',
     '    descriptor->DeviceID = g_nextDeviceId++;', '    descriptor->DeviceID = namespaceId;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a write protected namespace is a writable disk',
     '    if (data->Attributes & NVME_NSATTR_WRITE_PROTECTED) {', '    if (false) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'every namespace is a read-only disk',
     '    unsigned int flags = STORAGE_STATIC;\n', '    unsigned int flags = STORAGE_STATIC | STORAGE_READONLY;\n'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a registered disk is registered again',
     '        if (ns->Registration != NvmeNamespaceNotRegistered) {\n            continue;\n        }\n\n'
     '        // filed asks', '        // filed asks'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a failed rescan loses the old disks',
     '        __RestoreNamespaces(controller, &previous, firstNewDeviceId);\n', '        (void)firstNewDeviceId;\n'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace that became write protected keeps its disk',
     ' && ns->Descriptor.Flags == __DiskFlags(data)) {', ') {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace a request uses is freed when it goes',
     '        if (NvmeRequestUsesNamespace(controller, ns)) {\n            ns->Registration = NvmeNamespaceRemoved;',
     '        if (false) {\n            ns->Registration = NvmeNamespaceRemoved;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a removed namespace is still found by its device ID',
     '    if (ns == NULL || ns->Registration == NvmeNamespaceRemoved) {', '    if (ns == NULL) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a removed namespace is freed while a request uses it',
     '    if (ns->Registration != NvmeNamespaceRemoved || NvmeRequestUsesNamespace(controller, ns)) {',
     '    if (ns->Registration != NvmeNamespaceRemoved) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a removed namespace is matched by a later scan',
     '        if (ns->Registration != NvmeNamespaceRemoved && ns->Id == namespaceId &&',
     '        if (ns->Id == namespaceId &&'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the active list read past its end',
     ' && activeIds[i] != 0; i++) {', '; i++) {'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a scan that fails half way reports success',
     '        oserr = __ScanNamespace(controller, &previous, activeIds[i]);\n        if (oserr != OS_EOK) {\n            break;',
     '        (void)__ScanNamespace(controller, &previous, activeIds[i]);\n        if (oserr != OS_EOK) {\n            break;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a disk whose registration was not sent is marked registered',
     '            continue;\n        }\n        ns->Registration = NvmeNamespaceRegistered;',
     '        }\n        ns->Registration = NvmeNamespaceRegistered;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'disks that are not registered are unregistered',
     '    if (ns->Registration != NvmeNamespaceRegistered) {\n        return;\n    }\n', ''),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'freeing the disks leaves them registered with filed',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n    while', '    while'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace that vanished is unregistered as a stopping driver',
     '            __UnregisterDisk(controller, ns, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
     '            __UnregisterDisk(controller, ns, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the removal sends another reason than it is given',
     '        __UnregisterDisk(controller, element->value, reason);',
     '        __UnregisterDisk(controller, element->value, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'the free unregisters a disk of a stopped controller as reachable',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n    while',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);\n    while'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
nvme_runner.run('vali-nvme-namespace-', 'testing/nvme_namespace_test.c', MUTATIONS, args.mutation_check,
                extra_sources=('librt/libds/list.c',), protocols=True)
