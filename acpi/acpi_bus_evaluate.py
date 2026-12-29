"""The evaluation of an object of a device for its driver in acpi_bus_test.py
(OSIOCTLREQUEST_ACPI_EVALUATE, ddk/devices/acpi-evaluate.h, stage S6a of the
deviced work that reversed I7 and I11 of docs/acpi-input-design.md on
2026-12-21).

acpi_bus_test.py links services/deviced/firmware/acpi/evaluate.c with the
other namespace files, librt/libddk/system/devices/acpi-evaluate.c, and
acpi_bus_evaluate_test.c, which sends the requests. The fake OSDeviceIOCtl of
that file passes a request of libddk to the bus operations of the device, so
the libddk calls run end to end through the bus, the AML thread and ACPICA.
namespace.c is built with an evaluation deadline of DEADLINE_MS.

The DSDT: \\_SB.PRNT holds EVL0, the device that is evaluated, and SIBL, a
device next to it. Each holds names that only it has. EVL0 has a _DSM that
answers the HID over I2C UUID as the walk expects it, CLKD in the form of the
Asus Zenbook A16, values of each kind, values at each limit and one past it,
a method that echoes its arguments, one that returns nothing, one that fails,
one that sleeps, an alias of a method of its parent and a child device.

  evaluate        the values: an integer, a string, a buffer, nothing, CLKD
                  (a package of packages), the _DSM through
                  DeviceAcpiEvaluateDsm (functions 0 and 1), and arguments of
                  each kind echoed back. The names: a missing name, the
                  reserved names refused before the AML thread is asked,
                  names of the parent and the sibling, an alias, a device, a
                  method that fails. The limits of a result, each one at the
                  limit and one past it. Malformed requests: the buffer
                  length, the version, the name, too many arguments, a bad
                  item, bytes after the items. A handle that its path does
                  not name. The builders and readers of libddk and an answer
                  that is malformed. Every failure leaves the caller's
                  request as it was.
  evaluate-busy   a second evaluation of the device while one runs answers
                  OS_EBUSY, and a connections request of the same device is
                  answered meanwhile (the device lock is free). After the
                  first one, the device evaluates again.
  evaluate-timeout an evaluation that outlasts the deadline answers
                  OS_ETIMEOUT and leaves the caller's request as it was. One
                  sent right after it waits behind it and times out as well,
                  as the deadline counts from the queueing. Once the AML
                  thread is done, the result of the first is dropped with one
                  line, and a new evaluation works.
"""
import aml

FIRMWARE = 'services/deviced/firmware/acpi/'
EVALUATE = FIRMWARE + 'evaluate.c'
NAMESPACE = FIRMWARE + 'namespace.c'
DDK_EVALUATE = 'librt/libddk/system/devices/acpi-evaluate.c'
BUS_DEVICE = 'services/deviced/bus/acpi/device.c'
TEST = 'testing/acpi/acpi_bus_evaluate_test.c'
FAKES = [TEST, DDK_EVALUATE]

# The evaluation deadline of these builds, and how long SLOW sleeps. The
# busy and timeout scenarios wait for the sleep to end.
DEADLINE_MS = 600

OK, ENOENT, EINVALPARAMS, EPERMISSIONS, ETIMEOUT, ENOTSUPPORTED, EBUSY, EBUFFER, EDEVFAULT, EPROTOCOL = \
    0, 3, 4, 5, 6, 8, 10, 18, 24, 25

SB = '\\_SB_.'
EVL0 = SB + 'PRNT.EVL0'

# The HID over I2C _DSM UUID 3cdff6f7-4267-4555-ad05-b30a3d8938de, as ToUUID
# writes it.
HID_DSM_UUID = bytes([0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45, 0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38,
                      0xDE])
ARG1, ARG2 = b'\x69', b'\x6a'


def extra_flags(path):
    """namespace.c gets a short evaluation deadline, and the test knows it."""
    return ['-D__AML_EVALUATE_DEADLINE_MS=%dU' % DEADLINE_MS] if path in (NAMESPACE, TEST) else []


def _hid(text):
    return aml.name('_HID', aml.string(text))


def _alias(source, name):
    """Alias: a second name for an object (AliasOp)."""
    return b'\x06' + aml.name_string(source) + aml.name_seg(name)


def _integers(count, value=1):
    return aml.package(*[aml.integer(value)] * count)


