"""Check ddk-display (librt/libddk/display) and the display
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
LIBRARY = ROOT / 'librt/libddk/display'
# The display client of Mesa. A fault with 'source': 'vali' goes into a copy
# of this directory, which the harness option VALI_DIR points at.
VALI = ROOT / 'librt/mesa/src/vali'
SOURCES = {'display-common': LIBRARY, 'vali': VALI}

SANITIZERS = ('-fsanitize=address,undefined -fno-sanitize=function '
              '-fno-sanitize-recover=all -fno-omit-frame-pointer')

TESTS = ('display-sessions', 'display-images', 'display-states', 'display-lifetime', 'display-shares',
         'display-renders', 'display-handles', 'display-console', 'display-no-console', 'display-cursor',
         'display-mesa-client')

# Each fault: the file of display-common, or of the display client with
# 'source': 'vali', the text to replace (found exactly once), the new text,
# and the tests that must fail.
MUTATIONS = {
    'second-control-session': {
        'file': 'session.c',
        'old': '} else if (__HoldsAccess(session, access)) {',
        'new': '} else if (false && __HoldsAccess(session, access)) {',
        'fails': ['display-sessions', 'display-lifetime', 'display-console'],
    },
    'control-check-ignored': {
        'file': 'session.c',
        'old': 'return service->Control.Check(service->Control.Context, caller);',
        'new': 'return OS_EOK;',
        'fails': ['display-sessions'],
    },
    'capability-check-allows-all': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & capability) != capability) {',
        'new': 'if (capability == 0) {',
        'fails': ['display-sessions'],
    },
    'capability-check-any-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & capability) != capability) {',
        'new': 'if (capability == 0 || caller->Capabilities == 0) {',
        'fails': ['display-sessions'],
    },
    'capability-check-other-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & capability) != capability) {',
        'new': 'if (capability == 0 || !(caller->Capabilities & CAPABILITY_BOOT_VIDEO)) {',
        'fails': ['display-sessions'],
    },
    'capability-refusal-status': {
        'file': 'protocol.c',
        'old': ('                (unsigned long long)caller->Principal, name);\n'
                '        return OS_EPERMISSIONS;'),
        'new': ('                (unsigned long long)caller->Principal, name);\n'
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
    'console-may-control': {
        'file': 'session.c',
        'old': '    if (session->Access != DisplaySessionControl) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-console'],
    },
    'read-only-may-make-images': {
        'file': 'session.c',
        'old': 'if (session->Access == DisplaySessionReadOnly) {',
        'new': 'if (false) {',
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
        'old': '    return __CheckState(service, session, output, state, &list);\n',
        'new': '    (void)list;\n    return DisplayStateApply(service, caller, sessionRef, output, state);\n',
        'fails': ['display-states'],
    },
    'second-list-accepted': {
        'file': 'state.c',
        'old': '    if (DisplayHasPendingList(&service->Outputs[output])) {\n        return OS_EBUSY;\n    }\n',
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
    # The list number and the stopped output (S9 and S3 of
    # docs/display-mode-setting-design.md).
    'list-number-ignored': {
        'file': 'state.c',
        'old': 'if (state->ListNumber != info.ListNumber) {',
        'new': 'if (false) {',
        'fails': ['display-states', 'display-mesa-client'],
    },
    'list-number-newer-accepted': {
        'file': 'state.c',
        'old': 'if (state->ListNumber != info.ListNumber) {',
        'new': 'if (state->ListNumber < info.ListNumber) {',
        'fails': ['display-states'],
    },
    'list-number-only-version-3': {
        'file': 'state.c',
        'old': 'if (state->ListNumber != info.ListNumber) {',
        'new': 'if (session->Version == DISPLAY_COMMON_VERSION && state->ListNumber != info.ListNumber) {',
        'fails': ['display-states'],
    },
    'list-number-zero-accepted': {
        'file': 'state.c',
        'old': 'if (state->ListNumber != info.ListNumber) {',
        'new': 'if (state->ListNumber != 0 && state->ListNumber != info.ListNumber) {',
        'fails': ['display-states'],
    },
    'list-number-in-off-state': {
        'file': 'state.c',
        'old': 'if (state->Mode != 0 || state->ListNumber != 0 || ',
        'new': 'if (state->Mode != 0 || ',
        'fails': ['display-states'],
    },
    'list-number-not-answered': {
        'file': 'requests.c',
        'old': '        response.ListNumber = info.ListNumber;\n',
        'new': '',
        'fails': ['display-sessions', 'display-mesa-client'],
    },
    'list-number-not-read': {
        'file': 'protocol_private.h',
        'old': '        .ListNumber = state->ListNumber,\n',
        'new': '',
        'fails': ['display-states'],
    },
    'mode-index-not-checked': {
        'file': 'state.c',
        'old': 'if (index >= info->ModeCount) {',
        'new': 'if (false && index >= info->ModeCount) {',
        'fails': ['display-states', 'display-sessions'],
    },
    'stopped-lists-kept': {
        'file': 'state.c',
        'old': '    __DropOlderLists(service, slot, slot->ListCount);\n',
        'new': '',
        'fails': ['display-states'],
    },
    'stopped-without-released': {
        'file': 'state.c',
        'old': '    __DropOlderLists(service, slot, slot->ListCount);\n',
        'new': '    slot->ListCount = 0;\n',
        'fails': ['display-states'],
    },
    'stopped-keeps-newest': {
        'file': 'state.c',
        'old': '    __DropOlderLists(service, slot, slot->ListCount);\n',
        'new': '    __DropOlderLists(service, slot, slot->ListCount == 0 ? 0 : slot->ListCount - 1);\n',
        'fails': ['display-states'],
    },
    'stopped-restarts-sequence': {
        'file': 'state.c',
        'old': '    __DropOlderLists(service, slot, slot->ListCount);\n',
        'new': '    __DropOlderLists(service, slot, slot->ListCount);\n    slot->LastSequence = 0;\n',
        'fails': ['display-states', 'display-renders'],
    },
    # The console session (C1 to C4 of docs/display-console-design.md).
    'console-with-control': {
        'file': 'session.c',
        'old': '        case DISPLAY_OPEN_CONSOLE:\n',
        'new': '        case DISPLAY_OPEN_CONSOLE:\n        case DISPLAY_OPEN_CONTROL | DISPLAY_OPEN_CONSOLE:\n',
        'fails': ['display-console'],
    },
    'unknown-flag-accepted': {
        'file': 'session.c',
        'old': '        default:\n            return OS_ENOTSUPPORTED;',
        'new': '        default:\n            *accessOut = DisplaySessionReadOnly;\n            return OS_EOK;',
        'fails': ['display-sessions', 'display-console'],
    },
    'console-asks-the-control-check': {
        'file': 'session.c',
        'old': 'return service->Control.CheckConsole(service->Control.Context, caller);',
        'new': 'return service->Control.Check(service->Control.Context, caller);',
        'fails': ['display-console'],
    },
    'console-check-ignored': {
        'file': 'session.c',
        'old': 'return service->Control.CheckConsole(service->Control.Context, caller);',
        'new': 'return OS_EOK;',
        'fails': ['display-console'],
    },
    'console-check-not-required': {
        'file': 'service.c',
        'old': '        control->CheckConsole == NULL || ',
        'new': '        ',
        'fails': ['display-console'],
    },
    'console-with-control-capability': {
        'file': 'protocol.c',
        'old': 'return __CheckCapability(caller, CAPABILITY_DISPLAY_CONSOLE, "display-console");',
        'new': 'return __CheckCapability(caller, CAPABILITY_DISPLAY_CONTROL, "display-control");',
        'fails': ['display-console'],
    },
    'control-with-console-capability': {
        'file': 'protocol.c',
        'old': 'return __CheckCapability(caller, CAPABILITY_DISPLAY_CONTROL, "display-control");',
        'new': 'return __CheckCapability(caller, CAPABILITY_DISPLAY_CONSOLE, "display-console");',
        'fails': ['display-sessions', 'display-console'],
    },
    'second-console-session': {
        'file': 'session.c',
        'old': 'if (access == DisplaySessionReadOnly || session->Access != access) {',
        'new': 'if (access != DisplaySessionControl || session->Access != access) {',
        'fails': ['display-console'],
    },
    'console-keeps-control-out': {
        'file': 'session.c',
        'old': 'if (access == DisplaySessionReadOnly || session->Access != access) {',
        'new': 'if (access == DisplaySessionReadOnly || session->Access == DisplaySessionReadOnly) {',
        'fails': ['display-console'],
    },
    'closing-session-gives-access-up': {
        'file': 'session.c',
        'old': 'return session->State == DisplaySessionStateOpen || session->State == DisplaySessionStateClosing;',
        'new': 'return session->State == DisplaySessionStateOpen;',
        'fails': ['display-console', 'display-lifetime'],
    },
    'console-third-image': {
        'file': 'image.c',
        'old': 'return DISPLAY_CONSOLE_IMAGES;',
        'new': 'return service->Info.MaxImagesPerSession;',
        'fails': ['display-console'],
    },
    'console-image-limit-for-all': {
        'file': 'image.c',
        'old': 'if (session->Access == DisplaySessionConsole && ',
        'new': 'if (session != NULL && ',
        'fails': ['display-console', 'display-images'],
    },
    'console-applies-as-control': {
        'file': 'state.c',
        'old': 'if (session->Access == DisplaySessionConsole) {',
        'new': 'if (false) {',
        'fails': ['display-console'],
    },
    'console-state-not-shown-at-once': {
        'file': 'console.c',
        'old': '    status = DisplayConsoleShow(service, output);\n    if (status == OS_EOK) {',
        'new': '    status = OS_EOK;\n    if (status == OS_EOK) {',
        'fails': ['display-console'],
    },
    'console-over-control': {
        'file': 'console.c',
        'old': 'if (output->Console.State != DisplayConsoleWaiting || output->ControlledBy != NULL) {',
        'new': 'if (output->Console.State != DisplayConsoleWaiting) {',
        'fails': ['display-console'],
    },
    'console-shown-while-its-session-ends': {
        'file': 'console.c',
        'old': 'return output->Console.List.Session->State == DisplaySessionStateOpen;',
        'new': 'return true;',
        'fails': ['display-console'],
    },
    'console-does-not-wait': {
        'file': 'console.c',
        'old': 'if (!DisplayConsoleIsDue(slot) || DisplayHasPendingList(slot)) {',
        'new': 'if (!DisplayConsoleIsDue(slot)) {',
        'fails': ['display-console'],
    },
    'console-waits-forever': {
        'file': 'service.c',
        'old': 'status = DisplayConsoleShow(service, i);',
        'new': 'status = OS_EOK;',
        'fails': ['display-console'],
    },
    'console-old-list-shown': {
        'file': 'console.c',
        'old': 'if (console->ListNumber != info.ListNumber) {',
        'new': 'if (false) {',
        'fails': ['display-console'],
    },
    'console-list-number-not-stored': {
        'file': 'console.c',
        'old': '    slot->Console.ListNumber = listNumber;\n',
        'new': '    (void)listNumber;\n',
        'fails': ['display-console'],
    },
    'console-failed-describe-hidden': {
        'file': 'console.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        console->State = DisplayConsoleFailed;\n'
                '        return status;\n'
                '    }\n\n'
                '    // The mode index'),
        'new': ('    if (status != OS_EOK) {\n'
                '        console->State = DisplayConsoleFailed;\n'
                '        return OS_EOK;\n'
                '    }\n\n'
                '    // The mode index'),
        'fails': ['display-console'],
    },
    'console-failed-start-repeated': {
        'file': 'console.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        console->State = DisplayConsoleFailed;\n'
                '        return status;\n'
                '    }\n'
                '    console->State = DisplayConsoleGiven;'),
        'new': ('    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    console->State = DisplayConsoleGiven;'),
        'fails': ['display-console'],
    },
    'console-given-again': {
        'file': 'console.c',
        'old': '    console->State = DisplayConsoleGiven;\n',
        'new': '',
        'fails': ['display-console'],
    },
    'console-failed-never-tried-again': {
        'file': 'console.c',
        'old': 'if (output->Console.State == DisplayConsoleFailed) {',
        'new': 'if (false) {',
        'fails': ['display-console'],
    },
    'console-refused-state-kept': {
        'file': 'console.c',
        'old': '    slot->Console = previous;\n',
        'new': '    (void)previous;\n',
        'fails': ['display-console'],
    },
    'console-state-before-failed-start-kept': {
        'file': 'console.c',
        'old': '    if (slot->ListCount == 0) {\n        slot->Console.State = DisplayConsoleNone;\n    }\n',
        'new': '',
        'fails': ['display-console'],
    },
    # update_rows, and the backend kind of the display that needs it.
    'rows-from-the-control-session': {
        'file': 'console.c',
        'old': '    if (session->Access != DisplaySessionConsole) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-console'],
    },
    'rows-of-a-list-not-taken': {
        'file': 'console.c',
        'old': 'output->Lists[0].State == DisplayListActive &&\n           output->Lists[0].Image == image;',
        'new': 'output->Lists[0].Image == image;',
        'fails': ['display-console'],
    },
    'rows-of-any-image': {
        'file': 'console.c',
        'old': ' &&\n           output->Lists[0].Image == image;',
        'new': ' &&\n           (output->Lists[0].Image == image || true);',
        'fails': ['display-console'],
    },
    'rows-of-the-newest-list': {
        'file': 'console.c',
        'old': 'output->Lists[0].Image == image;',
        'new': 'output->Lists[output->ListCount - 1].Image == image;',
        'fails': ['display-console'],
    },
    'rows-none': {
        'file': 'console.c',
        'old': 'if (rowCount == 0 || rowCount > image->Description.Height ||',
        'new': 'if (rowCount > image->Description.Height ||',
        'fails': ['display-console'],
    },
    'rows-more-than-the-image': {
        'file': 'console.c',
        'old': 'if (rowCount == 0 || rowCount > image->Description.Height ||',
        'new': 'if (rowCount == 0 ||',
        'fails': ['display-console'],
    },
    'rows-past-the-end': {
        'file': 'console.c',
        'old': 'firstRow > image->Description.Height - rowCount) {',
        'new': 'firstRow >= image->Description.Height) {',
        'fails': ['display-console'],
    },
    'rows-last-one-refused': {
        'file': 'console.c',
        'old': 'firstRow > image->Description.Height - rowCount) {',
        'new': 'firstRow >= image->Description.Height - rowCount) {',
        'fails': ['display-console'],
    },
    'rows-on-the-first-output-only': {
        'file': 'console.c',
        'old': '            shownOn++;\n',
        'new': '            shownOn++;\n            break;\n',
        'fails': ['display-console'],
    },
    'rows-dropped-without-the-bit-as-an-error': {
        'file': 'console.c',
        'old': '    if (ops->UpdateRows == NULL) {\n        return OS_EOK;',
        'new': '    if (ops->UpdateRows == NULL) {\n        return OS_ENOTSUPPORTED;',
        'fails': ['display-console'],
    },
    'rows-bit-never-set': {
        'file': 'service.c',
        'old': '    if (backend->Ops->UpdateRows != NULL) {',
        'new': '    if (false) {',
        'fails': ['display-console'],
    },
    'rows-bit-always-set': {
        'file': 'service.c',
        'old': '    if (backend->Ops->UpdateRows != NULL) {',
        'new': '    if (true) {',
        'fails': ['display-console', 'display-sessions', 'display-renders'],
    },
    'rows-every-refusal-logged': {
        'file': 'requests.c',
        'old': '    WARNING_ONCE(display_update_rows, ',
        'new': '    WARNING(',
        'fails': ['display-console'],
    },
    'rows-refusal-not-logged': {
        'file': 'requests.c',
        'old': '        __LogRefusedRows(status);\n',
        'new': '        (void)__LogRefusedRows;\n',
        'fails': ['display-console'],
    },
    'rows-late-call-warned': {
        'file': 'requests.c',
        'old': '    if (status == OS_ENOENT || status == OS_EBUSY) {',
        'new': '    if (false) {',
        'fails': ['display-console'],
    },
    'rows-lock-kept': {
        'file': 'requests.c',
        'old': ('&session, &image, firstRow, rowCount);\n'
                '        DisplayRequestEnd(&request);\n'),
        'new': '&session, &image, firstRow, rowCount);\n',
        'fails': ['display-console'],
    },
    'firmware-kind-refused': {
        'file': 'service.c',
        'old': 'info->Backend > DisplayBackendVirtioGpu) {',
        'new': 'info->Backend > DisplayBackendFirmware) {',
        'fails': ['display-sessions'],
    },
    'unknown-kind-accepted': {
        'file': 'service.c',
        'old': 'info->Backend > DisplayBackendVirtioGpu) {',
        'new': 'info->Backend > DisplayBackendVirtioGpu + 1) {',
        'fails': ['display-sessions'],
    },
    'cursor-partial-ops-accepted': {
        'file': 'service.c',
        'old': 'if ((ops->SetCursor == NULL) != (ops->MoveCursor == NULL)) {',
        'new': 'if (false) {',
        'fails': ['display-sessions'],
    },
    'cursor-feature-missing': {
        'file': 'service.c',
        'old': 'service->Info.Features |= DISPLAY_FEATURE_CURSOR;',
        'new': '(void)service;',
        'fails': ['display-cursor'],
    },
    'cursor-hotspot-unchecked': {
        'file': 'state.c',
        'old': 'if (hotX >= DISPLAY_CURSOR_WIDTH || hotY >= DISPLAY_CURSOR_HEIGHT) {',
        'new': 'if (false) {',
        'fails': ['display-cursor'],
    },
    'cursor-replace-same-drops-use': {
        'file': 'state.c',
        'old': ('    DisplayImageUseBegin(newImage);\n'
                '    oldSession = slot->CursorSession;\n'
                '    oldImage = slot->CursorImage;\n'
                '    slot->CursorState = DisplayCursorActive;\n'
                '    slot->CursorSession = session;\n'
                '    slot->CursorImage = newImage;\n'
                '    if (oldImage != NULL) {\n'
                '        DisplayImageUseEnd(service, oldSession, oldImage);\n'
                '    }'),
        'new': ('    oldSession = slot->CursorSession;\n'
                '    oldImage = slot->CursorImage;\n'
                '    if (oldImage != NULL) {\n'
                '        DisplayImageUseEnd(service, oldSession, oldImage);\n'
                '    }\n'
                '    DisplayImageUseBegin(newImage);\n'
                '    slot->CursorState = DisplayCursorActive;\n'
                '    slot->CursorSession = session;\n'
                '    slot->CursorImage = newImage;'),
        'fails': ['display-cursor'],
    },
    'cursor-not-cleared-on-close': {
        'file': 'state.c',
        'old': '    status = DisplayClearSessionCursors(service, session);\n',
        'new': '    status = OS_EOK;\n',
        'fails': ['display-cursor'],
    },
    'console-forgotten-behind-client': {
        'file': 'state.c',
        'old': '    output->ListCount++;\n    DisplayConsoleOffScreen(output);\n',
        'new': '    output->ListCount++;\n',
        'fails': ['display-console'],
    },
    'console-forgotten-after-stop': {
        'file': 'state.c',
        'old': '    __DropOlderLists(service, slot, slot->ListCount);\n    DisplayConsoleOffScreen(slot);\n',
        'new': '    __DropOlderLists(service, slot, slot->ListCount);\n',
        'fails': ['display-console'],
    },
    'console-after-failed-start-of-control': {
        'file': 'state.c',
        'old': 'if (status != OS_EOK && service->Outputs[output].ListCount != 0) {',
        'new': 'if (status != OS_EOK) {',
        'fails': ['display-console'],
    },
    'console-stuck-after-refused-list-of-control': {
        'file': 'state.c',
        'old': 'if (status != OS_EOK && service->Outputs[output].ListCount != 0) {',
        'new': 'if (false) {',
        'fails': ['display-console'],
    },
    'console-over-off-of-control': {
        'file': 'state.c',
        'old': '    service->Outputs[output].ControlledBy = session;\n    return status;\n',
        'new': ('    if (list.Image != NULL) {\n        service->Outputs[output].ControlledBy = session;\n    }\n'
                '    return status;\n'),
        'fails': ['display-console'],
    },
    'console-after-an-off-list': {
        'file': 'state.c',
        'old': '    if (DisplayConsoleIsDue(slot)) {\n        status = DisplayConsoleGive(',
        'new': '    if (false) {\n        status = DisplayConsoleGive(',
        'fails': ['display-console'],
    },
    'console-not-back-after-off': {
        'file': 'state.c',
        'old': ('        status = DisplayConsoleShow(service, output);\n'
                '        if (status != OS_EOK) {\n'
                '            WARNING('),
        'new': ('        status = OS_EOK;\n'
                '        if (status != OS_EOK) {\n'
                '            WARNING('),
        'fails': ['display-console'],
    },
    'client-stays-after-refused-console': {
        'file': 'state.c',
        'old': '        if (slot->ListCount == 0) {\n            return OS_EOK;\n        }\n',
        'new': '        return OS_EOK;\n',
        'fails': ['display-console'],
    },
    'off-list-after-stopped-console': {
        'file': 'state.c',
        'old': '        if (slot->ListCount == 0) {\n            return OS_EOK;\n        }\n',
        'new': '',
        'fails': ['display-console'],
    },
    'off-list-given-twice': {
        'file': 'state.c',
        'old': 'if (newest == NULL || newest->Session != session) {\n        status',
        'new': 'if (newest == NULL || (newest->Session != session && newest->Session != NULL)) {\n        status',
        'fails': ['display-no-console', 'display-console'],
    },
    'control-outlives-session': {
        'file': 'console.c',
        'old': '    output->ControlledBy = NULL;\n',
        'new': '',
        'fails': ['display-console'],
    },
    'console-hidden-by-any-session': {
        'file': 'console.c',
        'old': '    if (output->ControlledBy != session) {\n        return;\n    }\n',
        'new': '    (void)session;\n',
        'fails': ['display-console'],
    },
    'console-state-with-released-image': {
        'file': 'console.c',
        'old': 'if (console->State != DisplayConsoleNone && console->List.Image == image) {',
        'new': 'if (image == NULL) {',
        'fails': ['display-console'],
    },
    'console-state-lost-with-any-image': {
        'file': 'console.c',
        'old': 'if (console->State != DisplayConsoleNone && console->List.Image == image) {',
        'new': 'if (image != NULL) {',
        'fails': ['display-console'],
    },
    'console-off-keeps-picture': {
        'file': 'console.c',
        'old': 'if (newest != NULL && newest->Session == session) {',
        'new': 'if (false && newest != NULL && newest->Session == session) {',
        'fails': ['display-console'],
    },
    'console-off-turns-client-off': {
        'file': 'console.c',
        'old': 'if (newest != NULL && newest->Session == session) {',
        'new': 'if (newest != NULL && session != NULL) {',
        'fails': ['display-console'],
    },
    'console-off-does-not-wait': {
        'file': 'console.c',
        'old': '        if (DisplayHasPendingList(slot)) {\n            return OS_EBUSY;\n        }\n',
        'new': '',
        'fails': ['display-console'],
    },
    'console-off-keeps-state': {
        'file': 'console.c',
        'old': '    slot->Console.State = DisplayConsoleNone;\n    return OS_EOK;\n',
        'new': '    return OS_EOK;\n',
        'fails': ['display-console'],
    },
    'no-room-for-both-ends': {
        'file': 'private.h',
        'old': '#define DISPLAY_OUTPUT_LISTS 4U',
        'new': '#define DISPLAY_OUTPUT_LISTS 3U',
        'fails': ['display-console'],
    },
    'present-over-another-session': {
        'file': 'state.c',
        'old': 'if (newest == NULL || newest->Image == NULL || newest->Session != session) {',
        'new': 'if (newest == NULL || newest->Image == NULL) {',
        'fails': ['display-console'],
    },
    # The module lock around every request (S4 of
    # docs/display-mode-setting-design.md).
    'request-without-lock': {
        'file': 'protocol.c',
        'old': ('    usched_mtx_lock(lock);\n'
                '    status = __CheckRequest(message, requestOut);\n'),
        'new': ('    status = __CheckRequest(message, requestOut);\n'
                '    usched_mtx_lock(lock);\n'),
        'fails': ['display-sessions'],
    },
    'refused-request-keeps-lock': {
        'file': 'protocol.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        usched_mtx_unlock(lock);\n'
                '        return status;\n'
                '    }\n'
                '    requestOut->Lock'),
        'new': ('    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    requestOut->Lock'),
        'fails': ['display-sessions'],
    },
    'answer-sent-with-lock': {
        'file': 'requests.c',
        'old': ('        status = DisplayStateApply(request.Service, &request.Caller, &session, output, &state);\n'
                '        DisplayRequestEnd(&request);\n'
                '    }\n'
                '    __CheckAnswer("apply_state", ctt_display_apply_state_response(message, status));\n'),
        'new': ('        status = DisplayStateApply(request.Service, &request.Caller, &session, output, &state);\n'
                '    }\n'
                '    __CheckAnswer("apply_state", ctt_display_apply_state_response(message, status));\n'
                '    if (status == OS_EOK) {\n'
                '        DisplayRequestEnd(&request);\n'
                '    }\n'),
        'fails': ['display-states'],
    },
    'service-used-after-unlock': {
        'file': 'requests.c',
        'old': ('        status = DisplayOutputQuery(request.Service, &request.Caller, &session, index, &info);\n'
                '        DisplayRequestEnd(&request);\n'),
        'new': ('        DisplayRequestEnd(&request);\n'
                '        status = DisplayOutputQuery(request.Service, &request.Caller, &session, index, &info);\n'),
        'fails': ['display-sessions'],
    },
    'disconnect-without-lock': {
        'file': 'protocol.c',
        'old': ('    usched_mtx_lock(lock);\n'
                '    if (g_binding.Service != NULL) {\n'
                '        status = DisplayServiceDisconnect(g_binding.Service, (uint64_t)client);\n'
                '    }\n'
                '    usched_mtx_unlock(lock);\n'),
        'new': ('    if (g_binding.Service != NULL) {\n'
                '        status = DisplayServiceDisconnect(g_binding.Service, (uint64_t)client);\n'
                '    }\n'),
        'fails': ['display-sessions'],
    },
    'disconnect-after-detach-served': {
        'file': 'protocol.c',
        'old': '    if (g_binding.Service != NULL) {\n        status = DisplayServiceDisconnect(',
        'new': '    if (true) {\n        status = DisplayServiceDisconnect(',
        'fails': ['display-sessions'],
    },
    'request-after-detach-served': {
        'file': 'protocol.c',
        'old': '    if (g_binding.Server == NULL) {\n        return OS_ENOENT;\n    }\n    if (g_binding.Server != message->server) {',
        'new': '    if (false) {',
        'fails': ['display-sessions'],
    },
    'detach-unregisters-the-contract': {
        'file': 'protocol.c',
        'old': '    memset(&g_binding, 0, sizeof(g_binding));\n',
        'new': ('    gracht_server_unregister_protocol(server, &ctt_display_server_protocol);\n'
                '    memset(&g_binding, 0, sizeof(g_binding));\n'),
        'fails': ['display-sessions'],
    },
    'rows-after-detach-logged': {
        'file': 'protocol.c',
        'old': '    if (lock == NULL) {\n        return OS_ENOENT;\n    }\n',
        'new': '    if (lock == NULL) {\n        return OS_EPERMISSIONS;\n    }\n',
        'fails': ['display-sessions'],
    },
    'attach-after-detach-refused': {
        'file': 'protocol.c',
        'old': 'if (result != 0 && errno != EEXIST) {',
        'new': 'if (result != 0) {',
        'fails': ['display-sessions'],
    },
    'attach-without-lock': {
        'file': 'protocol.c',
        'old': 'if (authenticate == NULL || lock == NULL) {',
        'new': 'if (authenticate == NULL) {',
        'fails': ['display-sessions'],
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
        'old': 'version > DISPLAY_COMMON_VERSION) {',
        'new': 'version > DISPLAY_FIRST_VERSION) {',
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
                '    // The outputs go off first, or'),
        'new': ('    session->State = DisplaySessionStateClosing;\n'
                '    __RevokeSessionToken(service, session);\n\n'
                '    // The outputs go off first, or'),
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
        'old': '        closeStatus = DisplaySessionClose(request->Service, &request->Caller, &session);',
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
        'old': 'return (display->features & VALI_DISPLAY_FEATURE_RENDER_WAIT) != 0;',
        'new': 'return display != NULL;',
        'fails': ['display-mesa-client'],
    },
    'mesa-render-wait-of-another-bit': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': 'return (display->features & VALI_DISPLAY_FEATURE_RENDER_WAIT) != 0;',
        'new': 'return display->features != 0;',
        'fails': ['display-mesa-client'],
    },
    'mesa-render-wait-never-seen': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   display->features = info.Features;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-device-of-the-log-wrong': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   return display->device_id;\n}',
        'new': '   return display->device_id + 1;\n}',
        'fails': ['display-mesa-client'],
    },
    # The plain present, for a client that draws with the CPU.
    'mesa-plain-present-waits-on-rendering': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': ('   return ctt_display_present(client, context, &args->session,\n'
                '                              VALI_DISPLAY_OUTPUT, args->image,\n'
                '                              args->request_id);'),
        'new': ('   return ctt_display_present_rendered(client, context, &args->session,\n'
                '                                       VALI_DISPLAY_OUTPUT, args->image,\n'
                '                                       args->request_id, 0);'),
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-sent-once': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   "present", VALI_DISPLAY_REPEAT,',
        'new': '   "present", VALI_DISPLAY_SEND_ONCE,',
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-answer-lost': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': ('   status = vali_display_call_run(display, &vali_display_plain_present_call,\n'
                '                                  &args, deadline, &attempts);\n'
                '   if (status != OS_EOK)\n      return status;\n'
                '   *answer = args.status;\n'),
        'new': ('   status = vali_display_call_run(display, &vali_display_plain_present_call,\n'
                '                                  &args, deadline, &attempts);\n'
                '   if (status != OS_EOK)\n      return status;\n'
                '   (void)answer;\n'),
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-id-after-refusal': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (status != OS_EOK || answer == OS_EOK)\n      display->next_request_id++;',
        'new': '   (void)status;\n   (void)answer;\n   display->next_request_id++;',
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-id-reused': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (status != OS_EOK || answer == OS_EOK)\n      display->next_request_id++;',
        'new': '   if (status == OS_EOK && answer == OS_EOK)\n      display->next_request_id++;',
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-id-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (status != OS_EOK || answer == OS_EOK)\n      display->next_request_id++;',
        'new': '   (void)answer;\n   if (status != OS_EOK)\n      display->next_request_id++;',
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-image-unchecked': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   image = vali_display_image_find(display, number, "present");\n   if (image == NULL)\n',
        'new': '   image = &display->images[number == 0 ? 0 : number - 1];\n   if (image == NULL)\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-plain-present-refusal-not-logged': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      mesa_loge("vali-display: present %llu of image %u answered status %u",',
        'new': '      mesa_logd("vali-display: present %llu of image %u answered status %u",',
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
        'old': ('                                                  deadline, &answer);\n'
                '   vali_display_end_request_id(display, status, answer);'),
        'new': ('                                                  deadline, &answer);\n'
                '   if (status == OS_EOK)\n      vali_display_end_request_id(display, status, answer);'),
        'fails': ['display-mesa-client'],
    },
    'mesa-request-id-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('                                                  deadline, &answer);\n'
                '   vali_display_end_request_id(display, status, answer);'),
        'new': ('                                                  deadline, &answer);\n'
                '   if (status != OS_EOK)\n      vali_display_end_request_id(display, status, answer);'),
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
    'mesa-list-number-not-sent': {
        'source': 'vali',
        'file': 'vali_display_service.c',
        'old': '   args.state.ListNumber = display->list_number;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-list-number-fixed': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('   display->mode_index = chosen_index;\n'
                '   display->list_number = output.ListNumber;\n'),
        'new': ('   display->mode_index = chosen_index;\n'
                '   display->list_number = 5;\n'),
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-retried-without-a-wait': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '         status = vali_display_apply_wait(display, deadline);\n',
        'new': '         (void)vali_display_apply_wait;\n         status = OS_EOK;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-busy-not-retried': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (answer == OS_EBUSY) {\n',
        'new': '      if (false) {\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-every-failure-retried': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (answer == OS_EBUSY) {\n',
        'new': '      if (answer != OS_ENOENT) {\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-tried-after-the-deadline': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ('   status = vali_display_deadline_passed(deadline, &passed);\n'
                '   if (status != OS_EOK)\n      return status;\n'
                '   if (passed) {\n      mesa_loge("vali-display: apply_state was'),
        'new': ('   status = vali_display_deadline_passed(deadline, &passed);\n'
                '   if (status != OS_EOK)\n      return status;\n'
                '   if (false) {\n      mesa_loge("vali-display: apply_state was'),
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-waits-a-frame': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '#define VALI_DISPLAY_HALF_FRAME_DIVIDEND UINT64_C(500000000000)',
        'new': '#define VALI_DISPLAY_HALF_FRAME_DIVIDEND UINT64_C(1000000000000)',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-wait-of-60-hz': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '                                     display->mode.RefreshRate,\n',
        'new': '                                     60000,\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-apply-wait-ends-at-an-event': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   } while (!passed);\n',
        'new': '   } while (!passed && display->events.count == 0);\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-wait-past-the-deadline': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   if (now < deadline && deadline - now > length)\n',
        'new': '   if (now < deadline)\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-busy-image-maybe-taken': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   *taken = VALI_DISPLAY_NOT_TAKEN;\n',
        'new': '   *taken = VALI_DISPLAY_MAYBE_TAKEN;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-unanswered-image-not-taken': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '         *taken = VALI_DISPLAY_MAYBE_TAKEN;\n',
        'new': '         *taken = VALI_DISPLAY_NOT_TAKEN;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-old-list-not-read-again': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': 'answer == OS_ENOENT && search == VALI_DISPLAY_SEARCH_LEFT',
        'new': 'answer == OS_ENOENT && search == VALI_DISPLAY_SEARCH_DONE',
        'fails': ['display-mesa-client'],
    },
    'mesa-old-list-read-every-time': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '         search = VALI_DISPLAY_SEARCH_DONE;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-list-only-mode-0': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   for (uint32_t i = 0; i < output.ModeCount; i++) {\n      status',
        'new': '   for (uint32_t i = 0; i < 1; i++) {\n      status',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-list-other-rate': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '          mode.RefreshRate != display->mode.RefreshRate)',
        'new': '          false)',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-list-other-width': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (mode.Width != display->mode.Width ||\n',
        'new': '      if (false ||\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-list-other-height': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '          mode.Height != display->mode.Height ||\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-index-not-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      display->mode_index = i;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-new-number-not-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      display->list_number = output.ListNumber;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-old-index-for-the-next-window': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   display->mode_index = chosen_index;\n',
        'new': '   (void)chosen_index;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-preferred-mode-ignored': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      preferred = (mode.Flags & VALI_DISPLAY_MODE_PREFERRED) != 0;\n',
        'new': '      preferred = false;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-preferred-index-not-kept': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '         chosen_index = i;\n',
        'new': '         chosen_index = VALI_DISPLAY_FALLBACK_MODE;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-last-mode-without-a-mark': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (preferred || i == VALI_DISPLAY_FALLBACK_MODE) {\n',
        'new': '      if (true) {\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-reads-past-the-preferred-mode': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '      if (preferred)\n         break;\n',
        'new': '',
        'fails': ['display-mesa-client'],
    },
    'mesa-reads-past-the-list': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': '   for (uint32_t i = 0; i < output.ModeCount; i++) {\n      bool preferred;\n',
        'new': '   for (uint32_t i = 0; i <= output.ModeCount; i++) {\n      bool preferred;\n',
        'fails': ['display-mesa-client'],
    },
    'mesa-refresh-rate-unchecked': {
        'source': 'vali',
        'file': 'vali_display.c',
        'old': ' || mode->RefreshRate == 0) {',
        'new': ') {',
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
