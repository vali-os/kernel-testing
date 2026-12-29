"""Mutation check of imported buffers (import_buffer in graphics.gr), of the
session handles of the graphics service, and of the board test program that
uses them (displaytest).

The graphics core (librt/libddk/graphics) attaches a grant token of
another process as a buffer of a session (GraphicsBufferImport in buffer.c),
and the SHM storage library (librt/libddk/graphics-shm) attaches and maps the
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

The faults of the import in Mesa's V3D driver
(librt/mesa/src/gallium/drivers/v3d, v3d_resource.c and v3d_bufmgr.c), which
graphics-v3d-vali-resource checks:
- driver-layout-unchecked: a layout other than raster order is taken.
- driver-short-row: a row shorter than the width of the image is taken.
- driver-full-row-refused: a row that the pixels fill without unused bytes is
  refused, which is the row of every image of the display.
- driver-partial-pixel: a row that is no whole number of pixels is taken.
- driver-size-unchecked: an image longer than the shared memory is taken.
- driver-size-32-bits: the length of the image is computed in 32 bits, so a
  length of 4 GiB counts as 0.
- driver-offset-ignored: the offset of the first row does not count in the
  length.
- driver-refused-image-kept: an image refused for its length keeps the
  imported buffer.
- driver-handle-kept: the buffer stays open when its GPU address cannot be
  read.
- driver-render-point-32-bits: the render point loses its upper 32 bits.
- driver-device-id-wrong: the device ID is the handle of the device in the
  layer.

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

The faults of how the display board test applies a state
(testing/target/displaytest/apply.c), which graphics-displaytest-apply checks:
- apply-busy-fails: a refused apply_state is the result at once.
- apply-every-failure-repeats: an answer other than OS_EBUSY is tried again.
- apply-no-limit: the state is tried for longer than the limit.
- apply-busy-passes: a state that is still refused at the limit passes.
- apply-fixed-pause: the pause is that of 60 Hz for every mode.
- apply-long-pause: the pause lasts until the limit.
- apply-pause-past-the-limit: the last pause goes past the limit.
- apply-limit-only-before-the-pause: a try is sent after the limit.
- apply-zero-rate: a mode without a refresh rate is taken.

The faults of the modes mode of the display board test
(testing/target/displaytest/modes.c), which graphics-displaytest-modes checks:
- modes-failed-goes-on: the next mode is tried without mode 0 after a failure.
- modes-stays-in-last: the program does not go back to mode 0.
- modes-skip-fails: a mode without an image counts as failed.
- modes-old-image-kept: the image before is never dropped.
- modes-image-dropped-early: the image on the screen is dropped before the
  next one is shown.
- modes-failed-image-kept: the image of a failed mode is kept.
- modes-not-shown-passes: a mode without a presented event counts as shown.
- modes-no-hold: a mode is not held.
- modes-zero-failure-passes: the test passes although mode 0 cannot be shown
  again.
- modes-failed-mode-passes: the test passes although a mode failed.
- modes-border-short: the border misses the right edge.
- modes-one-block-more: the picture has one block too many.
- modes-one-row-of-blocks: the blocks after the tenth cover the first ones.
- modes-other-rate: apply_state gets the refresh rate of another mode.

The faults of the hotplug mode of the display board test
(testing/target/displaytest/hotplug.c), which graphics-displaytest-hotplug
checks:
- hotplug-any-state-ends-the-wait: a wait ends at the first event, whatever its state.
- hotplug-first-match-ends-the-wait: a wait ends at the first event with its state, also when a
  newer one is there.
- hotplug-timeout-passes: a wait that ran out passes.
- hotplug-each-event-waits-again: an event of another state gives the wait 60 more seconds.
- hotplug-failed-wait-goes-on: a failed call of WaitEvent is tried again.
- hotplug-events-not-counted: the count of events stays at zero.
- hotplug-time-from-the-start: the times count from the first picture and not from the event
  before.
- hotplug-no-picture-without-a-monitor: the present while the cable is out is left out.
- hotplug-present-not-waited-for: a present that is never shown passes.
- hotplug-list-not-read-again: the last picture uses the list from before the pull.
- hotplug-old-image-kept: the image before the present is never dropped.
- hotplug-last-image-kept: the image before the last picture is never dropped.
- hotplug-failed-step-goes-on: the next step runs after one that failed.
- hotplug-apply-failure-passes: a refused apply_state passes.
- hotplug-same-picture: all pictures have the same count of blocks.
- hotplug-other-rate: apply_state gets the refresh rate of another mode.

The faults of the console-back mode of the display board test
(testing/target/displaytest/console_back.c), which
graphics-displaytest-console-back checks:
- console-back-opens-at-once: the program opens its session without giving the log its
  time first.
- console-back-console-size-taken: a mode of the size of the console counts as another
  size.
- console-back-width-alone: a mode of the same width and another height is passed
  over.
- console-back-height-alone: a mode of the same height and another width is passed
  over.
- console-back-one-image-tried: the first mode whose image cannot be made ends the
  test.
- console-back-no-mode-0: a list without a mode of another size ends the test.
- console-back-open-failure-ignored: the client goes on without a session.
- console-back-same-picture: both clients show the same picture.
- console-back-other-rate: apply_state gets the refresh rate of another mode.
- console-back-apply-failure-passes: a refused apply_state passes.
- console-back-not-shown-passes: a picture without a presented event passes.
- console-back-lines-not-drawn: the numbered lines have a level that syslogd does not
  draw.
- console-back-lines-early: the numbered lines come right after the switch to the
  picture.
- console-back-short-hold: the picture goes right after the numbered lines.
- console-back-same-line-numbers: the child writes the numbers of the program again.
- console-back-image-kept: the program keeps its image mapped when it closes its
  session.
- console-back-close-first: the image is released after its session was closed.
- console-back-close-failure-passes: a failed close passes.
- console-back-log-not-left: the log gets no time on the screen after a client.
- console-back-spawn-failure-ignored: the program waits for a child that did not
  start.
- console-back-long-wait: the program waits for the child for longer than its limit.
- console-back-short-wait: the wait for the child has a deadline that has passed.
- console-back-timeout-passes: a child that did not end in time passes.
- console-back-clean-end-passes: a child that ended without a crash passes.
- console-back-early-crash-passes: a child that crashed before its picture was held
  passes.
- console-back-half-hold-passes: a child that crashed after half of the time of its
  picture passes.
- console-back-exact-hold-fails: a child that crashed after exactly the time of its
  picture fails.
- console-back-report-ignored: the program does not look at the end of the child.
- console-back-failed-step-goes-on: the next step runs after one that failed.
- console-back-child-closes: the child closes its session before its end.
- console-back-child-failure-crashes: a child that cannot show its picture ends with
  abort().
- console-back-child-by-path: the API path alone makes a process the child.

The faults of the session handles in the graphics core and its protocol
(session.c, service.c, requests.c and protocol.c, stage 4 of
docs/display-session-end-design.md), which graphics-session-handle checks:
- handle-calls-unchecked: a service without the handle calls is created.
- handle-version-1-served: an open with version 1, whose reply had no token,
  is served.
- handle-repeat-new-token: a repeated open answers without the token of the
  first one.
- handle-repeat-first-slot: a repeated open answers with the token of the
  session in the first slot.
- handle-made-for-refused-open: the handle is made before the open found a
  free slot.
- handle-failed-create-opens: a session opens although its handle could not be
  made.
- handle-token-not-revoked: the token stays when its session has closed.
- handle-token-revoked-early: the token is revoked while the session still
  waits for its jobs, and again when it has closed.
- handle-revoke-failure-silent: a failed revoke is not logged.
- handle-bad-token-keeps-session: a session whose token cannot be encoded
  stays open.
- closed-handle-any-session: a closed handle ends the first session, whatever
  its ID.
- closed-handle-of-free-slot: the ID of a session that closed before still
  names its slot.
- closed-handle-still-active: the session of a closed handle keeps taking
  work.
- closed-handle-waits-answered: the pending waits of the client that is gone
  get a reply.
- closed-handle-not-collected: the session is only marked, so it stays until
  the next progress.
- closed-handle-status-of-others: the answer is the first error of any
  session.
- closed-handle-requests-kept: the kept wait requests of the client are not
  freed.
- closed-handle-of-any-server: a closed handle is taken for a server that is
  not attached.

The faults of the session handles in the V3D module
(modules/graphics/v3d/module, session_handle.c and service.c), which
graphics-v3d-module-session checks. The faults of the handle service it
shares with the display module are in bcm-display/bcm_display_test.py:
- module-handles-after-service: the graphics service starts before the handle
  service.
- module-handles-failure-ignored: the device serves although the handle
  service did not start.
- module-handles-run-on: the cleanup job is not told to end when the graphics
  service failed to start.
- module-handles-own-device: the calls of the core get no device.
- module-token-kept: the revoke does nothing.
- module-closed-handle-ignored: the ID of a closed handle does not reach the
  core.

The faults of the session handle in Mesa's V3D device layer
(librt/mesa/src/broadcom/vali, v3d_vali_device.c and v3d_vali_service.c),
which graphics-v3d-vali-session-handle checks:
- vali-handle-not-imported: the layer opens a session and leaves its token.
- vali-handle-failure-ignored: the device opens although the import failed.
- vali-failed-import-keeps-session: a session without a handle is not closed.
- vali-handle-not-released: the layer keeps the handle after the close.
- vali-handle-before-close: the handle goes before the close, so the close
  finds no session.
- vali-refused-context-keeps-handle: the handle stays open when the service
  refuses the context after the import.
- vali-release-without-handle: a device whose import failed releases a handle
  it never got.
- vali-old-version: the layer opens with version 1.

The faults of the time limit of a reply in Mesa's V3D device layer
(librt/mesa/src/broadcom/vali, v3d_vali_call.c, v3d_vali_convert.c,
v3d_vali_service.c and v3d_vali_submit.c), which graphics-v3d-vali-time-limit
checks:
- vali-reply-no-limit: the wait for a reply has no time limit.
- vali-wait-limit-fixed: the limit of a wait does not count from the deadline
  of its caller.
- vali-endless-wait-limited: a deadline so late that its limit would pass
  the largest time gets the limit of a short call.
- vali-wait-jobs-deadline-lost, vali-wait-completion-deadline-lost: the
  service call does not pass on the deadline of its caller.
- vali-slice-no-limit: the calls of a wait without a deadline have no time
  limit.
- vali-endless-wait-one-call: a wait without a deadline is one call without
  a deadline.
- vali-slice-timeout-returned: the caller of a wait without a deadline gets
  the timeout of a slice.
- vali-slice-error-asked-again: a wait without a deadline is asked again
  after an error of the service, not only after the timeout of a slice.
- vali-slice-timeout-logged: the timeout of a slice is logged.
- vali-slice-keeps-deadline: every slice has the deadline of the first one.
- vali-real-deadline-asked-again: a wait with a deadline goes on after it.
- vali-slice-length: a slice takes 5 seconds.
- vali-endless-fence-one-call: a fence wait without a timeout is one call
  with a deadline that never comes.
- vali-passed-state-read: the layer reads the state of the transport that the
  caller passed.
- vali-timeout-repeated: a call that was not answered in time is sent again.
- vali-timeout-not-lost: the device goes on after a call without an answer.
- vali-lost-still-sends: a lost device sends its later calls.
- vali-timeout-not-dropped: the call stays in the Gracht client, which then
  takes the late reply.
- vali-timeout-not-logged: the timeout gives no error line.
- vali-render-point-not-after-timeout: the buffers of a submission that was
  not answered in time count as idle.
- vali-limit-rounded-down: a limit below one millisecond becomes 0, which
  Gracht takes as no limit.
- vali-long-limit-cut: a limit that 32 bits of milliseconds cannot hold is
  made shorter.

The faults of the session handle in the V3D board test code
(testing/target/v3dtest), which graphics-v3d-clear checks:
- test-handle-not-released: the run keeps the handle after its session.
- test-handle-failure-ignored: the run goes on although the import failed.
- test-handle-failure-keeps-session: a session without a handle is not closed.

The faults of the graphics-end mode of the display board test
(testing/target/displaytest/graphics_end.c), which
graphics-displaytest-graphics-end checks:
- graphics-end-busy-fails: an import that finds the child's ends the case at
  once.
- graphics-end-no-limit: the program tries the import for longer than its
  limit.
- graphics-end-busy-passes: an import that is still refused at the limit
  passes.
- graphics-end-report-unchecked: the program imports also after a child that
  failed.
- graphics-end-child-closes: the child releases everything before its end.
- graphics-end-child-failure-crashes: a child that fails ends with abort().
- graphics-end-release-unchecked: a failed close of the program's session
  passes.
- graphics-end-token-length: a token of another length on the command line is
  taken.
- graphics-end-token-digits: a letter that is no digit is taken.

The copies go to --work, and the harness options GRAPHICS_COMMON_DIR,
GRAPHICS_SHM_DIR, DISPLAY_TEST_DIR, V3D_TEST_DIR, V3D_MODULE_DIR,
V3D_VALI_DIR, V3D_DRIVER_DIR and VALI_DIR point at them. The tree is only read. Each build directory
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
    'graphics-displaytest-apply': 'graphics-displaytest-apply-test',
    'graphics-displaytest-modes': 'graphics-displaytest-modes-test',
    'graphics-displaytest-hotplug': 'graphics-displaytest-hotplug-test',
    'graphics-displaytest-console-back': 'graphics-displaytest-console-back-test',
    'graphics-v3d-clear-list': 'graphics-v3d-clear-list-test',
    'graphics-v3d-vali-import': 'graphics-v3d-vali-import-test',
    'graphics-v3d-vali-handles': 'graphics-v3d-vali-handles-test',
    'graphics-v3d-vali-discovery': 'graphics-v3d-vali-discovery-test',
    'graphics-v3d-vali-resource': 'graphics-v3d-vali-resource-test',
    'graphics-session-handle': 'graphics-session-handle-test',
    'graphics-v3d-module-session': 'graphics-v3d-module-session-test',
    'graphics-v3d-vali-session-handle': 'graphics-v3d-vali-session-handle-test',
    'graphics-v3d-vali-time-limit': 'graphics-v3d-vali-time-limit-test',
    'graphics-v3d-clear': 'graphics-v3d-clear-test',
    'graphics-displaytest-graphics-end': 'graphics-displaytest-graphics-end-test',
}

COMMON = {'option': 'GRAPHICS_COMMON_DIR', 'directory': 'librt/libddk/graphics'}
SHM = {'option': 'GRAPHICS_SHM_DIR', 'directory': 'librt/libddk/graphics-shm'}
DISPLAY_TEST = {'option': 'DISPLAY_TEST_DIR', 'directory': 'testing/target/displaytest'}
V3D_TEST = {'option': 'V3D_TEST_DIR', 'directory': 'testing/target/v3dtest'}
V3D_MODULE = {'option': 'V3D_MODULE_DIR', 'directory': 'modules/graphics/v3d/module'}
V3D_VALI = {'option': 'V3D_VALI_DIR', 'directory': 'librt/mesa/src/broadcom/vali'}
V3D_DRIVER = {'option': 'V3D_DRIVER_DIR', 'directory': 'librt/mesa/src/gallium/drivers/v3d'}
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
        'old': ('      if (errno == EIO || errno == ETIMEDOUT)\n'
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
    'driver-layout-unchecked': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '        if (whandle->modifier != DRM_FORMAT_MOD_LINEAR) {',
        'new': '        if (false) {',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-short-row': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': 'whandle->stride < row_size || ',
        'new': '',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-full-row-refused': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': 'whandle->stride < row_size || ',
        'new': 'whandle->stride <= row_size || ',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-partial-pixel': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': ' || whandle->stride % rsc->cpp != 0',
        'new': '',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-size-unchecked': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '        if (end > bo->size) {',
        'new': '        if (false) {',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-size-32-bits': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '(uint64_t)whandle->stride * prsc->height0;',
        'new': 'whandle->stride * prsc->height0;',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-offset-ignored': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '        uint64_t end = whandle->offset +\n',
        'new': '        uint64_t end =\n',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-refused-image-kept': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '(unsigned long long)end, bo->size);\n                v3d_bo_unreference(&bo);\n',
        'new': '(unsigned long long)end, bo->size);\n',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-handle-kept': dict(V3D_DRIVER, **{
        'file': 'v3d_bufmgr.c',
        'old': '                ret = v3d_ioctl(screen->fd, DRM_IOCTL_GEM_CLOSE, &close);\n',
        'new': '                ret = close.handle == 0;\n',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-render-point-32-bits': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': ('                                  rsc->bo->handle, strerror(errno));\n'
                '                        return false;\n                }\n'),
        'new': ('                                  rsc->bo->handle, strerror(errno));\n'
                '                        return false;\n                }\n'
                '                *value = (uint32_t)*value;\n'),
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'driver-device-id-wrong': dict(V3D_DRIVER, **{
        'file': 'v3d_resource.c',
        'old': '                *value = device_id;',
        'new': '                *value = v3d_screen(pscreen)->fd;',
        'fails': ['graphics-v3d-vali-resource'],
    }),
    'handle-calls-unchecked': dict(COMMON, **{
        'file': 'service.c',
        'old': '    if (handles == NULL || handles->Create == NULL || handles->Revoke == NULL) {',
        'new': '    if (handles == NULL) {',
        'fails': ['graphics-session-handle'],
    }),
    'handle-version-1-served': dict(COMMON, **{
        'file': 'session.c',
        'old': 'version != GRAPHICS_COMMON_VERSION ||',
        'new': 'version > GRAPHICS_COMMON_VERSION ||',
        'fails': ['graphics-session-handle'],
    }),
    'handle-repeat-new-token': dict(COMMON, **{
        'file': 'session.c',
        'old': '            *tokenOut = session->Handle.Token;\n',
        'new': ('            *tokenOut = service->Sessions[0].Handle.Token;\n'
                '            tokenOut->ExportGlobalHandleID++;\n'
                '            tokenOut->ControlHandleID++;\n'),
        'fails': ['graphics-session-handle'],
    }),
    'handle-repeat-first-slot': dict(COMMON, **{
        'file': 'session.c',
        'old': '            *tokenOut = session->Handle.Token;\n',
        'new': '            *tokenOut = service->Sessions[0].Handle.Token;\n',
        'fails': ['graphics-session-handle'],
    }),
    'handle-made-for-refused-open': dict(COMMON, **{
        'file': 'session.c',
        'old': ('    if (freeIndex == service->Info.MaxSessions) {\n'
                '        return OS_EBUSY;\n'
                '    }\n'),
        'new': ('    if (freeIndex == service->Info.MaxSessions) {\n'
                '        (void)service->SessionHandles.Create(service->SessionHandles.Context, caller->Principal, &handle);\n'
                '        return OS_EBUSY;\n'
                '    }\n'),
        'fails': ['graphics-session-handle'],
    }),
    'handle-failed-create-opens': dict(COMMON, **{
        'file': 'session.c',
        'old': ('              (unsigned long long)caller->Principal, status);\n'
                '        return status;'),
        'new': ('              (unsigned long long)caller->Principal, status);\n'
                '        handle = (struct GraphicsSessionHandle) { 0 };'),
        'fails': ['graphics-session-handle'],
    }),
    'handle-token-not-revoked': dict(COMMON, **{
        'file': 'session.c',
        'old': '    __RevokeSessionToken(service, session);\n',
        'new': '    (void)__RevokeSessionToken;\n',
        'fails': ['graphics-session-handle'],
    }),
    'handle-token-revoked-early': dict(COMMON, **{
        'file': 'session.c',
        'old': ('    session->State = GraphicsSlotClosing;\n'
                '    // Drop'),
        'new': ('    session->State = GraphicsSlotClosing;\n'
                '    __RevokeSessionToken(service, session);\n'
                '    // Drop'),
        'fails': ['graphics-session-handle'],
    }),
    'handle-revoke-failure-silent': dict(COMMON, **{
        'file': 'session.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        // The kernel disables'),
        'new': ('    if (false) {\n'
                '        // The kernel disables'),
        'fails': ['graphics-session-handle'],
    }),
    'handle-bad-token-keeps-session': dict(COMMON, **{
        'file': 'requests.c',
        'old': '        closeStatus = GraphicsSessionClose(request.Service, &request.Caller, &session);',
        'new': '        closeStatus = OS_EOK;',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-any-session': dict(COMMON, **{
        'file': 'service.c',
        'old': 'if (session->State == GraphicsSlotFree || session->Handle.ResourceId != resourceId) {',
        'new': 'if (session->State == GraphicsSlotFree || resourceId == UINT32_MAX) {',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-of-free-slot': dict(COMMON, **{
        'file': 'service.c',
        'old': 'if (session->State == GraphicsSlotFree || session->Handle.ResourceId != resourceId) {',
        'new': 'if (session->Handle.ResourceId != resourceId) {',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-still-active': dict(COMMON, **{
        'file': 'service.c',
        'old': ('    session->State = GraphicsSlotClosing;\n'
                '    GraphicsEndWaitsWithoutReply(service, session);'),
        'new': '    GraphicsEndWaitsWithoutReply(service, session);',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-waits-answered': dict(COMMON, **{
        'file': 'service.c',
        'old': ('    session->State = GraphicsSlotClosing;\n'
                '    GraphicsEndWaitsWithoutReply(service, session);'),
        'new': ('    session->State = GraphicsSlotClosing;\n'
                '    (void)service;'),
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-not-collected': dict(COMMON, **{
        'file': 'service.c',
        'old': ('        __MarkClientGone(service, session);\n'
                '        status = GraphicsServiceCollect(service);'),
        'new': ('        __MarkClientGone(service, session);\n'
                '        status = OS_EBUSY;'),
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-status-of-others': dict(COMMON, **{
        'file': 'service.c',
        'old': '        return session->State == GraphicsSlotFree ? OS_EOK : status;',
        'new': '        return status;',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-requests-kept': dict(COMMON, **{
        'file': 'protocol.c',
        'old': ('    // requests kept for them, also while the session still closes.\n'
                '    GraphicsWaitRepliesAnswer();'),
        'new': '    // requests kept for them, also while the session still closes.',
        'fails': ['graphics-session-handle'],
    }),
    'closed-handle-of-any-server': dict(COMMON, **{
        'file': 'protocol.c',
        'old': ('    if (g_binding.Server == NULL || g_binding.Server != server) {\n'
                '        return OS_ENOENT;\n'
                '    }\n'
                '    status = GraphicsServiceSessionHandleClosed('),
        'new': ('    if (g_binding.Server == NULL) {\n'
                '        return OS_ENOENT;\n'
                '    }\n'
                '    (void)server;\n'
                '    status = GraphicsServiceSessionHandleClosed('),
        'fails': ['graphics-session-handle'],
    }),
    'module-handles-after-service': dict(V3D_MODULE, **{
        'file': 'service.c',
        'old': ('    status = V3dSessionHandlesStart(device);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    status = V3dServiceStart(device, now);\n'),
        'new': ('    status = V3dServiceStart(device, now);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    status = V3dSessionHandlesStart(device);\n'),
        'fails': ['graphics-v3d-module-session'],
    }),
    'module-handles-failure-ignored': dict(V3D_MODULE, **{
        'file': 'service.c',
        'old': ('    status = V3dSessionHandlesStart(device);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = V3dSessionHandlesStart(device);\n'
                '    if (false) {'),
        'fails': ['graphics-v3d-module-session'],
    }),
    'module-handles-run-on': dict(V3D_MODULE, **{
        'file': 'service.c',
        'old': '        SessionHandleServiceStop(&device->SessionHandles);\n',
        'new': '',
        'fails': ['graphics-v3d-module-session'],
    }),
    'module-handles-own-device': dict(V3D_MODULE, **{
        'file': 'session_handle.c',
        'old': ('        .Revoke = __RevokeSessionHandle,\n'
                '        .Context = device'),
        'new': ('        .Revoke = __RevokeSessionHandle,\n'
                '        .Context = (void*)(uintptr_t)(device == NULL)'),
        'fails': ['graphics-v3d-module-session'],
    }),
    'module-token-kept': dict(V3D_MODULE, **{
        'file': 'session_handle.c',
        'old': '    return SessionHandleRevoke(&handle->Token);',
        'new': ('    (void)handle;\n'
                '    return OS_EOK;'),
        'fails': ['graphics-v3d-module-session'],
    }),
    'module-closed-handle-ignored': dict(V3D_MODULE, **{
        'file': 'session_handle.c',
        'old': '    status = GraphicsProtocolSessionHandleClosed(device->Server, resourceId);',
        'new': '    status = OS_ENOENT;',
        'fails': ['graphics-v3d-module-session'],
    }),
    'vali-handle-not-imported': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': ('   if (v3d_vali_service_import_session(&token, &device->session.handle) != 0)\n'
                '      return -1;'),
        'new': '   (void)token;',
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-handle-failure-ignored': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': ('      errno = v3d_vali_errno_from_status(status);\n'
                '      return -1;\n'
                '   }\n'
                '   return 0;\n'
                '}\n'
                '\n'
                'int\n'
                'v3d_vali_service_release_session('),
        'new': ('      return 0;\n'
                '   }\n'
                '   return 0;\n'
                '}\n'
                '\n'
                'int\n'
                'v3d_vali_service_release_session('),
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-failed-import-keeps-session': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': ('   if (device->state != V3D_VALI_DEVICE_CLOSED) {\n'
                '      if (v3d_vali_service_close(&device->session) != 0) {'),
        'new': ('   if (device->state != V3D_VALI_DEVICE_CLOSED) {\n'
                '      if (device->state == V3D_VALI_DEVICE_SESSION_HELD &&\n'
                '          v3d_vali_service_close(&device->session) != 0) {'),
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-handle-not-released': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': ('          v3d_vali_service_release_session(&device->session.handle) != 0 &&\n'
                '          error == 0)'),
        'new': '          error == ENOTSUP)',
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-handle-before-close': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': '   if (device->state != V3D_VALI_DEVICE_CLOSED) {\n',
        'new': ('   if (device->state == V3D_VALI_DEVICE_SESSION_HELD)\n'
                '      (void)v3d_vali_service_release_session(&device->session.handle);\n'
                '   if (device->state != V3D_VALI_DEVICE_CLOSED) {\n'),
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-refused-context-keeps-handle': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': ('   device->state = V3D_VALI_DEVICE_SESSION_HELD;\n'
                '\n'
                '   if (v3d_vali_service_create_context('),
        'new': '   if (v3d_vali_service_create_context(',
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-release-without-handle': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': ('      if (device->state == V3D_VALI_DEVICE_SESSION_HELD &&\n'
                '          v3d_vali_service_release_session('),
        'new': '      if (v3d_vali_service_release_session(',
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-old-version': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.h',
        'old': '#define V3D_VALI_GRAPHICS_VERSION 2',
        'new': '#define V3D_VALI_GRAPHICS_VERSION 1',
        'fails': ['graphics-v3d-vali-session-handle'],
    }),
    'vali-reply-no-limit': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': ('   if (v3d_vali_deadline_after(V3D_VALI_ANSWER_NS, deadline) != 0)\n'
                '      return -1;\n'),
        'new': '   *deadline = V3D_VALI_NO_DEADLINE;\n',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-wait-limit-fixed': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': ('   if (after_wait > *deadline)\n'
                '      *deadline = after_wait;\n'),
        'new': '   (void)after_wait;\n',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-endless-wait-limited': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': '   uint64_t after_wait = V3D_VALI_NO_DEADLINE;',
        'new': '   uint64_t after_wait = 0;',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-wait-jobs-deadline-lost': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': ('&v3d_vali_wait_jobs_call, &args,\n'
                '                             &args.deadline, &args.status, deadline)'),
        'new': ('&v3d_vali_wait_jobs_call, &args,\n'
                '                             &args.deadline, &args.status, deadline & 0)'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-wait-completion-deadline-lost': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': ('&v3d_vali_wait_completion_call, &args,\n'
                '                             &args.deadline, &args.status, deadline)'),
        'new': ('&v3d_vali_wait_completion_call, &args,\n'
                '                             &args.deadline, &args.status, deadline & 0)'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-no-limit': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '                                 *sent_deadline, &attempts)',
        'new': '                                 deadline, &attempts)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-endless-wait-one-call': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': ('      if (deadline == V3D_VALI_NO_DEADLINE &&\n'
                '          v3d_vali_deadline_after('),
        'new': ('      if (false &&\n'
                '          v3d_vali_deadline_after('),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-timeout-returned': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '      if (deadline == V3D_VALI_NO_DEADLINE && *status == OS_ETIMEOUT)',
        'new': '      if (false)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-error-asked-again': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '      if (deadline == V3D_VALI_NO_DEADLINE && *status == OS_ETIMEOUT)',
        'new': '      if (deadline == V3D_VALI_NO_DEADLINE && *status != OS_EOK)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-timeout-logged': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '         continue;\n',
        'new': ('      {\n'
                '         mesa_logw("v3d-vali: %s: the deadline of a slice passed", call->name);\n'
                '         continue;\n'
                '      }\n'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-keeps-deadline': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': ('   for (;;) {\n'
                '      *sent_deadline = deadline;\n'
                '      if (deadline == V3D_VALI_NO_DEADLINE &&\n'),
        'new': ('   *sent_deadline = deadline;\n'
                '   for (;;) {\n'
                '      if (*sent_deadline == V3D_VALI_NO_DEADLINE &&\n'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-real-deadline-asked-again': dict(V3D_VALI, **{
        'file': 'v3d_vali_service.c',
        'old': '      if (deadline == V3D_VALI_NO_DEADLINE && *status == OS_ETIMEOUT)',
        'new': '      if (*status == OS_ETIMEOUT)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-slice-length': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.h',
        'old': '#define V3D_VALI_WAIT_SLICE_NS UINT64_C(1000000000)',
        'new': '#define V3D_VALI_WAIT_SLICE_NS UINT64_C(5000000000)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-endless-fence-one-call': dict(V3D_VALI, **{
        'file': 'v3d_vali_convert.c',
        'old': '   if (time_ns == INT64_MAX) {',
        'new': '   if (false) {',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-passed-state-read': dict(V3D_VALI, **{
        'file': 'v3d_vali_device.c',
        'old': '   device->session.transport.state = V3D_VALI_TRANSPORT_USABLE;\n',
        'new': '',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-timeout-repeated': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': ('      if (transport->state == V3D_VALI_TRANSPORT_LOST) {\n'
                '         errno = ETIMEDOUT;'),
        'new': ('      if (false) {\n'
                '         errno = ETIMEDOUT;'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-timeout-not-lost': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': '         transport->state = V3D_VALI_TRANSPORT_LOST;\n',
        'new': '',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-lost-still-sends': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': ('   if (transport->state == V3D_VALI_TRANSPORT_LOST) {\n'
                '      mesa_logd('),
        'new': ('   if (false) {\n'
                '      mesa_logd('),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-timeout-not-dropped': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': ('                   call->name, errno);\n'
                '      }\n'
                '      v3d_vali_call_abandon(transport, call, &message.base);\n'),
        'new': ('                   call->name, errno);\n'
                '      }\n'),
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-timeout-not-logged': dict(V3D_VALI, **{
        'file': 'v3d_vali_call.c',
        'old': '         mesa_loge("v3d-vali: %s: the graphics service did not answer in time, "',
        'new': '         mesa_logd("v3d-vali: %s: the graphics service did not answer in time, "',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-render-point-not-after-timeout': dict(V3D_VALI, **{
        'file': 'v3d_vali_submit.c',
        'old': '      if (errno == EIO || errno == ETIMEDOUT)',
        'new': '      if (errno == EIO)',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-limit-rounded-down': dict(V3D_VALI, **{
        'file': 'v3d_vali_convert.c',
        'old': '      milliseconds = (deadline - now) / V3D_VALI_NSEC_PER_MSEC + 1;',
        'new': '      milliseconds = (deadline - now) / V3D_VALI_NSEC_PER_MSEC;',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'vali-long-limit-cut': dict(V3D_VALI, **{
        'file': 'v3d_vali_convert.c',
        'old': 'milliseconds > UINT32_MAX ? 0 : (uint32_t)milliseconds',
        'new': 'milliseconds > UINT32_MAX ? UINT32_MAX : (uint32_t)milliseconds',
        'fails': ['graphics-v3d-vali-time-limit'],
    }),
    'test-handle-not-released': dict(V3D_TEST, **{
        'file': 'test_run.c',
        'old': ('    if (object->Kind == V3dTestObjectSession) {\n'
                '        handleStatus'),
        'new': ('    if (false) {\n'
                '        handleStatus'),
        'fails': ['graphics-v3d-clear'],
    }),
    'test-handle-failure-ignored': dict(V3D_TEST, **{
        'file': 'test_run.c',
        'old': ('    status = OSHandleImport(&token, &run->SessionHandle);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = OSHandleImport(&token, &run->SessionHandle);\n'
                '    if (false) {'),
        'fails': ['graphics-v3d-clear'],
    }),
    'test-handle-failure-keeps-session': dict(V3D_TEST, **{
        'file': 'test_run.c',
        'old': '        closeStatus = V3dCallClose(run);',
        'new': '        closeStatus = OS_EOK;',
        'fails': ['graphics-v3d-clear'],
    }),
    'modes-failed-goes-on': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': 'if (outcome == __OutcomeFailed && __ShowMode(',
        'new': 'if (false && __ShowMode(',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-stays-in-last': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': 'run.ShownMode != 0)) {',
        'new': 'false)) {',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-skip-fails': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '        return __OutcomeSkipped;\n',
        'new': '        return __OutcomeFailed;\n',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-old-image-kept': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '    __DropSlot(run, 1U - slot);\n',
        'new': '',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-image-dropped-early': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '    sent = calls->Now(calls->Context);\n',
        'new': ('    __DropSlot(run, 1U - slot);\n'
                '    sent = calls->Now(calls->Context);\n'),
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-failed-image-kept': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': ('              (unsigned long long)((answered - sent) / 1000000U));\n'
                '        __DropSlot(run, slot);\n'),
        'new': '              (unsigned long long)((answered - sent) / 1000000U));\n',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-not-shown-passes': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '    status = calls->WaitShown(calls->Context, slot);\n',
        'new': ('    status = calls->WaitShown(calls->Context, slot);\n'
                '    status = OS_EOK;\n'),
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-no-hold': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '        calls->Sleep(calls->Context, DISPLAY_MODES_HOLD_NS);\n',
        'new': '',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-zero-failure-passes': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        ERROR("displaytest: FAIL modes:'),
        'new': ('    if (false) {\n'
                '        ERROR("displaytest: FAIL modes:'),
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-failed-mode-passes': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '    if (firstFailure != OS_EOK) {',
        'new': '    if (false) {',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-border-short': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': '__Fill(image, image->Width - border, 0,',
        'new': '__Fill(image, image->Width - border - 1U, 0,',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-one-block-more': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': 'for (uint32_t i = 0; i < number; i++) {',
        'new': 'for (uint32_t i = 0; i <= number; i++) {',
        'fails': ['graphics-displaytest-modes'],
    }),
    'modes-one-row-of-blocks': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': 'cell * (row + 1U)',
        'new': 'cell + row * 0U',
        'fails': ['graphics-displaytest-modes'],
    }),
    'hotplug-any-state-ends-the-wait': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '        newest = event.State;\n',
        'new': '        newest = wanted;\n',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-first-match-ends-the-wait': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '        status = calls->WaitEvent(',
        'new': ('        if (newest == wanted) {\n'
                '            return OS_EOK;\n'
                '        }\n'
                '        status = calls->WaitEvent('),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-timeout-passes': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('                  __StateText(wanted), DISPLAY_HOTPLUG_WAIT_SECONDS);\n'
                '            return status;\n'),
        'new': ('                  __StateText(wanted), DISPLAY_HOTPLUG_WAIT_SECONDS);\n'
                '            return OS_EOK;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-each-event-waits-again': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '        newest = event.State;\n',
        'new': ('        newest = event.State;\n'
                '        deadline = calls->Modes.Now(calls->Modes.Context) + DISPLAY_HOTPLUG_WAIT_SECONDS * __NSEC_PER_SEC;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-failed-wait-goes-on': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('            ERROR("displaytest: hotplug: waiting for an event failed: %u", status);\n'
                '            return status;\n'),
        'new': ('            ERROR("displaytest: hotplug: waiting for an event failed: %u", status);\n'
                '            continue;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-events-not-counted': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '    run->EventCount++;\n',
        'new': '',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-time-from-the-start': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '    run->LastEventAt = event->Time;\n',
        'new': '',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-no-picture-without-a-monitor': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '        status = steps[i].Run(&run);\n',
        'new': '        status = steps[i].Run == __PresentWithoutMonitor ? OS_EOK : steps[i].Run(&run);\n',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-present-not-waited-for': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('    status = __WaitShown(run, slot, 1U, sentAt);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'),
        'new': ('    (void)__WaitShown(run, slot, 1U, sentAt);\n'
                '    run->Shown = slot;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-list-not-read-again': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('    uint32_t                        before = run->Shown;\n'
                '    oserr_t                         status;\n'
                '\n'
                '    status = __ReadList(run);\n'),
        'new': ('    uint32_t                        before = run->Shown;\n'
                '    oserr_t                         status;\n'
                '\n'
                '    status = OS_EOK;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-old-image-kept': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '    calls->Modes.DropImage(calls->Modes.Context, before);\n',
        'new': '',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-last-image-kept': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '    modes->DropImage(modes->Context, before);\n',
        'new': '    (void)modes;\n    (void)before;\n',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-failed-step-goes-on': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('                  i + 1U, steps[i].Name, status, run.EventCount);\n'
                '            return status;\n'),
        'new': '                  i + 1U, steps[i].Name, status, run.EventCount);\n',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-apply-failure-passes': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': ('        ERROR("displaytest: hotplug: apply_state of picture %u answered %u", number, status);\n'
                '        return status;\n'),
        'new': ('        ERROR("displaytest: hotplug: apply_state of picture %u answered %u", number, status);\n'
                '        return OS_EOK;\n'),
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'hotplug-same-picture': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': '    DisplayModesPaint(&image, number);\n',
        'new': '    DisplayModesPaint(&image, 0U * number);\n',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'apply-busy-fails': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '        if (status != OS_EBUSY) {',
        'new': '        if (true) {',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-every-failure-repeats': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '        if (status != OS_EBUSY) {',
        'new': '        if (status == OS_EOK) {',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-no-limit': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '        if (elapsed >= DISPLAY_APPLY_WAIT_NS) {',
        'new': '        if (elapsed >= 2U * DISPLAY_APPLY_WAIT_NS) {',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-busy-passes': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '            return OS_ETIMEOUT;',
        'new': '            return OS_EOK;',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-fixed-pause': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '    pause = __HALF_FRAME_DIVIDEND / refreshMillihertz;',
        'new': '    pause = __HALF_FRAME_DIVIDEND / 60000U;',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-long-pause': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': 'pause < left ? pause : left',
        'new': 'pause > left ? pause : left',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-pause-past-the-limit': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': 'pause < left ? pause : left',
        'new': 'pause != left ? pause : left',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-limit-only-before-the-pause': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '            elapsed = calls->Now(calls->Context) - start;\n        }\n',
        'new': '        }\n',
        'fails': ['graphics-displaytest-apply'],
    }),
    'apply-zero-rate': dict(DISPLAY_TEST, **{
        'file': 'apply.c',
        'old': '    if (refreshMillihertz == 0) {',
        'new': '    if (false) {',
        'fails': ['graphics-displaytest-apply'],
    }),
    'modes-other-rate': dict(DISPLAY_TEST, **{
        'file': 'modes.c',
        'old': 'slot, index, mode.RefreshMillihertz);',
        'new': 'slot, index, 60000U);',
        'fails': ['graphics-displaytest-modes'],
    }),
    'hotplug-other-rate': dict(DISPLAY_TEST, **{
        'file': 'hotplug.c',
        'old': 'slot, 0U, run->Mode.RefreshMillihertz);',
        'new': 'slot, 0U, 60000U);',
        'fails': ['graphics-displaytest-hotplug'],
    }),
    'console-back-opens-at-once': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('no client has opened the display",\n'
                '          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));\n'
                '    calls->Modes.Sleep(calls->Modes.Context, DISPLAY_CONSOLE_BACK_LOG_NS);\n'),
        'new': ('no client has opened the display",\n'
                '          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));\n'
                '    (void)calls;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-console-size-taken': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (modeOut->Width == DISPLAY_CONSOLE_BACK_WIDTH && modeOut->Height == DISPLAY_CONSOLE_BACK_HEIGHT) {',
        'new': 'if (false) {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-width-alone': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ' && modeOut->Height == DISPLAY_CONSOLE_BACK_HEIGHT) {',
        'new': ') {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-height-alone': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (modeOut->Width == DISPLAY_CONSOLE_BACK_WIDTH && ',
        'new': 'if (',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-one-image-tried': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '                i, modeOut->Width, modeOut->Height, status);\n',
        'new': ('                i, modeOut->Width, modeOut->Height, status);\n'
                '        return status;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-no-mode-0': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('    *indexOut = 0U;\n'
                '    status = __ReadMode(calls, 0U, modeOut);\n'),
        'new': ('    *indexOut = 0U;\n'
                '    status = OS_ENOENT;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-open-failure-ignored': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('opening the control session for picture %u failed: %u", picture, status);\n'
                '        return status;\n'),
        'new': ('opening the control session for picture %u failed: %u", picture, status);\n'
                '        return OS_EOK;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-same-picture': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'DisplayModesPaint(&image, picture);',
        'new': 'DisplayModesPaint(&image, __PROGRAM_PICTURE);',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-other-rate': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '__SLOT, index, mode.RefreshMillihertz);',
        'new': '__SLOT, index, 60000U);',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-apply-failure-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('apply_state of picture %u answered %u", picture, status);\n'
                '        return status;\n'),
        'new': ('apply_state of picture %u answered %u", picture, status);\n'
                '        return OS_EOK;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-not-shown-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('no presented event for picture %u: %u", picture, status);\n'
                '        return status;\n'),
        'new': ('no presented event for picture %u: %u", picture, status);\n'
                '        return OS_EOK;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-lines-not-drawn': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '        DEBUG("displaytest: console-back: line %u',
        'new': '        NOTICE("displaytest: console-back: line %u',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-lines-early': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('    modes->Sleep(modes->Context, DISPLAY_CONSOLE_BACK_HOLD_NS / 2U);\n'
                '    for ('),
        'new': '    for (',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-short-hold': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('    }\n'
                '    modes->Sleep(modes->Context, DISPLAY_CONSOLE_BACK_HOLD_NS / 2U);\n'
                '}'),
        'new': ('    }\n'
                '}'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-same-line-numbers': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '#define __FIRST_LINE(picture) (((picture) - 1U)',
        'new': '#define __FIRST_LINE(picture) (0U * ((picture) - 1U)',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-image-kept': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '    calls->Modes.DropImage(calls->Modes.Context, __SLOT);\n',
        'new': '',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-close-first': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('    calls->Modes.DropImage(calls->Modes.Context, __SLOT);\n'
                '    status = calls->Close(calls->Context);\n'),
        'new': ('    status = calls->Close(calls->Context);\n'
                '    calls->Modes.DropImage(calls->Modes.Context, __SLOT);\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-close-failure-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('closing the control session failed: %u", status);\n'
                '        return status;\n'),
        'new': 'closing the control session failed: %u", status);\n',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-log-not-left': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('          __FIRST_LINE(picture), __LAST_LINE(picture),\n'
                '          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));\n'
                '    calls->Modes.Sleep(calls->Modes.Context, DISPLAY_CONSOLE_BACK_LOG_NS);\n'),
        'new': ('          __FIRST_LINE(picture), __LAST_LINE(picture),\n'
                '          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));\n'
                '    (void)calls;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-spawn-failure-ignored': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('starting the child failed: %u", status);\n'
                '        return status;\n'),
        'new': 'starting the child failed: %u", status);\n',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-long-wait': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'startedAt + DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS',
        'new': 'startedAt + 2U * DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-short-wait': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'startedAt + DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS',
        'new': 'startedAt',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-timeout-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('(DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS / __NSEC_PER_SEC), status);\n'
                '        return status;\n'),
        'new': ('(DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS / __NSEC_PER_SEC), status);\n'
                '        return OS_EOK;\n'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-clean-end-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (report->Ending != DisplaySessionEndCrashed) {',
        'new': 'if (false) {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-early-crash-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (lifetime < DISPLAY_CONSOLE_BACK_HOLD_NS) {',
        'new': 'if (false) {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-half-hold-passes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (lifetime < DISPLAY_CONSOLE_BACK_HOLD_NS) {',
        'new': 'if (lifetime < DISPLAY_CONSOLE_BACK_HOLD_NS / 2U) {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-exact-hold-fails': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'if (lifetime < DISPLAY_CONSOLE_BACK_HOLD_NS) {',
        'new': 'if (lifetime <= DISPLAY_CONSOLE_BACK_HOLD_NS) {',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-report-ignored': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('    status = __CheckChildEnd(&report, modes->Now(modes->Context) - startedAt);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = __CheckChildEnd(&report, modes->Now(modes->Context) - startedAt);\n'
                '    if (false) {'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-failed-step-goes-on': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': ('i + 1U, steps[i].Name, status);\n'
                '            return status;\n'),
        'new': 'i + 1U, steps[i].Name, status);\n',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-child-closes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': '    // No release and no close. The end',
        'new': ('    (void)calls->Close(calls->Context);\n'
                '    // No release and no close. The end'),
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-child-failure-crashes': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);',
        'new': 'calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'console-back-child-by-path': dict(DISPLAY_TEST, **{
        'file': 'console_back.c',
        'old': 'strstr(commandLine, DISPLAY_CONSOLE_BACK_CHILD_OPTION) != NULL',
        'new': 'strstr(commandLine, "console-back-child") != NULL',
        'fails': ['graphics-displaytest-console-back'],
    }),
    'graphics-end-busy-fails': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': '        if (status != OS_EBUSY) {',
        'new': '        if (true) {',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-no-limit': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': 'if (now - start >= DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS) {',
        'new': 'if (now - start >= 2U * DISPLAY_GRAPHICS_END_IMPORT_WAIT_NS) {',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-busy-passes': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': '            return OS_ETIMEOUT;',
        'new': '            return OS_EOK;',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-report-unchecked': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': ('    status = DisplaySessionEndCheckReport(DISPLAY_GRAPHICS_END_MODE, which, &report);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = DisplaySessionEndCheckReport(DISPLAY_GRAPHICS_END_MODE, which, &report);\n'
                '    if (false) {'),
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-child-closes': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': '    // No release and no close, and',
        'new': ('    V3dTestReleaseAll(run);\n'
                '    // No release and no close, and'),
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-child-failure-crashes': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': 'calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);',
        'new': 'calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-release-unchecked': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': '    if (status == OS_EOK && run->ReleaseFailures != 0) {',
        'new': '    if (false) {',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-token-length': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': '    if (value == NULL || length != __TOKEN_WORDS * __WORD_DIGITS) {',
        'new': '    if (value == NULL || length < __TOKEN_WORDS * __WORD_DIGITS) {',
        'fails': ['graphics-displaytest-graphics-end'],
    }),
    'graphics-end-token-digits': dict(DISPLAY_TEST, **{
        'file': 'graphics_end.c',
        'old': "digits[i] >= 'a' && digits[i] <= 'f'",
        'new': "digits[i] >= 'a'",
        'fails': ['graphics-displaytest-graphics-end'],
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
    parser.add_argument('--only', action='append', default=[], help='Run only this fault (repeatable)')
    args = parser.parse_args()
    unknown = [name for name in args.only if name not in MUTATIONS]
    if unknown:
        raise SystemExit(f'unknown faults: {", ".join(unknown)}')
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)

    results = {}
    baseline = build_and_test(work, 'baseline', {})
    results['baseline'] = {'failed': baseline, 'ok': baseline == []}
    for name, mutation in MUTATIONS.items():
        if args.only and name not in args.only:
            continue
        failed = build_and_test(work, name, mutate(work, name, mutation))
        caught = failed is not None and all(test in failed for test in mutation['fails'])
        results[name] = {'failed': failed, 'must_fail': mutation['fails'], 'ok': caught}

    (work / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(json.dumps(results, indent=2))
    if not all(result['ok'] for result in results.values()):
        raise SystemExit('the mutation check failed, see results.json')


if __name__ == '__main__':
    main()
