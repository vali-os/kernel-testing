"""Mutation check of imported buffers (import_buffer in graphics.gr) and of the
board test program that uses them (displaytest gpu-present).

The graphics core (modules/graphics/common) attaches a grant token of
another process as a buffer of a session (GraphicsBufferImport in buffer.c),
and the SHM storage library (modules/graphics/shm) attaches and maps the
token (__Import in storage.c). The host tests graphics-import,
graphics-client-views, graphics-protocol-client-views and
graphics-v3d-hardware-storage check the rules. Mesa's V3D device layer
imports a token through import_buffer (v3d_vali_buffer_import_token), which
graphics-v3d-vali-import and graphics-v3d-vali-handles check. This script shows that the
tests see each fault below: it builds the harness once without a change, and
once for each fault with the fault put into a copy of the sources, and runs
the tests.

The faults of the core:
- length-unchecked: a token longer than MaxBufferBytes reaches the kernel.
- type-unchecked: a token that is not an SHM token reaches the kernel.
- not-charged: imported bytes do not count against MaxSessionBytes.
- retry-attaches-again: a repeated import attaches the token again and makes
  a second buffer instead of answering with the first.
- retry-ignores-secret: a repeat with the same export ID and another secret
  counts as the same token.
- retry-accepts-created: an import with the ID of a created buffer and a
  zero token returns the created buffer.
- create-accepts-import: a create_buffer with the ID of an imported buffer of
  the same size returns the imported buffer.
- secret-not-kept: the service keeps the export ID but not the secret.
- token-kept-after-destroy: the kept token stays in memory after the storage
  of the buffer was destroyed.
- client-view-of-import: export_buffer_view hands out a token for an
  imported buffer.
- bit-not-reported: GraphicsServiceFeatures never reports bit 5.

The faults of the SHM storage library:
- no-page-check: a token whose offset or length is not whole pages is
  attached.
- no-scope-check: a token without write access is attached before the map
  refuses it.
- leak-after-failed-map: the attachment stays when the map fails.
- read-only-map: the storage is mapped for reading only, so the service's
  own writes and the jobs of the test backend fault.
- map-at-token-offset: the storage is mapped from the token's offset into
  the token, as if attachment offsets counted from the start of the
  exporter's storage.

Two more faults of the core: import-while-stopping (a stopping service
still imports) and import-while-closing (a closing session still imports).

The faults of the GPU part of the gpu-present mode of the display board test
(testing/target/displaytest/gpu_present.c) and of the V3D board test code
it uses (testing/target/v3dtest), which graphics-displaytest-gpu and
graphics-v3d-clear-list check:
- gpu-no-feature-check: the program imports without looking at feature
  bit 5.
- gpu-no-wait: the program compares the pixels without waiting for the jobs.
- gpu-wait-too-early: wait_jobs asks for the request before the newest one.
- gpu-stride-ignored: the lists store each tile with the rows of the clear
  target, not those of the image.
- gpu-image-not-named: the jobs name only the list buffer, not the image.
- gpu-outside-unchecked: the comparison skips the pixels outside the square.
- gpu-import-not-held: the imported buffer is not held, so the program never
  releases it.
- gpu-submit-waits: the jobs of the gpu-render-wait mode are sent with a
  wait of the program, so the display module has nothing to wait for.
- gpu-ended-not-checked: the gpu-render-wait mode does not ask whether the
  jobs ended when the image was shown.
- stride-shorter-than-tile: V3dClearBuildListsWithStride takes a row shorter
  than the tile.

The faults of the import in Mesa's V3D device layer
(librt/mesa/src/broadcom/vali, rules 12 to 18 of v3d_vali_buffer.c), which
graphics-v3d-vali-import checks:
- vali-bit-unchecked: the layer imports without looking at feature bit 5.
- vali-single-use-sent: a token that can be attached only once is sent.
- vali-fields-unchecked: the result of the wire conversion of the token is
  ignored, so a token with invalid fields is sent.
- vali-own-sequence: the import takes its creation ID from the mapping
  sequence instead of the create_buffer sequence.
- vali-size-unchecked: an import size other than the token length is taken.
- vali-no-gpu-mapping: the imported buffer gets a handle without a GPU
  mapping.
- vali-not-given-back: a failed import keeps what the service gave.
- vali-view-exported: MMAP_BO of an imported buffer asks the service for a
  client view instead of mapping the imported token.
- vali-offset-wrong: GET_BO_OFFSET answers with the handle, not the GPU
  address.
- vali-render-point-device: the render point is the newest request ID of
  the device, not that of the buffer.
- vali-render-point-not-after-eio: a submission that failed in the
  transport leaves the render point of its buffers as it was.
- vali-device-id-generation: the device ID is the device generation of
  get_device, not its DeviceId.
- vali-import-null-unchecked: the import does not check its handle and size
  arguments for NULL.
The two faults below are seen by graphics-v3d-vali-handles:
- vali-offset-unknown-errno: GET_BO_OFFSET answers EINVAL instead of ENOENT
  for an unknown handle.
- vali-render-point-unknown-errno: the render point answers ENOENT instead of
  EINVAL for an unknown handle.

The faults of the driver search that Mesa's V3D device layer and display
client share (librt/mesa/src/vali/vali_driver_search.c), which
graphics-v3d-vali-discovery checks for the graphics and the display
protocol:
- search-takes-any-protocol: the first protocol_device event is taken,
  whatever its protocol.
- search-asks-low-byte: the question names only the low 8 bits of the
  protocol.

The faults of the session-end mode of the display board test
(testing/target/displaytest/session_end.c), which
graphics-displaytest-session-end checks:
- session-end-busy-fails: an open that finds the child's session ends the
  case at once.
- session-end-no-pause: the program tries open again without a pause.
- session-end-no-limit: the program tries open for ever.
- session-end-exit-crash-unchecked: a crash of the child of the exit case
  passes.
- session-end-crash-unchecked: a child of the crash case that exited passes.
- session-end-wait-deadline: the wait for child_exited has a deadline that
  has passed.
- session-end-no-close: the program keeps its session between the cases.
- session-end-child-closes: the child closes its session before its end.
- session-end-child-failure-crashes: a child that cannot open ends with
  abort().
- session-end-cases-swapped: the child of the exit case ends with abort().
- session-end-name-prefix: a case name on the command line that only begins
  with a known name is taken.

The copies go to --work, and the harness options GRAPHICS_COMMON_DIR,
GRAPHICS_SHM_DIR, DISPLAY_TEST_DIR, V3D_TEST_DIR, V3D_VALI_DIR and VALI_DIR
point at them. The tree is only read. Each build directory
is new, so run it in a memory limited scope:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/graphics/import_mutations.py --work build/<new directory>

The check passes when the tests pass without a change, and each fault makes
every test named for it fail. It writes results.json in --work.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

HARNESS = Path(__file__).resolve().parent
ROOT = HARNESS.parents[1]

# The tests the check builds and runs.
TESTS = {
    'graphics-import': 'graphics-import-test',
    'graphics-client-views': 'graphics-client-view-test',
    'graphics-protocol-client-views': 'graphics-protocol-client-views-test',
    'graphics-v3d-hardware-storage': 'graphics-v3d-hardware-storage-test',
    'graphics-displaytest-gpu': 'graphics-displaytest-gpu-test',
    'graphics-displaytest-session-end': 'graphics-displaytest-session-end-test',
    'graphics-v3d-clear-list': 'graphics-v3d-clear-list-test',
    'graphics-v3d-vali-import': 'graphics-v3d-vali-import-test',
    'graphics-v3d-vali-handles': 'graphics-v3d-vali-handles-test',
    'graphics-v3d-vali-discovery': 'graphics-v3d-vali-discovery-test',
}

COMMON = {'option': 'GRAPHICS_COMMON_DIR', 'directory': 'modules/graphics/common'}
SHM = {'option': 'GRAPHICS_SHM_DIR', 'directory': 'modules/graphics/shm'}
DISPLAY_TEST = {'option': 'DISPLAY_TEST_DIR', 'directory': 'testing/target/displaytest'}
V3D_TEST = {'option': 'V3D_TEST_DIR', 'directory': 'testing/target/v3dtest'}
V3D_VALI = {'option': 'V3D_VALI_DIR', 'directory': 'librt/mesa/src/broadcom/vali'}
VALI = {'option': 'VALI_DIR', 'directory': 'librt/mesa/src/vali'}

# Each fault: the harness option whose sources it changes, the source
# directory, the file, the text to replace (found exactly once), the new
# text, and the tests that must fail.
MUTATIONS = {
    'length-unchecked': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('if (token->Options.ResourceType != GrantTokenResourceTypeSHM || !length || '
                'length > limits->MaxBufferBytes) {'),
        'new': 'if (token->Options.ResourceType != GrantTokenResourceTypeSHM || !length) {',
        'fails': ['graphics-import'],
    }),
    'type-unchecked': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('if (token->Options.ResourceType != GrantTokenResourceTypeSHM || !length || '
                'length > limits->MaxBufferBytes) {'),
        'new': 'if (!length || length > limits->MaxBufferBytes) {',
        'fails': ['graphics-import'],
    }),
    'not-charged': dict(COMMON, **{
        'file': 'buffer.c',
        'old': 'if (freeIndex == limits->MaxBuffers || length > limits->MaxSessionBytes - session->Resources.Bytes) {',
        'new': 'if (freeIndex == limits->MaxBuffers) {',
        'fails': ['graphics-import'],
    }),
    'retry-attaches-again': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    if (creationId <= session->Resources.LastBufferCreationId) {\n'
                '        return __ReplayImport('),
        'new': '    if (false) {\n        return __ReplayImport(',
        'fails': ['graphics-import'],
    }),
    'retry-ignores-secret': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    return import->ExportGlobalHandleID == token->ExportGlobalHandleID &&\n'
                '        memcmp(import->Secret, token->Secret, sizeof(import->Secret)) == 0;'),
        'new': '    return import->ExportGlobalHandleID == token->ExportGlobalHandleID;',
        'fails': ['graphics-import'],
    }),
    'retry-accepts-created': dict(COMMON, **{
        'file': 'buffer.c',
        'old': 'if (buffer->Origin != GraphicsBufferImported || !__SameImportToken(&buffer->Import, token)) {',
        'new': 'if (!__SameImportToken(&buffer->Import, token)) {',
        'fails': ['graphics-import'],
    }),
    'create-accepts-import': dict(COMMON, **{
        'file': 'buffer.c',
        'old': 'if (buffer->Origin != GraphicsBufferCreated || buffer->Size != size) {',
        'new': 'if (buffer->Size != size) {',
        'fails': ['graphics-import'],
    }),
    'secret-not-kept': dict(COMMON, **{
        'file': 'buffer.c',
        'old': '    memcpy(buffer->Import.Secret, token->Secret, sizeof(buffer->Import.Secret));\n',
        'new': '',
        'fails': ['graphics-import'],
    }),
    'token-kept-after-destroy': dict(COMMON, **{
        'file': 'collection.c',
        'old': '    memset(&buffer->Import, 0, sizeof(buffer->Import));\n',
        'new': '',
        'fails': ['graphics-import'],
    }),
    'client-view-of-import': dict(COMMON, **{
        'file': 'client_view.c',
        'old': 'if (buffer->Origin == GraphicsBufferImported) {',
        'new': 'if (false) {',
        'fails': ['graphics-import', 'graphics-protocol-client-views'],
    }),
    'bit-not-reported': dict(COMMON, **{
        'file': 'service.c',
        'old': '        features |= GRAPHICS_FEATURE_IMPORT;',
        'new': '        (void)0;',
        'fails': ['graphics-import', 'graphics-client-views', 'graphics-protocol-client-views',
                  'graphics-v3d-hardware-storage'],
    }),
    'no-page-check': dict(SHM, **{
        'file': 'storage.c',
        'old': ('if ((token->Options.Data.SHM.Offset % pageSize) != 0 || '
                '(token->Options.Data.SHM.Length % pageSize) != 0) {'),
        'new': 'if (pageSize == 0) {',
        'fails': ['graphics-import'],
    }),
    'no-scope-check': dict(SHM, **{
        'file': 'storage.c',
        'old': 'if (((unsigned int)token->Options.Scope & scope) != scope) {',
        'new': 'if (scope == 0) {',
        'fails': ['graphics-import'],
    }),
    'leak-after-failed-map': dict(SHM, **{
        'file': 'storage.c',
        'old': '        undo = SHMRelease(&buffer->Handle);',
        'new': '        undo = OS_EOK;',
        'fails': ['graphics-import'],
    }),
    'read-only-map': dict(SHM, **{
        'file': 'storage.c',
        'old': 'status = SHMMap(&buffer->Handle, 0, buffer->Capacity, SHM_ACCESS_READ | SHM_ACCESS_WRITE);',
        'new': 'status = SHMMap(&buffer->Handle, 0, buffer->Capacity, SHM_ACCESS_READ);',
        'fails': ['graphics-import'],
    }),
    'import-while-stopping': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    if (service->Backend.Storage == NULL || service->Backend.Storage->Import == NULL) {\n'
                '        return OS_ENOTSUPPORTED;\n    }\n'
                '    if (session->State != GraphicsSlotActive || service->Stopping) {'),
        'new': ('    if (service->Backend.Storage == NULL || service->Backend.Storage->Import == NULL) {\n'
                '        return OS_ENOTSUPPORTED;\n    }\n'
                '    if (session->State != GraphicsSlotActive) {'),
        'fails': ['graphics-import'],
    }),
    'import-while-closing': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    if (service->Backend.Storage == NULL || service->Backend.Storage->Import == NULL) {\n'
                '        return OS_ENOTSUPPORTED;\n    }\n'
                '    if (session->State != GraphicsSlotActive || service->Stopping) {'),
        'new': ('    if (service->Backend.Storage == NULL || service->Backend.Storage->Import == NULL) {\n'
                '        return OS_ENOTSUPPORTED;\n    }\n'
                '    if (service->Stopping) {'),
        'fails': ['graphics-import'],
    }),
    'map-at-token-offset': dict(SHM, **{
        'file': 'storage.c',
        'old': 'status = SHMMap(&buffer->Handle, 0, buffer->Capacity, SHM_ACCESS_READ | SHM_ACCESS_WRITE);',
        'new': ('status = SHMMap(&buffer->Handle, token->Options.Data.SHM.Offset, buffer->Capacity, '
                'SHM_ACCESS_READ | SHM_ACCESS_WRITE);'),
        'fails': ['graphics-import'],
    }),
    'gpu-no-feature-check': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': 'if ((gpu->Run.Device.Features & DISPLAY_GPU_FEATURE_IMPORT) == 0) {',
        'new': 'if (false) {',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-no-wait': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '    if (V3dTestWaitJobs(&gpu->Run) != OS_EOK) {',
        'new': '    if (false) {',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-wait-too-early': dict(V3D_TEST, **{
        'file': 'test_run.c',
        'old': '    uint64_t newest = run->NextRequestId - 1U;',
        'new': '    uint64_t newest = run->NextRequestId - 2U;',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-stride-ignored': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '            work->Image->Stride,\n',
        'new': '            V3D_CLEAR_ROW_BYTES,\n',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-image-not-named': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '        commands.Accesses_count = 2;',
        'new': '        commands.Accesses_count = 1;',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-outside-unchecked': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '            if (pixel == expected) {',
        'new': '            if (pixel == expected || expected == DISPLAY_GPU_BACKGROUND) {',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-import-not-held': dict(V3D_TEST, **{
        'file': 'test_run.c',
        'old': ('    snprintf(heldName, sizeof(heldName), "%s buffer", name);\n'
                '    status = __Hold(run, V3dTestObjectBuffer, bufferOut, heldName);\n'
                '    if (status != OS_EOK) {\n'
                '        V3dTestFail(&run->Result, V3dTestStepCreateBuffers, status, "the %s cannot be held", '
                'heldName);\n'
                '    }\n'
                '    return status;\n'
                '}\n\noserr_t\nV3dTestCreateMapping('),
        'new': ('    (void)heldName;\n    return OS_EOK;\n}\n\noserr_t\nV3dTestCreateMapping('),
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-submit-waits': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '    *newestOut = gpu->Run.NextRequestId - 1U;\n    return OS_EOK;',
        'new': '    *newestOut = gpu->Run.NextRequestId - 1U;\n    return V3dTestWaitJobs(&gpu->Run);',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'gpu-ended-not-checked': dict(DISPLAY_TEST, **{
        'file': 'gpu_present.c',
        'old': '    status = V3dCallWaitJobs(&gpu->Run, newest, 0);',
        'new': '    status = OS_EOK;',
        'fails': ['graphics-displaytest-gpu'],
    }),
    'stride-shorter-than-tile': dict(V3D_TEST, **{
        'file': 'render_list.c',
        'old': 'if (rowBytes < V3D_CLEAR_ROW_BYTES || rowBytes > V3D_CLEAR_MAX_ROW_BYTES ||',
        'new': 'if (rowBytes > V3D_CLEAR_MAX_ROW_BYTES ||',
        'fails': ['graphics-v3d-clear-list'],
    }),
    'vali-bit-unchecked': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   if (device->import_rule != V3D_VALI_IMPORTS_SERVED) {',
        'new': '   if (false) {',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-single-use-sent': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   if ((token->Options.Flags & GrantTokenFlagsSingleUse) != 0) {',
        'new': '   if (false) {',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-fields-unchecked': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '   if (__ToSysGrantToken(token, &wire_token) != OS_EOK) {',
        'new': '   (void)__ToSysGrantToken(token, &wire_token);\n   if (0) {',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-own-sequence': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': ('   device->last_buffer_id++;\n'
                '   if (v3d_vali_service_import_buffer(&device->session, device->last_buffer_id,'),
        'new': ('   device->last_mapping_id++;\n'
                '   if (v3d_vali_service_import_buffer(&device->session, device->last_mapping_id,'),
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-size-unchecked': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   if (size != length) {',
        'new': '   if (false) {',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-no-gpu-mapping': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   buffer->size = length;\n   return v3d_vali_buffer_map_gpu(device, buffer);',
        'new': '   buffer->size = length;\n   return 0;',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-not-given-back': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': ('   if (v3d_vali_buffer_take_import(device, buffer) != 0) {\n'
                '      v3d_vali_buffer_abort_create(device, buffer);'),
        'new': ('   if (v3d_vali_buffer_take_import(device, buffer) != 0) {\n'
                '      free(buffer);'),
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-view-exported': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   buffer->view = V3D_VALI_VIEW_EXPORTED;\n\n   new_handle =',
        'new': '   buffer->view = V3D_VALI_VIEW_NONE;\n\n   new_handle =',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-offset-wrong': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   get->offset = buffer->gpu_address;',
        'new': '   get->offset = get->handle;',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-render-point-device': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   *request_id = buffer->last_request_id;',
        'new': '   *request_id = device->last_request_id;',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-render-point-not-after-eio': dict(V3D_VALI, **{
        'file': 'v3d_vali_submit.c',
        'old': ('      if (errno == EIO)\n'
                '         v3d_vali_submit_note_job(&job, device->last_request_id);'),
        'new': '      (void)0;',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-device-id-generation': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': '   device->device_id = info.DeviceId;',
        'new': '   device->device_id = (uuid_t)info.DeviceGeneration;',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'vali-offset-unknown-errno': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '      errno = ENOENT;\n      return -1;\n   }\n\n   get->offset',
        'new': '      errno = EINVAL;\n      return -1;\n   }\n\n   get->offset',
        'fails': ['graphics-v3d-vali-handles'],
    }),
    'vali-render-point-unknown-errno': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '      errno = EINVAL;\n      return -1;\n   }\n\n   *request_id',
        'new': '      errno = ENOENT;\n      return -1;\n   }\n\n   *request_id',
        'fails': ['graphics-v3d-vali-handles'],
    }),
    'vali-import-null-unchecked': dict(V3D_VALI, **{
        'file': 'v3d_vali_buffer.c',
        'old': '   if (token == NULL || handle == NULL || size == NULL) {',
        'new': '   if (token == NULL) {',
        'fails': ['graphics-v3d-vali-import'],
    }),
    'search-takes-any-protocol': dict(VALI, **{
        'file': 'vali_driver_search.c',
        'old': '   if (search->state != VALI_DRIVER_SEARCH_WAITING ||\n       protocol != search->protocol)\n',
        'new': '   (void)protocol;\n   if (search->state != VALI_DRIVER_SEARCH_WAITING)\n',
        'fails': ['graphics-v3d-vali-discovery'],
    }),
    'search-asks-low-byte': dict(VALI, **{
        'file': 'vali_driver_search.c',
        'old': '                                          search->protocol) != 0) {',
        'new': '                                          (uint16_t)(search->protocol & 0xFF)) != 0) {',
        'fails': ['graphics-v3d-vali-discovery'],
    }),
    'session-end-busy-fails': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '        if (status != OS_EBUSY) {',
        'new': '        if (true) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-no-pause': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '        calls->Sleep(calls->Context, DISPLAY_SESSION_END_OPEN_PAUSE_NS);',
        'new': '        (void)0;',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-no-limit': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '        if (now - start >= DISPLAY_SESSION_END_OPEN_WAIT_NS) {',
        'new': '        if (false) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-exit-crash-unchecked': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '        (report->Ending != DisplaySessionEndExited || report->ExitCode != 0)) {',
        'new': '        (report->ExitCode != 0)) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-crash-unchecked': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '    if (which == DisplaySessionEndCrash && report->Ending != DisplaySessionEndCrashed) {',
        'new': '    if (false) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-wait-deadline': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '    deadline = calls->Now(calls->Context) + DISPLAY_SESSION_END_CHILD_WAIT_NS;',
        'new': '    deadline = calls->Now(calls->Context);',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-no-close': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '    status = calls->CloseControl(calls->Context);',
        'new': '    status = OS_EOK;',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-child-closes': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '    // No close, and the handle stays open: the end of the process is all',
        'new': '    (void)calls->CloseControl(calls->Context);\n    // No close, and the handle stays open: the end of the process is all',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-child-failure-crashes': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': ('        ERROR("displaytest-child: FAIL case %s: open returned %u", name, status);\n'
                '        calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);'),
        'new': ('        ERROR("displaytest-child: FAIL case %s: open returned %u", name, status);\n'
                '        calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);'),
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-cases-swapped': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '    if (which == DisplaySessionEndCrash) {',
        'new': '    if (which == DisplaySessionEndExit) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
    'session-end-name-prefix': dict(DISPLAY_TEST, **{
        'file': 'session_end.c',
        'old': '        if (strlen(g_caseNames[i]) == length && strncmp(name, g_caseNames[i], length) == 0) {',
        'new': '        if (length != 0 && strncmp(name, g_caseNames[i], strlen(g_caseNames[i])) == 0) {',
        'fails': ['graphics-displaytest-session-end'],
    }),
}

# Seconds each step may take.
CONFIGURE_TIMEOUT = 600
BUILD_TIMEOUT = 1800
TEST_TIMEOUT = 600


def run(command, log, timeout):
    """Run a command with its output in log. Returns the exit code."""
    with log.open('w') as handle:
        handle.write(' '.join(str(word) for word in command) + '\n')
        handle.flush()
        return subprocess.run([str(word) for word in command], stdout=handle, stderr=subprocess.STDOUT,
                              timeout=timeout).returncode


def build_and_test(work, name, options):
    """Configure and build the tests in a new build directory, then run each.
    Returns the tests that failed, or None when the build failed."""
    build = work / name / 'build'
    if build.exists():
        shutil.rmtree(build)
    build.mkdir(parents=True)
    logs = work / name
    command = ['cmake', '-S', HARNESS, '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Debug']
    command += [f'-D{option}={path}' for option, path in options.items()]
    if run(command, logs / 'configure.log', CONFIGURE_TIMEOUT) != 0:
        return None
    if run(['cmake', '--build', build, '--target'] + list(TESTS.values()), logs / 'build.log', BUILD_TIMEOUT) != 0:
        return None
    failed = []
    for test in TESTS:
        if run(['ctest', '--test-dir', build, '-R', f'^{test}$', '--output-on-failure'], logs / f'{test}.log',
               TEST_TIMEOUT) != 0:
            failed.append(test)
    return failed


def mutate(work, name, mutation):
    """Copy the source directory and put the fault into the copy. Returns the
    harness option that names the copy."""
    copy = work / name / 'src'
    if copy.exists():
        shutil.rmtree(copy)
    shutil.copytree(ROOT / mutation['directory'], copy)
    path = copy / mutation['file']
    text = path.read_text()
    if text.count(mutation['old']) != 1:
        raise SystemExit(f'{name}: the text to change was found {text.count(mutation["old"])} times in '
                         f'{mutation["directory"]}/{mutation["file"]}, expected once. Update this script.')
    path.write_text(text.replace(mutation['old'], mutation['new']))
    return {mutation['option']: copy}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='New directory for the copies and the builds')
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)

    results = {}
    baseline = build_and_test(work, 'baseline', {})
    results['baseline'] = {'failed': baseline, 'ok': baseline == []}
    for name, mutation in MUTATIONS.items():
        failed = build_and_test(work, name, mutate(work, name, mutation))
        caught = failed is not None and all(test in failed for test in mutation['fails'])
        results[name] = {'failed': failed, 'must_fail': mutation['fails'], 'ok': caught}

    (work / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(json.dumps(results, indent=2))
    if not all(result['ok'] for result in results.values()):
        raise SystemExit('the mutation check failed, see results.json')


if __name__ == '__main__':
    main()