def dsdt_evaluate():
    clkd = [(0, 19200, 100, 7, 26, 10, 11), (0, 19200, 400, 2, 24, 5, 12), (0, 19200, 1000, 1, 18, 3, 9),
            (0,) * 7]
    evl0 = aml.device(
        'EVL0', _hid('VALI0E01'),
        aml.method('_DSM', 4, aml.if_(
            aml.lequal(aml.ARG0, aml.buffer(HID_DSM_UUID)),
            aml.if_(aml.lequal(ARG2, aml.ZERO), aml.return_(aml.buffer(b'\x03'))),
            aml.if_(aml.lequal(ARG2, aml.ONE), aml.return_(aml.integer(0x20)))),
            aml.return_(aml.buffer(b'\x00'))),
        aml.name('CLKD', aml.package(*[aml.package(*[aml.integer(value) for value in row]) for row in clkd])),
        aml.name('VINT', aml.integer(0x1234567890ABCDEF)),
        aml.name('VSTR', aml.string('hello')),
        aml.name('VBUF', aml.buffer(b'\x01\x02\x03\x04\x05')),
        # ECHO(selector, a, b, c) returns argument selector.
        aml.method('ECHO', 4,
                   aml.if_(aml.lequal(aml.ARG0, aml.ONE), aml.return_(ARG1)),
                   aml.if_(aml.lequal(aml.ARG0, aml.integer(2)), aml.return_(ARG2)),
                   aml.return_(aml.ARG3)),
        aml.method('NOTH', 0),
        # Reads a name the DSDT never defines, so the method fails.
        aml.method('FAIL', 0, aml.return_(aml.reference('\\OSYS'))),
        aml.method('SLOW', 0, aml.sleep(DEADLINE_MS * 5 // 2), aml.return_(aml.integer(7))),
        aml.method('_PS0', 0, aml.return_(aml.integer(0x50))),
        aml.method('_STA', 0, aml.return_(aml.integer(0x0F))),
        # The limits of a result: at the limit and one past it.
        aml.name('MAXB', aml.buffer(bytes(range(256)))),
        aml.name('BIGB', aml.buffer(bytes(257))),
        aml.name('MAXS', aml.string('s' * 255)),
        aml.name('BIGS', aml.string('s' * 256)),
        aml.name('MAXP', aml.package(*[aml.buffer(b'')] * 64)),
        aml.name('BIGP', aml.package(*[aml.buffer(b'')] * 65)),
        # 63 integers take 8 + 63 * 16 = 1016 bytes, 64 take 1032.
        aml.name('FITS', _integers(63)),
        aml.name('OVER', _integers(64)),
        aml.name('DEEP', aml.package(aml.package(aml.package(aml.ONE)))),
        aml.name('REFS', aml.package(aml.reference('\\_SB_.PRNT'))),
        _alias('\\_SB_.PRNT.PMTH', 'ALMT'),
        _alias('\\_SB_.PRNT.PONL', 'ALDT'),
        aml.device('SUBD', aml.name('_ADR', aml.ZERO)))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('PRNT', _hid('VALI0E00'),
                   aml.name('PONL', aml.integer(0x77)),
                   aml.method('PMTH', 0, aml.return_(aml.integer(5))),
                   evl0,
                   aml.device('SIBL', _hid('VALI0E02'), aml.name('SONL', aml.integer(0x55))),
                   aml.device('EVL1', _hid('VALI0E03'), aml.name('VINT', aml.integer(0x31))))))


def _results(run):
    """The eval lines: label -> (status, rest)."""
    result = {}
    for line in run.text.splitlines():
        if line.startswith('eval '):
            parts = line.split(' ', 3)
            assert parts[1] not in result, line
            result[parts[1]] = (int(parts[2]), parts[3] if len(parts) > 3 else '')
    return result


def _expect(results, label, status, rest=None):
    assert label in results, (label, sorted(results))
    assert results[label][0] == status, (label, results[label], status)
    if rest is not None:
        assert results[label][1] == rest, (label, results[label][1], rest)


CLKD_TEXT = ('p[p[i:0x0,i:0x4b00,i:0x64,i:0x7,i:0x1a,i:0xa,i:0xb],p[i:0x0,i:0x4b00,i:0x190,i:0x2,i:0x18,i:0x5,'
             'i:0xc],p[i:0x0,i:0x4b00,i:0x3e8,i:0x1,i:0x12,i:0x3,i:0x9],p[i:0x0,i:0x0,i:0x0,i:0x0,i:0x0,i:0x0,'
             'i:0x0]]')


