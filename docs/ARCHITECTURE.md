# Module components

The build still produces one NGINX module. Its implementation is separated by responsibility, with sources listed explicitly in `config`.

| File | Responsibility |
|---|---|
| `ngx_cache_purge_module.c` | Module registration, directives, configuration and lifecycle wiring |
| `ngx_cache_purge_handler.c` | HTTP dispatch, access checks, protocol/cache lookup and exact purge |
| `ngx_cache_purge_queue.c` | SHM admission and deduplication, scheduling, worker lifecycle and status metrics |
| `ngx_cache_purge_walk.c` | Bounded directory traversal, native cache-header validation, unlink and Vary cleanup |
| `ngx_cache_purge_invalidation.c` | Namespace state, generation rules, cache-key binding, invalidation, and the staged persistence boot, snapshot, lineage and lease |
| `ngx_cache_purge_persistence.c` | Master-owned persistence registry: identity across reloads, phase transitions, close-only descriptor abandonment |
| `ngx_cache_purge_refresh.c` | Bounded scans, conditional HEAD subrequests and continuation |
| `ngx_cache_purge_response.c` | HTTP result catalog, headers, escaping and response bodies |
| `ngx_cache_purge.h` | Private shared types/contracts and common path helpers |
| `ngx_cache_purge_invalidation.h` | Private invalidation interface, persistence modes and degraded reasons |
| `ngx_cache_purge_persistence.h` | Private registry entry, lifecycle phases and the OFD-lock backend guard |
| `ngx_cache_purge_upstream.h` | Protocol interfaces and version-specific core layout adapters |
| `ngx_cache_purge_posix.h`, `ngx_cache_purge_win32.h` | Platform filesystem operations |

“Generation” names the version of a logical cache key/namespace. Advancing that version makes older entries unreachable, including late writes using an old key. It describes one mechanism, not all v4 features. The invalidation component owns this mechanism.

The private headers are not a third-party ABI. Splitting files does not remove dependencies on version-specific NGINX cache and protocol structures; native layout checks and boundary builds cover those dependencies.

## Execution ownership

Workers own HTTP requests and completion callbacks. The shared queue owns accepted physical cleanup tasks independently of the submitting request. Optional core thread pools perform filesystem work; event-loop callbacks publish results and release admission credits. Incremental execution uses bounded traversal steps when no usable pool is available. REFRESH performs HTTP subrequests only in the event loop.

NGINX 1.7.11 introduced thread pools, but its `epoll` notification writes the wakeup before installing the callback. A worker can observe a null callback. The ordering is corrected in NGINX 1.7.12. On affected earlier epoll builds, this module warns and uses incremental execution for purge/REFRESH I/O. This fallback does not repair other users of the old core thread-pool API. The compatibility matrix checks both 1.7.11 fallback and 1.7.12 pooled paths.

## Native cache loader

The current design has no filesystem tag index to rebuild at cold start. Generation rules and namespace epochs do not require discovering every cache file before serving requests. Reusing the native cache loader therefore does not replace an existing bootstrap pass in this implementation.

