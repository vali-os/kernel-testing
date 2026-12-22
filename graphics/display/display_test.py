"""Check display-common (modules/graphics/display-common) and the display
client of Mesa (librt/mesa/src/vali) on a Linux host.

The harness in this directory builds display-common, the real Gracht runtime
and the generated code of the display contract, with a test backend that
stands in for the hardware. The tests call the service through the generated
client code over sockets. display-mesa-client runs Mesa's display client
against the same service. The build uses AddressSanitizer and
UndefinedBehaviorSanitizer, and any report stops the test. The function type
check of UBSan is left out, because the Gracht runtime calls its link
functions through a pointer of another type.

When the Vali compiler exists (VALI_CLANG, default /usr/local/valicc/bin/clang),
the sources of display-common are also compiled for i386, AMD64 and AArch64.
The Mesa build compiles the display client for Vali (docs/graphics-mesa-build.md).

--mutation-check puts each fault below into a copy of the sources of
display-common or of the display client, builds the harness against the
copies and runs the tests. Each fault must make every test named for it
fail. The tree is only read.

Run it in a memory limited scope, as the build runs several compilers:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/graphics/display/display_test.py --mutation-check

--work keeps the build directories in the given directory, which must not
exist. Without it they go into a temporary directory under TMPDIR.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HARNESS = Path(__file__).resolve().parent
ROOT = HARNESS.parents[2]
LIBRARY = ROOT / 'modules/graphics/display-common'
# The display client of Mesa. A fault with 'source': 'vali' goes into a copy
# of this directory, which the harness option VALI_DIR points at.
VALI = ROOT / 'librt/mesa/src/vali'
SOURCES = {'display-common': LIBRARY, 'vali': VALI}

SANITIZERS = ('-fsanitize=address,undefined -fno-sanitize=function '
              '-fno-sanitize-recover=all -fno-omit-frame-pointer')

TESTS = ('display-sessions', 'display-images', 'display-states', 'display-lifetime', 'display-shares',
         'display-renders', 'display-handles', 'display-mesa-client')

# Each fault: the file of display-common, or of the display client with
# 'source': 'vali', the text to replace (found exactly once), the new text,
# and the tests that must fail.
MUTATIONS = {
    'second-control-session': {
        'file': 'session.c',
        'old': '} else if (__HoldsControl(session)) {',
        'new': '} else if (false && __HoldsControl(session)) {',
        'fails': ['display-sessions', 'display-lifetime'],
    },
    'control-check-ignored': {
        'file': 'session.c',
        'old': 'status = service->Control.Check(service->Control.Context, caller);',
        'new': 'status = OS_EOK;',
        'fails': ['display-sessions'],
    },
    'capability-check-allows-all': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if (false) {',
        'fails': ['display-sessions'],
    },
    'capability-check-any-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if (caller->Capabilities == 0) {',
        'fails': ['display-sessions'],
    },
    'capability-check-other-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if ((caller->Capabilities & CAPABILITY_BOOT_VIDEO) != CAPABILITY_BOOT_VIDEO) {',
        'fails': ['display-sessions'],
    },
    'capability-refusal-status': {
        'file': 'protocol.c',
        'old': ('                (unsigned long long)caller->Principal);\n'
                '        return OS_EPERMISSIONS;'),
        'new': ('                (unsigned long long)caller->Principal);\n'
                '        return OS_EBUSY;'),
        'fails': ['display-sessions'],
    },
    'caller-not-checked': {
        'file': 'session.c',
        'old': '    if (!__SameCaller(&session->Caller, caller)) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-sessions'],
    },
    'generation-not-checked': {
        'file': 'session.c',
        'old': 'if (session->Generation != reference->Generation) {',
        'new': 'if (false) {',
        'fails': ['display-sessions'],
    },
    'read-only-may-change': {
        'file': 'session.c',
        'old': '    if (session->Access != DisplaySessionControl) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-sessions'],
    },
    'stride-alignment-ignored': {
        'file': 'image.c',
        'old': 'if (description->Stride % service->Info.StrideAlignment != 0) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'format-list-ignored': {
        'file': 'image.c',
        'old': 'if (!(service->Info.Formats & DISPLAY_FORMAT_BIT(description->Format))) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'tiled-layout-accepted': {
        'file': 'image.c',
        'old': 'if (description->Layout != DisplayLayoutLinear) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'size-limit-ignored': {
        'file': 'image.c',
        'old': 'pixelBytes > service->Info.MaxImageBytes - description->Offset) {',
        'new': 'false) {',
        'fails': ['display-images'],
    },
    'changed-repeat-accepted': {
        'file': 'image.c',
        'old': 'if (!__SameDescription(&image->Description, description)) {',
        'new': 'if (false && !__SameDescription(&image->Description, description)) {',
        'fails': ['display-images'],
    },
    'free-while-on-screen': {
        'file': 'image.c',
        'old': '        return;\n    }\n    if (image->ScanoutUses != 0) {\n        return;\n    }\n',
        'new': '        return;\n    }\n',
        'fails': ['display-lifetime'],
    },
    'failed-free-forgotten': {
        'file': 'image.c',
        'old': '              (uint32_t)(session - service->Sessions) + 1, status);\n        return status;\n    }\n',
        'new': '              (uint32_t)(session - service->Sessions) + 1, status);\n    }\n',
        'fails': ['display-images', 'display-lifetime'],
    },
    'released-at-presentation': {
        'file': 'state.c',
        'old': '    for (i = 0; i < taken; i++) {\n        list = &output->Lists[i];',
        'new': '    for (i = 0; i <= taken; i++) {\n        list = &output->Lists[i];',
        'fails': ['display-states'],
    },
    'presented-before-taken': {
        'file': 'state.c',
        'old': '    __AddList(slot, list);\n    __RecordPresent(',
        'new': ('    __AddList(slot, list);\n'
                '    (void)DisplayServiceListTaken(service, output, list->Sequence, 0);\n'
                '    __RecordPresent('),
        'fails': ['display-states'],
    },
    'presented-not-sent': {
        'file': 'state.c',
        'old': 'service->Events.Presented(list->Session->Caller.Endpoint, output, &reference, sequence, time);',
        'new': '(void)time;',
        'fails': ['display-states'],
    },
    'check-reaches-hardware': {
        'file': 'state.c',
        'old': '    return __CheckState(service, caller, session, output, state, &list);\n',
        'new': '    (void)list;\n    return DisplayStateApply(service, caller, session, output, state);\n',
        'fails': ['display-states'],
    },
    'second-list-accepted': {
        'file': 'state.c',
        'old': '    if (__HasPendingList(&service->Outputs[output])) {\n        return OS_EBUSY;\n    }\n',
        'new': '',
        'fails': ['display-states', 'display-lifetime'],
    },
    'failed-apply-recorded': {
        'file': 'state.c',
        'old': '        return status;\n    }\n    __AddList(slot, list);\n    return OS_EOK;\n',
        'new': ('        __AddList(slot, list);\n        return status;\n    }\n'
                '    __AddList(slot, list);\n    return OS_EOK;\n'),
        'fails': ['display-states', 'display-lifetime'],
    },
    'changed-present-repeat-accepted': {
        'file': 'state.c',
        'old': ('    if (output != last->Output || image->Slot != last->Image.Slot ||\n'
                '        image->Generation != last->Image.Generation || image->Type != last->Image.Type ||\n'
                '        renderPoint != last->RenderPoint) {'),
        'new': '    if ((output != last->Output && image->Slot != last->Image.Slot) || renderPoint != last->RenderPoint) {',
        'fails': ['display-states'],
    },
    'presented-for-released-image': {
        'file': 'state.c',
        'old': 'if (list->Image != NULL && list->Image->State == DisplayImageHeld &&',
        'new': 'if (list->Image != NULL &&',
        'fails': ['display-lifetime'],
    },
    'size-check-needs-both': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Width != mode->Width && image->Description.Height != mode->Height) {',
        'fails': ['display-states'],
    },
    'size-check-width-only': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Width != mode->Width) {',
        'fails': ['display-states'],
    },
    'size-check-height-only': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Height != mode->Height) {',
        'fails': ['display-states'],
    },
    'outputs-stay-on-at-end': {
        'file': 'session.c',
        'old': 'status = DisplayTurnOffSessionOutputs(service, session);',
        'new': 'status = OS_EOK;',
        'fails': ['display-lifetime'],
    },
    'share-repeat-makes-new': {
        'file': 'image.c',
        'old': '    if (image->Share == DisplayImageShared) {\n        *tokenOut = image->SharedToken;',
        'new': '    if (false) {\n        *tokenOut = image->SharedToken;',
        'fails': ['display-shares'],
    },
    'share-from-read-only': {
        'file': 'image.c',
        'old': ('    status = DisplayFindControlSession(service, caller, sessionRef, &session);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n'
                '    status = DisplayFindImage(service, session, imageRef, &image);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    // One shared token per image.'),
        'new': ('    status = DisplayFindSession(service, caller, sessionRef, &session);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n'
                '    status = DisplayFindImage(service, session, imageRef, &image);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
                '    // One shared token per image.'),
        'fails': ['display-shares'],
    },
    'failed-share-recorded': {
        'file': 'image.c',
        'old': ('        ERROR("display: the backend could not share image %u: %u", imageRef->Slot, status);\n'
                '        return status;'),
        'new': ('        ERROR("display: the backend could not share image %u: %u", imageRef->Slot, status);\n'
                '        image->Share = DisplayImageShared;\n        return status;'),
        'fails': ['display-shares'],
    },
    'share-kept-at-release': {
        'file': 'image.c',
        'old': ('    status = __UnshareImage(service, session, image);\n    if (status != OS_EOK) {\n'
                '        return;\n    }\n    if (image->ScanoutUses != 0) {'),
        'new': ('    status = OS_EOK;\n    if (status != OS_EOK) {\n'
                '        return;\n    }\n    if (image->ScanoutUses != 0) {'),
        'fails': ['display-shares'],
    },
    'freed-while-shared': {
        'file': 'image.c',
        'old': ('    status = __UnshareImage(service, session, image);\n    if (status != OS_EOK) {\n'
                '        return status;\n    }\n    status = service->Backend.Ops->DestroyImage('),
        'new': '    status = service->Backend.Ops->DestroyImage(',
        'fails': ['display-shares'],
    },
    'failed-unshare-forgotten': {
        'file': 'image.c',
        'old': ('(uint32_t)(session - service->Sessions) + 1, status);\n        return status;\n'
                '    }\n\n    // The service has no use for the token'),
        'new': ('(uint32_t)(session - service->Sessions) + 1, status);\n'
                '    }\n\n    // The service has no use for the token'),
        'fails': ['display-shares'],
    },
    'collect-skips-shown-unshare': {
        'file': 'image.c',
        'old': ('            status = __UnshareImage(service, session, image);\n'
                '            if (status != OS_EOK && firstError == OS_EOK) {\n'
                '                firstError = status;\n            }\n            continue;'),
        'new': '            continue;',
        'fails': ['display-shares'],
    },
    'share-calls-not-required': {
        'file': 'service.c',
        'old': '        ops->ShareImage == NULL || ops->UnshareImage == NULL ||\n',
        'new': '',
        'fails': ['display-shares'],
    },
    'slot-reused-while-draining': {
        'file': 'session.c',
        'old': '    if (session->ImageCount != 0) {\n        session->State = DisplaySessionStateDraining;',
        'new': '    if (false) {\n        session->State = DisplaySessionStateDraining;',
        'fails': ['display-lifetime'],
    },
    # The wait on rendering (stage 3 of docs/display-render-wait-design.md).
    'feature-bit-not-set': {
        'file': 'service.c',
        'old': '    if (backend->RenderSources != NULL) {\n        service->Info.Features |= DISPLAY_FEATURE_RENDER_WAIT;',
        'new': '    if (false) {\n        service->Info.Features |= DISPLAY_FEATURE_RENDER_WAIT;',
        'fails': ['display-sessions'],
    },
    'feature-bit-without-calls': {
        'file': 'service.c',
        'old': '    if (backend->RenderSources != NULL) {\n        service->Info.Features |= DISPLAY_FEATURE_RENDER_WAIT;',
        'new': '    if (true) {\n        service->Info.Features |= DISPLAY_FEATURE_RENDER_WAIT;',
        'fails': ['display-renders'],
    },
    'module-features-accepted': {
        'file': 'service.c',
        'old': '    if (info->Features != 0) {\n        return false;\n    }',
        'new': '',
        'fails': ['display-renders'],
    },
    'partial-render-calls-accepted': {
        'file': 'service.c',
        'old': 'return sources->Attach != NULL && sources->Read != NULL && sources->Destroy != NULL &&',
        'new': 'return sources->Attach != NULL &&',
        'fails': ['display-renders'],
    },
    'held-call-not-required': {
        'file': 'service.c',
        'old': ' &&\n           sources->PresentHeld != NULL;',
        'new': ';',
        'fails': ['display-renders'],
    },
    'version-two-refused': {
        'file': 'session.c',
        'old': 'version > DISPLAY_COMMON_VERSION ||',
        'new': 'version > DISPLAY_FIRST_VERSION ||',
        'fails': ['display-sessions', 'display-renders'],
    },
    'reopen-other-version-accepted': {
        'file': 'session.c',
        'old': 'if (session->Access != access || session->Version != version) {',
        'new': 'if (session->Access != access) {',
        'fails': ['display-renders'],
    },
    'version-one-may-wait': {
        'file': 'render.c',
        'old': '    if (session->Version < DISPLAY_RENDER_WAIT_VERSION) {\n        return OS_ENOTSUPPORTED;\n    }\n',
        'new': '    (void)session;\n',
        'fails': ['display-renders'],
    },
    'attach-without-share': {
        'file': 'render.c',
        'old': 'if (graphicsDeviceId == UUID_INVALID || image->Share != DisplayImageShared) {',
        'new': 'if (graphicsDeviceId == UUID_INVALID) {',
        'fails': ['display-renders'],
    },
    'attach-repeat-starts-again': {
        'file': 'render.c',
        'old': ('    if (image->Render.State == DisplayRenderSourceAttaching || '
                'image->Render.State == DisplayRenderSourceReady) {'),
        'new': '    if (false) {',
        'fails': ['display-renders'],
    },
    'attach-other-device-accepted': {
        'file': 'render.c',
        'old': '        if (image->Render.GraphicsDeviceId != graphicsDeviceId) {\n            return OS_EPROTOCOL;',
        'new': '        if (false) {\n            return OS_EPROTOCOL;',
        'fails': ['display-renders'],
    },
    'failed-attach-recorded': {
        'file': 'render.c',
        'old': ('              request.Image.ImageSlot, request.Image.SessionSlot, graphicsDeviceId, status);\n'
                '        return status;'),
        'new': ('              request.Image.ImageSlot, request.Image.SessionSlot, graphicsDeviceId, status);\n'
                '        image->Render.State = DisplayRenderSourceAttaching;\n        return status;'),
        'fails': ['display-renders'],
    },
    'stale-report-accepted': {
        'file': 'render.c',
        'old': '    if (image->State != DisplayImageHeld || image->Generation != key->Generation) {\n        return NULL;',
        'new': '    if (image->State != DisplayImageHeld) {\n        return NULL;',
        'fails': ['display-renders'],
    },
    'released-image-report-accepted': {
        'file': 'render.c',
        'old': '    if (image->State != DisplayImageHeld || image->Generation != key->Generation) {\n        return NULL;',
        'new': '    if (image->State == DisplayImageFree || image->Generation != key->Generation) {\n        return NULL;',
        'fails': ['display-renders'],
    },
    'second-report-accepted': {
        'file': 'render.c',
        'old': '    if (image->Render.State != DisplayRenderSourceAttaching) {\n        return NULL;',
        'new': '    if (false) {\n        return NULL;',
        'fails': ['display-renders'],
    },
    'late-source-kept': {
        'file': 'render.c',
        'old': ('                key->ImageSlot, key->SessionSlot);\n        if (source != NULL) {\n'
                '            service->Backend.RenderSources->Destroy(service->Backend.Device, source);\n        }'),
        'new': '                key->ImageSlot, key->SessionSlot);',
        'fails': ['display-renders'],
    },
    'ready-event-not-sent': {
        'file': 'render.c',
        'old': '    service->Events.RenderSourceReady(session->Caller.Endpoint, &reference, OS_EOK);',
        'new': '',
        'fails': ['display-renders'],
    },
    'empty-source-accepted': {
        'file': 'render.c',
        'old': '    if (status == OS_EOK && source == NULL) {',
        'new': '    if (false) {',
        'fails': ['display-renders'],
    },
    'render-point-zero-needs-source': {
        'file': 'render.c',
        'old': '    if (renderPoint == 0) {\n        return DisplayPresentGive(',
        'new': '    if (false) {\n        return DisplayPresentGive(',
        'fails': ['display-renders'],
    },
    'attaching-image-not-busy': {
        'file': 'render.c',
        'old': '    if (image->Render.State == DisplayRenderSourceAttaching) {\n        return OS_EBUSY;\n    }\n',
        'new': '',
        'fails': ['display-renders'],
    },
    'shown-before-point': {
        'file': 'render.c',
        'old': '    if (renderPoint <= progress.EndedThrough) {',
        'new': '    if (renderPoint <= progress.AcceptedThrough) {',
        'fails': ['display-renders'],
    },
    'point-above-accepted-held': {
        'file': 'render.c',
        'old': '    if (renderPoint > progress.AcceptedThrough) {\n        return OS_EINVALPARAMS;\n    }\n',
        'new': '',
        'fails': ['display-renders'],
    },
    'stopped-held-at-request': {
        'file': 'render.c',
        'old': ('    if (progress.State != DisplayRenderSessionOpen) {\n'
                '        __WarnShownEarly(service, session, image,'),
        'new': '    if (false) {\n        __WarnShownEarly(service, session, image,',
        'fails': ['display-renders'],
    },
    'hold-not-told': {
        'file': 'render.c',
        'old': '    service->Backend.RenderSources->PresentHeld(service->Backend.Device);\n',
        'new': '',
        'fails': ['display-renders'],
    },
    'held-told-when-shown': {
        'file': 'render.c',
        'old': '    if (renderPoint <= progress.EndedThrough) {\n',
        'new': ('    if (renderPoint <= progress.EndedThrough) {\n'
                '        service->Backend.RenderSources->PresentHeld(service->Backend.Device);\n'),
        'fails': ['display-renders'],
    },
    'held-given-before-point': {
        'file': 'render.c',
        'old': '    if (held->RenderPoint <= progress.EndedThrough) {',
        'new': '    if (held->RenderPoint <= progress.AcceptedThrough) {',
        'fails': ['display-renders'],
    },
    'stopped-waits-for-deadline': {
        'file': 'render.c',
        'old': ('    if (progress.State != DisplayRenderSessionOpen) {\n'
                '        __WarnShownEarly(service, held->Session,'),
        'new': '    if (false) {\n        __WarnShownEarly(service, held->Session,',
        'fails': ['display-renders'],
    },
    'deadline-ignored': {
        'file': 'render.c',
        'old': '    if (now >= held->Deadline) {',
        'new': '    if (false) {',
        'fails': ['display-renders'],
    },
    'deadline-from-zero': {
        'file': 'render.c',
        'old': '    if (held->Deadline == 0) {\n        held->Deadline = now + DISPLAY_RENDER_DEADLINE_NS;\n        return OS_EOK;\n    }\n',
        'new': '',
        'fails': ['display-renders'],
    },
    'warning-for-every-present': {
        'file': 'render.c',
        'old': '    if (image->Render.Warning == DisplayRenderWarned) {\n        return;\n    }\n',
        'new': '',
        'fails': ['display-renders'],
    },
    'render-generation-not-checked': {
        'file': 'render.c',
        'old': ('    if (progress.SessionGeneration != image->Render.SessionGeneration) {\n'
                '        return __FailSource('),
        'new': '    if (false) {\n        return __FailSource(',
        'fails': ['display-renders'],
    },
    'failed-source-keeps-other-outputs': {
        'file': 'render.c',
        'old': '        if (held == NULL || held->Image != image) {\n            continue;\n        }\n        status = DisplayGiveHeldList(',
        'new': '        if (held == NULL || held->Image != image || i != 0) {\n            continue;\n        }\n        status = DisplayGiveHeldList(',
        'fails': ['display-renders'],
    },
    'waiting-not-reported': {
        'file': 'render.c',
        'old': '            waiting = true;',
        'new': '',
        'fails': ['display-renders'],
    },
    'waiting-latest-deadline': {
        'file': 'render.c',
        'old': 'if (!waiting || held->Deadline < waitOut->Deadline) {',
        'new': 'if (!waiting || held->Deadline > waitOut->Deadline) {',
        'fails': ['display-renders'],
    },
    'held-not-pending': {
        'file': 'state.c',
        'old': ('        if (output->Lists[i].State == DisplayListPending ||\n'
                '            output->Lists[i].State == DisplayListWaitingRender) {'),
        'new': '        if (output->Lists[i].State == DisplayListPending) {',
        'fails': ['display-renders'],
    },
    'held-not-an-image-use': {
        'file': 'state.c',
        'old': '    slot->ListCount++;\n    DisplayImageUseBegin(entry->Image);',
        'new': '    slot->ListCount++;\n    entry->Image->ScanoutUses += 0;',
        'fails': ['display-renders'],
    },
    'held-sequence-at-hold': {
        'file': 'state.c',
        'old': '    entry->State = DisplayListWaitingRender;\n    entry->Sequence = 0;',
        'new': '    entry->State = DisplayListWaitingRender;\n    entry->Sequence = ++slot->LastSequence;',
        'fails': ['display-renders'],
    },
    'held-present-not-recorded': {
        'file': 'state.c',
        'old': '    DisplayImageUseBegin(entry->Image);\n    __RecordPresent(',
        'new': '    DisplayImageUseBegin(entry->Image);\n    if (false) __RecordPresent(',
        'fails': ['display-renders'],
    },
    'held-kept-after-close': {
        'file': 'state.c',
        'old': '        if (held != NULL && held->Session == session) {\n            DisplayDropHeldList(service, i);',
        'new': '        if (held != NULL && held->Session == NULL) {\n            DisplayDropHeldList(service, i);',
        'fails': ['display-renders'],
    },
    'list-taken-accepts-held': {
        'file': 'state.c',
        'old': 'if (slot->Lists[taken].Sequence == sequence && slot->Lists[taken].State == DisplayListPending) {',
        'new': 'if (slot->Lists[taken].Sequence == sequence && slot->Lists[taken].State != DisplayListActive) {',
        'fails': ['display-renders'],
    },
    'refused-held-kept': {
        'file': 'state.c',
        'old': '        DisplayDropHeldList(service, output);\n        return status;',
        'new': '        return status;',
        'fails': ['display-renders'],
    },
    'repeat-ignores-render-point': {
        'file': 'state.c',
        'old': ' ||\n        renderPoint != last->RenderPoint) {',
        'new': ') {\n        (void)renderPoint;',
        'fails': ['display-renders'],
    },
    'source-ends-at-release': {
        'file': 'image.c',
        'old': '    image->State = DisplayImageReleased;\n\n',
        'new': '    image->State = DisplayImageReleased;\n    DisplayRenderSourceEnd(service, image);\n\n',
        'fails': ['display-renders'],
    },
    'source-kept-after-free': {
        'file': 'image.c',
        'old': '    DisplayRenderSourceEnd(service, image);\n    image->State = DisplayImageFree;',
        'new': '    image->State = DisplayImageFree;',
        'fails': ['display-renders'],
    },
    # The session handle (docs/display-session-end-design.md, stage 1).
    'handle-not-made': {
        'file': 'session.c',
        'old': '    status = service->SessionHandles.Create(service->SessionHandles.Context, caller->Principal, &handle);',
        'new': '    status = OS_EOK;\n    handle = (struct DisplaySessionHandle) { 0 };',
        'fails': ['display-handles', 'display-renders'],
    },
    'handle-failure-ignored': {
        'file': 'session.c',
        'old': ('              (unsigned long long)caller->Principal, status);\n'
                '        return status;'),
        'new': ('              (unsigned long long)caller->Principal, status);\n'
                '        handle = (struct DisplaySessionHandle) { 0 };'),
        'fails': ['display-handles'],
    },
    'handle-for-endpoint': {
        'file': 'session.c',
        'old': 'service->SessionHandles.Create(service->SessionHandles.Context, caller->Principal, &handle);',
        'new': 'service->SessionHandles.Create(service->SessionHandles.Context, caller->Endpoint, &handle);',
        'fails': ['display-handles'],
    },
    'handle-not-kept': {
        'file': 'session.c',
        'old': '    session->Handle = handle;\n',
        'new': '',
        'fails': ['display-handles', 'display-renders'],
    },
    'repeat-without-token': {
        'file': 'session.c',
        'old': '        *tokenOut = session->Handle.Token;',
        'new': '        *tokenOut = (GrantToken_t) { 0 };',
        'fails': ['display-handles'],
    },
    'close-keeps-token': {
        'file': 'session.c',
        'old': '    __RevokeSessionToken(service, session);\n',
        'new': '    (void)__RevokeSessionToken;\n',
        'fails': ['display-handles', 'display-sessions'],
    },
    'revoke-before-outputs-off': {
        'file': 'session.c',
        'old': ('    session->State = DisplaySessionStateClosing;\n\n'
                '    // The outputs go off first.'),
        'new': ('    session->State = DisplaySessionStateClosing;\n'
                '    __RevokeSessionToken(service, session);\n\n'
                '    // The outputs go off first.'),
        'fails': ['display-handles'],
    },
    'handle-calls-optional': {
        'file': 'service.c',
        'old': 'return handles != NULL && handles->Create != NULL && handles->Revoke != NULL;',
        'new': 'return handles != NULL;',
        'fails': ['display-sessions'],
    },
    'handle-closed-ignored': {
        'file': 'service.c',
        'old': '        return DisplayCloseSessionSlot(service, session);',
        'new': '        return OS_EOK;',
        'fails': ['display-handles', 'display-renders'],
    },
    'handle-closed-any-session': {
        'file': 'service.c',
        'old': '        if (session->Handle.ResourceId != resourceId) {',
        'new': '        if (resourceId == UUID_INVALID) {',
        'fails': ['display-handles'],
    },
    'handle-closed-skips-closing': {
        'file': 'service.c',
        'old': ('        if (session->State != DisplaySessionStateOpen && session->State != DisplaySessionStateClosing) {\n'
                '            continue;\n'
                '        }\n'
                '        if (session->Handle.ResourceId != resourceId) {'),
        'new': ('        if (session->State != DisplaySessionStateOpen) {\n'
                '            continue;\n'
                '        }\n'
                '        if (session->Handle.ResourceId != resourceId) {'),
        'fails': ['display-handles'],
    },
    'handle-closed-reaches-draining': {
        'file': 'service.c',
        'old': ('        if (session->State != DisplaySessionStateOpen && session->State != DisplaySessionStateClosing) {\n'
                '            continue;\n'
                '        }\n'
                '        if (session->Handle.ResourceId != resourceId) {'),
        'new': ('        if (session->State == DisplaySessionStateFree) {\n'
                '            continue;\n'
                '        }\n'
                '        if (session->Handle.ResourceId != resourceId) {'),
        'fails': ['display-handles'],
    },
    'open-reply-without-token': {
        'file': 'requests.c',
        'old': '    *sessionOut = __DisplaySessionToWire(&session);\n    *tokenOut = wireToken;',
        'new': '    *sessionOut = __DisplaySessionToWire(&session);\n    (void)wireToken;\n    (void)tokenOut;',
        'fails': ['display-handles'],
    },
    'encoding-failure-keeps-session': {
        'file': 'requests.c',
        'old': '        closeStatus = DisplaySessionClose(request.Service, &request.Caller, &session);',
        'new': '        closeStatus = OS_EOK;',
        'fails': ['display-handles'],
    },
    # The display client of Mesa (librt/mesa/src/vali), the rules in the head
    # comments of vali_display.c, vali_display_service.c and
    # vali_display_event.c.
    'mesa-no-subscribe': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   status = vali_display_service_subscribe(display);\n   if (status != OS_EOK)\n      return status;\n',
        'new': '   status = OS_EOK;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-version-unchecked': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': 'if (info.CommonVersion < VALI_DISPLAY_VERSION) {',
        'new': 'if (false) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-render-wait-unchecked': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': 'if ((info.Features & VALI_DISPLAY_FEATURE_RENDER_WAIT) == 0) {',
        'new': 'if (false) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-handle-not-imported': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   status = OSHandleImport(&token, &display->session_handle);\n',
        'new': '   status = OS_EOK;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-import-failure-keeps-session': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      return answer;\n   }\n   display->stage = VALI_DISPLAY_STAGE_SESSION;\n',
        'new': '      return answer;\n   }\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-handle-kept-at-close': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      status = OSHandleRelease(&display->session_handle);\n',
        'new': '      status = OS_EOK;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-handle-kept-after-failed-close': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (display->stage >= VALI_DISPLAY_STAGE_OPEN) {',
        'new': '   if (display->stage >= VALI_DISPLAY_STAGE_OPEN && close_status == OS_EOK) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-stride-not-rounded': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   uint64_t stride = (row + alignment - 1) / alignment * alignment;',
        'new': '   uint64_t stride = row + 0 * alignment;',
        'fails': ['display-mesa-client'],
    },
    'mesa-pixels-not-mapped': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   image->pixels = SHMBuffer(&image->attachment);',
        'new': '   image->pixels = NULL;',
        'fails': ['display-mesa-client'],
    },
    'mesa-failed-map-keeps-image': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('   status = vali_display_image_map(image, &token, pixel_bytes);\n'
                '   if (status != OS_EOK) {\n'
                '      vali_display_create_give_back(display, &image->ref);'),
        'new': ('   status = vali_display_image_map(image, &token, pixel_bytes);\n'
                '   if (status != OS_EOK) {'),
        'fails': ['display-mesa-client'],
    },
    'mesa-creation-id-reused': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      /* The service may have made the image: the ID is never used again. */\n      display->next_creation_id++;',
        'new': '      /* The service may have made the image: the ID is never used again. */',
        'fails': ['display-mesa-client'],
    },
    'mesa-request-id-reused': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      /* The service may have taken the present: the ID is never used again. */\n      display->next_request_id++;',
        'new': '      /* The service may have taken the present: the ID is never used again. */',
        'fails': ['display-mesa-client'],
    },
    'mesa-request-id-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      return answer;\n   }\n   display->next_request_id++;\n   return OS_EOK;',
        'new': '      return answer;\n   }\n   return OS_EOK;',
        'fails': ['display-mesa-client'],
    },
    'mesa-attach-no-wait': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   return vali_display_wait_source(display, image, number, deadline);',
        'new': '   (void)vali_display_wait_source;\n   return OS_EOK;',
        'fails': ['display-mesa-client'],
    },
    'mesa-attach-ready-sent-again': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('   if (image->source == VALI_DISPLAY_SOURCE_READY &&\n'
                '       image->source_device == graphics_device_id)\n'
                '      return OS_EOK;\n'),
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-close-busy-not-retried': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (answer != OS_EBUSY) {\n         mesa_loge("vali-display: close answered status %u",',
        'new': '      if (true) {\n         mesa_loge("vali-display: close answered status %u",',
        'fails': ['display-mesa-client'],
    },
    'mesa-released-events-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   vali_display_drop_events(display, number);\n',
        'new': '   (void)vali_display_drop_events;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-repeated': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   "apply_state", VALI_DISPLAY_SEND_ONCE,',
        'new': '   "apply_state", VALI_DISPLAY_REPEAT,',
        'fails': ['display-mesa-client'],
    },
    'mesa-open-not-repeated': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   "open", VALI_DISPLAY_REPEAT,',
        'new': '   "open", VALI_DISPLAY_SEND_ONCE,',
        'fails': ['display-mesa-client'],
    },
    'mesa-create-not-repeated': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   "create_image", VALI_DISPLAY_REPEAT,',
        'new': '   "create_image", VALI_DISPLAY_SEND_ONCE,',
        'fails': ['display-mesa-client'],
    },
    'mesa-present-not-repeated': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   "present_rendered", VALI_DISPLAY_REPEAT,',
        'new': '   "present_rendered", VALI_DISPLAY_SEND_ONCE,',
        'fails': ['display-mesa-client'],
    },
    'mesa-repeated-release-fails': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   if (status == OS_ENOENT && attempts > 1) {',
        'new': '   if (status == OS_ENOENT && attempts > 2) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-sent-after-deadline': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   if (passed) {\n      *attempt = VALI_DISPLAY_LATE;\n      return OS_EOK;\n   }\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-late-reply-repeated': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   *attempt = passed ? VALI_DISPLAY_LATE : VALI_DISPLAY_LOST;',
        'new': '   *attempt = passed ? VALI_DISPLAY_LOST : VALI_DISPLAY_LOST;',
        'fails': ['display-mesa-client'],
    },
    'mesa-events-dropped-during-reply': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   *attempt = VALI_DISPLAY_ANSWERED;\n',
        'new': '   *attempt = VALI_DISPLAY_ANSWERED;\n   display->events.count = 0;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-newest-event-first': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '   *event = events->entries[events->first];',
        'new': '   *event = events->entries[(events->first + events->count - 1) % VALI_DISPLAY_EVENTS];',
        'fails': ['display-mesa-client'],
    },
    'mesa-lost-events-silent': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '      events->state = VALI_DISPLAY_EVENTS_LOST;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-drain-reads-nothing': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': ('      status = vali_display_event_receive(display, deadline);\n'
                '      if (status != OS_EOK)\n'
                '         return status;\n'
                '      if (display->events.count != 0)\n'
                '         continue;\n'),
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-wait-ends-early': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '      if (passed)\n         return OS_ETIMEOUT;\n   }\n}',
        'new': '      (void)passed;\n      return OS_ETIMEOUT;\n   }\n}',
        'fails': ['display-mesa-client'],
    },
    'mesa-take-does-not-wrap': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '   events->first = (events->first + 1) % VALI_DISPLAY_EVENTS;',
        'new': '   events->first = events->first + 1;',
        'fails': ['display-mesa-client'],
    },
    'mesa-keep-does-not-wrap': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '   events->entries[(events->first + events->count) % VALI_DISPLAY_EVENTS] =',
        'new': '   events->entries[events->first + events->count] =',
        'fails': ['display-mesa-client'],
    },
    'mesa-other-output-kept': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '   if (image == NULL || output != VALI_DISPLAY_OUTPUT) {',
        'new': '   if (image == NULL) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-generation-not-compared': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '          left->Generation == right->Generation &&\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-close-failure-hidden': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('         mesa_loge("vali-display: close answered status %u",\n'
                '                   (unsigned)answer);\n'
                '         return answer;'),
        'new': ('         mesa_loge("vali-display: close answered status %u",\n'
                '                   (unsigned)answer);\n'
                '         return OS_EOK;'),
        'fails': ['display-mesa-client'],
    },
    'mesa-alignment-unchecked': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (info.StrideAlignment == 0) {',
        'new': '   if (false) {',
        'fails': ['display-mesa-client'],
    },
    'mesa-ready-only-while-attaching': {
        'source': 'vali',
        'file': 'vali_display_event.c',
        'old': '   if (image == NULL) {\n      mesa_logd("vali-display: render_source_ready',
        'new': '   if (image == NULL || image->source != VALI_DISPLAY_SOURCE_ATTACHING) {\n      mesa_logd("vali-display: render_source_ready',
        'fails': ['display-mesa-client'],
    },
}


def run(command, log, cwd=None):
    """Runs a command with its output in log. Returns True on success."""
    with open(log, 'a') as output:
        output.write('$ ' + ' '.join(str(part) for part in command) + '\n')
        output.flush()
        result = subprocess.run([str(part) for part in command], cwd=cwd, stdout=output,
                                stderr=subprocess.STDOUT, timeout=900)
    return result.returncode == 0


def configure(build, library, vali, log):
    command = ['cmake', '-S', HARNESS, '-B', build, '-DCMAKE_BUILD_TYPE=Debug',
               '-DCMAKE_C_COMPILER=' + os.environ.get('CC', 'clang'),
               '-DCMAKE_C_FLAGS=' + SANITIZERS, '-DDISPLAY_COMMON_DIR=' + str(library),
               '-DVALI_DIR=' + str(vali)]
    if not run(command, log):
        raise RuntimeError('configuring the harness failed, see ' + str(log))


def build_and_test(build, log):
    """Builds the harness and runs every test.
    Returns None when the build failed, otherwise the names of the failed tests."""
    if not run(['cmake', '--build', build, '-j4'], log):
        return None
    failed = []
    for test in TESTS:
        if not run(['ctest', '--test-dir', build, '-R', '^' + test + '$', '--output-on-failure'], log):
            failed.append(test)
    return failed


def generate_contracts(output):
    """Generates the display and process contracts for the cross-compilation."""
    generated = output / 'generated'
    generated.mkdir(exist_ok=True)
    for contract in (ROOT / 'protocols/contracts/display.gr', ROOT / 'protocols/process.gr'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(contract), '--out', str(generated),
                        '--lang-c', '--client', '--server'], check=True, capture_output=True)
    return generated


def cross_compile(output):
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if not Path(compiler).exists():
        print('Vali compiler not found, cross-compilation skipped:', compiler, flush=True)
        return
    generated = generate_contracts(output)
    includes = ['-isystem', str(generated), '-I', str(LIBRARY / 'include'), '-I', str(LIBRARY)]
    for include in ('librt/libc/include', 'librt/libos/include', 'librt/libgracht/include'):
        includes += ['-I', str(ROOT / include)]
    sources = sorted(LIBRARY.glob('*.c'))
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [compiler, '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions',
                 '-ffreestanding', '-nostdlibinc', '-DMOLLENOS', '-O2', '-Wall', '-Wextra', '-Werror']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in sources:
            subprocess.run(flags + includes + ['-c', str(source), '-o', str(output / (source.stem + '.o'))],
                           check=True)
        print('display-common production compilation:', arch, 'passed', flush=True)


def mutation_check(work):
    mutants = {key: work / ('mutant-' + key) for key in SOURCES}
    build = work / 'mutant-build'
    log = work / 'mutations.log'
    for key, directory in SOURCES.items():
        shutil.copytree(directory, mutants[key])
    configure(build, mutants['display-common'], mutants['vali'], log)
    for name, mutation in MUTATIONS.items():
        key = mutation.get('source', 'display-common')
        source = SOURCES[key] / mutation['file']
        text = source.read_text()
        assert text.count(mutation['old']) == 1, name
        # Every file of both copies is written again, so the build sees each
        # one as changed and no fault stays behind from the mutation before.
        for original_key, directory in SOURCES.items():
            for original in directory.iterdir():
                if original.is_file():
                    shutil.copyfile(original, mutants[original_key] / original.name)
        (mutants[key] / mutation['file']).write_text(text.replace(mutation['old'], mutation['new']))
        failed = build_and_test(build, log)
        if failed is None:
            raise RuntimeError('the mutation ' + name + ' did not build, see ' + str(log))
        missed = [test for test in mutation['fails'] if test not in failed]
        if missed:
            raise RuntimeError('Undetected regression ' + name + ' in ' + ', '.join(missed))
        print('Rejected mutation:', name, '(failed: ' + ', '.join(failed) + ')', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--work', type=Path)
    args = parser.parse_args()

    if args.work is not None:
        args.work.mkdir(parents=True)
        work = args.work.resolve()
        cleanup = None
    else:
        cleanup = tempfile.TemporaryDirectory(prefix='vali-display-')
        work = Path(cleanup.name)
    try:
        cross_compile(work)
        log = work / 'tree.log'
        configure(work / 'tree-build', LIBRARY, VALI, log)
        failed = build_and_test(work / 'tree-build', log)
        if failed is None or failed:
            raise RuntimeError('display tests failed, see ' + str(log))
        print('display tests passed:', ', '.join(TESTS), flush=True)
        if args.mutation_check:
            mutation_check(work)
    finally:
        if cleanup is not None:
            cleanup.cleanup()


if __name__ == '__main__':
    main()
