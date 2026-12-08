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
| `graphics-buffers` | Zeroed allocation, buffer replay, range overflow, byte/slot/job limits, stable completion snapshots, ordered fills, independent session progress, released dependency capacity, failed preparation, a Start rejected inside the submit (the submit answers `OS_EOK`, and the completion gives the error after the next progress call), a poll error while the job runs, a failed write and post-disconnect draining. |
| `graphics-protocol` | Two real connections, generated codecs, malformed request rejection, authenticated buffer/fill/completion calls, range/count limits, duplicate submission, pending readback, empty error replies and stale references. Mapping calls: create, retry, query and release, empty error replies, a truncated create, and a mapping left bound at disconnect. Job calls: `get_job_limits`, the test copy with accesses, a mapping and a dependency, retries, rejected lists, modes and ranges, and a truncated copy. `export_buffer_view` returning `OS_ENOTSUPPORTED` with an empty reply, since host storage cannot be shared. |
| `graphics-mappings` | GPU mappings in the core: create, query and release, creation retries, stale, cross-session and wrong-type references, the per-session limit, Bind and Unbind failures, buffer release while mapped, stable and separate addresses, session close, disconnect and service destroy, creation in a closing session or stopping service, a retry while Unbind is pending, a retry of the creation ID of a released buffer that its mapping keeps alive (`OS_ENOENT`, and `OS_EPROTOCOL` for another size, with nothing created), and a backend without memory callbacks. |
| `graphics-jobs` | Multi-buffer jobs: copies across buffers, duplicate and aliased accesses merging to write, a mapping and its buffer as one storage, readers that do not wait for each other, read/write and write/write order within and across contexts, several dependencies including failed ones, list limits, every replay case, a partial write failing after a failed writer while an overwrite runs, and the exact accesses Prepare receives (order, size, mode, GPU address and Bind state). The start at submit: a job that nothing blocks reaches Start inside its submit, before any progress call. A job behind an unfinished job of its context, also without a shared buffer, and a job with a dependency that has not ended both wait, and start in the progress call that ends the earlier job. A dependency that failed before the submit fails the job without Start, and its completion reads in progress until the next progress call. An identical retry of a started job does not start it again. |
| `graphics-job-lifetimes` | Buffer, mapping and completion release right after acceptance, a retry of the creation ID of a released buffer whose storage the pending job keeps (`OS_ENOENT`, and `OS_EPROTOCOL` for another size, with nothing created) and again after the storage is gone, mapping unbind after its last job, session close and disconnect with pending multi-buffer jobs, a backend without memory callbacks, CPU access blocking every access that reaches the buffer, the fence pool holding many waiting jobs whose dependencies ended and were released, a failed libos finish that is retried and drops each use count once, and `GraphicsJobStartAccepted` called directly (private), which starts a running job no second time and leaves a job that a rejected Start moved to Finishing for progress. |
| `graphics-job-rollback` | Admission failure at each step: a bad reference in the middle of the list, a busy buffer late in the list, a released dependency, an empty fence pool, a failed Prepare, a rejected range and a failed publication. Free fences, job entries, live backend jobs and every use count must be unchanged, and the request ID unused. Also a closing context, the libos dependency scratch filled to its exact bound, and every job limit checked at service creation. |
| `graphics-shm` | Real libos SHM wrappers and native adapter: stable mappings, explicit CPU modes, protected End failures, stale tokens, active-view disconnect and retryable close/partial release. The adapter's callbacks called directly: a second Begin and a Destroy while CPU access is active, a Begin after a failed Destroy, sizes of zero and past the 32-bit token length, and a receiver of UUID_INVALID. |
| `graphics-client-views` | Client views with the SHM adapter: export, attach, map, a client write that a copy job reads and a read back through a read-only view, all inside client CPU access; a read-only token refusing a writable mapping and a write session; identical and changed retries; a token used by another group, also the service's; stale, cross-session, wrong-type and out-of-range references, unknown access, a closing session and a stopping service; revoke on buffer release, session close, disconnect and service destroy, each with a later attach failing while the client's mapping stays readable; a failed revoke that keeps the storage and is retried by collection and by session close, and a successful revoke that clears the whole record; a failed export and a receiver wider than 32 bits leaving no trace; host storage without view callbacks; feature bits and an incomplete view table. |
| `graphics-client-view-jobs` | Jobs and client CPU access: a copy waiting for a client writer and running after it ends, a client reader not stopping a reading job, a client reader making the job wait at its write step without reading the source twice, the service's read and write returning `OS_EBUSY` while the client holds conflicting access, and a client stalling its own session close. |
| `graphics-protocol-client-views` | `export_buffer_view` through the generated codecs with SHM storage: feature bit 2, the token and size, an identical retry, a changed access, an unknown access value, another session, a wrong-type reference and a truncated request, each with an empty reply and no export; a token that the wire conversion refuses, through a test-only wrapper around Export, giving an error with an empty reply; the test read refused while the client writes and seeing its bytes afterwards; revoke through `release_buffer`. |
| `graphics-buffer-limits` | The buffer limits at their upper bounds: a service with 4096 buffers of up to 256 MiB is accepted, also with a session byte limit of 2^40, and one past each bound is refused. One session fills both tables with 4096 buffers and 4096 mappings. The next buffer and the next mapping are refused with `OS_EBUSY` and nothing is made. Creation retries in the last slot, released IDs at high slots, reuse of slot 4001 and of the last slot with new generations, and a job that names mappings in the first, a middle and the last slot. The test GPU allocator gives separate ranges also after reuse leaves its records out of address order. A 4K render target (33177600 bytes) in native SHM storage is created, mapped, exported as a client view and written by a job in its last page, which the client reads back. A buffer of exactly 256 MiB is accepted and one byte more is refused. |
| `graphics-table-sizes` | Prints what the service sets aside at start for 64, 1024 and 4096 buffers with 8 and 64 job slots, 64 accesses and 16 dependencies, including the reservation each session has for session jobs. It counts the allocations of service creation and checks that they match the structure sizes of the build, for one and for two sessions. |
| `graphics-shm-process-clients` | The same two-process client flow through native SHM storage with a host kernel boundary. |
| `graphics-waits` | Completion waits in the core: an ended job and a zero, past or equal deadline answered at once; a wait answered when the job ends, for a successful job, a failed job and a rejected Start; a timeout that leaves the job, its counts and its fence as they were, followed by a second wait that gets the result; no deadline, also at the largest time; never early, also when an older time is passed in; an ended failed job answered at once with `OS_EOK` and the failure as result; several waits on one completion, each answered once; the full table answering `OS_EBUSY` while answers known at once still work; released, stale, wrong-type, out-of-range and cross-session references and another caller; two sessions that do not disturb each other; `GraphicsWaitDrop` undoing a registration and refusing a finished or unknown wait. |
| `graphics-wait-lifetimes` | Waits that end early: completion release and buffer release (`OS_ENOENT`), session close (`OS_ENOENT`, also while close is busy), disconnect (no reply, also for a finished wait not handed over yet) and service stop (`OS_ECANCELLED`). Jobs go on in every case. Wait entries and fences are back where they were, a finished wait that is never taken does not stop session close or destroy, and a service without buffers has no wait table. After a destroy attempt that returned `OS_EBUSY`, new waits of both kinds get `OS_ECANCELLED` at once, also for a stale reference, and nothing is registered. Changed private generations of a job entry and a buffer entry end pending waits with `OS_ENOENT`. A job held in Finishing, by a failed libos finish or by hand, is pending for poll and wait, and the wait is answered once the job is complete. |
| `graphics-session-jobs` | Session jobs in the core, with the ordering-only test job: a session job waiting at its submit for an earlier list job of another context, a later list job and a later session job waiting for it, each started in the progress call that ends the job before it, and list readers both started at their submit again after it; a failed session job failing only a job with an explicit dependency on it, and a failed list writer not failing a later session job; a released mapping and buffer kept until the session jobs accepted before the release have ended, and not by a later one; a buffer mapped after the newest session job free at once (count, wait, CPU read, unbind), and one mapped before it busy even when the job does not name it; a buffer whose mapping entry another buffer's mapping took over, which a session job on that mapping leaves free; PendingUses counting each pending session job and a buffer wait answered after the last; CPU access refused while a session job uses the buffer, and a session job refused while any buffer has a CPU interval, also one whose end failed, with the private interval count followed through Begin, End, a failed End and a refused Begin; retries in the other form; rollback at each step of a session admission, with the session reservation binding changed by hand to make publication fail; session close, disconnect and service destroy draining a session job; a backend without memory callbacks; one job entry with no dependency scratch, two entries with room for exactly one dependency, and every fence free again after the jobs ended; and a failed libos finish that keeps the next session job waiting. |
| `graphics-jobs-waits` | Waits on the jobs of a session by request ID (`wait_jobs`): answered at once when no job at or below the ID is pending, also while a later job runs; answered when the last covered job ends while a later job in another context still runs; a failed job counting as ended with no result; session jobs and list jobs both counting; a released completion not mattering; deadline zero polling and keeping nothing, and a deadline that passes while the job goes on; zero, an ID above the newest accepted job and the ID of a refused job, each `OS_EINVALPARAMS`, and another caller; session close ending a pending wait and answering a new one with `OS_ENOENT`; a stopping service answering `OS_ECANCELLED`; a full wait table answering `OS_EBUSY` while an answer known at once still comes; the same question asked several times; and a job held in Finishing by a failed libos finish, which stays pending (a poll answers `OS_ETIMEOUT`) until the retry completes it and the kept wait is answered. |
| `graphics-buffer-waits` | Buffer waits: an idle buffer answered at once, a wait that ends only after every job in every context, a job that names only the mapping, a job accepted while the wait is pending, deadlines and timeouts that keep the jobs, references that do not resolve, and completion and buffer waits sharing one table. |
| `graphics-protocol-waits` | `wait_completion`, `wait_buffer` and `wait_jobs` through the generated codecs: immediate answers, including a job that ended with a failure; a timeout reply with a zero result; late replies that reach the right client and the right request and never come early; several replies read in another order; early ends through `release_completion`, `release_buffer` and `close`; a full table; a request larger than any wait request (`OS_EPROTOCOL`, nothing kept) and a truncated one; a request that fails authentication, for both operations, with nothing registered or kept; a direct keep into a held place or past the last place, refused without touching the held request; a place held by hand for the next index, so a wait request cannot be kept and the handler undoes the registration and replies with the error; a disconnect with waits pending, which frees their kept requests while another client's wait goes on; detach answering a pending wait with `OS_ECANCELLED`; and, after attaching again, new waits of every kind after a busy destroy attempt, answered `OS_ECANCELLED` at once. For `wait_jobs`: an answer at once, a deadline of zero, a zero ID and an ID above the newest job, a refused caller, a late reply when the covered job ends while the next job of the context waits, a wait kept and freed at disconnect, ended by close and by detach. |
| `graphics-v3d-extension-describe` | The V3D extension in the core: the identity registers of V3D 4.2 and 7.1 passed on unchanged and decoded as Mesa does, read once at creation; the service features saying yes only to command list jobs, in both forms; another caller, a stale session and a closing session; creation refused without both hardware callbacks or when the identity cannot be read. Hardware that runs list jobs only: feature bit 9 clear, a session job refused with `OS_EINVALPARAMS` before anything is taken (no Prepare, fences and context counts unchanged), its request ID then taken by a list job, and an unknown job form refused at creation. |
| `graphics-v3d-extension-command-list` | Command lists and tile ranges: a full job reaching the double's Prepare with the exact start and end addresses of both lists and the addresses and lengths of the tile memory, and every access in order; a list that ends at the very end of its mapping; a binning list that starts in one mapping and ends in another, as Mesa's lists do after a branch; a job without a binning list; each rule broken on its own: a missing rendering list, a list with only a start or only an end, missing tile ranges with a binning list, tile ranges without one, also with only a mapping or an offset left in them, an end at offset 0, an end at or before its start in one mapping, a start or an end past or wrapping around its mapping, a tile range past, beyond or wrapping around its mapping, a position or a range in a mapping that is not in the access list, a buffer in the access list, Overwrite where a list starts or ends, Read and Overwrite for tile memory, a mapping named twice with a forbidding mode first and an allowing mode second (accepted, with the right addresses) or with two forbidding modes (refused), every flag bit on a job with an access list, and a list or a range that ends past 0xFFFFFFFF or lies in a mapping at 4 GiB. |
| `graphics-v3d-extension-job` | Command list jobs: both dependency lists waited for, whichever holds the completion that ends last; a failed completion in either list failing the job without Start; order within a context and between contexts that write the same tile memory, and readers in two contexts and jobs of two sessions running side by side; a completion of another session; the access and dependency limits of the core and of the library, a count without its array, and exactly the limits; buffers, mappings and the completion released right after acceptance; a wait that times out and one that ends with the job. |
| `graphics-v3d-extension-retry` | Retries: an identical retry returning the same completion without a second Prepare; each of 22 changes on its own (the mapping and the offset of the start and the end of each list, the mapping, offset and length of each tile range, an access mode, the access order, the context, a completion moved between the lists, swapped or dropped, and the binning list dropped) returning `OS_EPROTOCOL`, and the same change accepted under a new ID; a retry with a flag returning `OS_EINVALPARAMS`. Rollback at each step: a stale session and another caller before the command is looked at, a flag, a stale mapping late in the list, a released completion after a pending one, a tile range past its mapping in Prepare and a failing hardware Prepare, each with fences, job entries, backend jobs and use counts unchanged, and the request ID still free. |
| `graphics-v3d-extension-protocol` | The V3D extension through the generated codecs and real connections: `get_device` reporting the V3D backend and version 1; `describe_gpu` for both GPUs, and another version and another client's session with empty replies; a full submission whose GPU addresses reach the double, a binning list that ends in another mapping, a lost reply recovered by a retry without a second Prepare, a changed retry, another version, another client's session, a tile range named for reading, the session flag on a job with an access list, lists longer than any service allows and a truncated request; a wait with no deadline answered when the job ends; a session job without accesses reaching the double with the same addresses; a service of the V3D kind without the extension answering with version 0 and `OS_ENOTSUPPORTED`, then with the extension attached and detached again; a core of the test kind refusing the extension; handler tables without a callback or a version refused, and failing handlers whose outputs never reach the client. |
| `graphics-v3d-extension-session` | Session jobs of the V3D extension: the GPU addresses of a session job, and Prepare receiving each named mapping once in region order with mode Write, also when the binning list ends in another mapping; the session flag with an access list, another flag bit, a buffer, a reference that is all zero and a released mapping in a region, and a tile range past its mapping, each refused with nothing taken; order against list jobs of the other context in both directions; retries in the other form; a mapping the job does not name, released after acceptance, unbound only after the job ended. |
| `graphics-v3d-extension-message-size` | The largest `submit_cl` any service accepts (64 accesses, 16 dependencies) encoded by the generated client: 1772 bytes, at most the 2048-byte default message size that both ends of a Vali graphics connection use. A client limited to exactly 1772 bytes sends it, one limited to 1771 fails with `EMSGSIZE`, and the service decodes the whole request. |
| `graphics-v3d-vali-device` | The V3D device layer of Mesa (`librt/mesa/src/broadcom/vali`) over real connections: open and close; close while buffers, GPU mappings, a mapped view, sync objects and a sync file are held and a job runs, with nothing left once the job ends; sync files duplicated, merged and closed after their device; two devices whose handles mean nothing to each other; a third open the session limit refuses, with its transport closed; a lost `create_context` reply; a service without GPU mappings and one without client views, each refused with `ENODEV` after `get_device` alone, with the transport closed once. |
| `graphics-v3d-vali-handles` | The same layer: every request without a connection fails with `ENOSYS`, writes nothing and sends nothing; unknown, closed and stale device, buffer, sync object and sync file handles, bad flags, sizes, offsets and missing structures for every call, `GET_PARAM` and `SUBMIT_CL` included, each failing with the DRM errno and sending nothing. |
| `graphics-v3d-vali-buffer` | The same layer: create, map, write and read back through the service; nonzero, distinct and stable GPU addresses; one view and one mapping per buffer; the buffer and byte limits, a storage failure, a bind failure, a GPU address past 4 GiB and an export failure, each leaving nothing behind; answers that break the contract (GPU address 0, a mapping shorter than the buffer, a view of another size, a token shorter than the buffer), each refused and given back; lost `create_buffer`, `create_mapping` and release replies, a wait that reports success before the reply arrived, a call that fails before it is sent, and both attempts lost; a buffer the service no longer has, which `GEM_CLOSE` reports as `ENOENT`; `WAIT_BO` answered at once without a call to the service for a buffer that no `SUBMIT_CL` named, also while the fixture's own job on it is pending (the waits on jobs of the layer are in `graphics-v3d-vali-wait`). |
| `graphics-v3d-vali-sync` | The same layer: sync objects created signaled and without a fence; waits with a poll, a passed time, a deadline that runs out and one that does not; a failed job counting as signaled; `WAIT_ALL` over several sync objects; a wait for any over several that answers from what has ended, with `first_signaled`, and `-ENOSYS` when nothing has ended and the deadline lies ahead; one sync object waited for with its deadline; replacing and sharing a completion and its release when the last sync object goes; destroy reporting a completion the service no longer has. |
| `graphics-v3d-vali-sync-file` | The same layer: export as a snapshot, import, a signaled sync file, duplicate, merge of two and into none, the six close orders of a sync object, a sync file and its duplicate, close reporting a completion the service no longer has, and sync files of two devices. |
| `graphics-v3d-vali-param` | The same layer against the V3D extension and the double: `GET_PARAM` for the seven registers of V3D 4.2 and 7.1, each under its own parameter; the driver's own `v3d_get_device_info` (`src/broadcom/common/v3d_device_info.c`, compiled unchanged) over the layer's ioctl entry, giving the version, revision, VPM size and QPU count of each GPU, no performance counters and no reset counter; one `describe_gpu` call for all later questions; every `SUPPORTS_*` answer 0, also when the service sets every feature bit; `MAX_PERF_COUNTERS` 0 and both reset counters `EINVAL`; an unknown parameter, `pad` and a register question with a value, each `EINVAL` without a call; a lost reply; a service without command lists (`ENODEV`, asked again later) and a service without the extension (`EOPNOTSUPP`, also for `SUBMIT_CL`, which asks `describe_gpu` before it sends anything). |
| `graphics-v3d-vali-submit` | The same layer: `SUBMIT_CL` turned into a list job of `submit_cl`, with feature bit 9 cleared in the `describe_gpu` answer. The typical job as `v3d_job_submit` sends it, with every access in order and mode write, the positions and tile ranges on the wire and the GPU addresses the double receives; the second job waiting for the first one through the sync object that is input and output; a job without a binning list, whose tile fields and binning input are not looked at; each input in its own dependency list, an unknown and a signaled input adding nothing, an input without a fence refused; the tile allocation fitting its buffer and the tile state as the rest of its buffer; two buffers that touch, an end at the end of the first, a start at the start of the second and a list across both; addresses in a buffer that the job does not name and in the gap after a buffer that is not page sized; the cache flush and extension flags, a performance monitor, `pad`, unknown flags, no handles, a missing array, unknown and stale handles, more buffers than the job limit and more inputs than the dependency limit, each refused before anything is sent. |
| `graphics-v3d-vali-submit-lifetime` | The same layer, with session jobs: the completion of a job without an output kept until the next job and released then; an output sync object exported to a sync file that keeps the completion after the sync object is destroyed; a full job table answered `OS_EBUSY`, a wait for the newest job and the same request sent again with the same ID; a wait for the newest job that fails in the transport twice, failing the request with `EIO` without a second `submit_cl` and keeping the newest job; a table that sync files hold, failing with `EBUSY`, and at once a second time; a run of frames with fences waited for two frames later; a lost reply that does not run the job twice, a call that fails before it is sent, and both replies lost (`EIO`); device close while a job runs, with a sync file closed afterwards. |
| `graphics-v3d-vali-many-buffers` | The same layer with 1000 buffers alive on one device: each has a nonzero GPU address below 4 GiB and none overlap. `CREATE_BO` fails with `EBUSY` both when the buffer table is full and when the session byte limit is reached, and leaves no buffer, mapping or storage behind. A freed slot is used again. With feature bit 9 cleared, a list job names 64 of the buffers, spread over the whole range, and the double receives all 64 accesses and the addresses of the request. A second device sends a session job that names 500 of 1000 buffers: the service gets the flag and no list, the double the addresses and the four mappings they lie in, a buffer the job did not name is free at once without a call, and one it named answers `ETIME` until the job ends. |
| `graphics-v3d-vali-session` | The same layer against the V3D extension: `SUBMIT_CL` as a session job when `describe_gpu` sets feature bit 9. The first submission of a device that never asked `GET_PARAM` reads the GPU description and the job limits itself and sends the flag and no access list; the double gets the addresses of the request and the three mappings they lie in; six handles, more than the job limit of four, are sent; an unknown handle (`ENOENT`), a tile state in a buffer the job does not name and an address in no buffer (`EINVAL`) send nothing and use no request ID. With the bit cleared the same device sends the list form, with `E2BIG` past the limit. |
| `graphics-v3d-vali-wait` | `WAIT_BO` of the same layer, in both job forms: a buffer named only by the first of two jobs is free once that job has ended while the second job is still pending, and answers `ETIME` with a zero timeout before; buffers that no job named, and buffers whose job is known to have ended, answered without a call; a deadline that passes, not early; a lost reply recovered by the repeated `wait_jobs`, and `EIO` after two lost replies, which teaches the layer nothing; a buffer closed while its job is pending and a new buffer in its handle slot, answered without a call; a submission that never reached the service, whose request ID `wait_jobs` refuses, answered from the jobs before it; a submission whose replies were both lost, which the service accepted and `WAIT_BO` waits for; and a submission the service refused, which notes nothing on its buffers. |
| `graphics-v3d-vali-cpu-access` | `v3d_vali_buffer_begin_cpu` of the same layer, which the driver calls each time it gets the pointer of a buffer, in both job forms: buffers that no job named, and buffers whose jobs are known to have ended, answered without a call and without progress, also while another job is pending; a begin on a buffer named by the first of two jobs returns once that job has ended while the second job is still pending, and a begin on the buffer of the second job only after it has ended; a lost reply recovered by the repeated `wait_jobs`, and `EIO` after two lost replies, which teaches the layer nothing; a submission that never reached the service, answered from the job before it; unknown buffer and device handles. |
| `graphics-v3d-vali-discovery` | The driver search of the same layer (`v3d_vali_discovery.c`) against a stand-in for the device manager over a host socket: one graphics device found at once, with one question for protocol 0x50 sent after the subscribe; the first of two devices taken; no graphics device, with events of other protocols arriving until shortly before the deadline, failing with `ENODEV` only once the deadline has passed; events of two other protocols before the graphics device, dropped and counted; a driver that announces itself while the search waits; events sent after the search returned, which reach neither the search state while it is allocated nor after it was freed, and a broadcast that no longer reaches the client; a subscribe that cannot be prepared or sent, a question that cannot be sent and a receive that fails, each `EIO`; a registration that fails, which sends nothing; unsubscribe and unregister on every path after the registration; and a device opened at the driver the search found. |
| `graphics-v3d-hardware-bring-up` | The V3D hardware library on the register model: the register writes of bring-up on V3D 4.2 and 7.1 in order (on 7.1 the sms power up first, with core0 not even read before the sms block is idle), the overflow chunks entered in the page table, the identity read once and `ReadIdentity` answering `OS_EBUSY` before; another GPU than the variant refused by the version check and by creation without touching core0 or the sms block; incomplete setups; a failure at each step of the memory set-up giving back everything; teardown masking the interrupts, refusing while a mapping or a job record is in use, and going on after failed DMA calls; the address limit capped at 2^36 - 1. |
| `graphics-v3d-hardware-memory` | Page table entries after Bind (valid, writable, a bus page above 4 GiB, the buffer's bytes behind each page) and after Unbind; Unbind answering busy until its flush has finished, with the pages mapped for the device until then; two flushes one after the other and a flush asked for during a flush; a job submitted while a flush is pending, which the library only queues and starts in a later step once no flush is pending; the edges of the address allocator (granule 0, the last granule, first fit, a full space); the edges of page table entries (the last bus page, pages past it, pages that are not whole, segments that do not cover the bytes); Bind and Unbind failures; a DMA layer that returns segments for more pages than asked (`ExtraPages`), refused before the next mapping's entries are touched, with nothing left mapped. |
| `graphics-v3d-hardware-jobs` | The binning and the render sequence register by register on V3D 4.2 and 7.1, the first one written inside the submit; a job without a binning list, whose render start is written inside the submit; overflow memory: three chunks in order, and the pool running out (a reset at once, without waiting for the hang check, `OS_EOOM`, every chunk back); an MMU fault during a job, the fault state cleared by writing back the value read, the job failing and the next one running; ten faults of one job logged as the first one in full and one line with the count, every fault cleared, the count starting from zero for the next job in the same record, and faults without a running job logged each; a job that faults and then runs out of overflow memory keeping its first failure; a second Start and a Destroy of a queued and of a running record, refused with the record and the queue intact; interrupt bits that belong to no step; four jobs of two sessions, each queued by its submit, run in start order, one at a time; every job slot of both sessions at once, twice. |
| `graphics-v3d-hardware-reset` | The hang check: two looks 500 ms apart, not earlier; slow jobs that move their current address, only their return address, or only their current address, which are not hangs; two identical jobs in the same job record, where the second job's first look sees the first job's last addresses, neither reset; what happens while a reset waits for the timer (Start queues, Bind writes the page table, no register is touched); the reset sequence of 4.2 and 7.1 register by register, with the power cut only after the sms isolation ended; a flush that misses its 100 ms deadline, not one step early; two failed power cycles repaired by the third; bring-up that never finishes because the sms block or the MMU flush never answers, Failed after three attempts; three failed resets: queued and later jobs end with `OS_EDEVFAULT`, the hung job keeps its buffers and Poll reports the error, nothing touches the GPU any more. |
| `graphics-v3d-hardware-dma` | The DMA use rule: a client that reads the render target through its client view makes the job wait, with the uses begun so far ended again on each try, and the job starts once the client lets go; the client cannot begin CPU access while the job runs; a client reader of a buffer the job only reads stops it too; a failed end keeps Poll at `OS_EINPROGRESS` while the GPU already runs the next job; a failed end during a rollback keeps that use for the next try; a failed begin fails the job before the GPU sees it; a mapping named twice gets one use; teardown refused while jobs are queued. |
| `graphics-v3d-module-start` | The start and the release of the V3D module (`platform.c`): the variant from the compatible list in firmware order; every call of the start in order on V3D 4.2 and 7.1 (DevicePrepare, the register ranges, hub, core0, sms, each interrupt line with hub, core0, the shared memory and the event, DMAOpen with the MMU's address limit, DeviceStart) and the release in reverse; a GPU that reads zero (QEMU) or reports another version, refused after one hub read with core0 and sms never mapped; a failure at each call of the start, undoing exactly the steps before it in reverse order; a cleanup context of a failed DMAOpen closed; window, range and type checks; an undo step that fails, kept and finished by a later release. |
| `graphics-v3d-module-interrupt` | The fast handler on the register model: it reads both blocks, writes exactly the bits it read to each clear register, adds them to the block's word and signals once; nothing raised means nothing claimed, written or signalled; failed clears and signals are counted, and taking the bits resets the count; both lines of V3D 7.1 with the same handler, source 0 and 1; a failed line setup destroys every line; the worker step takes what was collected. |
| `graphics-v3d-module-service` | The worker step and the service: bring-up to a core and an extension attached to a host server, with the device's ID, the time of creation as generation and the limits of the design, and the library's pools sized from the same limits; a job that ends with only the fast handler and the worker step between the model and the core; a bring-up that fails three times, with two DeviceReset calls between, and the device released; an attach of the common or of the V3D protocol that fails, undone; a stop that detaches at once and waits for the pending job, freeing the extension after the core; the power cycle as one DeviceReset with no idle check, and a failed reset that leaves the device resetting until the next one; one failed reset repaired by the next attempt; three failed resets ending in Failed, then the teardown from deviced's resetting state (DeviceStop refused while DMA and the line are held, then accepted after them); a hang reset; the timer step once a period, not one nanosecond early, with NextTimer moved on by one period. |
| `graphics-v3d-module-reset` | The rule that lets requests run while the worker waits in the power cycle, on V3D 4.2 and 7.1: when the module calls DeviceReset during a reset after a hang, requests run over the host transport (a new buffer and its mapping, a released mapping) and through the core (a list job, two polls, a wait). The submit hands the list job to the library's Start, which only queues it. No GPU register is read or written meanwhile, the power cycle is not entered again, and the library stays at its power cycle step. After the reset the new mapping is in the page table with a finished flush that covers it, the released mapping is unbound with its entries cleared, the job runs and the wait is answered. |
| `graphics-v3d-clear-list` | The hand written render lists of the clear test of the V3D board test program (`testing/target/v3dtest`) for V3D 4.2 and 7.1, for three pairs of GPU addresses, are equal byte for byte to the same packets packed by Mesa's own packer from the pack headers its `gen_pack_header.py` makes out of `v3d_packet.xml`. Also the version choice from CORE0_IDENT0 and CORE0_IDENT1, and no list for an unknown version or a misaligned list buffer. Also the hang list of the reset test: 16 NOP packets equal to Mesa's NOP packer for both versions, at byte 8192 after the whole clear image, past the read ahead of the clear lists and with 1024 bytes and more behind it, written without changing any other byte, and refused with nothing written for an image that is too short. |
| `graphics-v3d-clear` | The board test program's clear test against the V3D module's sources on the register model, over the host transport, on V3D 4.2 and 7.1 (`v3d_program_fixture.c`). A stand-in for the GPU writes the target once the render executor started. Covered: an untouched target (FAIL at compare, pixel (0,0)), a cleared one (PASS), swapped red and blue, one wrong last pixel, a hung job ended by the reset (FAIL at job), a wait that times out first (FAIL at wait, with the context and session busy and finished by the driver later), V3D 5.0 from describe_gpu (FAIL at version), a failed export and a failed buffer, and a refused release. The job time measurement after a pass on 4.2 and 7.1: 16 more jobs with different times, each released before the next, and the shortest, median and longest time the test computes from the clock at each submit and at each answer that a job ended. A timed job that the reset ends with an error, and one whose wait times out, stop the measurement without changing the PASS. The clock moves inside each submit_cl call in the timing cases, so a job time that starts after the submit fails. A context release that answers `OS_EBUSY` after the job ended gives FAIL at release, counted as a release failure. A target mapping answered at GPU address 0, at 4 GiB, or so that it ends past 4 GiB gives FAIL at map-buffers, and one that ends exactly at 4 GiB passes that check. Each run checks the render start and end registers, the list bytes as the GPU reads them, the job's accesses as the program sent them (list mapping with Read, target mapping with Write, nothing else), the access of each client view, one device use of each buffer for each job begun before its render start and ended after the executor stopped (recorded through wrappers of `DMABeginUse` and `DMAEndUse`), the order of the releases, and that no session, SHM object or DMA mapping is left. The cases that render also check that the driver started each job while it handled `submit_cl`: when the answer arrived, no worker step had run and the model counted the job's render start. |
| `graphics-v3d-triangle-tables` | The recorded triangle job of the board test program (`testing/target/v3dtest/triangle_job_v42.c` and `triangle_job_v71.c`) as checked in, with no Mesa build: both versions are found by their version and nothing for 0, 33 or 50. Every address field lies inside its buffer and points into a buffer of the job, at most just past its end. The generic tile list, the target store, the tile list base and the shader record fields are named and point where they must. The lists lie inside their buffers with room for the read ahead (256 bytes on 4.2, 1024 on 7.1). The buffers fit the module's limits (largest buffer, session bytes, buffers, job accesses). The tile state is the rest of its buffer. Then every rule of `V3dTriangleCheck` broken once on a copy, each refused for its own reason, a table in another layout with `OS_ENOTSUPPORTED`. The loader with addresses that differ from buffer to buffer: every field holds its target's address plus its offset, every other byte the recorded byte or zero, nothing past the buffer is written, a wrong index and a short buffer are refused with nothing written, and only buffers with bytes or fields count as content. The placing of pixels against the triangle at the 2 pixel margin, for corners given counterclockwise and clockwise. |
| `graphics-v3d-triangle-tiling` | The UIF layout without XOR of the board test program (`tiling.c`) against Mesa's own `v3d_tiling.c`, compiled for the host: for 1, 2, 4, 8 and 16 bytes a pixel and three image shapes each (one block column, columns with a part column and padded height, an image that ends inside a block), and for the recorded targets, Mesa stores three images whose bytes hold the column, the row and the place in the pixel, and every byte the program places for a pixel must hold all three. `V3dTilingCheckUif` accepts each shape with exactly its layout size and refuses one byte less, an unknown pixel size, a padded height below the height or not of whole blocks, and an empty image. Mesa's `u_format_gen.h` is generated as Mesa's build does, which needs Python's yaml module. |
| `graphics-v3d-triangle` | The board test program's triangle test against the V3D module's sources on the register model, on V3D 4.2 and 7.1 (`v3d_program_fixture.c`). A stand-in for the GPU reads every buffer through the page table at the render start and draws its own picture into the target with Mesa's tiling code. Covered: the triangle drawn (PASS on 4.2 and 7.1, with the program's picture equal to the stand-in's), an untouched target, red and blue swapped (the first pixel inside named as swapped, `?` in the picture), the triangle 12 pixels to the right, the picture stored row by row, a hung job ended by the reset (FAIL at job), a wait that times out (FAIL at wait, busy context and session finished by the driver), the third buffer without storage (FAIL at create-buffers, the two before it released) and V3D 5.0 (FAIL at version, nothing created). Each run that reached the GPU checks the job as sent (an access for every buffer, lists and data with Read, tile memory and target with Write, the table's positions and tile ranges, no dependencies, no flags), the binning and render start and end and the tile allocation, size and tile state registers, every buffer as the GPU reads it against the table loaded with the driver's addresses, one device use of every buffer begun before binning and ended after rendering, the client views (read and write for every buffer with content, then read only for the target), the release of everything in reverse order, and that nothing is left. It also checks that the driver started the binner while it handled `submit_cl`: when the answer arrived, no worker step had run, the binner had started and the render executor had not. One more case runs it with the prefix `v3d-triangle-after-reset` and checks that the summary carries it. |
| `graphics-v3d-reset` | The board test program's reset test against the V3D module's sources on the register model (`v3d_program_fixture.c`). A model script hangs the first job as the hang list does on a board. The pass on V3D 4.2 and 7.1: the hang check finds the job after two looks, one DeviceReset, the job ends with `OS_ETIMEOUT` more than 1 s after its submit, and the clear job after it renders with the same list mapping, the same page table entry of the list buffer and the same list bytes, PASS. Both jobs started while the driver handled their submit_cl (`Answers`). The hung job names only the list buffer, so it has one device use, and the clear job one of each buffer. The views, and the release of both completions, the mappings, the buffers, the context and the session in that order. Also a reset that works on its third DeviceReset (deviced's stand-in refuses two). Failures, each with its exact summary line: a job that ends without an error, one that ends with `OS_EDEVFAULT` after a failed register write at its start, a job that keeps moving past the 5 s deadline (busy releases finished by the driver later), and a clear after the reset that leaves the target untouched. Last, three refused DeviceReset requests: the library is Failed, the hung job never ends, the test fails at hang and the clear job is never sent. That case runs last, because a Failed module keeps its job and cannot be stopped. |
| `graphics-v3d-test-verdict` | The board test program's last line (`V3dTestVerdictLine`) for all 16 combinations of four passed and failed tests, also for tests without a verdict, and a short buffer that gets a cut, terminated line. |
| `graphics-v3d-record-analysis` | The analysis of the triangle recorder (`testing/v3drecord/record.py`) on made up recordings: a recording that keeps every rule gives its fields with the low bits kept. A stop for a differing byte where no address can be, a change that is the step of no buffer, an address past its buffer, buffers that differ in number, size or place, a first run that differs from the second once moved, fewer or more fields than Mesa's dump, a field in another source or target buffer or with an offset beyond the low bits, and a recording that ends early, has trailing bytes or is no recording. |
| `graphics-v3d-triangle-record` | Only with `-DV3D_RECORD_MESA_BUILD=<native Mesa build directory>`: records the triangle job again with `testing/v3drecord/record.py --compare` and requires the tables to equal the checked-in ones byte for byte. |
| `graphics-v3d-vali-hardware` | End to end: Mesa's device layer, the real core, the real extension and the real hardware library on the register model. The identity reaches `GET_PARAM`, the bytes the driver writes through its view are the bytes behind the page table, `SUBMIT_CL` sends a list job because bit 9 is clear, the GPU runs the request's lists, and only the overflow memory holds a device use afterwards. A second job is started until it holds a device use of each of its four buffers. `v3d_vali_buffer_begin_cpu` called then returns only after the hardware library ended those uses, and a CPU write after it reaches the GPU's view of the buffer. |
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
The `param`, `submit`, `submit-lifetime`, `session` and `wait` tests start the
fixture with a V3D kind instead (`V3DTestServiceV3d42`, `V3DTestServiceV3d71`): a core of the V3D
backend kind with the V3D extension attached and the V3D double as its device,
with the same storage, client views and clock. Its limits are 6 buffers, 8 job
slots, 4 accesses and 2 dependencies for each job, so tests can fill the job
table and name too many buffers. Its V3D extension sets feature bit 9, so the
layer sends session jobs. `V3DTestReplyNoSessionJobs` clears the bit in the
`describe_gpu` reply, and a device that asks then sends list jobs. The
`many-buffers` test starts it with limits
of its own (`V3DTestStartV3dWithLimits`): 1000 buffers and 64 accesses for each
job. The host SHM model has room for 1024 storage objects, and the test GPU
allocator for `GRAPHICS_MAX_BUFFERS` mappings.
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

The sync object and sync file tests do not need V3D jobs. They submit test
fills on the layer's session through the private surface in
`v3d_vali_private.h` and hand their completions to sync objects with
`v3d_vali_syncobj_set_completion`. A test fill cannot run on a V3D kind,
because the double runs the jobs there. The
transport can drop replies after the service carried a call out, and fail a
call before it is sent, to check the layer's repeated requests. It can also
report success for a wait whose reply has not arrived. The fixture creates its
own core, so it can move GPU addresses past 4 GiB or to 0, and leave out the
memory callbacks or the client view callbacks. The test programs link with
`--wrap` for `ctt_graphics_create_mapping_response`,
`ctt_graphics_export_buffer_view_response` and
`ctt_graphics_v3d_describe_gpu_response`. The fixture's wrappers write wrong
lengths, sizes and feature bits into those replies on their way to the client,
while the service itself works as it should. They also link with `--wrap` for
the client functions `ctt_graphics_v3d_submit_cl` and
`ctt_graphics_v3d_submit_cl_result`, so the fixture keeps a copy of each
command list the layer sends and of the completion it gets back
(`V3DTestSubmitRecord`). Its context
callbacks count contexts like the test backend's own. `v3d_vali_log.c` stands
in for Mesa's logging, which needs more of Mesa than the tests build.
`v3d_vali_page_size.c` stands in for Mesa's `os_get_page_size` from
`util/os_misc.c` for the same reason. The parameter test needs it for the
driver's decoder.

The `discovery` test runs the layer's driver search against
`v3d_vali_deviced.c`, a stand-in for the device manager. It serves the real
`sys_device` contract (`protocols/device.gr`) through generated server
bindings on a host socket. It answers `get_devices_by_protocol` the way
deviced does: one `protocol_device` event to the asking client for each known
device of the protocol, and no event that ends the list. A test can also make
it broadcast events before the answer or a number of milliseconds after it.
The search's two link functions come from the stand-in: the message needs no
address on a socket, and the receive handles the stand-in's server and the
client's messages in steps of up to 5 ms until a message arrived or the
deadline passed. The program links with `--wrap` for the five `sys_device`
client functions the search calls, to record their order and to make one fail.
The last case routes the driver handle the search found to the fixture's
graphics service and opens a device there. The host has no IPC handles, so the
route is a table in the test. The Vali transport's own wait (`ioset_wait` on
the IPC link) is not built here.

`V3D_VALI_DIR` may name a copy of the layer's sources, so a mutation check can
change the copy and leave the tree alone.

## The V3D double

The `graphics-v3d-extension-*` tests drive the V3D extension library
(`modules/graphics/v3d`) through `v3d_double.c`, a stand-in for V3D hardware
behind the library's hardware interface. It is not a GPU and not the test
backend. It runs no command list and touches no buffer bytes. It does four
things:

- It reports the identity registers of a V3D 4.2 or a V3D 7.1. The values are
  those of Mesa's drm-shim for V3D (`librt/mesa/src/broadcom/drm-shim/v3d_noop.c`),
  which Mesa uses to run its driver without hardware. Decoded the way Mesa
  does, they give V3D 4.2 with 8 QPUs and revision 14, and V3D 7.1 with 16 QPUs
  and revision 7, each with a 64 KiB VPM.
- It records what Prepare received: the GPU addresses, the backend context and the
  resolved accesses. Tests compare them with the GPU addresses of their
  mappings.
- It states that the hardware runs both job forms, or list jobs only when a
  test sets `ListJobsOnly`, as the hardware library does.
- It ends each job `JobTicks` device ticks after Start. Its jobs use the
  switches and counters of the test backend's `Execution`: `FailPrepare`,
  `FailStart`, `PollError`, `Hang`, `Result` and `Tick`. So
  `GraphicsTestAdvance` and the `advance` test message move them as well.

The double is the device of a core of the V3D backend kind, as the backend of
a V3D module would be. It passes contexts, storage and GPU mappings on to the
test backend. Its Bind adds `AddressShift` to every GPU address, so a test can
place mappings at the end of the 32-bit address space.
`GraphicsV3dDoubleBackend` returns its callbacks with a storage table the
caller picks. The Mesa layer fixture uses it with the SHM storage. `v3d_fixture.c` builds
jobs and a scene of four mappings: command lists, tile allocation, tile state
and a render target. `v3d_extension_protocol_test.c` also attaches handler tables of its
own to check the seam in graphics-common.

## The V3D hardware library on a register model

The `graphics-v3d-hardware-*` tests build `modules/graphics/v3d/hardware`
unchanged and run it with the real core, the real SHM storage and the real V3D
extension. Three host pieces stand in for the hardware:

- `v3d_model.c` is a register model of V3D 4.2 and 7.1 behind `DeviceIoRead`
  and `DeviceIoWrite`. It reports the identity of Mesa's drm-shim, models the
  MMU busy bits (`FlushBusyReads`, `MmuStuck`), reads the page table back
  through the bus address the library programmed, runs both executors for the
  ticks a script says, raises `OUT_OF_MEMORY` and waits for memory, makes the
  binner write an address through the page table to cause a fault, hangs an
  executor, keeps interrupt status and masks, models the 7.1 sms states, and
  stands in for the module's power cycle. It records every register write in
  order. Its register offsets and bits come from `v3d_model_registers.h`,
  written from the hardware facts on their own, so a wrong number in the
  library's header does not hide on both sides.
- `dma_host.c` is a host version of the DMA calls the library uses, on top of
  the host SHM model. A persistent mapping keeps its storage alive. Device
  addresses lie above 4 GiB, and a mapping has a segment for each two pages
  with gaps between them. A device use conflicts with CPU access sessions on
  the same storage as `docs/ddk-dma.md` describes, and `shm_host.c` refuses a
  CPU begin while a conflicting device use is active.
- `v3d_hardware_fixture.c` plays the module: it creates the backend, runs the
  timer until bring-up is done, creates the core and the extension, and on
  each step moves the model one tick, hands in the interrupt bits, moves the
  clock 10 ms and runs core progress and the timer entry point.

The tests read private state of the library (`private.h`) where the public
interface shows nothing, such as the queue, and say so. The
`graphics-v3d-vali-hardware` test runs the Mesa layer fixture with
`V3DTestServiceHardware42`, which does the same on the host clock.

## The V3D module

The `graphics-v3d-module-*` tests build `platform.c`, `interrupt.c` and
`service.c` of `modules/graphics/v3d/module` unchanged, on the register model,
the host DMA model and the real hardware library, core and extension. `main.c`
needs the module runtime and is left out. `V3D_MODULE_DIR` and
`V3D_HARDWARE_DIR` may name copies of the module's and the library's sources,
so a mutation check can change a copy and leave the tree alone.

- `v3d_module_host.c` stands in for the DDK calls the models do not have: the
  device stages, `DeviceReset`, the register ranges and their mapping,
  `DMAOpen` and `DMAClose`, and the interrupt calls. It logs every call in
  order and can make any call fail once. Like deviced, it refuses DeviceStop
  and DevicePrepare while a DMA context or an interrupt line is held
  (`IdleCheck`, on by default, and no module test turns it off). A
  DevicePrepare after a DeviceStop power cycles the model. `DeviceReset`
  works as deviced's: refused before DevicePrepare, no idle check, the model
  power cycled on success, and after a failure only another reset or
  DeviceStop is accepted. It runs a line's handler the way the kernel would
  (`V3dModuleHostFire`). A test can run work at the start of each stage call
  and each reset (`StageHook`), which is where the module's worker waits for
  deviced, and give a range another type than memory (`Types`).
- `v3d_module_fixture.c` plays `main.c`: it fills the device record, runs the
  start, fires the lines the model raises, and calls the worker step with a
  clock that moves 10 ms each time. It also connects clients over the host
  transport and runs one of their requests at a time
  (`V3dModuleExchange`).

The register model knows a block by its ID, so the module's own copies of the
blocks reach it. `NoGpu` makes every hub read give zero, as QEMU's `raspi4b`
machine does.

## The V3D board test program

The `graphics-v3d-clear*`, `graphics-v3d-triangle*`, `graphics-v3d-reset`
and `graphics-v3d-test-verdict` tests build the tests of
`testing/target/v3dtest` unchanged: the shared `test_run.c`, `test_calls.c`
and `test_views.c`, the clear test's `clear.c` and `render_list.c`, the
reset test's `reset.c`, and the triangle test's `triangle.c`, tables,
loader, layout and image check. `V3D_TEST_DIR` may name a copy of them for a mutation check.
The program's main file finds the driver through deviced and needs the Vali
runtime, so it is left out. `v3d_program_fixture.c` gives the program a
transport over the host link that runs worker steps of the module until a
reply comes, runs the program as its own security group, so its client views
are its own, and records what the program and the driver did through
wrappers of the generated functions, `DMABeginUse` and `DMAEndUse`. When the
answer to a `submit_cl` arrives, the fixture also notes how many worker steps
the call ran and how often each executor of the model has started
(`Answers`). After each run it checks that no line logged during the run is longer than the 255
bytes Vali's system log keeps (`OSKERNELLOG_MESSAGE_MAX`). The host
`OSSysLogWrite` in `testing/fence_test_logging.c` keeps the length of the
longest message for that.

`graphics-v3d-clear-list` builds `v3d_clear_mesa.c` twice, with
`V3D_VERSION` 42 and 71, against pack headers that Mesa's generator writes
into the build directory. That file sets the field values a second time,
apart from the program, so a wrong bit position or a missing field shows as
a byte that differs. `graphics-v3d-triangle-tiling` and the GPU stand-in of
`graphics-v3d-triangle` use `v3d_triangle_tiling_mesa.c`, which calls Mesa's
`v3d_tiling.c` behind plain C types, because Mesa's headers and the Vali
headers do not mix.

## Test-specific boundaries

`graphics_test.gr` is compiled and registered only here. It provides bounded
read/write copies, two typed jobs and deterministic device progress. The fill
job has one access. The copy job reads its first access and writes its second,
and further accesses only take part in ordering. Both jobs check their byte
ranges in Prepare and reach the bytes only through the storage callbacks. The
common production contract carries buffer management, job limits and completion
polling, not command semantics or diagnostic byte arrays. The only hardware
extension, V3D, runs here against a double (see "The V3D double").

The test backend also has an ordering-only job (`GraphicsTestSubmitOrder`). It
may name any accesses with any modes and touches no bytes, so tests can hold
reader entries without a destination buffer. Its request may also be a session
job (`Form` set to `GraphicsJobFormSession`, with mappings in mode Write). The
fill and copy jobs take kernel CPU access through the storage callbacks only
for the accesses they read or write. In a session job those are named
mappings, so they take none for the other mapped buffers. Each Prepare call records the
resolved accesses it received in `Execution.Prepared`.

The job tests share `job_fixture.c`. Its `GraphicsTestFreeFences` takes every
free fence of the private pool and gives them back, so rollback tests can see a
leaked fence directly. A few cases also read private counts, change a
reservation binding to make publication fail, or change a job's completion
generation to make the libos finish step fail once. They say so where they do it.
`GRAPHICS_COMMON_DIR` may name a copy of the core's sources
(`modules/graphics/common`), so a mutation check can change the copy and leave
the tree alone. Tests that read private state still include the private
headers of the tree.

The core tries to start a job inside its submit (`GraphicsJobStartAccepted`).
A test job that nothing blocks therefore runs from the submit on. Its
`DelayTicks` count from the device tick at the submit, and the first progress
call after the submit already polls it. A job ends only in a progress call.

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
  the same. Device uses of the host DMA model take part in the same rule, for
  the whole storage.

What it does not model:

- Page tables and caches. DMA is modelled by `dma_host.c` only for the V3D
  hardware tests.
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
cmake --build /tmp/graphics-aarch64 --target graphics-common graphics-shm graphics-v3d graphics-v3d-hardware -j 4
```

That uses the installed Vali toolchain and builds `graphics-core.lib`,
`graphics-common.lib`, `graphics-shm.lib`, `graphics-v3d.lib` and
`graphics-v3d-hardware.lib`, including native authentication
and native SHM/access imports. It does not build or
install the Linux fixture. Cross-process sharing on Vali itself, DMA access,
hardware stop and a Vali module/process-death integration test remain separate
work. See [the service notes](../../modules/graphics/README.md).