Persistence does not change this. A warm restore keeps the epoch and the rules, and a cold start makes every existing file unreachable until it is requested again. After a warm restore the native cache loader repopulates its own shared-memory index from disk, but nginx opens a cache file by name for a key that is not in that index yet, so HITs do not wait for that pass. The module does not replace it. The test suite does not measure a restart (see the [coverage map](../t/COVERAGE.md)); the [operations guide](OPERATIONS.md#origin-load) quotes the one local measurement that was taken.

For a future persistent file-to-tag index, populating it during the native loader walk could avoid a second directory walk. That needs a defined metadata format and a core integration point: `ngx_http_file_cache_loader` is an internal callback, not a public per-file module hook. Merely wrapping the path's loader callback does not expose every visited file. Any integration must preserve the native manager/loader data and lifecycle, including the manager callback unit change at 1.11.5. The fixture for that boundary is a prototype, not a production loader backend.

Relevant core implementation: [`src/http/ngx_http_file_cache.c`](https://github.com/nginx/nginx/blob/master/src/http/ngx_http_file_cache.c), [`src/event/modules/ngx_epoll_module.c`](https://github.com/nginx/nginx/blob/master/src/event/modules/ngx_epoll_module.c), and the versioned [1.7.11](https://nginx.org/download/nginx-1.7.11.tar.gz) / [1.7.12](https://nginx.org/download/nginx-1.7.12.tar.gz) source archives.

## Namespace state persistence

This section describes how the persistence contract in [generation-key operation](OPERATIONS.md#generation-invalidation) is implemented. It applies to Linux builds with the descriptor-relative backend (`NGX_CACHE_PURGE_HAVE_AT`, probed in `config`) and Linux open-file-description locks (`NGX_CACHE_PURGE_HAVE_OFD_LOCK`, defined when `F_OFD_SETLK` is available). On other platforms a namespace keeps serving and invalidating in memory, and no snapshot is ever restored.

**Ownership.** `ngx_cache_purge_persistence.c` keeps one registry entry per namespace, allocated from the process heap so that it survives reloads and is never freed with a cycle pool. The master (daemon or foreground) and a single-process NGINX own the state directory descriptor, the lock descriptor and the dirty/poisoned evidence. The registry phases are NEW → VERIFIED → LOCKED → ACTIVE → FINALIZING → RELEASED, with FAILED and POISONED as terminal sinks; `ngx_http_cache_purge_persistence_transition()` enforces every transition. Workers, the cache manager and the cache loader run a close-only abandonment of the inherited descriptors in the module `init_process` hook: it never unlocks, unlinks, rewrites or publishes anything, so a forked process cannot keep the master's lock alive after the master exits or reach the state directory through a descriptor that the path checks no longer govern. A reload only attaches to an existing entry.

**Boot.** `ngx_http_cache_purge_generation_boot()` runs in `init_module` and returns immediately for `nginx -t`/`-T`. It is staged:

1. Preflight for every namespace: draw both epoch candidates from the OS CSPRNG before anything touches the directory; decide same-UID from the effective UIDs (a non-root master cannot switch users, a root master takes the worker user from the core configuration); require a master-private parent of the state directory; verify the state directory (no-follow directory-only open, owner and mode checked, device and inode recorded, mode tightened to `0700`); detect two namespaces that resolve to the same directory.
2. Acquire the OFD lock on `.lock` for every namespace that still plans to persist; detect aliased lock inodes.
3. Decide restore, rotation or cold start per namespace without touching shared state.
4. Perform the fallible durable precommits: sweep stale temporaries, handle the dirty marker, create a new epoch when needed and publish the RUNNING lease.
5. One commit point of pure memory work publishes every outcome.

A precommit failure rolls every namespace back in reverse order: it removes only artifacts the boot created, restores directory modes and preserves dirty evidence. Fatal for the whole boot are: missing shared state, an allocation failure of a registry entry or boot plan in the preflight, two namespaces that resolve to the same state directory and two that use the same lock inode (every case except the allocation failure logs an `[emerg]` message; all of them run the rollback above). Environment problems select the degraded or disabled outcome for that namespace.

**Anchoring and lock.** Every later operation on a file inside the state directory resolves relative to the verified directory descriptor (`openat`, `renameat`, `unlinkat`, `fstatat`); for those files the configured path is only a label. The two trusted-side files outside the directory, the lineage record and the lease, are opened by absolute path instead: only after the parent of the state directory, or the control directory, has passed its trust check, with `O_NOFOLLOW`, and authenticated by `fstat` (a regular file owned by the master, a single link, no group/other permissions, the exact record size). The lock is `F_OFD_SETLK` on `<state-directory>/.lock`, which must be a regular master-owned single-link file without group/other permissions. There is no legacy process-lock fallback: without the anchored backend or the OFD backend the namespace runs the explicit non-persistent path (`degraded_reason: state-lock`). Contention, meaning a second live master, disables the namespace cache for that run instead of risking two writers.

**Snapshot and restore.** The snapshot `<hex(name)>.state` is one buffer: serialized under the namespace lock, CRC32-checksummed, SHA-1-digested for the lineage record from the same bytes (no reopen), then published through an unpredictable exclusive temporary file (`O_EXCL|O_NOFOLLOW`, 16 CSPRNG hex digits), a complete write (a zero-progress write is a hard error), file fsync, checked close, descriptor-relative rename and directory fsync. On restore the file is read exactly once into one bounded buffer; the lease is bound to its header, the trusted record's full-snapshot SHA-1 is recomputed over the same bytes, and the bytes are parsed into a private temporary model that checks every committed-format contract (magic, version, namespace identity, reserved fields, ten-digit epoch, counters, CRC32, rule count, rule kind, key length, generation range, truncation, trailing bytes, duplicates) before any shared state is touched. A refused model is freed; a refused snapshot never partially restores.

**Trusted-side evidence.** `<state-directory>.p4-lineage`, a sibling of the directory in its parent, binds the complete snapshot with a SHA-1 digest. `/var/lib/ngx-cache-purge/<sha1(state path)>.lease` is a precommitted lease that every persistent run publishes as RUNNING before its first mutation and that only a committed snapshot turns CLEAN. A boot restores only with no dirty marker, a CLEAN lease naming exactly this snapshot and a matching lineage record. The module never deletes the snapshot or the lineage record. A degraded run poisons the record before serving; when it cannot, because the parent is not master-private, the cache is disabled instead.

**Mutation evidence.** `ngx_http_cache_purge_generation_invalidate()` runs as begin and serial, rule change, publication, evidence commit, each step under its own acquisition of the namespace lock, so a worker killed between steps releases the lock instead of wedging the namespace. The shared state carries `committed_serial`, `mutation_in_progress` and `poisoned`. A snapshot consults this gate first: the early attempt refuses without latching, because a live mutator may still finish; the final attempt, run after the workers are gone, refuses and latches `poisoned` for the rest of the run. The first early attempt sets `draining`, and every later invalidation is rejected at each step.

**Shutdown watchdog.** One `pthread_mutex_t` in `ngx_cache_purge_module.c` guards the whole watchdog lifecycle: the cycle pointer, the started/stop/done flags and the atfork restart flag. `init_module` decides under the mutex whether a run needs a watchdog (always in a foreground master; in a daemon master only when a thread from a previous incarnation is still running) and publishes the newest cycle there, so the thread can never observe a cycle write that raced with a lock-free reader. The thread takes the mutex per iteration, observes `ngx_quit`/`ngx_terminate`, runs the early persist while holding the mutex (which also excludes a concurrent fork), sleeps 100 ms and gives up after 50 attempts with a warning. The unified stop sets the stop flag under the mutex, releases it and only then joins; the atfork prepare handler stops the thread the same way and holds the mutex across `fork()`. Signals are blocked around `pthread_create` so the thread inherits the mask; if the previous mask cannot be restored even after one bounded retry, the process exits with status 2 instead of staying alive with TERM/HUP blocked.

**Scope limits.** The lineage SHA-1 binds integrity against a writer inside the state directory; it is not authentication against a same-UID writer, and no local record can detect a complete rollback performed outside the assumed boundary. OFD covers locking and descriptor lifetime only. Shared state between different module versions (refused through the shared-state and snapshot version fields) and network filesystems are outside the trusted guarantee. NGINX shared-zone mutexes are not robust: a process killed while holding one wedges that namespace until a restart, and recovery is not claimed.

## Execution model

In this section, **invalidation** means making an old cache key unusable; **cleanup** means deleting its files. **Admission** means reserving a queue slot for pending or active cleanup. **SHM** is memory shared by NGINX workers; a **worker** is a process serving requests. A namespace sweep is a directory walk that removes files made obsolete by generation rules.

A **task** is one wildcard or `purge_all` operation. A **batch** is the number of tasks a worker processes before a throttle pause. A **slice** is one bounded step of an incremental directory walk; a task may need many slices.

With generation keys, one physical sweep per cache path and namespace coalesces all accepted invalidations. REFRESH pages are separate HTTP operations, not purge queue tasks.

| Request and configuration | File traversal | HTTP completion |
|---|---|---|
| Legacy exact key, with or without Vary matching | Request worker; Vary adds a directory walk | After the operation |
| Wildcard or `purge_all`, background queue off | Request worker, synchronous walk | After the walk |
| Background task, selected pool | One pool task per worker at a time | `202` after admission |
| Background task, no usable thread pool | Worker event loop, incremental slices | `202` after enqueueing |
| Queue capacity/allocation exhausted | Request waits for admission; no request-bound walk | `202` once admitted |
| Generation PURGE, any key shape | Deferred namespace sweep; no request-bound cache open/unlink | `200 invalidated` after publication and admission |
| REFRESH endpoint | Bounded scan and up to 32 serial HEAD probes | `200` JSON with completion and continuation fields |

Rows without generation keys describe legacy behavior. A generation request waiting for capacity returns `200` after admission, not `202`.

An incremental slice stops after at most 64 directory iterations or after observing 5 ms of elapsed time. These budgets include skipped entries and directory endings. They cannot bound a single filesystem syscall.

To move background file operations into threads, build with `--with-threads` and define a core pool in the **main** context, outside `http`:

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` selects an existing named pool in `http`, `server` or `location`. Its default is `default`; NGINX creates that pool with its standard defaults when it is referenced but not declared explicitly. Custom pool names must be declared with core `thread_pool`. Pool selection is inherited; the first accepted request selects the executor for coalesced work. Each worker has its own core pools. Pool saturation retries submission after 10 ms and retains the task's admission credit; it never starts a synchronous walk because the selected pool is full. Without compiled thread support, on Windows, in single-process mode, or when an old task's named pool has been removed by reload, execution uses the incremental cursor.

REFRESH uses the selected pool for one additional scanner per worker. Native HTTP subrequests run in the event loop; their state is never accessed by the I/O thread.

The queue and index use a slab mutex for structural edits. Admission and background callbacks use trylock and retry through timers. Pending **and running** tasks stay in a core string rbtree per cache path; comparisons of complete keys resolve hash collisions. Index operations are `O(log Q)` for `Q` outstanding tasks on that path; cache-path lookup is linear in the number of registered paths. Native `ngx_queue_t` lists track pending and active work. The first duplicate of a running operation requests a replay; further requests coalesce into that replay. The replay goes to the pending tail after the current pass, so a later purge is not silently discarded. Continuous new purges may cause further passes. The queue credit is released only after final completion. Filesystem work and response formatting run outside the lock.

The rbtree only deduplicates physical cleanup tasks. Generation rules live in bounded byte tries in a separate SHM zone. A strict namespace sweep has a different index identity from a legacy key task; REFRESH decisions join that same cleanup path.

A full queue or failed task allocation leaves the HTTP request waiting for admission with a 10 ms retry timer and core disconnect handling. Requests and cleanup handlers stay in their owning worker; SHM never contains request pointers. HTTP/2 and HTTP/3 connection-wide reading is not disabled. No 429/503 is generated for queue pressure, and a short already-read PURGE is not guaranteed to produce a TCP Zero Window. Outstanding requests still cost request memory and connections; use core timeouts and admission policies for the deployment's connection budget.

Accepted tasks retain their keys, pool names and temporary-path settings across ordinary reloads. A newer duplicate updates the protection settings for a pending task or its next replay. Disabling new background admission retains accepted work. A gracefully exiting worker finishes its current pass and takes no new task. Fast exit returns an unfinished incremental task to the pending queue without completing its filesystem walk in the exit hook. Core thread-pool teardown owns the lifetime of submitted thread tasks.

PID/slot epochs identify assigned tasks. Workers check at most 64 active records per recovery pass, at one-second intervals, and requeue work whose owner exited. This recovers abandoned assignments; it is not a transactional journal. A crash during a shared-list or slab update can still corrupt state and require a restart. Deletions performed immediately before a crash may be absent from metrics. Pending work and replays need a running worker: drain before stopping when completion matters. The queue is not durable.

Internal queue layouts are not an upgrade ABI. Deploy this build with a full restart when replacing a build with a different layout, draining accepted work first if it must complete. Ordinary reloads of the same build reuse the zone.

Deletion is best effort. A `202` confirms acceptance, not completed deletion; a completed walk is not an atomic cache snapshot. Concurrent requests may create cache entries during or after the walk, and file errors are logged. Wildcard and full-cache walks unlink files without synchronously updating every native cache node. Exact and Vary operations invalidate matched nodes.

An upstream error that NGINX caches without a file (an intercepted status with `error_page`, or a cached 502/504) exists only as a state of its keys-zone node. An exact PURGE clears that state and answers `purged`; `deleted` counts only files actually unlinked, so it is `0` unless an older file was left under the node, which is removed as well. Wildcard and `purge_all` walks find entries by file, so they do not reach such nodes: the error stays cached until its `*_cache_valid` time ends or an exact PURGE clears it.

Failed background passes retry after 100 ms, 1 s and 10 s, at most three times. Delayed tasks keep their deduplication/admission slot but allow other tasks to run. A fresh PURGE resets this retry window. After exhaustion the task is retired and an error is logged; inspect `cleanup.exhausted` and retry after fixing storage. Generation invalidation remains effective even if physical cleanup fails. Missing files are expected races; malformed files are skipped, not endlessly retried.