def check_evaluate(run):
    results = _results(run)
    # Values of each kind.
    _expect(results, 'VINT', OK, 'i:0x1234567890abcdef')
    _expect(results, 'VSTR', OK, 's:hello')
    _expect(results, 'VBUF', OK, 'b:0102030405')
    _expect(results, 'NOTH', OK, 'none')
    _expect(results, 'CLKD', OK, CLKD_TEXT)
    _expect(results, 'dsm-1', OK, 'i:0x20')
    _expect(results, 'dsm-0', OK, 'b:03')
    _expect(results, 'dsm-other-uuid', OK, 'b:00')
    # Arguments of each kind come back as they went.
    _expect(results, 'echo-string', OK, 's:vali')
    _expect(results, 'echo-buffer', OK, 'b:deadbeef')
    _expect(results, 'echo-package', OK, 'p[i:0x1,p[i:0x2,s:x],b:09,s:]')
    _expect(results, 'echo-empty-package', OK, 'p[]')
    # Names.
    _expect(results, 'MISS', ENOENT)
    for name in ('_PS0', '_PS3', '_STA', '_INI', '_CRS', '_SRS', '_ON_', '_EJ0'):
        _expect(results, name, EPERMISSIONS, 'unchanged')
        assert run.log(r'^acpi: the driver of %s asked to evaluate %s, a reserved name, refused$' %
                       (EVL0.replace('\\', '\\\\').replace('.', '\\.'), name), level=2), name
    # _PS0 never ran: the AML thread logged nothing for it.
    assert not run.log(r'_PS0 of'), run.logs
    _expect(results, 'PONL', ENOENT, 'unchanged')
    _expect(results, 'PMTH', ENOENT, 'unchanged')
    _expect(results, 'SONL', ENOENT, 'unchanged')
    # ACPICA's lookup answers the method of a method alias, whose parent is
    # PRNT. An alias of a data object is an object of type 21.
    _expect(results, 'ALMT', ENOENT, 'unchanged')
    assert run.log(r'^acpi: ALMT found for .*EVL0 is not a child of the device, it is not evaluated$', level=3)
    _expect(results, 'ALDT', ENOTSUPPORTED, 'unchanged')
    assert run.log(r'^acpi: ALDT of .*EVL0 is an object of type 21, which is not evaluated for a driver$', level=2)
    assert run.log(r'^acpi: SUBD of .*EVL0 is an object of type 6, which is not evaluated for a driver$', level=2)
    _expect(results, 'SUBD', ENOTSUPPORTED, 'unchanged')
    _expect(results, 'FAIL', EDEVFAULT, 'unchanged')
    assert run.log(r'^acpi: FAIL of .*EVL0 failed for its driver \(AE_NOT_FOUND\)$', level=3)
    # Limits of a result.
    _expect(results, 'MAXB', OK, 'b:' + bytes(range(256)).hex())
    _expect(results, 'MAXS', OK, 's:' + 's' * 255)
    _expect(results, 'MAXP', OK, 'p[' + ','.join(['b:'] * 64) + ']')
    _expect(results, 'FITS', OK, 'p[' + ','.join(['i:0x1'] * 63) + ']')
    for name, reason in (('BIGB', 'a buffer that is too long'), ('BIGS', 'a string that is too long or holds a zero '
                                                                         'byte'),
                         ('BIGP', 'a package that is nested too deep or has too many elements'),
                         ('OVER', 'a result that does not fit'),
                         ('DEEP', 'a package that is nested too deep or has too many elements'),
                         ('REFS', 'a value of a kind that is not handed to drivers')):
        _expect(results, name, ENOTSUPPORTED, 'unchanged')
        assert len(run.log(r'^acpi: %s of .*EVL0 answered %s \(type \d+\), which is not handed to its driver$' %
                           (name, reason), level=2)) == 1, name
    # Malformed requests are refused before the AML thread is asked.
    for label in ('short-buffer', 'version', 'name-lower', 'name-digit-first', 'name-zero', 'five-arguments',
                  'bad-type', 'trailing-bytes', 'string-without-zero', 'deep-argument', 'long-length'):
        _expect(results, label, EINVALPARAMS, 'unchanged')
    _expect(results, 'four-arguments', OK, 'i:0x6')
    # A handle that its path does not name is never used.
    _expect(results, 'stale-handle', ENOENT, 'unchanged')
    assert run.log(r'^acpi: .*EVL0 is no longer the device the walk found, VINT is not evaluated$', level=2)
    _expect(results, 'other-device', OK, 'i:0x31')
    # The builders and readers of libddk.
    for label, status in (('ddk-name-short', EINVALPARAMS), ('ddk-name-long', EINVALPARAMS),
                          ('ddk-fifth-argument', EINVALPARAMS), ('ddk-deep-package', EINVALPARAMS),
                          ('ddk-many-elements', EINVALPARAMS), ('ddk-long-string', EINVALPARAMS),
                          ('ddk-long-buffer', EINVALPARAMS), ('ddk-full', EBUFFER),
                          ('ddk-unchanged-on-failure', OK),
                          ('ddk-wrong-type', EINVALPARAMS), ('ddk-element-past-end', ENOENT),
                          ('ddk-answer-two-items', EPROTOCOL), ('ddk-answer-trailing', EPROTOCOL),
                          ('ddk-answer-version', EPROTOCOL)):
        _expect(results, label, status)
    # libddk refuses a package that still waits for its elements itself.
    _expect(results, 'ddk-open-package', EINVALPARAMS, 'not-sent')
    for label in ('parse-truncated', 'parse-type', 'parse-integer-length', 'parse-string-no-zero',
                  'parse-string-early-zero', 'parse-buffer-long', 'parse-package-many', 'parse-package-deep',
                  'parse-element-truncated', 'check-trailing', 'check-missing'):
        _expect(results, label, EPROTOCOL)
    _expect(results, 'parse-deepest-integer', OK)
    _expect(results, 'ddk-call-bytes', OK, '64')


