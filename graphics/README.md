# Graphics buffer acceptance harness

This Linux host harness builds the real graphics core, Gracht runtime, generated
bindings and libos fence/reservation implementations from this source tree. It
uses a software backend with deterministic delayed byte-fill commands and both
host allocation and native SHM storage. No download or GPU is required.

Run out of tree:

```sh
cmake -S /path/to/vali/testing/graphics -B /tmp/graphics-build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/graphics-build -j 4
ctest --test-dir /tmp/graphics-build --output-on-failure
```

Use a separate build for AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
cmake -S /path/to/vali/testing/graphics -B /tmp/graphics-sanitized -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_C_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer'
cmake --build /tmp/graphics-sanitized -j 4
ctest --test-dir /tmp/graphics-sanitized --output-on-failure
```

The socket tests need permission to create local Linux abstract Unix sockets.
They do not create socket paths in the filesystem. The process fixture uses a
unique name, observes server readiness, applies timeouts, and terminates only its
own children on failure. Assertions remain enabled in Release test builds.

## Acceptance coverage

| Test | Behavior checked |
| --- | --- |
| `graphics-core` | Original negotiation, authentication, context retry, quotas, stale generations and cleanup tests. |
| `graphics-buffers` | Zeroed allocation, buffer replay, range overflow, byte/slot/job limits, stable completion snapshots, ordered fills, independent session progress, released dependency capacity, failed preparation/start/poll/write and post-disconnect draining. |
| `graphics-protocol` | Two real connections, generated codecs, malformed request rejection, authenticated buffer/fill/completion calls, range/count limits, duplicate submission, pending readback, empty error replies and stale references. Mapping calls: create, retry, query and release, empty error replies, a truncated create, and a mapping left bound at disconnect. Job calls: `get_job_limits`, the test copy with accesses, a mapping and a dependency, retries, rejected lists, modes and ranges, and a truncated copy. `export_buffer_view` returning `OS_ENOTSUPPORTED` with an empty reply, since host storage cannot be shared. |
| `graphics-mappings` | GPU mappings in the core: create, query and release, creation retries, stale, cross-session and wrong-type references, the per-session limit, Bind and Unbind failures, buffer release while mapped, stable and separate addresses, session close, disconnect and service destroy, creation in a closing session or stopping service, a retry while Unbind is pending, and a backend without memory callbacks. |
| `graphics-jobs` | Multi-buffer jobs: copies across buffers, duplicate and aliased accesses merging to write, a mapping and its buffer as one storage, readers that do not wait for each other, read/write and write/write order within and across contexts, several dependencies including failed ones, list limits, every replay case, a partial write failing after a failed writer while an overwrite runs, and the exact accesses Prepare receives (order, size, mode, GPU address and Bind state). |
| `graphics-job-lifetimes` | Buffer, mapping and completion release right after acceptance, mapping unbind after its last job, session close and disconnect with pending multi-buffer jobs, a backend without memory callbacks, CPU access blocking every access that reaches the buffer, the fence pool holding many waiting jobs whose dependencies ended and were released, and a failed libos finish that is retried and drops each use count once. |
| `graphics-job-rollback` | Admission failure at each step: a bad reference in the middle of the list, a busy buffer late in the list, a released dependency, an empty fence pool, a failed Prepare, a rejected range and a failed publication. Free fences, job entries, live backend jobs and every use count must be unchanged, and the request ID unused. Also a closing context, the libos dependency scratch filled to its exact bound, and every job limit checked at service creation. |
| `graphics-shm` | Real libos SHM wrappers and native adapter: stable mappings, explicit CPU modes, protected End failures, stale tokens, active-view disconnect and retryable close/partial release. The adapter's callbacks called directly: a second Begin and a Destroy while CPU access is active, a Begin after a failed Destroy, sizes of zero and past the 32-bit token length, and a receiver of UUID_INVALID. |
| `graphics-client-views` | Client views with the SHM adapter: export, attach, map, a client write that a copy job reads and a read back through a read-only view, all inside client CPU access; a read-only token refusing a writable mapping and a write session; identical and changed retries; a token used by another group, also the service's; stale, cross-session, wrong-type and out-of-range references, unknown access, a closing session and a stopping service; revoke on buffer release, session close, disconnect and service destroy, each with a later attach failing while the client's mapping stays readable; a failed revoke that keeps the storage and is retried by collection and by session close, and a successful revoke that clears the whole record; a failed export and a receiver wider than 32 bits leaving no trace; host storage without view callbacks; feature bits and an incomplete view table. |
| `graphics-client-view-jobs` | Jobs and client CPU access: a copy waiting for a client writer and running after it ends, a client reader not stopping a reading job, a client reader making the job wait at its write step without reading the source twice, the service's read and write returning `OS_EBUSY` while the client holds conflicting access, and a client stalling its own session close. |
| `graphics-protocol-client-views` | `export_buffer_view` through the generated codecs with SHM storage: feature bit 2, the token and size, an identical retry, a changed access, an unknown access value, another session, a wrong-type reference and a truncated request, each with an empty reply and no export; a token that the wire conversion refuses, through a test-only wrapper around Export, giving an error with an empty reply; the test read refused while the client writes and seeing its bytes afterwards; revoke through `release_buffer`. |
| `graphics-shm-process-clients` | The same two-process client flow through native SHM storage with a host kernel boundary. |
| `graphics-waits` | Completion waits in the core: an ended job and a zero, past or equal deadline answered at once; a wait answered when the job ends, for a successful job, a failed job and a rejected Start; a timeout that leaves the job, its counts and its fence as they were, followed by a second wait that gets the result; no deadline, also at the largest time; never early, also when an older time is passed in; an ended failed job answered at once with `OS_EOK` and the failure as result; several waits on one completion, each answered once; the full table answering `OS_EBUSY` while answers known at once still work; released, stale, wrong-type, out-of-range and cross-session references and another caller; two sessions that do not disturb each other; `GraphicsWaitDrop` undoing a registration and refusing a finished or unknown wait. |
| `graphics-wait-lifetimes` | Waits that end early: completion release and buffer release (`OS_ENOENT`), session close (`OS_ENOENT`, also while close is busy), disconnect (no reply, also for a finished wait not handed over yet) and service stop (`OS_ECANCELLED`). Jobs go on in every case. Wait entries and fences are back where they were, a finished wait that is never taken does not stop session close or destroy, and a service without buffers has no wait table. After a destroy attempt that returned `OS_EBUSY`, new waits of both kinds get `OS_ECANCELLED` at once, also for a stale reference, and nothing is registered. Changed private generations of a job entry and a buffer entry end pending waits with `OS_ENOENT`. A job held in Finishing, by a failed libos finish or by hand, is pending for poll and wait, and the wait is answered once the job is complete. |
| `graphics-buffer-waits` | Buffer waits: an idle buffer answered at once, a wait that ends only after every job in every context, a job that names only the mapping, a job accepted while the wait is pending, deadlines and timeouts that keep the jobs, references that do not resolve, and completion and buffer waits sharing one table. |
| `graphics-protocol-waits` | `wait_completion` and `wait_buffer` through the generated codecs: immediate answers, including a job that ended with a failure; a timeout reply with a zero result; late replies that reach the right client and the right request and never come early; several replies read in another order; early ends through `release_completion`, `release_buffer` and `close`; a full table; a request larger than any wait request (`OS_EPROTOCOL`, nothing kept) and a truncated one; a request that fails authentication, for both operations, with nothing registered or kept; a direct keep into a held place or past the last place, refused without touching the held request; a place held by hand for the next index, so a wait request cannot be kept and the handler undoes the registration and replies with the error; a disconnect with waits pending, which frees their kept requests while another client's wait goes on; detach answering a pending wait with `OS_ECANCELLED`; and, after attaching again, new waits of both kinds after a busy destroy attempt, answered `OS_ECANCELLED` at once. |
| `graphics-v3d-vali-device` | The V3D device layer of Mesa (`librt/mesa/src/broadcom/vali`) over real connections: open and close; close while buffers, GPU mappings, a mapped view, sync objects and a sync file are held and a job runs, with nothing left once the job ends; sync files duplicated, merged and closed after their device; two devices whose handles mean nothing to each other; a third open the session limit refuses, with its transport closed; a lost `create_context` reply; a service without GPU mappings and one without client views, each refused with `ENODEV` after `get_device` alone, with the transport closed once. |
| `graphics-v3d-vali-handles` | The same layer: every request without a connection fails with `ENOSYS`, writes nothing and sends nothing; unknown, closed and stale device, buffer, sync object and sync file handles, bad flags, sizes, offsets and missing structures for every call, each failing with the DRM errno and sending nothing. |
| `graphics-v3d-vali-buffer` | The same layer: create, map, write and read back through the service; nonzero, distinct and stable GPU addresses; one view and one mapping per buffer; the buffer and byte limits, a storage failure, a bind failure, a GPU address past 4 GiB and an export failure, each leaving nothing behind; answers that break the contract (GPU address 0, a mapping shorter than the buffer, a view of another size, a token shorter than the buffer), each refused and given back; lost `create_buffer`, `create_mapping` and release replies, a wait that reports success before the reply arrived, a call that fails before it is sent, and both attempts lost; a buffer the service no longer has, which `GEM_CLOSE` reports as `ENOENT`; `WAIT_BO` idle, polled with a zero timeout, timing out and ending with the job. |
| `graphics-v3d-vali-sync` | The same layer: sync objects created signaled and without a fence; waits with a poll, a passed time, a deadline that runs out and one that does not; a failed job counting as signaled; `WAIT_ALL` over several sync objects; a wait for any over several that answers from what has ended, with `first_signaled`, and `-ENOSYS` when nothing has ended and the deadline lies ahead; one sync object waited for with its deadline; replacing and sharing a completion and its release when the last sync object goes; destroy reporting a completion the service no longer has. |
| `graphics-v3d-vali-sync-file` | The same layer: export as a snapshot, import, a signaled sync file, duplicate, merge of two and into none, the six close orders of a sync object, a sync file and its duplicate, close reporting a completion the service no longer has, and sync files of two devices. |
| `graphics-process-clients` | Separate server and two client processes upload, submit/retry, poll and verify partial-fill readback. Both leave work pending after releasing public references; the server timer finishes all four jobs and frees every resource. |

The delayed fill covers only its requested range; clients verify surrounding bytes
remain unchanged. Completion A remains complete while B on the same context is
pending. Poll errors leave contexts and storage valid; pending work cannot be read
or freed. A full CPU overwrite repairs failed writer history through real libos
reservation operations. The capacity regression keeps old dependency fences after
their original completion slots are recycled.

## The V3D device layer of Mesa

The `graphics-v3d-vali-*` tests compile the device layer sources from
`librt/mesa/src/broadcom/vali` for the host, except the Vali transport, and
run them against this core with the SHM storage, GPU mappings and client views.
`v3d_vali_fixture.c` supplies the layer's transport through
`v3d_vali_device_open_transport`, one real connection per device. The test
process is the server and the client on one thread. While the layer waits for
a reply, the transport handles the server's requests, and when the reply is
still missing it makes one progress call of the service with the host's
monotonic time, the clock the layer reads. The device moves one tick on each
of those calls only when the test sets `V3DTestDeviceRunning`, so a test can
let a deadline run out while a job stands still. Kernel calls run as the
client's group, and the fixture switches to the service's group while it runs
the server, so the layer attaches view tokens as the client.

The layer cannot submit jobs yet. The tests submit test fills on the layer's
session through the private surface in `v3d_vali_private.h` and hand their
completions to sync objects with `v3d_vali_syncobj_set_completion`. The
transport can drop replies after the service carried a call out, and fail a
call before it is sent, to check the layer's repeated requests. It can also
report success for a wait whose reply has not arrived. The fixture creates its
own core, so it can move GPU addresses past 4 GiB or to 0, and leave out the
memory callbacks or the client view callbacks. The test programs link with
`--wrap` for `ctt_graphics_create_mapping_response` and
`ctt_graphics_export_buffer_view_response`. The fixture's wrappers write wrong
lengths and sizes into those replies on their way to the client, while the
service itself works as it should. Its context
callbacks count contexts like the test backend's own. `v3d_vali_log.c` stands
in for Mesa's logging, which needs more of Mesa than the tests build.

## Test-specific boundaries

`graphics_test.gr` is compiled and registered only here. It provides bounded
read/write copies, two typed jobs and deterministic device progress. The fill
job has one access. The copy job reads its first access and writes its second,
and further accesses only take part in ordering. Both jobs check their byte
ranges in Prepare and reach the bytes only through the storage callbacks. The
common production contract carries buffer management, job limits and completion
polling, not command semantics or diagnostic byte arrays. No hardware extension
is enabled.

The test backend also has an ordering-only job (`GraphicsTestSubmitOrder`). It
may name any accesses with any modes and touches no bytes, so tests can hold
reader entries without a destination buffer. Each Prepare call records the
resolved accesses it received in `Execution.Prepared`.

The job tests share `job_fixture.c`. Its `GraphicsTestFreeFences` takes every
free fence of the private pool and gives them back, so rollback tests can see a
leaked fence directly. A few cases also read private counts, change a
reservation binding to make publication fail, or change a job's completion
generation to make the libos finish step fail once. They say so where they do it.

The fixture's event loop also advances work without client messages, including
after both clients disconnect. It goes through `GraphicsProtocolProgress` with
the host's monotonic time, as a module does on Vali.

The harness has a clock that only tests move: `GraphicsTestBackend.Now`, in
nanoseconds. `GraphicsTestAdvance` passes it to `GraphicsServiceProgress` on
every step, and `GraphicsTestProtocolAdvance` passes it to
`GraphicsProtocolProgress`, which also sends late wait replies. The `advance`
test message uses the latter. Device ticks and the clock are separate, so a
test can let time pass without any job moving, and the other way round.
`wait_fixture.c` reads the private wait table to count entries in use, and
`GraphicsWaitRepliesHeld` counts the kept requests of the protocol layer. The
test clients have room for 12 replies that are not read yet, because several
late wait replies can arrive together. Core tests can freeze execution, inject an
observation error, and later resume it without changing public completion state.
Execution, storage failures and context cleanup have separate controls.

The test backend also has memory callbacks (`gpu_memory.c`). They hand out GPU
addresses from a small software allocator. Addresses are nonzero, page aligned
and end at or below 4 GiB, as V3D uses 32-bit GPU addresses. Bind takes the
lowest free range, so a range is handed out again only after its Unbind
succeeded. `Gpu.FailBind` and `Gpu.FailUnbind` make the callbacks fail, and
`Gpu.Disabled` creates the core without memory callbacks. The device still
reports itself as the test backend. No page tables or DMA mappings exist here.

The original storage fixture uses host allocations. It cannot share memory, so
it has no client view callbacks. The SHM fixture compiles `graphics-shm` unchanged
together with the actual libos `shm.c`, `shm_access.c`, `grants.c` and
`syscalls.c`. `shm_host.c` and `shm_host_tokens.c` replace only the kernel
boundary, the local handle registry (one reference per attachment) and
`MemoryPageSize`. The token part of the model is in `shm_host_tokens.c`.

What the kernel model checks, following the kernel sources:

- SHM flags: the adapter must create storage without `SHM_PRIVATE` and without
  a key, in whole pages. Creation, session open, begin, end, close, release
  after an unmap, export and revoke can be made to fail.
- Storage is a Linux memfd. The service's attachment and every token attachment
  map it on their own, so a client gets its own address, and a read-only
  mapping is really read-only.
- Handles live in the grant table of one security group. A test switches group
  with `GraphicsShmHostSwitchGroup` to act as a client. A call that names a
  handle of another group fails as the kernel lookup does. The helpers in
  `view_client.c` do this around every libos call.
- Tokens are checked field by field, bound to one group and carry a scope. A
  read-only token refuses a writable mapping and a write session. A mapping
  must keep every exposed page inside the token range.
- Revoke removes the export record, so a later attach fails with
  `OS_EINVALPARAMS`, as it does on the kernel once the record is gone. The
  storage stays alive for as long as an attachment or an export that is not
  revoked refers to it. An existing client mapping keeps working.
- CPU access sessions on the same storage exclude each other: readers run
  together, a writer runs alone. Sessions of the service and of a client count
  the same.

What it does not model:

- Page tables, caches and DMA.
- Begins that wait. Every caller in the harness asks without waiting.
- Single-use tokens.
- A kernel revoke that disables the token and then fails to close the control
  handle. The model fails before anything changes, which is the case where the
  token keeps working.
- A second process. The client runs in the same process as the service, with a
  second, separate attachment and its own mapping. That is enough to check the
  service's rules. It does not test real sharing between processes on Vali.

The actual libos `fence_pool.c`, `buffer_access.c` and `fence_storage.c` are also
compiled into the harness.
`sync_host.c` supplies TLS and deliberately fails on a blocking/futex call: pools
are private, no shared waiters exist, and this executor must never wait for itself.
This tests libos tracking logic without claiming native cache/device transitions.

The native library can be compiled separately:

```sh
cmake -S /path/to/vali -B /tmp/graphics-aarch64 -G Ninja \
    -DVALI_ARCH=aarch64 -DVALI_PLATFORM=rpi
cmake --build /tmp/graphics-aarch64 --target graphics-common graphics-shm -j 4
```

That uses the installed Vali toolchain and builds `graphics-core.lib` and
`graphics-common.lib` and `graphics-shm.lib`, including native authentication
and native SHM/access imports. It does not build or
install the Linux fixture. Cross-process sharing on Vali itself, DMA access,
hardware stop and a Vali module/process-death integration test remain separate
work. See [the service notes](../../modules/graphics/README.md).
