"""Check the EGL platform of Vali (librt/mesa/src/egl/drivers/dri2/platform_vali.c)
and the board program gleswindow on a Linux host.

The harness in this directory builds Mesa's EGL with the platform vali and
runs it on the real display client (librt/mesa/src/vali) and the real
display-common with its test backend. README.md says what is a stand-in. The
build uses AddressSanitizer and UndefinedBehaviorSanitizer, and any report
stops the test. The function type check of UBSan is left out, because the
Gracht runtime calls its link functions through a pointer of another type.

--mutation-check puts each fault below into a copy of src/egl, of the program's
sources or of the display session code it uses (testing/target/displayclient),
builds the harness against the copies and runs the tests.
Each fault must make every test named for it fail. The tree is only read.

Run it in a memory limited scope, as the build runs several compilers:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/egl-window/egl_window_test.py --mutation-check

--work keeps the build directories in the given directory, which must not
exist. Without it they go into a temporary directory under TMPDIR. --only runs
the named faults only.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HARNESS = Path(__file__).resolve().parent
ROOT = HARNESS.parents[1]
EGL = ROOT / 'librt/mesa/src/egl'
PROGRAM = ROOT / 'testing/target/gleswindow'
CLIENT = ROOT / 'testing/target/displayclient'
SOURCES = {'egl': EGL, 'program': PROGRAM, 'client': CLIENT}

SANITIZERS = ('-fsanitize=address,undefined -fno-sanitize=function '
              '-fno-sanitize-recover=all -fno-omit-frame-pointer')

TESTS = ('egl-window-platform', 'egl-window-program')
TARGETS = ('egl-window-platform-test', 'egl-window-program-test')

PLATFORM = 'drivers/dri2/platform_vali.c'
HEADER = 'drivers/dri2/egl_dri2.h'
SURFACELESS = 'drivers/dri2/platform_surfaceless.c'


def fault(old, new, file=PLATFORM, source='egl', fails=('egl-window-platform',)):
    """A fault: the text to replace (found exactly once), the new text, the
    file and its source directory, and the tests that must fail."""
    return {'old': old, 'new': new, 'file': file, 'source': source, 'fails': fails}


def program_fault(old, new, file='gleswindow.c'):
    return fault(old, new, file, 'program', ('egl-window-program',))


def client_fault(old, new):
    return fault(old, new, 'display_session.c', 'client', ('egl-window-program',))


MUTATIONS = {
    # The order of a frame.
    'swap-throttles': fault('__DRI2_NOTHROTTLE_SWAPBUFFER);', '__DRI2_THROTTLE_SWAPBUFFER);'),
    'no-flush': fault('''   dri2_flush_drawable_for_swapbuffers_flags(disp, draw,
                                             __DRI2_NOTHROTTLE_SWAPBUFFER);

''', ''),
    'render-point-ignored': fault('''back->display_image, render_point,
                                        deadline);''', '''back->display_image, 0,
                                        deadline);'''),
    'no-pacing': fault('''   } else if (!dri2_vali_wait_presented(dri2_surf)) {''', '''   } else if (false) {'''),
    'no-invalidate': fault('''   error = dri2_vali_choose_back(dri2_surf);
   dri_invalidate_drawable(dri2_surf->dri_drawable);
   if (error''', '''   error = dri2_vali_choose_back(dri2_surf);
   if (error'''),

    # The buffers.
    'presented-is-free': fault('buffer->state = DRI2_VALI_BUFFER_SHOWN;', 'buffer->state = DRI2_VALI_BUFFER_FREE;'),
    'five-buffers': fault('#define DRI2_VALI_BUFFERS 4', '#define DRI2_VALI_BUFFERS 5', HEADER),
    'three-buffers': fault('#define DRI2_VALI_BUFFERS 4', '#define DRI2_VALI_BUFFERS 3', HEADER),
    'new-buffer-before-released': fault('''      if (!dri2_vali_read_arrived(dri2_surf))
         return EGL_BAD_NATIVE_WINDOW;
      buffer = ''', '''      buffer = '''),
    'attach-other-device': fault('                                              device_id, deadline);',
                                 '                                              device_id + 1, deadline);'),
    'failed-buffer-kept': fault('''fail:
   dri2_vali_release_buffer(dri2_dpy, buffer);
''', '''fail:
'''),
    'buffer-failure-hidden': fault('return dri2_vali_error(dri2_dpy, EGL_BAD_ALLOC);',
                                   'return dri2_vali_error(dri2_dpy, EGL_BAD_SURFACE);'),
    'dropped-frame-ignored': fault('                 event->image);\n      buffer->state = DRI2_VALI_BUFFER_FREE;',
                                   '                 event->image);\n'
                                   '      if (buffer->state == DRI2_VALI_BUFFER_SHOWN)\n'
                                   '         buffer->state = DRI2_VALI_BUFFER_FREE;'),

    # The first picture.
    'first-picture-not-black': fault('   memset(info.pixels, 0, (size_t)info.stride * info.height);\n', ''),
    'first-picture-half': fault('(size_t)info.stride * info.height);', '(size_t)info.stride * info.height / 2);'),
    'first-buffer-drawn-into': fault('''   if (taken != VALI_DISPLAY_NOT_TAKEN)
''', '''   if (taken == VALI_DISPLAY_MAYBE_TAKEN)
'''),

    # Deadlines.
    'event-deadline-short': fault('#define VALI_EVENT_NS (3 * VALI_NSEC_PER_SEC)',
                                  '#define VALI_EVENT_NS (1 * VALI_NSEC_PER_SEC)'),
    'event-deadline-long': fault('#define VALI_EVENT_NS (3 * VALI_NSEC_PER_SEC)',
                                 '#define VALI_EVENT_NS (30 * VALI_NSEC_PER_SEC)'),
    'deadline-moves': fault('''   while (dri2_vali_find_state(dri2_surf, DRI2_VALI_BUFFER_PRESENTED)) {
      if (''', '''   for (unsigned tries = 0; dri2_vali_find_state(dri2_surf, DRI2_VALI_BUFFER_PRESENTED);) {
      if (tries++ < 2 && dri2_vali_deadline(VALI_EVENT_NS, &deadline) && !dri2_vali_wait_event(dri2_surf, deadline, "again"))
         continue;
      if ('''),
    'deadline-ignored': fault('''   } else if (!dri2_vali_wait_presented(dri2_surf)) {''',
                              '''   } else if (!dri2_vali_wait_presented(dri2_surf) && false) {'''),
    'deadline-not-logged': fault('''      _eglLog(_EGL_WARNING, "vali: %s within %u ms", missing,
              (unsigned)(VALI_EVENT_NS / 1000000));
''', ''),
    'back-lost-at-deadline': fault('''         dri2_dpy->vali_state = DRI2_VALI_DISPLAY_SILENT;
      return dri2_vali_error''', '''         dri2_dpy->vali_state = DRI2_VALI_DISPLAY_SILENT;
      dri2_surf->vali_back = NULL;
      return dri2_vali_error'''),
    'refused-frame-hidden': fault('''   return dri2_vali_error(dri2_dpy, EGL_BAD_SURFACE);
}

/**
 * Called via eglSwapBuffers()''', '''   return EGL_SUCCESS;
}

/**
 * Called via eglSwapBuffers()'''),

    # Lost answers (rule 6).
    'lost-frame-drawn-into': fault('''      back->state = DRI2_VALI_BUFFER_PRESENTED;
      dri2_surf->vali_back = NULL;
      dri2_vali_check_failure''', '''      dri2_vali_check_failure'''),
    'lost-frame-not-invalidated': fault('''      if (!dri2_surf->vali_back)
         dri_invalidate_drawable(dri2_surf->dri_drawable);
''', ''),
    'lost-frame-waited-for': fault('''   if (dri2_dpy->vali_state == DRI2_VALI_DISPLAY_SILENT) {
      if (!dri2''', '''   if (false) {
      if (!dri2'''),
    'busy-display-not-asked-again': fault('''   if (status == OS_EBUSY &&
''', '''   if (false && status == OS_EBUSY &&
'''),
    'lost-frame-never-free': fault('''      settle = dri2_vali_find_state(dri2_surf, DRI2_VALI_BUFFER_PRESENTED);
''',
                                   '''      settle = false;
'''),
    'lost-frame-free-while-shown': fault('''   if (!dri2_vali_read_arrived(dri2_surf))
      return false;

   for''', '''   for'''),
    'silence-lasts': fault('''      back->state = DRI2_VALI_BUFFER_PRESENTED;
      dri2_dpy->vali_state = DRI2_VALI_DISPLAY_WORKS;
''', '''      back->state = DRI2_VALI_BUFFER_PRESENTED;
'''),
    'lost-first-picture-forgotten': fault('''   if (taken != VALI_DISPLAY_NOT_TAKEN)
''', '''   if (taken == VALI_DISPLAY_TAKEN)
'''),

    # The time that turning the output on may take, and the mode of a window
    # (rule 13).
    'apply-deadline-short': fault('#define VALI_APPLY_NS (3 * VALI_NSEC_PER_SEC)',
                                  '#define VALI_APPLY_NS (1 * VALI_NSEC_PER_SEC)'),
    'apply-deadline-long': fault('#define VALI_APPLY_NS (3 * VALI_NSEC_PER_SEC)',
                                 '#define VALI_APPLY_NS (30 * VALI_NSEC_PER_SEC)'),
    'refused-first-picture-waited-for': fault('''   if (taken != VALI_DISPLAY_NOT_TAKEN)
''', '''   if (true)
'''),
    'mode-not-read-again': fault('''   if (!dri2_vali_read_mode(dri2_dpy)) {
''', '''   if (dri2_dpy->vali_mode.width == 0 && !dri2_vali_read_mode(dri2_dpy)) {
'''),
    'no-mode-ignored': fault('''   if (!dri2_vali_read_mode(dri2_dpy)) {
''', '''   if (!dri2_vali_read_mode(dri2_dpy) && false) {
'''),

    # A window that fails after its first picture (rule 7).
    'failed-window-does-not-wait': fault('''cleanup_buffers:
   (void)dri2_vali_wait_presented(dri2_surf);
''', '''cleanup_buffers:
'''),

    # Drawing without a back buffer (rule 8).
    'no-spare-image': fault('      else\n         buffers->back = dri2_vali_get_spare(dri2_surf);\n',
                            '      else if (dri2_vali_get_spare(dri2_surf))\n         return 0;\n'),
    'spare-image-for-each-draw': fault('   if (!dri2_surf->vali_spare) {\n', '   if (true) {\n'),
    'spare-image-kept': fault('''   dri2_surf->vali_back = NULL;
   dri2_vali_release_spare(dri2_surf);
''', '''   dri2_surf->vali_back = NULL;
'''),

    # Lost windows (rule 9).
    'unexpected-presented-ignored': fault('      if (buffer->state != DRI2_VALI_BUFFER_PRESENTED) {\n',
                                          '      if (false) {\n'),
    'lost-events-not-final': fault('   case OS_EBUFFER:\n', '   case OS_EOVERFLOW:\n'),
    'gone-display-not-final': fault('   case OS_ECONNABORTED:\n', '   case OS_EOVERFLOW:\n'),
    'hanging-display-not-final': fault('''      if (dri2_dpy->vali_state == DRI2_VALI_DISPLAY_SILENT)
         dri2_vali_lose_display(dri2_dpy,
                                "the display driver does not answer");
      else if''', '''      if'''),
    'gone-graphics-not-final': fault('''      if (dri2_dpy->vali_state == DRI2_VALI_DISPLAY_REFUSED)
''', '''      if (false)
'''),
    'one-lost-job-is-final': fault('''      if (dri2_dpy->vali_state == DRI2_VALI_DISPLAY_REFUSED)
''', '''      if (true)
'''),
    'lost-source-not-final': fault('   case OS_ENOTSUPPORTED:\n', '   case OS_EOVERFLOW:\n'),
    'lost-surface-not-marked': fault('      dri2_dpy->vali_window->base.Lost = EGL_TRUE;', '      (void)reason;'),
    'loss-not-logged': fault('''   _eglLog(_EGL_WARNING,
           "vali: the window is lost''', '''   _eglLog(_EGL_DEBUG,
           "vali: the window is lost'''),
    'new-window-on-lost-display': fault('''   if (dri2_dpy->vali_state == DRI2_VALI_DISPLAY_LOST) {
      _eglError''', '''   if (false) {
      _eglError'''),
    'lost-window-waits-at-the-end': fault('''   if (dri2_dpy->vali_state != DRI2_VALI_DISPLAY_LOST &&
       dri2_vali_deadline''', '''   if (dri2_vali_deadline'''),

    # The swap interval (rule 12).
    'interval-0-offered': fault('''   dri2_setup_screen(disp);
''', '''   dri2_setup_screen(disp);
   dri2_dpy->min_swap_interval = 0;
'''),
    'no-back-not-chosen': fault('''      error = dri2_vali_choose_back(dri2_surf);
      dri_invalidate''', '''      error = EGL_SUCCESS;
      dri_invalidate'''),

    # The start.
    'other-renderers-tried': fault('   if (disp->Options.Zink)\n', '   if (false)\n'),
    'display-without-the-wait-taken': fault(
        '   if (!software &&\n       !vali_display_can_wait_on_rendering(dri2_dpy->vali_dpy)) {', '   if (false) {'),
    'refused-display-another-error': fault('''      return _eglError(EGL_NOT_INITIALIZED,
                       "the display cannot wait''', '''      return _eglError(EGL_BAD_ALLOC,
                       "the display cannot wait'''),
    'no-screen-another-error': fault('return _eglError(EGL_NOT_INITIALIZED, "failed to create the screen");',
                                     'return _eglError(EGL_BAD_ALLOC, "failed to create the screen");'),
    'no-display-another-error': fault('return _eglError(EGL_NOT_INITIALIZED, "failed to open the display");',
                                      'return _eglError(EGL_BAD_ALLOC, "failed to open the display");'),
    'zink-another-error': fault('''      return _eglError(EGL_NOT_INITIALIZED,
                       "the Vali platform has''', '''      return _eglError(EGL_BAD_ALLOC,
                       "the Vali platform has'''),
    'native-display-another-error': fault('''      return _eglError(EGL_NOT_INITIALIZED,
                       "the native display''', '''      return _eglError(EGL_BAD_ALLOC,
                       "the native display'''),
    'refused-display-not-logged': fault('''      _eglLog(_EGL_WARNING,
              "vali: display device %u cannot wait''', '''      _eglLog(_EGL_DEBUG,
              "vali: display device %u cannot wait'''),
    'every-format-offered': fault('gl_config->color_format != PIPE_FORMAT_BGRX8888_UNORM ||', 'false ||'),
    'multisampling-offered': fault('          gl_config->samples > 1)\n', '          false)\n'),
    'native-window-unchecked': fault('   if ((uintptr_t)native_window != VALI_NATIVE_WINDOW) {', '   if (false) {'),
    'second-window': fault('   if (dri2_dpy->vali_window) {', '   if (false) {'),
    'sync-counts-first-picture': fault('      if (dri2_surf->vali_sequence != 0)\n', ''),

    # The end.
    'driver-image-kept': fault('''   if (buffer->dri_image)
      dri2_destroy_image(buffer->dri_image);
''', ''),
    'last-frame-not-shown': fault('''    */
   (void)dri2_vali_wait_presented(dri2_surf);

''', '''    */
'''),
    'images-kept': fault('''   driDestroyDrawable(dri2_surf->dri_drawable);
   dri2_vali_release_buffers(dri2_surf);
   dri2_dpy''', '''   driDestroyDrawable(dri2_surf->dri_drawable);
   dri2_dpy'''),
    'window-kept': fault('   dri2_dpy->vali_window = NULL;\n', ''),
    'display-kept': fault('   (void)vali_display_close(dri2_dpy->vali_dpy, deadline);\n', ''),
    'teardown-missing': fault('      dri2_teardown_vali(dri2_dpy);\n', '', 'drivers/dri2/egl_dri2.c'),

    # The software mode (the software parts of the rules 1, 3, 8 and 9, and rule 14).
    'software-looks-for-a-gpu': fault('   const bool software = disp->Options.ForceSoftware;',
                                      '   const bool software = false;'),
    'software-with-the-image-loader': fault('''   &dri2_vali_swrast_loader_extension.base,
''', '''   &dri2_vali_swrast_loader_extension.base,
   &dri2_vali_image_loader_extension.base,
'''),
    'software-needs-the-wait': fault(
        '   if (!software &&\n       !vali_display_can_wait_on_rendering(dri2_dpy->vali_dpy)) {',
        '   if (!vali_display_can_wait_on_rendering(dri2_dpy->vali_dpy)) {'),
    'software-asks-for-the-v3d': fault('strdup(software ? "swrast" : "v3d")', 'strdup("v3d")'),
    'v3d-asks-for-the-software': fault('strdup(software ? "swrast" : "v3d")', 'strdup("swrast")'),
    'software-screen-named-v3d': fault('software ? "software" : "V3D");', 'software ? "V3D" : "V3D");'),
    'software-shares-images': fault('''   if (dri2_vali_is_software(dri2_dpy))
      return true;
''', ''),
    'software-waits-on-rendering': fault('''   if (dri2_vali_is_software(dri2_dpy))
      return vali_display_present(''', '''   if (false)
      return vali_display_present('''),
    'v3d-does-not-wait-on-rendering': fault('''   if (dri2_vali_is_software(dri2_dpy))
      return vali_display_present(''', '''   if (true)
      return vali_display_present('''),
    'frame-not-copied': fault('   if (error == EGL_SUCCESS && software)\n',
                              '   if (error == EGL_SUCCESS && software && false)\n'),
    'frame-copied-before-the-turn': fault('''   error = dri2_vali_wait_turn(dri2_surf);
   if (error == EGL_SUCCESS && software)
      error = dri2_vali_copy_frame(dri2_surf);
''', '''   error = software ? dri2_vali_copy_frame(dri2_surf) : EGL_SUCCESS;
   if (error == EGL_SUCCESS)
      error = dri2_vali_wait_turn(dri2_surf);
'''),
    'missing-frame-shown': fault('return dri2_surf->vali_copied ? EGL_SUCCESS : EGL_BAD_SURFACE;',
                                 'return EGL_SUCCESS;'),
    'older-copy-counts': fault('   dri2_surf->vali_copied = false;\n', ''),
    'kept-frame-not-shown': fault('      if (error != EGL_SUCCESS || !software)\n', '      if (true)\n'),
    'old-drawing-shown': fault('      if (error != EGL_SUCCESS || !software)\n', '      if (error != EGL_SUCCESS)\n'),
    'copy-not-cut-to-the-width': fault('   w = MIN2(w, dri2_surf->base.Width - x);\n', ''),
    'copy-not-cut-to-the-height': fault('   h = MIN2(h, dri2_surf->base.Height - y);\n', ''),
    'copy-cut-without-the-place': fault('MIN2(w, dri2_surf->base.Width - x)', 'MIN2(w, dri2_surf->base.Width)'),
    'copy-cut-without-the-row': fault('MIN2(h, dri2_surf->base.Height - y)', 'MIN2(h, dri2_surf->base.Height)'),
    'copy-before-the-window': fault('   if (!back || x < 0 || y < 0)\n', '   if (!back)\n'),
    'copy-without-an-image': fault('   if (!back || x < 0 || y < 0)\n      return;\n',
                                   '   if (!back)\n      back = &dri2_surf->vali_buffers[0];\n'
                                   '   if (x < 0 || y < 0)\n      return;\n'),
    'copy-of-half-the-row': fault('      memcpy(target, data, (size_t)w * VALI_PIXEL_BYTES);',
                                  '      memcpy(target, data, (size_t)w * VALI_PIXEL_BYTES / 2);'),
    'copy-upside-down': fault('''      target += back->stride;
      data += stride;
''', '''      target = (char *)back->pixels + (size_t)(h - 2 - row) * back->stride;
      data += stride;
'''),
    'image-rows-without-the-gap': fault('      target += back->stride;\n',
                                        '      target += dri2_surf->base.Width * VALI_PIXEL_BYTES;\n'),
    'driver-rows-of-the-window': fault('      data += stride;\n', '      data += w * VALI_PIXEL_BYTES;\n'),
    'front-buffer-not-filled': fault('   memset(data, 0, (size_t)w * h * VALI_PIXEL_BYTES);\n', ''),
    'drawable-of-another-size': fault('   *h = dri2_surf->base.Height;\n', '   *h = dri2_surf->base.Width;\n'),
    'graphics-blamed-in-software': fault('''                                dri2_vali_is_software(dri2_dpy)
''', '''                                false
'''),
    'output-blamed-with-a-v3d': fault('''                                dri2_vali_is_software(dri2_dpy)
''', '''                                true
'''),
    'software-loses-a-graphics-session': fault('''      if (!dri2_vali_is_software(dri2_dpy))
         dri2_vali_lose_display(''', '''      if (true)
         dri2_vali_lose_display('''),
    'lost-graphics-session-ignored': fault('''      if (!dri2_vali_is_software(dri2_dpy))
         dri2_vali_lose_display(''', '''      if (false)
         dri2_vali_lose_display('''),

    # The searches of the surfaceless platform.
    'surfaceless-searches-for-software': fault(
        '   if (!disp->Options.Zink && !disp->Options.ForceSoftware)\n', '   if (!disp->Options.Zink)\n', SURFACELESS),
    'surfaceless-searches-for-zink': fault(
        '   if (!disp->Options.Zink && !disp->Options.ForceSoftware)\n', '   if (!disp->Options.ForceSoftware)\n',
        SURFACELESS),
    'surfaceless-never-searches': fault(
        '   if (!disp->Options.Zink && !disp->Options.ForceSoftware)\n', '   if (false)\n', SURFACELESS),

    # The checks of the board program.
    'program-ignores-pixels': program_fault('        if (color != points[i].Color) {', '        if (false) {'),
    'program-ignores-pace': program_fault(
        '    if (mean < pace->MeanMinUs || mean > pace->MeanMaxUs) {', '    if (false) {'),
    'program-takes-slow-frames': program_fault(
        '    if (mean < pace->MeanMinUs || mean > pace->MeanMaxUs) {', '    if (mean < pace->MeanMinUs) {'),
    'program-takes-fast-frames': program_fault(
        '    if (mean < pace->MeanMinUs || mean > pace->MeanMaxUs) {', '    if (mean > pace->MeanMaxUs) {'),
    'program-never-software': program_fault(
        'strstr((const char*)renderer, __SOFTWARE_RENDERER) != NULL', 'false'),
    'program-always-software': program_fault(
        'strstr((const char*)renderer, __SOFTWARE_RENDERER) != NULL', 'true'),
    'program-software-draws-for-seconds': program_fault(
        'window->Renderer == __RendererSoftware ? __SOFTWARE_FRAMES : ', ''),
    'program-software-draws-fewer-frames': program_fault(
        '#define __SOFTWARE_FRAMES 60U', '#define __SOFTWARE_FRAMES 50U'),
    'program-software-takes-fast-frames': program_fault('        if (mean < pace->MeanMinUs) {', '        if (false) {'),
    'program-software-refuses-slow-frames': program_fault(
        '        if (mean < pace->MeanMinUs) {', '        if (mean < pace->MeanMinUs || mean > pace->MeanMaxUs) {'),
    'program-draws-upside-down': program_fault(
        '(GLint)(scene->Height - square.Top - GLES_WINDOW_CORNER)', '(GLint)square.Top'),
    'program-triangle-points-down': program_fault('{ 0.0f, 1.0f, -1.0f, -1.0f, 1.0f, -1.0f }',
                                                  '{ 0.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f }'),
    'program-skips-second-round': program_fault('round <= __ROUNDS && result', 'round < __ROUNDS && result'),
    'program-skips-the-end': program_fault('        (void)__EndSteps(&window, result, plan->End);\n',
                                           '        (void)__EndSteps;\n        (void)plan->End;\n'),
    'program-keeps-numbers': program_fault('    window->Scene.Frame = 0;\n', ''),
    'program-wants-a-new-frame-each-swap': program_fault(
        '    newFrames = after.Frames - before.Frames;\n',
        '    newFrames = after.Frames - before.Frames;\n'
        '    if (newFrames == 0) {\n'
        '        __Fail(result, window, step, "the swap did not wait");\n'
        '        return false;\n'
        '    }\n'),
    'program-accepts-an-early-swap': program_fault('after.Frames < window->Scene.Frame || ', ''),

    # The times that follow from the refresh rate, and where the rate comes from.
    'program-always-60-hz': program_fault('__PaceOf(mode.RefreshMillihertz)', '__PaceOf(__DEFAULT_REFRESH_MILLIHERTZ)'),
    'program-late-at-60-hz': program_fault('.LateUs = refreshUs * 3U / 2U,', '.LateUs = 25000U,'),
    'program-least-time-of-60-hz': program_fault(
        '.MeanMinUs = (uint32_t)((uint64_t)refreshUs * 96U / 100U),', '.MeanMinUs = 16000U,'),
    'program-most-time-of-60-hz': program_fault('.MeanMaxUs = refreshUs * 3U / 2U\n', '.MeanMaxUs = 25000U\n'),
    'program-frames-of-60-hz': program_fault(
        '((uint64_t)pace->RefreshMillihertz * seconds + 500U) / 1000U',
        '((uint64_t)pace->RefreshMillihertz * 0U + 60U * seconds)'),
    'program-unknown-rate-fails': program_fault(
        '        window->Pace = __PaceOf(__DEFAULT_REFRESH_MILLIHERTZ);\n',
        '        window->Pace = __PaceOf(__DEFAULT_REFRESH_MILLIHERTZ / 2U);\n'),
    'program-takes-the-last-mode': program_fault(
        '        if (preferred || found != OS_EOK) {', '        if (true) {', 'display_mode.c'),
    'program-ignores-the-mark': program_fault(
        '        preferred = (mode.Flags & DISPLAY_CLIENT_MODE_PREFERRED) != 0;\n', '        preferred = false;\n',
        'display_mode.c'),
    'program-ignores-the-size': program_fault(
        'mode.Width != width || mode.Height != height || ',
        '((mode.Width != width || mode.Height != height) && false) || ', 'display_mode.c'),
    'program-ignores-the-width': program_fault(
        'mode.Width != width || ', '(mode.Width != width && false) || ', 'display_mode.c'),
    'program-ignores-the-height': program_fault(
        'mode.Height != height || ', '(mode.Height != height && false) || ', 'display_mode.c'),
    'program-asks-for-control': program_fault(
        '__DISPLAY_VERSION, DISPLAY_CLIENT_READ_ONLY)', '__DISPLAY_VERSION, DISPLAY_CLIENT_CONTROL)', 'display_mode.c'),
    'program-session-stays-open': program_fault(
        '    closeStatus = DisplayClientClose(&session);\n', '    closeStatus = OS_EOK;\n', 'display_mode.c'),
    'client-handle-kept': client_fault('    return OSHandleRelease(&session->Handle);\n', '    return OS_EOK;\n'),
    'client-handle-not-imported': client_fault(
        '    status = OSHandleImport(&token, &session->Handle);\n', '    (void)session;\n    status = OS_EOK;\n'),
    'client-refusal-hidden': client_fault('    return answer;\n}\n', '    (void)answer;\n    return OS_EOK;\n}\n'),
    'program-tries-once': program_fault('#define __START_TRIES    8U', '#define __START_TRIES    1U'),
}


def run(command, log):
    """Runs a command with its output in log. Returns True on success."""
    with open(log, 'a') as output:
        output.write('$ ' + ' '.join(str(part) for part in command) + '\n')
        output.flush()
        result = subprocess.run([str(part) for part in command], stdout=output, stderr=subprocess.STDOUT,
                                timeout=900)
    return result.returncode == 0


def configure(build, egl, program, client, log):
    command = ['cmake', '-S', HARNESS, '-B', build, '-DCMAKE_BUILD_TYPE=Debug',
               '-DCMAKE_C_COMPILER=' + os.environ.get('CC', 'clang'),
               '-DCMAKE_C_FLAGS=' + SANITIZERS, '-DEGL_DIR=' + str(egl), '-DPROGRAM_DIR=' + str(program),
               '-DDISPLAY_CLIENT_DIR=' + str(client)]
    if not run(command, log):
        raise RuntimeError('configuring the harness failed, see ' + str(log))


def build_and_test(build, log, tests=TESTS):
    """Builds the harness and runs the tests.
    Returns None when the build failed, otherwise the names of the failed tests."""
    if not run(['cmake', '--build', build, '-j4', '--target', *TARGETS], log):
        return None
    return [test for test in tests
            if not run(['ctest', '--test-dir', build, '-R', '^' + test + '$', '--output-on-failure'], log)]


def mutation_check(work, names):
    copies = {key: work / ('mutant-' + key) for key in SOURCES}
    build = work / 'mutant-build'
    log = work / 'mutations.log'
    for key, directory in SOURCES.items():
        shutil.copytree(directory, copies[key])
    configure(build, copies['egl'], copies['program'], copies['client'], log)
    problems = []
    for name in names:
        mutation = MUTATIONS[name]
        original = SOURCES[mutation['source']] / mutation['file']
        copy = copies[mutation['source']] / mutation['file']
        text = original.read_text()
        assert text.count(mutation['old']) == 1, name
        copy.write_text(text.replace(mutation['old'], mutation['new']))
        # The program test draws full pictures and takes longer, so it only
        # runs for the faults that name it.
        failed = build_and_test(build, log, mutation['fails'])
        copy.write_text(text)
        if failed is None:
            print('Did not build:', name, flush=True)
            problems.append(name + ' did not build')
        elif set(mutation['fails']) - set(failed):
            print('Not detected:', name, flush=True)
            problems.append(name + ' was not detected')
        else:
            print('Rejected mutation:', name, flush=True)
    if problems:
        raise RuntimeError('; '.join(problems) + ', see ' + str(log))
    print(len(names), 'mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--only', nargs='+', choices=sorted(MUTATIONS), metavar='FAULT')
    parser.add_argument('--work', type=Path)
    args = parser.parse_args()

    cleanup = None
    if args.work is not None:
        args.work.mkdir(parents=True)
        work = args.work.resolve()
    else:
        cleanup = tempfile.TemporaryDirectory(prefix='vali-egl-window-')
        work = Path(cleanup.name)
    try:
        log = work / 'tree.log'
        configure(work / 'tree-build', EGL, PROGRAM, CLIENT, log)
        failed = build_and_test(work / 'tree-build', log)
        if failed is None or failed:
            raise RuntimeError('EGL window tests failed, see ' + str(log))
        print('EGL window tests passed:', ', '.join(TESTS), flush=True)
        if args.mutation_check or args.only:
            mutation_check(work, args.only or list(MUTATIONS))
    finally:
        if cleanup is not None:
            cleanup.cleanup()


if __name__ == '__main__':
    main()