def check_busy(run):
    results = _results(run)
    _expect(results, 'slow', ETIMEOUT, 'unchanged')
    _expect(results, 'second', EBUSY, 'unchanged')
    _expect(results, 'connections', OK)
    _expect(results, 'after', OK, 'i:0x1234567890abcdef')
    assert run.log(r'^acpi: %s already runs an evaluation for its driver \(%d\)$' %
                   (EVL0.replace('\\', '\\\\').replace('.', '\\.'), EBUSY), level=2)


def check_timeout(run):
    results = _results(run)
    _expect(results, 'slow', ETIMEOUT, 'unchanged')
    _expect(results, 'queued', ETIMEOUT, 'unchanged')
    _expect(results, 'later', OK, 'i:0x1234567890abcdef')
    assert run.log(r'^acpi: the evaluation did not finish within %d ms \(it ran for \d+ ms\), its caller gives up$'
                   % DEADLINE_MS, level=3)
    assert run.log(r'^acpi: the evaluation did not start within %d ms, the AML thread is still busy with an earlier '
                   r'request$' % DEADLINE_MS, level=3)
    assert run.log(r'^acpi: the evaluation finished after \d+ ms, after its caller gave up, and its result is '
                   r'dropped \(0\)$', level=2)


SCENARIOS = [
    ('evaluate', dsdt_evaluate, ['evaluate=values', 'evaluate=names', 'evaluate=limits', 'evaluate=malformed',
                                 'evaluate=stale', 'evaluate=ddk'], check_evaluate),
    ('evaluate-busy', dsdt_evaluate, ['evaluate=busy'], check_busy),
    ('evaluate-timeout', dsdt_evaluate, ['evaluate=timeout'], check_timeout),
]

# The lookup in __FindObject. AcpiGetHandle never searches the levels above
# the device, so the parent check can only be caught together with a lookup
# that does.
LOOKUP = '    acpiStatus = AcpiGetHandle(evaluation->Device, (char*)name, object);\n'
UPSEARCH = ('    ACPI_HANDLE scope = evaluation->Device;\n'
            '    do {\n        acpiStatus = AcpiGetHandle(scope, (char*)name, object);\n'
            '    } while (ACPI_FAILURE(acpiStatus) && ACPI_SUCCESS(AcpiGetParent(scope, &scope)));\n')
PARENT_CHECK = '    if (ACPI_FAILURE(acpiStatus) || parent != evaluation->Device) {'
NO_PARENT_CHECK = '    if (ACPI_FAILURE(acpiStatus)) {'
FIND_LOOKUP = (LOOKUP + '    if (acpiStatus == AE_NOT_FOUND) {\n        return OS_ENOENT;\n    }\n'
               '    if (ACPI_FAILURE(acpiStatus)) {\n'
               '        ERROR("acpi: looking up %s below %s failed (%s)", name, evaluation->Path, '
               'AcpiFormatException(acpiStatus));\n'
               '        return OS_ENOENT;\n    }\n\n'
               '    acpiStatus = AcpiGetParent(*object, &parent);\n' + PARENT_CHECK)

