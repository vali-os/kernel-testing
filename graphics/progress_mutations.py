"""Mutation check of progress records, open_progress and the rule of one live
import per token (stage 2 of docs/display-render-wait-design.md), of the
wake of the readers (stage 5), and of the late replies of waits.

The graphics core (modules/graphics/common) makes a progress record for each
session just before its first import (GraphicsProgressRecordMake in
progress_record.c), stores the newest accepted request ID before it answers a
submit (__RecordJob in admission.c) and the request ID up to which every job
ended after each progress pass (GraphicsServiceProgress in progress.c, from
GraphicsJobsEndedThrough in wait.c). open_progress (GraphicsOpenProgress)
gives each reader session a read-only token of its own. The import refuses a
second live import of a token (GraphicsBufferImport and GraphicsFindImport in
buffer.c). The host tests graphics-progress-record, graphics-import,
graphics-protocol-client-views and graphics-jobs-waits check the rules. This
script shows that the tests see each fault below: it builds the harness once
without a change, and once for each fault with the fault put into a copy of
the core's sources, and runs the tests.

The faults of the record values:
- ended-highest-ended: EndedThrough is the highest request ID of a job that
  ended, not the one below the lowest pending job.
- ended-is-lowest-pending: EndedThrough is the lowest pending request ID
  itself, one too high.
- ended-at-finishing: a job in Finishing counts as ended, before its
  completion is published.
- accepted-after-reply: admission does not store the record, so the newest
  request ID reaches the record only on the next progress pass, after the
  submit was answered.
- not-stored-in-progress: progress passes do not store the record.
- changes-not-counted: an update stores the values without counting a change.
- changes-always-counted: an update counts a change also when nothing changed.

The faults of the record's life:
- record-at-open: every session gets a record when it opens, not at its
  first import.
- storage-kept-after-failed-begin: when BeginCpu of a new record fails, its
  storage is not destroyed.
- import-after-failed-record: an import goes on when its record cannot be
  made.
- closed-while-jobs-pend: the close of a session ends its record before its
  jobs ended.
- stop-not-marked: a stopping service does not mark its records Stopped.
- stop-replaced-by-closed: a session that closes in a stopping service
  writes Closed over Stopped.
- stop-counted-twice: a retried destroy counts another change.
- reader-token-kept-at-close: the close of a reader session does not revoke
  its tokens.
- reader-token-kept-at-end: the end of a record does not revoke its reader
  tokens.

The faults of open_progress:
- secret-not-compared: a token with the right export ID and another secret
  finds the import.
- generation-of-reader: the reply carries the generation of the reader's
  session, not the one of the importing session.
- token-for-importer: the record token is bound to the importing session's
  principal, not the caller's.
- token-read-write: the record token allows writing.
- one-token-for-all: every reader gets the token of the first one.
- repeat-exports-again: a repeat makes a new token.
- open-while-stopping: a stopping service still gives tokens.
- open-while-closing: a closing reader session still gets tokens.
- bit-4-without-views: bit 4 is reported, and records are made, without
  client view callbacks.

The faults of the import rule:
- second-import-allowed: a second live import of a token is not refused.
- second-import-by-secret: only a token with the same export ID and the same
  secret counts as the same token.
- refused-before-repeat: the rule is checked before a repeat of the first
  import is answered, so the repeat is refused too.
- released-import-not-counted: an import counts only while the client holds
  its reference, not while a job still uses its storage.

The faults of the wake of the readers (stage 5, R8):
- no-wake-after-end: a change that moves EndedThrough wakes nobody, so a
  reader in another process sleeps until its deadline.
- wake-on-accepted: a change of AcceptedThrough alone wakes the readers.
- no-wake-at-stop: a stopping service marks Stopped without a wake.
- no-wake-at-close: the end of a record with Closed wakes nobody.
- wake-at-end-without-news: the end of a record that shows nothing new (a
  stopped service, no job ended since) wakes the readers.
- final-ended-wakes-only-on-state: the end of a record wakes the readers only
  when the state moves, so the final values of a session whose record was
  already Stopped wake nobody.
- wake-before-store: the wake comes before Changes is stored.
- wake-private: the wake uses a private futex, which a reader in another
  process never sees.
- wake-failure-logged-each-time: a failed wake is logged on every change.
- wake-failure-silent: a failed wake is not logged.
- reader-reads-again: the display module's wait (record_futex.c in
  modules/graphics/bcm-display/module) loads Changes again instead of using
  the value of the reading it acts on, so a change between that reading and
  the wait is lost.

The faults of the late replies (wait_replies.c and GraphicsProtocolDetach in
protocol.c). The send of a reply can let other jobs run, so nothing may be kept
across it. graphics-protocol-waits runs such a job's work during a send:
- place-freed-after-send: the place of a kept request is freed after its reply
  was sent.
- reply-from-freed-place: the reply is sent from the place that was freed, not
  from a copy of the request.
- detach-refuses-late: detach refuses new requests only after it sent its
  replies, so a wait that comes in between is never answered.

That Changes grows only after the values were stored (release order) cannot
be seen by a host test that runs in one thread, so no fault covers it. The
order of the wake after the stores is seen, because the stand-in of the wake
reads the record.

The copies go to --work, and the harness option GRAPHICS_COMMON_DIR points at
them. The tree is only read. Each build directory is new, so run it in a
memory limited scope:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/graphics/progress_mutations.py --work build/<new directory>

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
    'graphics-progress-record': 'graphics-progress-record-test',
    'graphics-import': 'graphics-import-test',
    'graphics-protocol-client-views': 'graphics-protocol-client-views-test',
    'graphics-jobs-waits': 'graphics-jobs-wait-test',
    'graphics-protocol-waits': 'graphics-protocol-waits-test',
}

COMMON = {'option': 'GRAPHICS_COMMON_DIR', 'directory': 'modules/graphics/common'}
BCM_MODULE = {'option': 'BCM_DISPLAY_MODULE_DIR', 'directory': 'modules/graphics/bcm-display/module'}
RECORD = 'graphics-progress-record'
WAITS = 'graphics-protocol-waits'

# Each fault: the harness option whose sources it changes, the source
# directory, the file, the text to replace (found exactly once), the new
# text, and the tests that must fail.
MUTATIONS = {
    'ended-highest-ended': dict(COMMON, **{
        'file': 'wait.c',
        'old': ('        if (!__JobPending(job)) {\n'
                '            continue;\n'
                '        }\n'
                '        if (lowest == 0 || job->RequestId < lowest) {\n'
                '            lowest = job->RequestId;\n'
                '        }\n'
                '    }\n'
                '    if (lowest == 0) {\n'
                '        return session->Resources.LastSubmissionId;\n'
                '    }\n'
                '    return lowest - 1;'),
        'new': ('        if (job->State != GraphicsJobComplete) {\n'
                '            continue;\n'
                '        }\n'
                '        if (job->RequestId > lowest) {\n'
                '            lowest = job->RequestId;\n'
                '        }\n'
                '    }\n'
                '    return lowest;'),
        'fails': [RECORD],
    }),
    'ended-is-lowest-pending': dict(COMMON, **{
        'file': 'wait.c',
        'old': '    return lowest - 1;',
        'new': '    return lowest;',
        'fails': [RECORD],
    }),
    'ended-at-finishing': dict(COMMON, **{
        'file': 'wait.c',
        'old': ('        if (!__JobPending(job)) {\n'
                '            continue;\n'
                '        }\n'
                '        if (lowest == 0 || job->RequestId < lowest) {'),
        'new': ('        if (!__JobPending(job) || job->State == GraphicsJobFinishing) {\n'
                '            continue;\n'
                '        }\n'
                '        if (lowest == 0 || job->RequestId < lowest) {'),
        'fails': [RECORD],
    }),
    'accepted-after-reply': dict(COMMON, **{
        'file': 'admission.c',
        'old': '    GraphicsProgressRecordUpdate(service, session);\n}',
        'new': '    (void)service;\n}',
        'fails': [RECORD],
    }),
    'not-stored-in-progress': dict(COMMON, **{
        'file': 'progress.c',
        'old': '        GraphicsProgressRecordUpdate(service, &service->Sessions[i]);\n',
        'new': '',
        'fails': [RECORD],
    }),
    'changes-not-counted': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    if (change == __ValuesEnded) {\n'
                '        __CountChange(service, session, progress, __ChangeWakeReaders);\n'
                '    } else if (change == __ValuesAcceptedOnly) {\n'
                '        __CountChange(service, session, progress, __ChangeQuiet);\n'
                '    }'),
        'new': '    (void)change;',
        'fails': [RECORD],
    }),
    'changes-always-counted': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    } else if (change == __ValuesAcceptedOnly) {\n'
                '        __CountChange(service, session, progress, __ChangeQuiet);\n'
                '    }'),
        'new': ('    } else {\n'
                '        __CountChange(service, session, progress, __ChangeQuiet);\n'
                '    }'),
        'fails': [RECORD],
    }),
    'record-at-open': dict(COMMON, **{
        'file': 'session.c',
        'old': ('    session->State = GraphicsSlotActive;\n'
                '    __SessionReference(service, freeIndex, sessionOut);'),
        'new': ('    session->State = GraphicsSlotActive;\n'
                '    (void)GraphicsProgressRecordMake(service, session);\n'
                '    __SessionReference(service, freeIndex, sessionOut);'),
        'fails': [RECORD],
    }),
    'storage-kept-after-failed-begin': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '        undo = storage->Destroy(service->Backend.Device, pages);',
        'new': '        undo = OS_EOK;',
        'fails': [RECORD],
    }),
    'import-after-failed-record': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    status = GraphicsProgressRecordMake(service, session);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'),
        'new': '    (void)GraphicsProgressRecordMake(service, session);\n',
        'fails': [RECORD],
    }),
    'closed-while-jobs-pend': dict(COMMON, **{
        'file': 'collection.c',
        'old': '    GraphicsCloseMappings(service, session);\n',
        'new': '    GraphicsCloseMappings(service, session);\n    (void)GraphicsCloseProgress(service, session);\n',
        'fails': [RECORD],
    }),
    'stop-not-marked': dict(COMMON, **{
        'file': 'service.c',
        'old': '    GraphicsProgressRecordsStop(service);\n',
        'new': '',
        'fails': [RECORD],
    }),
    'stop-replaced-by-closed': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': 'finalState = service->Stopping ? GraphicsProgressStopped : GraphicsProgressClosed;',
        'new': 'finalState = GraphicsProgressClosed;',
        'fails': [RECORD],
    }),
    'stop-counted-twice': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('        if (progress->RecordState == GraphicsProgressStopped) {\n'
                '            continue;\n'
                '        }\n'),
        'new': '',
        'fails': [RECORD],
    }),
    'reader-token-kept-at-close': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    readerStatus = __CloseReaderTokens(service, session);',
        'new': '    (void)__CloseReaderTokens;\n    readerStatus = OS_EOK;',
        'fails': [RECORD, 'graphics-protocol-client-views'],
    }),
    'reader-token-kept-at-end': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    for (i = 0; i < service->Info.MaxSessions; i++) {\n'
                '        status = __RevokeReader(service, progress, &progress->Readers[i]);'),
        'new': ('    for (i = 0; i < service->Info.MaxSessions && false; i++) {\n'
                '        status = __RevokeReader(service, progress, &progress->Readers[i]);'),
        'fails': [RECORD],
    }),
    'secret-not-compared': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': 'if (memcmp(buffer->Import.Secret, imageToken->Secret, sizeof(buffer->Import.Secret)) != 0) {',
        'new': 'if (false) {',
        'fails': [RECORD],
    }),
    'generation-of-reader': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    *sessionGenerationOut = owner->Generation;',
        'new': '    *sessionGenerationOut = reader->Generation;',
        'fails': [RECORD],
    }),
    'token-for-importer': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '            GraphicsClientViewRead,\n            caller->Principal,',
        'new': '            GraphicsClientViewRead,\n            owner->Caller.Principal,',
        'fails': [RECORD],
    }),
    'token-read-write': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '            GraphicsClientViewRead,\n            caller->Principal,',
        'new': '            GraphicsClientViewReadWrite,\n            caller->Principal,',
        'fails': [RECORD, 'graphics-protocol-client-views'],
    }),
    'one-token-for-all': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    entry = &progress->Readers[__SessionIndex(service, reader)];',
        'new': '    entry = &progress->Readers[0];',
        'fails': [RECORD],
    }),
    'repeat-exports-again': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    if (entry->State != GraphicsProgressReaderExported) {\n        status = ',
        'new': '    if (true) {\n        status = ',
        'fails': [RECORD, 'graphics-protocol-client-views'],
    }),
    'open-while-stopping': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    if (reader->State != GraphicsSlotActive || service->Stopping) {',
        'new': '    if (reader->State != GraphicsSlotActive) {',
        'fails': [RECORD],
    }),
    'open-while-closing': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    if (reader->State != GraphicsSlotActive || service->Stopping) {',
        'new': '    if (service->Stopping) {',
        'fails': [RECORD],
    }),
    'bit-4-without-views': dict(COMMON, **{
        'file': 'private.h',
        'old': 'return __GraphicsHasClientViews(service) && service->Backend.Storage->Import != NULL;',
        'new': 'return service->Backend.Storage != NULL && service->Backend.Storage->Import != NULL;',
        'fails': [RECORD],
    }),
    'second-import-allowed': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    if (GraphicsFindImport(service, token->ExportGlobalHandleID, &owner, &buffer) == OS_EOK) {\n'
                '        return OS_EBUSY;\n'
                '    }\n'),
        'new': '    (void)owner;\n',
        'fails': [RECORD],
    }),
    'second-import-by-secret': dict(COMMON, **{
        'file': 'buffer.c',
        'old': '    if (GraphicsFindImport(service, token->ExportGlobalHandleID, &owner, &buffer) == OS_EOK) {\n',
        'new': ('    if (GraphicsFindImport(service, token->ExportGlobalHandleID, &owner, &buffer) == OS_EOK &&\n'
                '        memcmp(buffer->Import.Secret, token->Secret, sizeof(buffer->Import.Secret)) == 0) {\n'),
        'fails': [RECORD],
    }),
    'refused-before-repeat': dict(COMMON, **{
        'file': 'buffer.c',
        'old': ('    if (creationId <= session->Resources.LastBufferCreationId) {\n'
                '        return __ReplayImport('),
        'new': ('    if (GraphicsFindImport(service, token->ExportGlobalHandleID, &owner, &buffer) == OS_EOK) {\n'
                '        return OS_EBUSY;\n'
                '    }\n'
                '    if (creationId <= session->Resources.LastBufferCreationId) {\n'
                '        return __ReplayImport('),
        'fails': [RECORD, 'graphics-import'],
    }),
    'released-import-not-counted': dict(COMMON, **{
        'file': 'buffer.c',
        'old': '            if (buffer->Storage == NULL || buffer->Origin != GraphicsBufferImported) {',
        'new': '            if (buffer->Storage == NULL || !buffer->Public || buffer->Origin != GraphicsBufferImported) {',
        'fails': [RECORD],
    }),
    'no-wake-after-end': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    if (change == __ValuesEnded) {\n'
                '        __CountChange(service, session, progress, __ChangeWakeReaders);\n'),
        'new': ('    if (change == __ValuesEnded) {\n'
                '        __CountChange(service, session, progress, __ChangeQuiet);\n'),
        'fails': [RECORD],
    }),
    'wake-on-accepted': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    } else if (change == __ValuesAcceptedOnly) {\n'
                '        __CountChange(service, session, progress, __ChangeQuiet);\n'),
        'new': ('    } else if (change == __ValuesAcceptedOnly) {\n'
                '        __CountChange(service, session, progress, __ChangeWakeReaders);\n'),
        'fails': [RECORD],
    }),
    'no-wake-at-stop': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '        __CountChange(service, &service->Sessions[i], progress, __ChangeWakeReaders);\n',
        'new': '        __CountChange(service, &service->Sessions[i], progress, __ChangeQuiet);\n',
        'fails': [RECORD],
    }),
    'no-wake-at-close': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '            wake = __ChangeWakeReaders;\n',
        'new': '            wake = __ChangeQuiet;\n',
        'fails': [RECORD],
    }),
    'wake-at-end-without-news': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    enum __ChangeWake               wake = __ChangeQuiet;\n',
        'new': '    enum __ChangeWake               wake = __ChangeWakeReaders;\n',
        'fails': [RECORD],
    }),
    'wake-before-store': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': ('    progress->Changes++;\n'
                '    atomic_store_explicit(&progress->Record->Changes, progress->Changes, memory_order_release);\n'
                '    if (wake == __ChangeWakeReaders) {\n'
                '        __WakeReaders(service, session, progress);\n'
                '    }\n'),
        'new': ('    if (wake == __ChangeWakeReaders) {\n'
                '        __WakeReaders(service, session, progress);\n'
                '    }\n'
                '    progress->Changes++;\n'
                '    atomic_store_explicit(&progress->Record->Changes, progress->Changes, memory_order_release);\n'),
        'fails': [RECORD],
    }),
    'wake-private': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    parameters.Flags = FUTEX_FLAG_WAKE;\n',
        'new': '    parameters.Flags = FUTEX_FLAG_WAKE | FUTEX_FLAG_PRIVATE;\n',
        'fails': [RECORD],
    }),
    'wake-failure-logged-each-time': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '        progress->WakeLog = GraphicsProgressFaultLogged;\n',
        'new': '',
        'fails': [RECORD],
    }),
    'wake-failure-silent': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '    if (progress->WakeLog == GraphicsProgressFaultNotLogged) {\n',
        'new': '    if (false) {\n',
        'fails': [RECORD],
    }),
    'final-ended-wakes-only-on-state': dict(COMMON, **{
        'file': 'progress_record.c',
        'old': '        if (change == __ValuesEnded || progress->RecordState != finalState) {\n',
        'new': '        (void)change;\n        if (progress->RecordState != finalState) {\n',
        'fails': [RECORD],
    }),
    'reader-reads-again': dict(BCM_MODULE, **{
        'file': 'record_futex.c',
        'old': '    parameters.Expected0 = (int)seen;\n',
        'new': '    parameters.Expected0 = (int)atomic_load(&record->Changes);\n    (void)seen;\n',
        'fails': [RECORD],
    }),
    'place-freed-after-send': dict(COMMON, **{
        'file': 'wait_replies.c',
        'old': ('    __ReleaseKept(kept);\n'
                '    __SendReply(request, &answer);\n'),
        'new': ('    __SendReply(request, &answer);\n'
                '    __ReleaseKept(kept);\n'),
        'fails': [WAITS],
    }),
    'reply-from-freed-place': dict(COMMON, **{
        'file': 'wait_replies.c',
        'old': '    __SendReply(request, &answer);\n',
        'new': '    __SendReply(kept->Message, &answer);\n',
        'fails': [WAITS],
    }),
    'detach-refuses-late': dict(COMMON, **{
        'file': 'protocol.c',
        'old': ('    memset(&g_binding, 0, sizeof(g_binding));\n'
                '    GraphicsV3dRequestsReset();\n'
                '\n'
                '    // No reply can be sent after detach. End every pending wait and answer it\n'
                '    // with OS_ECANCELLED while the server can still send. Jobs go on.\n'
                '    GraphicsServiceEndWaits(service);\n'
                '    GraphicsWaitRepliesAnswer();\n'),
        'new': ('    GraphicsServiceEndWaits(service);\n'
                '    GraphicsWaitRepliesAnswer();\n'
                '    memset(&g_binding, 0, sizeof(g_binding));\n'
                '    GraphicsV3dRequestsReset();\n'),
        'fails': [WAITS],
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
