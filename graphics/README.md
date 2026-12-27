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
| `graphics-client-views` | Client views with the SHM adapter: export, attach, map, a client write that a copy job reads and a read back through a read-only view, all inside client CPU access; a read-only token refusing a writable mapping and a write session; identical and changed retries; a token used by another group, also the service's; stale, cross-session, wrong-type and out-of-range references, unknown access, a closing session and a stopping service; revoke on buffer release, session close, disconnect and service destroy, each with a later attach failing while the client's mapping stays readable; a failed revoke that keeps the storage and is retried by collection and by session close, and a successful revoke that clears the whole record; a failed export and a receiver wider than 32 bits leaving no trace; host storage without view callbacks; feature bits and an incomplete view table; feature bit 3: the plain SHM table states that views need access calls, a copy that states the opposite gets bit 3 and a session may require it, no bit 3 without view callbacks, and a value outside the enum refused at creation. |
| `graphics-client-view-jobs` | Jobs and client CPU access: a copy waiting for a client writer and running after it ends, a client reader not stopping a reading job, a client reader making the job wait at its write step without reading the source twice, the service's read and write returning `OS_EBUSY` while the client holds conflicting access, and a client stalling its own session close. |
| `graphics-protocol-client-views` | `export_buffer_view` through the generated codecs with SHM storage: feature bits 2, 4 and 5, the token and size, an identical retry, a changed access, an unknown access value, another session, a wrong-type reference and a truncated request, each with an empty reply and no export; a token that the wire conversion refuses, through a test-only wrapper around Export, giving an error with an empty reply; the test read refused while the client writes and seeing its bytes afterwards; revoke through `release_buffer`. `import_buffer` and `open_progress` through the codecs: a refused wire token with an empty reply, the record token for reading only with the caller as receiver and the importer's generation, a repeat with the same token, and its revoke through `close`. |
| `graphics-import` | Imported buffers (`import_buffer`) with the SHM adapter. An exporter runs as its own security group and shares storage it filled, as the display module does with `share_image`. Feature bit 5 comes with the Import callback and not without it, where the import answers `OS_ENOTSUPPORTED` and attaches nothing. The SHM storage also reports bit 4. An import with receiver Any and one bound to the service group: the size is the token length, the service keeps the export ID and the secret, reads what the exporter wrote and binds the storage for the GPU, and a fill job writes bytes that the exporter then sees. Release lets go of the attachment, clears the kept token and leaves the exporter's storage alone, while the session's progress record stays. Retries: the same token (no second attach, also after a revoke), another token, the same export with another secret, the ID of a created buffer, a zero token on that ID, a create with the ID of an import, a released import and a zero ID. Tokens of another resource type, of length 0, above `MaxBufferBytes`, not in whole pages (length and offset), read only, of another receiver or revoked, and a failed map (`FailMap` of the host model). Each leaves no attachment and uses up no ID or slot, and the attach count shows which checks run before the kernel. Imported bytes count against `MaxSessionBytes`, and a full buffer table refuses an import. An import has no client view. A pending job keeps the attachment after release and revoke, and session close, disconnect and service destroy let go of it. |
| `graphics-progress-record` | Progress records and `open_progress` (feature bit 4) with the SHM adapter, and the rule of one live import per token. An exporter shares a page as its own group. A reader session attaches its record token as its own group and reads the record through that mapping. Bit 4 comes with Import and client views, not without client views (the import then makes no record and `open_progress` answers `OS_ENOTSUPPORTED`) and not without Import. Jobs, buffers and mappings make no record, and a failed first import keeps the record it made. The record against `wait_jobs` after every submit and every progress tick: `AcceptedThrough` is the newest request ID as soon as the submit returns, `wait_jobs` with deadline zero answers `OS_EOK` exactly for the IDs at or below `EndedThrough`, and `Changes` grows by one exactly when a value changed. The cases: jobs on two contexts that end out of order, request IDs with a gap, a failed job, a session job before a list job on another context, a job that hangs until a reset ends it with an error (a preset result of the test backend), and a job held in Finishing by a failed libos finish. `open_progress`: an export never imported and a wrong secret (`OS_ENOENT`, no export), the token's fields (SHM, read only, receiver the caller's principal, the whole page), attach refused for other groups and a writable map refused, a repeat with the same token and no export, a second reader with its own token, the importer's generation in the reply and in the record while the reader's session has another one, another caller (`OS_EPERMISSIONS`), a stopping service and a closing reader (`OS_EBUSY`). Lifetime: close and disconnect of the reader revoke its token while its mapping keeps reading, and a new session of the same principal gets a new token. The importer's close and disconnect wait for its job with the record still open, then the record shows `Closed` with every job ended in one change, every reader token is revoked and the record's storage is gone. A stopping service marks the record `Stopped` at once, a retried destroy counts no change, and the record keeps `Stopped` after the session closed and the service is gone. A failed revoke and a failed end of CPU access keep the session closing and are retried. One live import: a second import in the same or another session, also with another secret, answers `OS_EBUSY` without an attach and uses up no ID, a repeat of the first still works, a released import that a job uses still counts, and once its storage is gone another session imports the token and `open_progress` finds that session. The wake of the readers (stage 5): a change that ends a job, `Stopped` and `Closed` wake the waiters on `Changes` with a shared futex, after the values and `Changes` were stored, while an accepted job, a pass without a change and the end of a record that shows nothing new wake nobody. A failed wake is logged once for each record, and the record still changes. A second process waits on its read-only mapping of the record with the display module's `record_futex.c` over Linux futexes: it returns once for each change that ends a job, at once when the change came between its reading and its wait, and at its deadline when nothing wakes it. |
| `graphics-buffer-limits` | The buffer limits at their upper bounds: a service with 4096 buffers of up to 256 MiB is accepted, also with a session byte limit of 2^40, and one past each bound is refused. One session fills both tables with 4096 buffers and 4096 mappings. The next buffer and the next mapping are refused with `OS_EBUSY` and nothing is made. Creation retries in the last slot, released IDs at high slots, reuse of slot 4001 and of the last slot with new generations, and a job that names mappings in the first, a middle and the last slot. The test GPU allocator gives separate ranges also after reuse leaves its records out of address order. A 4K render target (33177600 bytes) in native SHM storage is created, mapped, exported as a client view and written by a job in its last page, which the client reads back. A buffer of exactly 256 MiB is accepted and one byte more is refused. |
| `graphics-table-sizes` | Prints what the service sets aside at start for 64, 1024 and 4096 buffers with 8 and 64 job slots, 64 accesses and 16 dependencies, including the reservation each session has for session jobs. It counts the allocations of service creation and checks that they match the structure sizes of the build, for one and for two sessions. |
| `graphics-shm-process-clients` | The same two-process client flow through native SHM storage with a host kernel boundary. |
| `graphics-waits` | Completion waits in the core: an ended job and a zero, past or equal deadline answered at once; a wait answered when the job ends, for a successful job, a failed job and a rejected Start; a timeout that leaves the job, its counts and its fence as they were, followed by a second wait that gets the result; no deadline, also at the largest time; never early, also when an older time is passed in; an ended failed job answered at once with `OS_EOK` and the failure as result; several waits on one completion, each answered once; the full table answering `OS_EBUSY` while answers known at once still work; released, stale, wrong-type, out-of-range and cross-session references and another caller; two sessions that do not disturb each other; `GraphicsWaitDrop` undoing a registration and refusing a finished or unknown wait. |
| `graphics-wait-lifetimes` | Waits that end early: completion release and buffer release (`OS_ENOENT`), session close (`OS_ENOENT`, also while close is busy), disconnect (no reply, also for a finished wait not handed over yet) and service stop (`OS_ECANCELLED`). Jobs go on in every case. Wait entries and fences are back where they were, a finished wait that is never taken does not stop session close or destroy, and a service without buffers has no wait table. After a destroy attempt that returned `OS_EBUSY`, new waits of both kinds get `OS_ECANCELLED` at once, also for a stale reference, and nothing is registered. Changed private generations of a job entry and a buffer entry end pending waits with `OS_ENOENT`. A job held in Finishing, by a failed libos finish or by hand, is pending for poll and wait, and the wait is answered once the job is complete. |
| `graphics-session-jobs` | Session jobs in the core, with the ordering-only test job: a session job waiting at its submit for an earlier list job of another context, a later list job and a later session job waiting for it, each started in the progress call that ends the job before it, and list readers both started at their submit again after it; a failed session job failing only a job with an explicit dependency on it, and a failed list writer not failing a later session job; a released mapping and buffer kept until the session jobs accepted before the release have ended, and not by a later one; a buffer mapped after the newest session job free at once (count, wait, CPU read, unbind), and one mapped before it busy even when the job does not name it; a buffer whose mapping entry another buffer's mapping took over, which a session job on that mapping leaves free; PendingUses counting each pending session job and a buffer wait answered after the last; CPU access refused while a session job uses the buffer, and a session job refused while any buffer has a CPU interval, also one whose end failed, with the private interval count followed through Begin, End, a failed End and a refused Begin; retries in the other form; rollback at each step of a session admission, with the session reservation binding changed by hand to make publication fail; session close, disconnect and service destroy draining a session job; a backend without memory callbacks; one job entry with no dependency scratch, two entries with room for exactly one dependency, and every fence free again after the jobs ended; and a failed libos finish that keeps the next session job waiting. |
| `graphics-jobs-waits` | Waits on the jobs of a session by request ID (`wait_jobs`): answered at once when no job at or below the ID is pending, also while a later job runs; answered when the last covered job ends while a later job in another context still runs; a failed job counting as ended with no result; session jobs and list jobs both counting; a released completion not mattering; deadline zero polling and keeping nothing, and a deadline that passes while the job goes on; zero, an ID above the newest accepted job and the ID of a refused job, each `OS_EINVALPARAMS`, and another caller; session close ending a pending wait and answering a new one with `OS_ENOENT`; a stopping service answering `OS_ECANCELLED`; a full wait table answering `OS_EBUSY` while an answer known at once still comes; the same question asked several times; and a job held in Finishing by a failed libos finish, which stays pending (a poll answers `OS_ETIMEOUT`) until the retry completes it and the kept wait is answered. |
| `graphics-buffer-waits` | Buffer waits: an idle buffer answered at once, a wait that ends only after every job in every context, a job that names only the mapping, a job accepted while the wait is pending, deadlines and timeouts that keep the jobs, references that do not resolve, and completion and buffer waits sharing one table. |
| `graphics-session-handle` | The session handle of each session (stage 4 of `docs/display-session-end-design.md`) through the generated codecs, with the kernel model of `handle_host.c`: a service without the handle calls is not created; the token in the reply of `open`, for the caller's group and importable once; the same token for a repeated `open`, for each of two callers its own; no handle for a refused `open`, version 1 included; a closed handle that ends its session with running jobs and two pending waits, without a reply and with their kept requests freed, and leaves the other session alone; an ID that names no session, also after its slot was used again; the ID of a session that is closing already; the token revoked once by `close`, a disconnect, a closed handle and the end of the service; a failed `Create`, a token that cannot be encoded and a failed revoke. |
| `graphics-protocol-waits` | `wait_completion`, `wait_buffer` and `wait_jobs` through the generated codecs: immediate answers, including a job that ended with a failure; a timeout reply with a zero result; late replies that reach the right client and the right request and never come early; several replies read in another order; early ends through `release_completion`, `release_buffer` and `close`; a full table; a request larger than any wait request (`OS_EPROTOCOL`, nothing kept) and a truncated one; a request that fails authentication, for both operations, with nothing registered or kept; a direct keep into a held place or past the last place, refused without touching the held request; a place held by hand for the next index, so a wait request cannot be kept and the handler undoes the registration and replies with the error; a disconnect with waits pending, which frees their kept requests while another client's wait goes on; detach answering a pending wait with `OS_ECANCELLED`; and, after attaching again, new waits of every kind after a busy destroy attempt, answered `OS_ECANCELLED` at once. For `wait_jobs`: an answer at once, a deadline of zero, a zero ID and an ID above the newest job, a refused caller, a late reply when the covered job ends while the next job of the context waits, a wait kept and freed at disconnect, ended by close and by detach. The work of another job in the middle of the send of a late reply (a stand-in of `gracht_server_respond`): a new wait that gets the same index and is kept, a second answer round, a disconnect of the client and a detach, each with one reply for each request and right counts, and a wait request during the replies of detach, refused with `OS_EPERMISSIONS`. |
| `graphics-v3d-extension-describe` | The V3D extension in the core: the identity registers of V3D 4.2 and 7.1 passed on unchanged and decoded as Mesa does, read once at creation; the service features saying yes only to command list jobs, in both forms; another caller, a stale session and a closing session; creation refused without both hardware callbacks or when the identity cannot be read. Hardware that runs list jobs only: feature bit 9 clear, a session job refused with `OS_EINVALPARAMS` before anything is taken (no Prepare, fences and context counts unchanged), its request ID then taken by a list job, and an unknown job form refused at creation. |
| `graphics-v3d-extension-command-list` | Command lists and tile ranges: a full job reaching the double's Prepare with the exact start and end addresses of both lists and the addresses and lengths of the tile memory, and every access in order; a list that ends at the very end of its mapping; a binning list that starts in one mapping and ends in another, as Mesa's lists do after a branch; a job without a binning list; each rule broken on its own: a missing rendering list, a list with only a start or only an end, missing tile ranges with a binning list, tile ranges without one, also with only a mapping or an offset left in them, an end at offset 0, an end at or before its start in one mapping, a start or an end past or wrapping around its mapping, a tile range past, beyond or wrapping around its mapping, a position or a range in a mapping that is not in the access list, a buffer in the access list, Overwrite where a list starts or ends, Read and Overwrite for tile memory, a mapping named twice with a forbidding mode first and an allowing mode second (accepted, with the right addresses) or with two forbidding modes (refused), every flag bit on a job with an access list, and a list or a range that ends past 0xFFFFFFFF or lies in a mapping at 4 GiB. |
| `graphics-v3d-extension-job` | Command list jobs: both dependency lists waited for, whichever holds the completion that ends last; a failed completion in either list failing the job without Start; order within a context and between contexts that write the same tile memory, and readers in two contexts and jobs of two sessions running side by side; a completion of another session; the access and dependency limits of the core and of the library, a count without its array, and exactly the limits; buffers, mappings and the completion released right after acceptance; a wait that times out and one that ends with the job. |
| `graphics-v3d-extension-retry` | Retries: an identical retry returning the same completion without a second Prepare; each of 22 changes on its own (the mapping and the offset of the start and the end of each list, the mapping, offset and length of each tile range, an access mode, the access order, the context, a completion moved between the lists, swapped or dropped, and the binning list dropped) returning `OS_EPROTOCOL`, and the same change accepted under a new ID; a retry with a flag returning `OS_EINVALPARAMS`. Rollback at each step: a stale session and another caller before the command is looked at, a flag, a stale mapping late in the list, a released completion after a pending one, a tile range past its mapping in Prepare and a failing hardware Prepare, each with fences, job entries, backend jobs and use counts unchanged, and the request ID still free. |
| `graphics-v3d-extension-protocol` | The V3D extension through the generated codecs and real connections: `get_device` reporting the V3D backend and version 1; `describe_gpu` for both GPUs, and another version and another client's session with empty replies; a full submission whose GPU addresses reach the double, a binning list that ends in another mapping, a lost reply recovered by a retry without a second Prepare, a changed retry, another version, another client's session, a tile range named for reading, the session flag on a job with an access list, lists longer than any service allows and a truncated request; a wait with no deadline answered when the job ends; a session job without accesses reaching the double with the same addresses; a service of the V3D kind without the extension answering with version 0 and `OS_ENOTSUPPORTED`, then with the extension attached and detached again; a core of the test kind refusing the extension; handler tables without a callback or a version refused, and failing handlers whose outputs never reach the client. |
| `graphics-v3d-extension-session` | Session jobs of the V3D extension: the GPU addresses of a session job, and Prepare receiving each named mapping once in region order with mode Write, also when the binning list ends in another mapping; the session flag with an access list, another flag bit, a buffer, a reference that is all zero and a released mapping in a region, and a tile range past its mapping, each refused with nothing taken; order against list jobs of the other context in both directions; retries in the other form; a mapping the job does not name, released after acceptance, unbound only after the job ended. |
| `graphics-v3d-extension-message-size` | The largest `submit_cl` any service accepts (64 accesses, 16 dependencies) encoded by the generated client: 1772 bytes, at most the 2048-byte default message size that both ends of a Vali graphics connection use. A client limited to exactly 1772 bytes sends it, one limited to 1771 fails with `EMSGSIZE`, and the service decodes the whole request. |
| `graphics-v3d-vali-device` | The V3D device layer of Mesa (`librt/mesa/src/broadcom/vali`) over real connections: open and close; close while buffers, GPU mappings, a mapped view, sync objects and a sync file are held and a job runs, with nothing left once the job ends; sync files duplicated, merged and closed after their device; two devices whose handles mean nothing to each other; a third open the session limit refuses, with its transport closed; a lost `create_context` reply; a service without GPU mappings and one without client views, each refused with `ENODEV` after `get_device` alone, with the transport closed once. |
| `graphics-v3d-vali-handles` | The same layer: every request without a connection fails with `ENOSYS`, writes nothing and sends nothing; unknown, closed and stale device, buffer, sync object and sync file handles, bad flags, sizes, offsets and missing structures for every call, `GET_PARAM`, `SUBMIT_CL`, `GET_BO_OFFSET`, the import, the render point and the device ID included, each failing with the DRM errno and sending nothing. |
| `graphics-v3d-vali-buffer` | The same layer: create, map, write and read back through the service; nonzero, distinct and stable GPU addresses; one view and one mapping per buffer; the buffer and byte limits, a storage failure, a bind failure, a GPU address past 4 GiB and an export failure, each leaving nothing behind; answers that break the contract (GPU address 0, a mapping shorter than the buffer, a view of another size, a token shorter than the buffer), each refused and given back; lost `create_buffer`, `create_mapping` and release replies, a wait that reports success before the reply arrived, a call that fails before it is sent, and both attempts lost; a buffer the service no longer has, which `GEM_CLOSE` reports as `ENOENT`; `WAIT_BO` answered at once without a call to the service for a buffer that no `SUBMIT_CL` named, also while the fixture's own job on it is pending (the waits on jobs of the layer are in `graphics-v3d-vali-wait`). |
| `graphics-v3d-vali-sync` | The same layer: sync objects created signaled and without a fence; waits with a poll, a passed time, a deadline that runs out and one that does not; a failed job counting as signaled; `WAIT_ALL` over several sync objects; a wait for any over several that answers from what has ended, with `first_signaled`, and `-ENOSYS` when nothing has ended and the deadline lies ahead; one sync object waited for with its deadline; replacing and sharing a completion and its release when the last sync object goes; destroy reporting a completion the service no longer has. |
| `graphics-v3d-vali-sync-file` | The same layer: export as a snapshot, import, a signaled sync file, duplicate, merge of two and into none, the six close orders of a sync object, a sync file and its duplicate, close reporting a completion the service no longer has, and sync files of two devices. |
| `graphics-v3d-vali-param` | The same layer against the V3D extension and the double: `GET_PARAM` for the seven registers of V3D 4.2 and 7.1, each under its own parameter; the driver's own `v3d_get_device_info` (`src/broadcom/common/v3d_device_info.c`, compiled unchanged) over the layer's ioctl entry, giving the version, revision, VPM size and QPU count of each GPU, no performance counters and no reset counter; one `describe_gpu` call for all later questions; every `SUPPORTS_*` answer 0, also when the service sets every feature bit; `MAX_PERF_COUNTERS` 0 and both reset counters `EINVAL`; an unknown parameter, `pad` and a register question with a value, each `EINVAL` without a call; a lost reply; a service without command lists (`ENODEV`, asked again later) and a service without the extension (`EOPNOTSUPP`, also for `SUBMIT_CL`, which asks `describe_gpu` before it sends anything). |
| `graphics-v3d-vali-submit` | The same layer: `SUBMIT_CL` turned into a list job of `submit_cl`, with feature bit 9 cleared in the `describe_gpu` answer. The typical job as `v3d_job_submit` sends it, with every access in order and mode write, the positions and tile ranges on the wire and the GPU addresses the double receives; the second job waiting for the first one through the sync object that is input and output; a job without a binning list, whose tile fields and binning input are not looked at; each input in its own dependency list, an unknown and a signaled input adding nothing, an input without a fence refused; the tile allocation fitting its buffer and the tile state as the rest of its buffer; two buffers that touch, an end at the end of the first, a start at the start of the second and a list across both; addresses in a buffer that the job does not name and in the gap after a buffer that is not page sized; the cache flush and extension flags, a performance monitor, `pad`, unknown flags, no handles, a missing array, unknown and stale handles, more buffers than the job limit and more inputs than the dependency limit, each refused before anything is sent. |
| `graphics-v3d-vali-submit-lifetime` | The same layer, with session jobs: the completion of a job without an output kept until the next job and released then; an output sync object exported to a sync file that keeps the completion after the sync object is destroyed; a full job table answered `OS_EBUSY`, a wait for the newest job and the same request sent again with the same ID; a wait for the newest job that fails in the transport twice, failing the request with `EIO` without a second `submit_cl` and keeping the newest job; a table that sync files hold, failing with `EBUSY`, and at once a second time; a run of frames with fences waited for two frames later; a lost reply that does not run the job twice, a call that fails before it is sent, and both replies lost (`EIO`); device close while a job runs, with a sync file closed afterwards. |
| `graphics-v3d-vali-many-buffers` | The same layer with 1000 buffers alive on one device: each has a nonzero GPU address below 4 GiB and none overlap. `CREATE_BO` fails with `EBUSY` both when the buffer table is full and when the session byte limit is reached, and leaves no buffer, mapping or storage behind. A freed slot is used again. With feature bit 9 cleared, a list job names 64 of the buffers, spread over the whole range, and the double receives all 64 accesses and the addresses of the request. A second device sends a session job that names 500 of 1000 buffers: the service gets the flag and no list, the double the addresses and the four mappings they lie in, a buffer the job did not name is free at once without a call, and one it named answers `ETIME` until the job ends. |
| `graphics-v3d-vali-session` | The same layer against the V3D extension: `SUBMIT_CL` as a session job when `describe_gpu` sets feature bit 9. The first submission of a device that never asked `GET_PARAM` reads the GPU description and the job limits itself and sends the flag and no access list; the double gets the addresses of the request and the three mappings they lie in; six handles, more than the job limit of four, are sent; an unknown handle (`ENOENT`), a tile state in a buffer the job does not name and an address in no buffer (`EINVAL`) send nothing and use no request ID. With the bit cleared the same device sends the list form, with `E2BIG` past the limit. |
| `graphics-v3d-vali-wait` | `WAIT_BO` of the same layer, in both job forms: a buffer named only by the first of two jobs is free once that job has ended while the second job is still pending, and answers `ETIME` with a zero timeout before; buffers that no job named, and buffers whose job is known to have ended, answered without a call; a deadline that passes, not early; a lost reply recovered by the repeated `wait_jobs`, and `EIO` after two lost replies, which teaches the layer nothing; a buffer closed while its job is pending and a new buffer in its handle slot, answered without a call; a submission that never reached the service, whose request ID `wait_jobs` refuses, answered from the jobs before it; a submission whose replies were both lost, which the service accepted and `WAIT_BO` waits for; and a submission the service refused, which notes nothing on its buffers. |
| `graphics-v3d-vali-cpu-access` | `v3d_vali_buffer_begin_cpu` of the same layer, which the driver calls each time it gets the pointer of a buffer, in both job forms: buffers that no job named, and buffers whose jobs are known to have ended, answered without a call and without progress, also while another job is pending; a begin on a buffer named by the first of two jobs returns once that job has ended while the second job is still pending, and a begin on the buffer of the second job only after it has ended; a lost reply recovered by the repeated `wait_jobs`, and `EIO` after two lost replies, which teaches the layer nothing; a submission that never reached the service, answered from the job before it; unknown buffer and device handles. These cases run with feature bit 3 of `get_device` cleared by the fixture (`V3DTestViewsBit`). With bit 3 set, a begin returns at once without a call and without progress, while the device runs and a job that named the buffer is pending, and that job is still pending afterwards. `WAIT_BO` still waits for it. |
| `graphics-v3d-vali-discovery` | The driver search that the same layer and the display client of Mesa share (`librt/mesa/src/vali/vali_driver_search.c`) against a stand-in for the device manager over a host socket: one graphics device found at once, with one question for the graphics protocol (`SERVICE_CTT_GRAPHICS_ID`, all 16 bits) sent after the subscribe; the first of two devices taken; no graphics device, with events of other protocols arriving until shortly before the deadline, failing with `ENODEV` only once the deadline has passed; events of two other protocols before the graphics device, one of them with the same low byte as the graphics ID, dropped and counted; a driver that announces itself while the search waits; events sent after the search returned, which reach neither the search state while it is allocated nor after it was freed, and a broadcast that no longer reaches the client; a subscribe that cannot be prepared or sent, a question that cannot be sent and a receive that fails, each `EIO`; a registration that fails, which sends nothing; unsubscribe and unregister on every path after the registration; a device opened at the driver the search found; and the search of the display client: with a graphics and a display device known, the question names the display protocol (`SERVICE_CTT_DISPLAY_ID`) and the display device is taken, and with only a graphics device known the search fails with `ENODEV` at its deadline and cleans up. |
| `graphics-v3d-hardware-bring-up` | The V3D hardware library on the register model: the register writes of bring-up on V3D 4.2 and 7.1 in order (on 7.1 the sms power up first, with core0 not even read before the sms block is idle), the overflow chunks entered in the page table, the identity read once and `ReadIdentity` answering `OS_EBUSY` before; another GPU than the variant refused by the version check and by creation without touching core0 or the sms block; incomplete setups; a failure at each step of the memory set-up giving back everything; teardown masking the interrupts, refusing while a mapping or a job record is in use, and going on after failed DMA calls; the address limit capped at 2^36 - 1; both job forms reported by `GraphicsV3dBackendHardware`. |
| `graphics-v3d-hardware-memory` | Page table entries after Bind (valid, writable, a bus page above 4 GiB, the buffer's bytes behind each page) and after Unbind; Unbind answering busy until its flush has finished, with the pages mapped for the device until then; two flushes one after the other and a flush asked for during a flush; a job submitted while a flush is pending, which the library only queues and starts in a later step once no flush is pending; the edges of the address allocator (granule 0, the last granule, first fit, a full space); the edges of page table entries (the last bus page, pages past it, pages that are not whole, segments that do not cover the bytes); Bind and Unbind failures; a DMA layer that returns segments for more pages than asked (`ExtraPages`), refused before the next mapping's entries are touched, with nothing left mapped. |
| `graphics-v3d-hardware-jobs` | The binning and the render sequence register by register on V3D 4.2 and 7.1, the first one written inside the submit; a job without a binning list, whose render start is written inside the submit; overflow memory: three chunks in order, and the pool running out (a reset at once, without waiting for the hang check, `OS_EOOM`, every chunk back); an MMU fault during a job, the fault state cleared by writing back the value read, the job failing and the next one running; ten faults of one job logged as the first one in full and one line with the count, every fault cleared, the count starting from zero for the next job in the same record, and faults without a running job logged each; a job that faults and then runs out of overflow memory keeping its first failure; a second Start and a Destroy of a queued and of a running record, refused with the record and the queue intact; interrupt bits that belong to no step; four jobs of two sessions, each queued by its submit, run in start order, one at a time; every job slot of both sessions at once, twice. |
| `graphics-v3d-hardware-reset` | The hang check: two looks 500 ms apart, not earlier; slow jobs that move their current address, only their return address, or only their current address, which are not hangs; two identical jobs in the same job record, where the second job's first look sees the first job's last addresses, neither reset; what happens while a reset waits for the timer (Start queues, Bind writes the page table, no register is touched); the reset sequence of 4.2 and 7.1 register by register, with the power cut only after the sms isolation ended; a flush that misses its 100 ms deadline, not one step early; two failed power cycles repaired by the third; bring-up that never finishes because the sms block or the MMU flush never answers, Failed after three attempts; three failed resets: queued and later jobs end with `OS_EDEVFAULT`, the hung job keeps its buffers and Poll reports the error, nothing touches the GPU any more. |
| `graphics-v3d-hardware-storage` | Buffer storage of the hardware library. Every buffer is created with `DMACreateStorage` through the backend's own context, also in a second fixture whose context is the other one of the model, and the overflow memory stays plain SHM. The same job, service copies and client view give the same bytes and uses with uncached and with cached storage. Uncached storage gets no cache work, cached storage one begin and one end for each mapping. A client view has the policy of its storage, as the memory query reports it. A failed `DMACreateStorage` fails the buffer creation and leaves nothing. A buffer released while mapped keeps its storage until the mapping is released and unbound, and no storage is ever released while a DMA mapping of it lives. The plain SHM table still uses SHMCreate, and `GraphicsShmDeviceStorageCreate` refuses a zero size before the DMA call and passes on a missing context. The service reports feature bit 3 of the device description with uncached and with cached storage. |
| `graphics-v3d-hardware-session` | Session jobs on the hardware library, with the real core and extension. The backend reports both job forms, `describe_gpu` sets feature bit 9, and every buffer comes from `DMACreateStorage` with the backend's own context and is uncached: the tie that `GraphicsV3dStorageSetUp` keeps. A session scene job on V3D 4.2 and 7.1 writes the same registers as the list job and holds one device use of each of the three mappings its lists and tile ranges name (command buffer, tile allocation, tile state, read from the job record), none of the target, so a client view can read the target while the job runs. It does no cache work. On cached storage a session job does cache work on its three named mappings only, a list job on all four. A session with eight mapped buffers and an access limit of six: the list job naming all eight is refused, the session job runs. A mapping released while a session job is pending stays bound and in the page table until the job ends. One made after the job was accepted is unbound at once. A session job that hangs is reset, ends with `OS_ETIMEOUT`, its uses end, the mappings survive and the next session job runs. |
| `graphics-v3d-hardware-dma` | The DMA use rule: a client that reads the render target through its client view makes the job wait, with the uses begun so far ended again on each try, and the job starts once the client lets go; the client cannot begin CPU access while the job runs; a client reader of a buffer the job only reads stops it too; a failed end keeps Poll at `OS_EINPROGRESS` while the GPU already runs the next job; a failed end during a rollback keeps that use for the next try; a failed begin fails the job before the GPU sees it; a mapping named twice gets one use; teardown refused while jobs are queued. |
| `graphics-v3d-module-start` | The start and the release of the V3D module (`platform.c`): the variant from the compatible list in firmware order; every call of the start in order on V3D 4.2 and 7.1 (DevicePrepare, the register ranges, hub, core0, sms, each interrupt line with hub, core0, the shared memory and the event, DMAOpen with the MMU's address limit, DeviceStart) and the release in reverse; a GPU that reads zero (QEMU) or reports another version, refused after one hub read with core0 and sms never mapped; a failure at each call of the start, undoing exactly the steps before it in reverse order; a cleanup context of a failed DMAOpen closed; window, range and type checks; an undo step that fails, kept and finished by a later release. |
| `graphics-v3d-module-interrupt` | The fast handler on the register model: it reads both blocks, writes exactly the bits it read to each clear register, adds them to the block's word and signals once; nothing raised means nothing claimed, written or signalled; failed clears and signals are counted, and taking the bits resets the count; both lines of V3D 7.1 with the same handler, source 0 and 1; a failed line setup destroys every line; the worker step takes what was collected. |
| `graphics-v3d-module-service` | The worker step and the service: bring-up to a core and an extension attached to a host server, with the device's ID, the time of creation as generation and the limits of the design, and the library's pools sized from the same limits; a job that ends with only the fast handler and the worker step between the model and the core; a bring-up that fails three times, with two DeviceReset calls between, and the device released; an attach of the common or of the V3D protocol that fails, undone; a stop that detaches at once and waits for the pending job, freeing the extension after the core; the power cycle as one DeviceReset with no idle check, and a failed reset that leaves the device resetting until the next one; one failed reset repaired by the next attempt; three failed resets ending in Failed, then the teardown from deviced's resetting state (DeviceStop refused while DMA and the line are held, then accepted after them); a hang reset; the timer step once a period, not one nanosecond early, with NextTimer moved on by one period. |
| `graphics-v3d-module-reset` | The rule that lets requests run while the worker waits in the power cycle, on V3D 4.2 and 7.1: when the module calls DeviceReset during a reset after a hang, requests run over the host transport (a new buffer and its mapping, a released mapping) and through the core (a list job, two polls, a wait). The submit hands the list job to the library's Start, which only queues it. No GPU register is read or written meanwhile, the power cycle is not entered again, and the library stays at its power cycle step. After the reset the new mapping is in the page table with a finished flush that covers it, the released mapping is unbound with its entries cleared, the job runs and the wait is answered. |
| `graphics-v3d-module-session` | The session handles of the V3D module (`session_handle.c`, `service.c`) with the shared handle service (`modules/graphics/session-handle`), built unchanged on the kernel model: the handle service starts before the graphics service and never for a bring-up that fails; each failed step of its start, which stops the device; a graphics service that fails to start after it; a client that ends without `close`, and one that closed first; a client that ends while its job runs on the GPU; the unload, where no `open` gets a handle any more, no ID reaches the core, and both sessions end without the registration. |
| `graphics-v3d-clear-list` | The hand written render lists of the clear test of the V3D board test program (`testing/target/v3dtest`) for V3D 4.2 and 7.1, for three pairs of GPU addresses, both clear colours (`V3D_CLEAR_COLOR` and the second colour of the write-while-busy test) and one and 600 supertile runs (the first jobs of the write-while-busy test), are equal byte for byte to the same packets packed by Mesa's own packer from the pack headers its `gen_pack_header.py` makes out of `v3d_packet.xml`. Also the version choice from CORE0_IDENT0 and CORE0_IDENT1, and no list for an unknown version or a misaligned list buffer. The supertile run count: 0 is refused, 648 runs fit on 4.2 and 651 on 7.1 with the render list ending inside its 2048 bytes, one more is refused with `OS_EBUFFER`, and nothing past the list parts is written then. Also the hang list of the reset test: 16 NOP packets equal to Mesa's NOP packer for both versions, at byte 8192 after the whole clear image, past the read ahead of the clear lists and with 1024 bytes and more behind it, written without changing any other byte, and refused with nothing written for an image that is too short. The lists of a tile inside a larger image (`V3dClearBuildListsWithStride`, used by the gpu-present mode of the display board test) with rows of 256, 7680 and 1048572 bytes equal Mesa's packer for both versions, and a row shorter than the tile, one of part of a pixel and one past the 20 bit stride field are refused. |
| `graphics-v3d-clear` | The board test program's clear test against the V3D module's sources on the register model, over the host transport, on V3D 4.2 and 7.1 (`v3d_program_fixture.c`). A stand-in for the GPU writes the target once the render executor started. Covered: an untouched target (FAIL at compare, pixel (0,0)), a cleared one (PASS), swapped red and blue, one wrong last pixel, a hung job ended by the reset (FAIL at job), a wait that times out first (FAIL at wait, with the context and session busy and finished by the driver later), V3D 5.0 from describe_gpu (FAIL at version), a failed export and a failed buffer, and a refused release. The job time measurement after a pass on 4.2 and 7.1: 16 more jobs with different times, each released before the next, and the shortest, median and longest time the test computes from the clock at each submit and at each answer that a job ended. A timed job that the reset ends with an error, and one whose wait times out, stop the measurement without changing the PASS. The clock moves inside each submit_cl call in the timing cases, so a job time that starts after the submit fails. A context release that answers `OS_EBUSY` after the job ended gives FAIL at release, counted as a release failure. A target mapping answered at GPU address 0, at 4 GiB, or so that it ends past 4 GiB gives FAIL at map-buffers, and one that ends exactly at 4 GiB passes that check. Each run checks the render start and end registers, the list bytes as the GPU reads them, the job's accesses as the program sent them (list mapping with Read, target mapping with Write, nothing else), the access of each client view, one device use of each buffer for each job begun before its render start and ended after the executor stopped (recorded through wrappers of `DMABeginUse` and `DMAEndUse`), the order of the releases, and that no session, SHM object or DMA mapping is left. The cases that render also check that the driver started each job while it handled `submit_cl`: when the answer arrived, no worker step had run and the model counted the job's render start. Feature bit 3 on 4.2 and 7.1: with the bit the hardware library gives, the run passes and the program makes no CPU access call on its views. With the bit cleared in the `get_device` answer, it passes and each of its two views opens, begins, ends and closes CPU access once (counted through wrappers of the four libos calls, only for the program's own security group). |
| `graphics-displaytest-gpu` | The GPU part of the gpu-present mode of the display board test (`testing/target/displaytest/gpu_present.c`), unchanged, against the V3D module on the register model (`v3d_program_fixture.c`). An exporter group makes a 448x384 image with 2048-byte rows and shares it with any receiver. A GPU stand-in reads the lists of each render job through the page table, checks them against `V3dClearBuildListsWithStride` for that tile and writes the tile. A pass on V3D 4.2 and 7.1 has 16 render starts, each job a list job that names the list mapping with Read and the image mapping with Write. The exporter's storage then holds the square and the background, the releases come in reverse order and nothing is left. With feature bit 5 cleared in the `get_device` answer the run fails at describe-device and nothing is rendered. A revoked token and an image narrower than the square fail at create-buffers. A GPU that writes nothing, writes with the rows of the clear target, or writes one pixel left of the square fails at compare. The parts of the gpu-render-wait mode (`DisplayGpuPrepare` to `DisplayGpuRelease`) on V3D 4.2 and 7.1: the preparation imports the image and sends no job, the 16 jobs go out without a wait, and after worker steps that stand in for the display module's wait the check of the ended jobs and the comparison pass. When the check is asked right after the jobs were sent, as for an image shown too early, the run fails at wait with `OS_ETIMEOUT`. |
| `graphics-displaytest-session-end` | The session-end mode of the display board test (`testing/target/displaytest/session_end.c`), unchanged, against a script of its calls that stands in for processd, the child and the display module. The pass: both cases (the child ends by `exit(0)`, then by `abort()`) in order, the program opens only after the `child_exited` event, tries `open` again every 20 ms while it answers `OS_EBUSY`, shows its picture, closes its session between the cases, keeps it after the last one and logs the PASS line. Every failure ends with one FAIL line that names the case: no child, no `child_exited` within 40 s, a child that ended another way than its case asks, a session that still lives 3 s after the child ended (151 tries), another answer of `open`, a failed picture or close. The child: open, the picture of its case, the end by `exit(0)` or `abort()` without close, and `exit(1)` when it fails. The command line of the child, written and read back. It cannot show that processd reports a crash, that the kernel closes the handles of the child, or that the display module ends the session. |
| `graphics-displaytest-apply` | How the display board test applies a state (`testing/target/displaytest/apply.c`), unchanged, against a model that answers `OS_EBUSY` only while an earlier list is pending. A free output takes the state at the first try. An earlier list that goes at the next frame or after 1.6 seconds: the sleeps are half a frame at 60, 59.94, 50, 30 and 24 Hz. A list that stays ends with `OS_ETIMEOUT` after 3 seconds, and no try follows. Every other answer is the result at once, also after `OS_EBUSY`. A refresh rate of zero is refused before any call. |
| `graphics-displaytest-modes` | The modes mode of the display board test (`testing/target/displaytest/modes.c`), unchanged, against a model of the display module that refuses a wrong size, a list while one is pending and a mode that does not exist. Every mode is shown once and held, and mode 0 comes back. A mode without an image is skipped. A mode that fails at `get_mode`, at `apply_state` or without a `presented` event is counted, and mode 0 is shown before the next one. The run fails when a mode failed or when mode 0 cannot be shown again. At most two images live at a time, and the image on the screen is never dropped. The picture at five sizes, with up to 127 blocks: the border at all four edges and the count of blocks. |
| `graphics-displaytest-hotplug` | The hotplug mode of the display board test (`testing/target/displaytest/hotplug.c`), unchanged, against a model of the display module and of the HDMI cable. The model refuses a list that is gone, a wrong size and a present while a picture is pending. The good run is compared line by line. Another monitor comes back with a new list, and the last picture must have its size. A cable that bounces, an event that repeats a state and an unknown state are counted, and the newest event decides. Each call that can fail, a present that does not complete while the monitor is gone, and both waits of 60 seconds that run out end the run with one FAIL line that names the step. |
| `graphics-displaytest-console-back` | The console-back mode of the display board test (`testing/target/displaytest/console_back.c`), unchanged, with `modes.c` and `apply.c`, against a model of the display module that shows a console while no client has control. The model refuses a second control session, a mode that does not exist, a wrong size, and a list while an earlier one is pending. The child runs its real steps on the same model. The good run is compared line by line, with the time of each picture and of the log on the screen, and the numbered lines must have a level that syslogd draws and come in the middle of their picture. No mode of another size, a mode without an image, no image at all, a busy `apply_state` that is tried again and one that stays busy. Each call that can fail in the program and in the child ends the run with one FAIL line that names the step, and so does a child that ends after 40 seconds, without a crash, or before it can have held its picture. A crash 1 ms before that time fails the step, and one at exactly that time passes. |
| `graphics-displaytest-graphics-end` | The graphics-end mode of the display board test (`testing/target/displaytest/graphics_end.c`), unchanged, against the V3D module on the register model. The program and its child run with a connection each. The child's session handle is closed some pauses after its end, and until then the program's import of the same image must be refused. Covered: the pass on V3D 4.2 and 7.1, a session that never ends (the limit of the tries), a child that could not import and one that ended another way than its case asks, a failed spawn, wait and close, and the command line with the token of the image. |
| `graphics-v3d-triangle-tables` | The recorded triangle job of the board test program (`testing/target/v3dtest/triangle_job_v42.c` and `triangle_job_v71.c`) as checked in, with no Mesa build: both versions are found by their version and nothing for 0, 33 or 50. Every address field lies inside its buffer and points into a buffer of the job, at most just past its end. The generic tile list, the target store, the tile list base and the shader record fields are named and point where they must. The lists lie inside their buffers with room for the read ahead (256 bytes on 4.2, 1024 on 7.1). The buffers fit the module's limits (largest buffer, session bytes, buffers, job accesses). The tile state is the rest of its buffer. Then every rule of `V3dTriangleCheck` broken once on a copy, each refused for its own reason, a table in another layout with `OS_ENOTSUPPORTED`. The loader with addresses that differ from buffer to buffer: every field holds its target's address plus its offset, every other byte the recorded byte or zero, nothing past the buffer is written, a wrong index and a short buffer are refused with nothing written, and only buffers with bytes or fields count as content. The placing of pixels against the triangle at the 2 pixel margin, for corners given counterclockwise and clockwise. |
| `graphics-v3d-triangle-tiling` | The UIF layout without XOR of the board test program (`tiling.c`) against Mesa's own `v3d_tiling.c`, compiled for the host: for 1, 2, 4, 8 and 16 bytes a pixel and three image shapes each (one block column, columns with a part column and padded height, an image that ends inside a block), and for the recorded targets, Mesa stores three images whose bytes hold the column, the row and the place in the pixel, and every byte the program places for a pixel must hold all three. `V3dTilingCheckUif` accepts each shape with exactly its layout size and refuses one byte less, an unknown pixel size, a padded height below the height or not of whole blocks, and an empty image. Mesa's `u_format_gen.h` is generated as Mesa's build does, which needs Python's yaml module. |
| `graphics-v3d-triangle` | The board test program's triangle test against the V3D module's sources on the register model, on V3D 4.2 and 7.1 (`v3d_program_fixture.c`). A stand-in for the GPU reads every buffer through the page table at the render start and draws its own picture into the target with Mesa's tiling code. Covered: the triangle drawn (PASS on 4.2 and 7.1, with the program's picture equal to the stand-in's), an untouched target, red and blue swapped (the first pixel inside named as swapped, `?` in the picture), the triangle 12 pixels to the right, the picture stored row by row, a hung job ended by the reset (FAIL at job), a wait that times out (FAIL at wait, busy context and session finished by the driver), the third buffer without storage (FAIL at create-buffers, the two before it released) and V3D 5.0 (FAIL at version, nothing created). Each run that reached the GPU checks the job as sent (an access for every buffer, lists and data with Read, tile memory and target with Write, the table's positions and tile ranges, no dependencies, no flags), the binning and render start and end and the tile allocation, size and tile state registers, every buffer as the GPU reads it against the table loaded with the driver's addresses, one device use of every buffer begun before binning and ended after rendering, the client views (read and write for every buffer with content, then read only for the target), the release of everything in reverse order, and that nothing is left. It also checks that the driver started the binner while it handled `submit_cl`: when the answer arrived, no worker step had run, the binner had started and the render executor had not. One more case runs it with the prefix `v3d-triangle-after-reset` and checks that the summary carries it. Two more run it as the session triangle test (`v3d-session-triangle`) on 4.2 and 7.1: PASS with the same picture, the job sent with the session job flag and no accesses, and a device use of only the four buffers its lists and tile ranges name, none of the target, the shaders, the vertices or the uniforms. |
| `graphics-v3d-reset` | The board test program's reset test against the V3D module's sources on the register model (`v3d_program_fixture.c`). A model script hangs the first job as the hang list does on a board. The pass on V3D 4.2 and 7.1: the hang check finds the job after two looks, one DeviceReset, the job ends with `OS_ETIMEOUT` more than 1 s after its submit, and the clear job after it renders with the same list mapping, the same page table entry of the list buffer and the same list bytes, PASS. Both jobs started while the driver handled their submit_cl (`Answers`). The hung job names only the list buffer, so it has one device use, and the clear job one of each buffer. The views, and the release of both completions, the mappings, the buffers, the context and the session in that order. Also a reset that works on its third DeviceReset (deviced's stand-in refuses two). Failures, each with its exact summary line: a job that ends without an error, one that ends with `OS_EDEVFAULT` after a failed register write at its start, a job that keeps moving past the 5 s deadline (busy releases finished by the driver later), and a clear after the reset that leaves the target untouched. Last, three refused DeviceReset requests: the library is Failed, the hung job never ends, the test fails at hang and the clear job is never sent. That case runs last, because a Failed module keeps its job and cannot be stopped. |
| `graphics-v3d-session` | The board test program's session job tests (`session.c`) against the V3D module's sources on the register model (`v3d_program_fixture.c`). A stand-in for the GPU finds the target whose list the render executor was given, and fills the target with its colour only when the list buffer, read through the page table, holds the lists the test expects for that target, with the supertile run count the test expects (600 for the first jobs of write-while-busy, at least 100, and one for every other list), and when the render executor was given the whole render list. Session clear: PASS on 4.2 and 7.1, FAIL at describe-gpu with feature bit 9 hidden and nothing created, FAIL at compare when the GPU writes nothing. Write-while-busy: PASS on 4.2 and 7.1 with nine session jobs, eight of the first list and one of the second, and the second list's view asked for while the first job rendered. It fails at busy when the program is so slow (200 worker steps before each view) that the first jobs have ended, and at compare, naming both colours, when the GPU writes the first colour into the second target. When the third first job hangs and the reset ends it with `OS_ETIMEOUT` while the rest end well, it fails at job and names that job. In every write-while-busy case the program logged no line from its first `submit_cl` until it read the answer of the busy step's wait. Many-buffers: 65 buffers mapped against the module's 64 accesses and PASS, and FAIL at limits, before a context or a buffer exists, when `get_resource_limits` answers 64 buffers. Each run checks that its jobs were session jobs, that the hardware library took device uses of the list buffers only, the views, the releases in reverse order, and that nothing is left. |
| `graphics-v3d-test-verdict` | The board test program's last line (`V3dTestVerdictLine`) for all 2048 combinations of eleven passed and failed tests, also for tests without a verdict, and a short buffer that gets a cut, terminated line. The line with every test failed fits the program's buffer of 256 bytes and the 255 bytes the system log keeps. |
| `graphics-v3d-cache` | The board test program's three cache tests (`view_cache.c`, `stale.c`) against the V3D module on the register model, with the program fixture. View cache: uncached device storage gives `uncached` for both views and a PASS, cached storage `cached` and a PASS. A last page with the other policy (`FlipLastPage`), a failed memory query and ordinary memory that reads as uncached each fail at view-cache. Handover: eight 1 MiB buffers that read zero pass with both policies, and the program's own memory is given back. Three stale lines of 0xA5 that the DMA model writes into the first buffer (`StaleLines`) fail at compare with 192 bytes in three whole lines, the first at offset 0 of buffer 0. A fill that gets no memory fails at fill before any buffer exists. GPU write: a cleared target passes on 4.2 and 7.1. A line of 64 zero bytes fails with one whole line at offset 128, four wrong bytes with one line that is only partly wrong, an untouched target with all 256 lines. Each case checks the views the program asked for and that nothing is left. |
| `graphics-v3d-record-analysis` | The analysis of the triangle recorder (`testing/v3drecord/record.py`) on made up recordings: a recording that keeps every rule gives its fields with the low bits kept. A stop for a differing byte where no address can be, a change that is the step of no buffer, an address past its buffer, buffers that differ in number, size or place, a first run that differs from the second once moved, fewer or more fields than Mesa's dump, a field in another source or target buffer or with an offset beyond the low bits, and a recording that ends early, has trailing bytes or is no recording. |
| `graphics-v3d-triangle-record` | Only with `-DV3D_RECORD_MESA_BUILD=<native Mesa build directory>`: records the triangle job again with `testing/v3drecord/record.py --compare` and requires the tables to equal the checked-in ones byte for byte. |
| `graphics-v3d-vali-hardware` | End to end: Mesa's device layer, the real core, the real extension and the real hardware library on the register model. The identity reaches `GET_PARAM`, the bytes the driver writes through its view are the bytes behind the page table, `SUBMIT_CL` sends a session job because the library sets bit 9, and a list job when the fixture hides the bit, the GPU runs the request's lists, and only the overflow memory holds a device use afterwards. In both forms a second job is started until it holds its device uses: of each of its four buffers as a list job, of the three its lists and tile ranges name as a session job. With feature bit 3 hidden by the fixture, `v3d_vali_buffer_begin_cpu` called then returns only after the hardware library ended those uses, and a CPU write after it reaches the GPU's view of the buffer. With the bit 3 that the library's device storage gives, the begin returns at once without a call, and the uses are still held afterwards. |
| `graphics-v3d-vali-import` | Imported buffers of the same layer (`v3d_vali_buffer_import_token`, rules 12 to 18 of `v3d_vali_buffer.c`). A sharer of its own security group shares filled storage with a token for any receiver, as the display module does with `share_image`. The import gives the token length as size and a GPU address that `GET_BO_OFFSET` returns without a call and `query_mapping` confirms. `MMAP_BO` asks nothing and exports no view: the layer maps the token, sees the sharer's bytes (not zeroed), and writes in both directions reach the other side and the service. A fill job writes bytes the sharer reads. Creates before and after an import share one ID sequence. `GEM_CLOSE` lets go of both attachments and leaves the sharer's storage alone. A second import of a token fails with `EBUSY` on the same and on a second device until `GEM_CLOSE` or the device close of the first. Refused: a single-use token and a token whose fields the wire conversion refuses (by the layer, without a call and with one error line, after which the next import works), a good token without room for the handle or the size, and by the service a token not in whole pages, read only, above `MaxBufferBytes` or revoked. Each failing step is given back and the token imports again: the service's map (`FailMap`), the GPU bind, an address past 4 GiB or at 0, a short mapping and an import size that is not the token length. The CPU view fails for a revoked token, a failed map and a token for the service group only, while the buffer keeps working on the GPU. Lost replies of `import_buffer` and `create_mapping`, a failed prepare and an early wait recover with one attach. Both replies lost: `EIO`, and the import stays in the service until the device closes. A service without the Import callback: `EOPNOTSUPP` without a call. The device ID is the `DeviceId` of `get_device`. On the V3D double in both job forms, the imported page is the scene's render target: the list job names its mapping and the double gets its address, the session job names only the lists and tile memory and still makes `WAIT_BO` wait. The render point is 0 before a job, follows the newest job that named the buffer, also after both replies of a submission were lost and after one that was never sent, and stays 0 for a buffer no job named. A buffer closed while a job uses it keeps its token busy until the job has ended. The double touches no bytes, so only the fill job checks pixels. |
| `graphics-v3d-vali-time-limit` | The time limit of a reply in the same layer (`v3d_vali_call.h`): when the reply of each kind of call is due, counted from the caller's own deadline for `WAIT_BO` and a sync object wait; a wait without a deadline, asked in slices of one second that its caller does not see and that log nothing, for `WAIT_BO`, `v3d_vali_buffer_begin_cpu`, a sync object wait and a submission that finds no free job slot; an error of the service in the first or in a later slice, which ends the wait; a service that falls silent in the first or in a later slice; a transport passed with another state, which is not read; a service that takes `create_buffer`, `wait_jobs`, `submit_cl` or one of the calls of an open and does not answer, each failing with `ETIMEDOUT` after one attempt with one error line of the call; later calls that fail at once with `EIO` and send nothing, also after the late reply arrived; the buffers of a submission that may have been accepted, which stay busy; the close of such a device, whose handle ends the session; a second device that goes on. |
| `graphics-v3d-vali-time-limit-full` | The same program with one silent `create_buffer` that waits the layer's whole limit of 10 seconds. |
| `graphics-v3d-vali-session-handle` | The session handle in the same layer: one handle for each device, released after the close; an `open` whose reply was lost; an import that fails and a token that is not valid, each closing the session again without a release of a handle; a context refused after the import, which closes the session and releases the handle; a close that never reached the service, which the end of the handle makes up for; a process that ends with a device, a mapped buffer and a running job. The fixture tells the service nothing of a connection that ends, as on the Vali link. |
| `graphics-v3d-vali-resource` | The import of a grant token in Mesa's V3D driver. The driver's own `v3d_resource.c` and `v3d_bufmgr.c` are compiled as if for Vali (`v3d_vali_driver.c`) and run on the device layer and the real core. A token of a page becomes a raster resource with the row length of the handle, the size of the token and the GPU address of the layer. Its contents count as written, and its buffer is never kept for reuse. The CPU mapping is the sharer's memory in both directions. After the release the token imports again. An image that ends at the last byte is taken, also with an offset. Refused with one error line and nothing left behind: another layout, a row shorter than the width or no whole number of pixels, and an image, an offset or a length of 4 GiB past the end of the memory. A second import of a token fails and the first keeps working. When the GPU address cannot be read, the buffer is closed. The render point is 0 before a job and all 64 bits of the request ID after it. The device ID is that of `get_device`. The DRI frontend and the GPU work are not covered. |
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
report success for a wait whose reply has not arrived. For a silent call
(`SilentCalls`) the server does not run, and the transport waits with
`gracht_client_await_timeout` as the Vali transport does. `V3DTestServe` then
lets the service answer the call too late. `ServiceAheadNs` moves the service
clock ahead, so the deadline of a slice passes at once, and `EndJobsAtCall`
ends the jobs right before a chosen call. `WaitError` replaces the status of the
answers to both waits, and `MaxCalls` stops a test whose layer asks for ever.
The fixture creates its
own core, so it can move GPU addresses past 4 GiB or to 0, and leave out the
memory callbacks, the client view callbacks or the Import callback
(`V3DTestServiceNoImport`, a service without feature bit 5). Every kind
reports the device ID `V3D_TEST_DEVICE_ID`, which differs from the device
generation and the versions. The test programs link with `--wrap` for
`ctt_graphics_create_mapping_response`,
`ctt_graphics_export_buffer_view_response`,
`ctt_graphics_import_buffer_response` and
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

The `discovery` test runs the driver search of the layer and of the
display client against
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
route is a table in the test. The Vali side of the search (`vali_link.c`, with
`ioset_wait` on the IPC link) is not built here.

The display client of Mesa (`librt/mesa/src/vali/vali_display*.c`) is tested
in the display harness next to display-common, `testing/graphics/display`, as
`display-mesa-client`. It needs the real display-common, its test backend
and its fake session handles, which live there:

| Test | Behavior checked |
| --- | --- |
| `display-mesa-client` | The display client of Mesa against the real display-common with the test backend, over a socket, with a host transport (`mesa_transport.c`) and stand-ins for the libos calls of the client (`os_host.c`: `OSHandleImport` and `OSHandleRelease` on the fake session handles, `SHMAttachToken`, `SHMMap`, `SHMBuffer` and `SHMRelease` on the storages of the backend). The backend refuses a list while the one before is pending, as bcm-display does. The server sends no event to a connection that did not subscribe, as on Vali, and a client that never subscribed gets none. Open: subscribe, `get_device`, `open`, the import of the session token, `get_output` and `get_mode` in order. The handle is held while the display is open and released after the session closed, and then control is free. Open failures, each with nothing left and one error line: contract version 2 and a stride alignment of 0 (no `open` sent), control held (`OS_EBUSY`), a token that cannot be imported (the session is closed again and its token revoked), and a failed first message. Images: the mode's size, a row of 100 pixels rounded up to 448 bytes, the CPU mapping of exactly that storage's token over its whole length, a released number given out again, and a failed attach or map of the token, which releases the image again. `share_image` gives the backend's shared token, once. `attach_render_source` waits for the event and returns at once for a second call. It fails for an unshared image (`OS_EINVALPARAMS`), a failed source (`OS_ENOENT`) and no event before the deadline. A lost reply whose attach failed before the repeat gives the failure, and the late success of the repeat still counts. `apply_state` then `present_rendered`: `presented` comes before the `released` of the image it replaced, and the sequence grows by one. `OS_EBUSY` while a present is pending and `OS_EINVALPARAMS` for a render point above the accepted jobs reach the caller unchanged. A display without the wait on rendering (bit 1 of `Features` alone, as fb-display has) is opened and told apart, and refuses `attach_render_source` and `present_rendered`. The plain `present` on it shows an image that was never shared, with the same events. A pending list, an output that is off and a failure of the hardware reach the caller unchanged and use no request ID. A lost answer is asked for again and shows nothing more, and a late one uses its ID up. Both presents share one sequence of IDs. Events that arrive while a reply is awaited are kept in order. A read ends at its deadline, and a read with a passed deadline takes only what arrived. The events of a released image are dropped, and so are a presented event of output 1 (display-common sends it for a list the test gives the client's session there) and events that name an older generation of a held slot (given to the event table directly, as display-common cannot send them in order). 41 events read one or two at a time wrap the ring on both sides and come out right. A 33rd event that finds no room makes every read fail with `OS_EBUFFER`. Lost replies: each call of open, and `create_image`, `share_image`, `attach_render_source`, `present_rendered`, `release_image` and `close` are repeated and carried out once. `apply_state` is not repeated. When both replies of a present or a create are lost, the ID is used up. Late answers give `OS_ETIMEOUT` without a repeat, also for `apply_state`, and a call whose deadline passed is not sent. Close while a list is pending is tried again after the `presented` event until it is taken. At the deadline close gives `OS_ETIMEOUT` and destroys the handle all the same, and the module ends the session from it once the list was taken. Another failure of close (the backend refuses the list that turns the output off) reaches the caller, the handle is still destroyed, and the module ends the session from it. `apply_state` while an earlier list is pending: it is tried again after half a frame at 60, 30 and 5 Hz, until the list is taken or the deadline passes, and events that come meanwhile stay in order. Every other failure is the result at once. After the list of modes changed: the client finds the mode of its images at the same or another index and tries once more. It fails when the list has no mode of that size and rate, or changes again. The next window gets the preferred mode of the new list, also when it is not the first one, and mode 0 when none is marked. A preferred mode that is not usable fails the read. |

`V3D_VALI_DIR` may name a copy of the layer's sources, so a mutation check can
change the copy and leave the tree alone. `V3D_DRIVER_DIR` does the same for
the sources of Mesa's V3D driver, which `graphics-v3d-vali-resource` builds.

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
  test sets `ListJobsOnly`, as a backend whose buffers need cache work must.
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
  CPU begin while a conflicting device use is active. `DMACreateStorage`
  makes SHM storage with the CPU cache policy a test chooses (`DeviceCache`,
  uncached unless a test asks for cached) and records the context that made
  it. A device use of cached storage counts as cache work (`CacheWork`), a
  use of uncached storage does not. `StaleLines` writes lines of 0xA5 into
  the next device storage, as storage would hold whose handover cleaned no
  line. The model has two contexts and hands them out in turns, so a
  context kept from an earlier fixture is never the current one.
- `v3d_hardware_fixture.c` plays the module: it creates the backend, runs the
  timer until bring-up is done, creates the core and the extension, and on
  each step moves the model one tick, hands in the interrupt bits, moves the
  clock 10 ms and runs core progress and the timer entry point.

The tests read private state of the library (`private.h`) where the public
interface shows nothing, such as the queue, and say so. The
`graphics-v3d-vali-hardware` test runs the Mesa layer fixture with
`V3DTestServiceHardware42`, which does the same on the host clock.

`device_storage_mutations.py` checks that the tests see twenty-three faults. Three
are faults of the buffer storage, seen by `graphics-v3d-hardware-storage`
and `graphics-v3d-cache`: storage made with plain SHM again, storage
released while its mapping is still bound (in a copy of the core), and
storage made through the context of an earlier backend. Three break the tie
between the storage and the job forms: session jobs offered on plain SHM
storage, list jobs only on device storage, and forms that
`GraphicsV3dBackendHardware` does not report. The other ten break session
jobs: no device use at all, a mapping unbound while a session job may use
it, and seven faults of the board test program's session tests (the list
form sent, feature bit 9 not checked, the busy check skipped, the second
list written before the first jobs, the result of each first job not
checked, the first list built with one supertile run, the run count of the
first list set to 1, and a line logged inside the quiet window). Seven break
feature bit 3 (client views without access calls): the bit stated by the
plain SHM table, the bit not stated by the hardware library's storage, the
bit not reported by the core, Mesa's layer waiting with the bit, Mesa's
layer not waiting without it, and the board test program making no access
calls without the bit or making them with it. The script's docstring names
the tests that must fail for each. It builds each fault in a copy of the
sources, through `V3D_HARDWARE_DIR`, `GRAPHICS_COMMON_DIR`,
`GRAPHICS_SHM_DIR`, `V3D_VALI_DIR` and `V3D_TEST_DIR`, in a new build
directory, and passes when the tests pass without a fault and fail with each
one:

```sh
systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \
    python3 testing/graphics/device_storage_mutations.py --work build/<new directory>
```

No host test can see a missing barrier. Mesa's device layer and the board
test program make a store barrier before each job and a read barrier after a
job's end (`dma_wmb` and `dma_rmb` of `os/barrier.h`). On the host both are
only compiler barriers, and the host has one coherent memory, so removing
them changes no result. Check them in the AArch64 objects instead, with
`llvm-objdump -d` from the Vali compiler: `dmb oshst` in
`v3d_vali_barrier_before_job` (called from `v3d_vali_service_submit_cl`) and
in `V3dCallSubmit`, and `dmb oshld` in `v3d_vali_service_wait_jobs`,
`v3d_vali_service_wait_completion` and `V3dCallWait`.

## The V3D module

The `graphics-v3d-module-*` tests build `platform.c`, `interrupt.c`,
`service.c` and `session_handle.c` of `modules/graphics/v3d/module` and
`service.c` of `modules/graphics/session-handle` unchanged, on the register model,
the host DMA model and the real hardware library, core and extension. `main.c`
needs the module runtime and is left out. `V3D_MODULE_DIR` and
`V3D_HARDWARE_DIR` may name copies of the module's and the library's sources,
and `SESSION_HANDLE_DIR` one of the handle service, so a mutation check can change a copy and leave the tree alone.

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
  (`V3dModuleExchange`). It runs the cleanup job of the session handles while
  its queue has a wakeup (`V3dModuleRunCleanup`) and does the first steps of
  OnUnload (`V3dModuleStopHandles`). The service hears nothing of a client that
  disconnects, as on Vali.

The register model knows a block by its ID, so the module's own copies of the
blocks reach it. `NoGpu` makes every hub read give zero, as QEMU's `raspi4b`
machine does.

## The V3D board test program

The `graphics-v3d-clear*`, `graphics-v3d-triangle*`, `graphics-v3d-reset`,
`graphics-v3d-cache`, `graphics-v3d-session` and `graphics-v3d-test-verdict`
tests build the tests of `testing/target/v3dtest` unchanged: the shared
`test_run.c`, `test_calls.c` and `test_views.c`, the clear test's `clear.c`
and `render_list.c`, the reset test's `reset.c`, the cache tests'
`view_cache.c` and `stale.c`, the session job tests' `session.c`, and the
triangle test's `triangle.c`, tables, loader, layout and image check.
The cache tests' memory calls (`MemoryAllocate`, `MemoryFree`,
`MemoryQueryAttributes`) come from `memory_host.c`, which answers a query
for a page of an SHM mapping with the policy of its storage. `V3D_TEST_DIR` may name a copy of them for a mutation check.
The program's main file finds the driver through deviced and needs the Vali
runtime, so it is left out. `v3d_program_fixture.c` gives the program a
transport over the host link that runs worker steps of the module until a
reply comes, runs the program as its own security group, so its client views
are its own, and records what the program and the driver did through
wrappers of the generated functions, `DMABeginUse` and `DMAEndUse`. When the
answer to a `submit_cl` arrives, the fixture also notes how many worker steps
the call ran and how often each executor of the model has started
(`Answers`). It can hide feature bit 9 in the `describe_gpu` answer
(`Features`), lower the buffer limit that `get_resource_limits` answers
(`MaxBuffersAnswer`), and run worker steps before each `export_buffer_view`
request (`StepsBeforeExport`), as a slow program would. It counts the lines
the program logs (those that start with `v3d-`, through a wrapper of
`OSSysLogWrite`) and the lines inside the quiet window of the
write-while-busy test: from the run's first `submit_cl` request until the
program has read the answer to the first `wait_completion` whose deadline
had passed when it was sent (`Window`, `LinesInWindow`). A view record keeps
the render executor's starts and state when the program asked for it. After
each run it checks that no line logged during the run is longer than the 255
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