MUTATIONS = [
    # The check before the AML thread (evaluate.c).
    (EVALUATE, "    if (request->Name[0] == '_' && memcmp(request->Name, g_dsmName, DEVICE_ACPI_NAME_LENGTH) != 0) {",
     "    if (request->Name[0] == '\\0' && memcmp(request->Name, g_dsmName, DEVICE_ACPI_NAME_LENGTH) != 0) {",
     'a driver runs any reserved name'),
    (EVALUATE, '        if (!__IsNameCharacter(request->Name[i], i)) {', '        if (0) {',
     'a name that is no name segment is looked up'),
    (EVALUATE, '    status = DeviceAcpiValuesCheck(request->Data, request->Length, request->Count);\n',
     '    status = OS_EOK;\n', 'malformed arguments reach the AML thread'),
    (EVALUATE, '    if (request->Count > DEVICE_ACPI_MAX_ARGUMENTS || request->Length',
     '    if (request->Count > DEVICE_ACPI_MAX_ARGUMENTS + 1 || request->Length', 'five arguments are accepted'),
    (EVALUATE, '    if (request->Version != DEVICE_ACPI_EVALUATE_VERSION) {', '    if (0) {',
     'a request of another version is read'),
    # The lookup on the AML thread.
    (EVALUATE, PARENT_CHECK, '    if (ACPI_FAILURE(acpiStatus)) {',
     'the parent check is dropped: an alias runs the method of another device'),
    (EVALUATE, FIND_LOOKUP, FIND_LOOKUP.replace(LOOKUP, UPSEARCH).replace(PARENT_CHECK, NO_PARENT_CHECK),
     'the lookup searches the levels above the device and the parent check is dropped'),
    (EVALUATE, '        case ACPI_TYPE_PACKAGE:\n            return OS_EOK;\n        default:',
     '        case ACPI_TYPE_PACKAGE:\n            return OS_EOK;\n        default:\n            return OS_EOK;',
     'an alias or a device is evaluated'),
    (EVALUATE, '    if (ACPI_FAILURE(acpiStatus) || current != evaluation->Device) {',
     '    if (ACPI_FAILURE(acpiStatus)) {', 'a handle that its path does not name is used'),
    (EVALUATE, '        return OS_EDEVFAULT;', '        return OS_ENOENT;', 'failing AML looks like a missing name'),
    # Packing the result.
    (EVALUATE, '    if (size > capacity - *used) {\n        return OS_ENOTSUPPORTED;',
     '    if (0) {\n        return OS_ENOTSUPPORTED;', 'a result larger than the data area is written'),
    (EVALUATE, '            if (object->Buffer.Length > DEVICE_ACPI_MAX_BUFFER) {',
     '            if (object->Buffer.Length > DEVICE_ACPI_MAX_BUFFER + 1) {', 'a buffer over the limit is handed over'),
    (EVALUATE, '            if (object->String.Length > DEVICE_ACPI_MAX_STRING ||',
     '            if (object->String.Length > DEVICE_ACPI_MAX_STRING + 1 ||', 'a string over the limit is handed over'),
    (EVALUATE, '            if (depth > DEVICE_ACPI_MAX_DEPTH || object->Package.Count > DEVICE_ACPI_MAX_ELEMENTS) {',
     '            if (depth > DEVICE_ACPI_MAX_DEPTH + 1 || object->Package.Count > DEVICE_ACPI_MAX_ELEMENTS) {',
     'a package nested three deep is handed over'),
    (EVALUATE, '            if (depth > DEVICE_ACPI_MAX_DEPTH || object->Package.Count > DEVICE_ACPI_MAX_ELEMENTS) {',
     '            if (depth > DEVICE_ACPI_MAX_DEPTH || object->Package.Count > DEVICE_ACPI_MAX_ELEMENTS + 1) {',
     'a package of 65 elements is handed over'),
    (EVALUATE, '        default:\n            failure->Reason = "a value of a kind that is not handed to drivers";\n'
               '            return OS_ENOTSUPPORTED;',
     '        default:\n            return OS_EOK;', 'a reference is handed over'),
    (EVALUATE, '    call->Count = 1;\n    call->Length = used;', '    call->Count = 1;\n    call->Length = used - 4;',
     'the result length is wrong'),
    # The request to the AML thread (namespace.c).
    (NAMESPACE, '    [__AmlOperationEvaluate]        = { "evaluation", __AML_EVALUATE_DEADLINE_MS }',
     '    [__AmlOperationEvaluate]        = { "evaluation", __AML_LOAD_DEADLINE_MS }',
     'an evaluation waits as long as the namespace load'),
    (NAMESPACE, '            if (request->Status == OS_EOK) {\n                *(struct DeviceAcpiEvaluateRequest*)output',
     '            if (1) {\n                *(struct DeviceAcpiEvaluateRequest*)output',
     'a failed evaluation writes to the caller'),
    (NAMESPACE, '    request->Evaluation.Call = *call;\n', '',
     'the AML thread gets no copy of the arguments'),
    # The bus (device.c).
    (BUS_DEVICE, '    if (device->Evaluation == AcpiBusEvaluationRunning) {', '    if (0) {',
     'two evaluations of one device run at once'),
    (BUS_DEVICE, '    device->Evaluation = AcpiBusEvaluationRunning;\n    usched_mtx_unlock(&device->Lock);\n\n'
                 '    // The AML thread logs a failure with its reason.\n'
                 '    status = AcpiNamespaceEvaluate(device->Node->Handle, path, buffer);\n\n'
                 '    usched_mtx_lock(&device->Lock);\n',
     '    device->Evaluation = AcpiBusEvaluationRunning;\n'
     '    status = AcpiNamespaceEvaluate(device->Node->Handle, path, buffer);\n',
     'the device lock is held across the wait for the AML thread'),
    (BUS_DEVICE, '    device->Evaluation = AcpiBusEvaluationIdle;\n', '',
     'the device stays busy after an evaluation'),
    (BUS_DEVICE, '    if (buffer == NULL || length != sizeof(struct DeviceAcpiEvaluateRequest)) {',
     '    if (buffer == NULL) {', 'a short evaluation buffer is read'),
    (BUS_DEVICE, '    status = AcpiEvaluateCheckRequest(path, buffer);\n', '    status = OS_EOK;\n',
     'the request is not checked'),
    # libddk.
    (DDK_EVALUATE, '    if (call->OpenCount == 0 && call->Request.Count == DEVICE_ACPI_MAX_ARGUMENTS) {',
     '    if (0) {', 'libddk adds a fifth argument'),
    (DDK_EVALUATE, '    if (size > DEVICE_ACPI_EVALUATE_DATA_SIZE - call->Request.Length) {',
     '    if (size > DEVICE_ACPI_EVALUATE_DATA_SIZE + 64 - call->Request.Length) {',
     'libddk writes past the data area'),
    (DDK_EVALUATE, 'count > DEVICE_ACPI_MAX_ELEMENTS || call->OpenCount == DEVICE_ACPI_MAX_DEPTH) {',
     'count > DEVICE_ACPI_MAX_ELEMENTS) {', 'libddk nests packages three deep'),
    (DDK_EVALUATE, '        call->Open[call->OpenCount - 1]--;\n', '',
     'the elements of a package count as arguments'),
    (DDK_EVALUATE, '                memchr(bytes + sizeof(header), 0, header.Length) != bytes + sizeof(header) + '
                   'header.Length - 1) {',
     '                0) {', 'a string without its ending zero is read'),
    (DDK_EVALUATE, '            if (header.Length > DEVICE_ACPI_MAX_ELEMENTS || depth > DEVICE_ACPI_MAX_DEPTH) {',
     '            if (header.Length > DEVICE_ACPI_MAX_ELEMENTS) {', 'a package nested three deep is read'),
    (DDK_EVALUATE, '    if (offset != length) {\n        return OS_EPROTOCOL;', '    if (0) {\n        return OS_EPROTOCOL;',
     'bytes after the last item are accepted'),
    (DDK_EVALUATE, '    if (call->Request.Version != DEVICE_ACPI_EVALUATE_VERSION || call->Request.Count > 1 ||',
     '    if (call->Request.Version != DEVICE_ACPI_EVALUATE_VERSION ||', 'an answer of two items is read'),
    (DDK_EVALUATE, '    if (call->OpenCount != 0) {\n        return OS_EINVALPARAMS;\n    }\n\n    status = OSDeviceIOCtl(',
     '    status = OSDeviceIOCtl(', 'a package without its elements is sent'),
    (DDK_EVALUATE, '    if (index >= package->Length) {\n        return OS_ENOENT;',
     '    if (index > package->Length) {\n        return OS_ENOENT;', 'an element past the end is read'),
]