## Imported buffers and the gpu-present mode

`import_mutations.py` checks that the tests see 205 faults. Eighteen are faults of `import_buffer` in the core (`buffer.c`, `client_view.c`,
`collection.c`, `service.c`) and in the SHM storage library (`storage.c`):
the length or the resource type not checked, imported bytes not charged, a
retry that attaches again or ignores the secret, the ID of a created buffer
or a zero token accepted as an import retry, a create retry that returns an
import, the secret not kept, the kept token left after the storage was
destroyed, a client view of an import, feature bit 5 not reported, an import
in a stopping service or a closing session, no page check, no access check
before the attach, an attachment left after a failed map, a read-only map,
and a map from the token's offset. Ten are faults of
the gpu-present and gpu-render-wait modes of the display board test and of
the V3D board test code they use: no check of feature bit 5, no wait, a wait
for the request before the newest, the stride left out of the lists, jobs
that do not name the image, the pixels outside the square not compared, the
imported buffer not held for the release, a row shorter than the tile
accepted, jobs of gpu-render-wait sent with a wait of the program, and no
check that the jobs had ended when the image was shown. Fifteen are faults
of the import in Mesa's V3D device layer. `graphics-v3d-vali-import` sees
thirteen: feature bit 5 not checked, a single-use token sent, a token with
invalid fields sent, no NULL check of the handle and size, the creation ID taken
from the mapping sequence, an import size other than the token length
taken, no GPU mapping, a failed import not given back, a client view asked
for an imported buffer, `GET_BO_OFFSET` answering the handle, the render
point of the device instead of the buffer, no render point after a
submission that failed in the transport, and the device generation as the
device ID. `graphics-v3d-vali-handles` sees two: `GET_BO_OFFSET` and the
render point answering the wrong errno for an unknown handle. Eleven are faults
of the import in Mesa's V3D driver, which `graphics-v3d-vali-resource` sees:
the layout, a short row, a row of a partial pixel or the length not checked,
a row without unused bytes refused,
the length computed in 32 bits or without the offset, the buffer kept after a
refusal or after a failed read of its GPU address, a render point of 32 bits,
and a wrong device ID. Two are faults of the driver search, eleven of the
session-end mode of the display board test, nine of how it applies a state
(`graphics-displaytest-apply`), fourteen of its modes mode
(`graphics-displaytest-modes`), sixteen of its hotplug mode
(`graphics-displaytest-hotplug`) and thirty-two of its console-back mode
(`graphics-displaytest-console-back`). Forty-four are faults of the
session handles: eighteen in the graphics core and its protocol
(`graphics-session-handle`), six in the V3D module
(`graphics-v3d-module-session`), eight in Mesa's device layer
(`graphics-v3d-vali-session-handle`), three in the V3D board test code
(`graphics-v3d-clear`) and nine in the graphics-end mode of the display board
test (`graphics-displaytest-graphics-end`). Twenty-three are faults of the time
limit of a reply in Mesa's device layer (`graphics-v3d-vali-time-limit`): no
limit, a limit that does not count from the caller's deadline or cuts a very
long wait short, a limit rounded down to none, a wait without a deadline sent
as one call (also for a fence), slices without a limit, of another length, with
the deadline of the first one, that are logged, that the caller sees or that go
on after an error of the service, a wait with a deadline that goes on after it,
a passed transport state that is read, a call that is repeated, not dropped or
not logged after its timeout, a device that goes on after one, and buffers that
count as idle after a submission without an answer.
The faults of the shared handle
service are in `bcm-display/bcm_display_test.py`. The script's docstring lists
every fault. `--only <fault>` runs one of them.
It builds each fault in a copy of the sources through
`GRAPHICS_COMMON_DIR`, `GRAPHICS_SHM_DIR`, `DISPLAY_TEST_DIR`,
`V3D_TEST_DIR`, `V3D_MODULE_DIR`, `V3D_VALI_DIR`, `V3D_DRIVER_DIR` and
`VALI_DIR`, in a new build directory:

```sh
systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \
    python3 testing/graphics/import_mutations.py --work build/<new directory>
```

`graphics-displaytest-gpu` uses the program fixture of the V3D board test.
The fixture can clear feature bit 5 in the `get_device` answer
(`ImportBit`). The host SHM model can fail the next map of a token
attachment once (`FailMap`).

## Progress records and one import per token

`progress_mutations.py` checks that the tests see forty faults. Twenty-nine
are faults of stage 2 of the render wait design in the core (`wait.c`, `admission.c`,
`progress.c`, `progress_record.c`, `session.c`, `collection.c`, `service.c`,
`private.h`, `buffer.c`). Seven are faults of the record's values:
`EndedThrough` as the highest ended request ID or as the lowest pending one,
a job in Finishing counted as ended, `AcceptedThrough` stored only after the
submit was answered, no store in progress passes, and `Changes` not counted
or counted without a change. Nine are faults of the record's life: a record
for every session at open, the storage of a record kept when its CPU access
could not be opened, an import that goes on without its record, a record
ended while jobs pend, no `Stopped` at stop, `Closed` written over
`Stopped`, a retried destroy counted again, and reader tokens kept at the
reader's close or at the end of the record. Nine
are faults of `open_progress`: the secret not compared, the reader's
generation in the reply instead of the importer's, the token bound to
the importer, a writable token, one token for every reader, a new export for
a repeat, a token in a stopping service or for a closing reader, and bit 4
without client views. Four are faults of the import rule: no refusal, a
refusal only for the same secret, a refusal before the repeat is answered,
and a released import that a job uses not counted. That `Changes` grows only
after the values were stored cannot be seen by a test in one thread, so no
fault covers it. Eleven are faults of the wake of stage 5: no wake after a
change that ends a job, a wake after a change of `AcceptedThrough` alone, no
wake at `Stopped` or at `Closed`, a wake at the end of a record that shows
nothing new, no wake for the final values of a record that was already
`Stopped`, a wake before `Changes` is stored, a private wake, a failed
wake logged on every change or never, and a wait of the display module
(`record_futex.c`) that loads `Changes` again instead of using the value it
read. The script's docstring names the tests that must fail for each. It
builds each fault in a copy of the core through `GRAPHICS_COMMON_DIR`, or in
a copy of the display module's sources through `BCM_DISPLAY_MODULE_DIR`, in
a new build directory:

```sh
systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \
    python3 testing/graphics/progress_mutations.py --work build/<new directory>
```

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
`GRAPHICS_SHM_DIR` may name a copy of `modules/graphics/shm`, so a mutation
check can change the copy and leave the tree alone.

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
- The session handles have a model of their own (`handle_host.c`), after
  `kernel/handles/provider.c` and `grants.c`: resources, single-use tokens,
  the references clients import, which have IDs of their own, and the queue
  of the IDs whose last reference is gone. `handle_host_os.c` puts the libos
  calls of the handle service and of its clients on top. A wait of the
  cleanup job outside a job, with a lock held or without a wakeup stops the
  test. `GraphicsShmHostReset` also requires that every token was revoked
  exactly once and that no client reference is left. A graphics core without
  a module gets its handle calls from `GraphicsHandleHostOps`.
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
- Each storage object has a CPU cache policy, fixed at creation: cached for
  SHMCreate, chosen by the test for device storage. `ReleasesWhileMapped`
  counts releases of a creator attachment while a DMA mapping of its storage
  lives, and `GraphicsShmHostReset` requires it to be zero.

What it does not model:

- Page tables and caches. The cache policy of storage only shows in memory
  queries and in the cache work the DMA model counts. DMA is modelled by
  `dma_host.c` only for the V3D hardware tests.
- Begins that wait. Every caller in the harness asks without waiting.
- Single-use tokens of SHM storage. The tokens of session handles are
  single-use, in `handle_host.c`.
- A kernel revoke that disables the token and then fails to close the control
  handle. The model fails before anything changes, which is the case where the
  token keeps working.
- A second process. The client runs in the same process as the service, with a
  second, separate attachment and its own mapping. That is enough to check the
  service's rules. It does not test real sharing between processes on Vali.

The actual libos `fence_pool.c`, `buffer_access.c` and `fence_storage.c` are also
compiled into the harness.
`sync_host.c` supplies TLS and deliberately fails on a blocking futex wait: pools
are private, no shared waiters exist, and this executor must never wait for itself.
A futex wake answers `OS_ENOENT`, as the kernel does when no waiter is queued,
because a progress record wakes its readers after each change that ends a job.
A test can hand `OSFutex` to a function of its own (`sync_host.h`):
`graphics-progress-record` uses one that sees each wake, and one over Linux
futexes for its case with a second process.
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
