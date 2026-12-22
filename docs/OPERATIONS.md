# Operating the cache purge module

Configuration reference: [directives](DIRECTIVES.md).

For native cache storage, key design, freshness and stale-response policy, see the [NGINX cache configuration guide](CACHE_CONFIGURATION.md).

<a id="generation-invalidation"></a>

## Generation-key invalidation

Use generation keys when newly arriving requests must stop using stale content as soon as PURGE completes. A request already fetching from the origin may finish later, but its old cache write cannot become a HIT for new requests. Physical files are deleted separately.

A namespace groups keys that share invalidation rules. Its epoch, generation counters and rules live in shared memory. A full restart would reset every key to generation 1 and make every existing cache file unreachable, so the module can persist them to a state directory and restore them at the next start — but only when the persisted state is provably trusted. Sharing a namespace across cache paths shares invalidation, while cleanup only targets the addressed path. See [performance tuning](#performance-tuning) before deployment.

<a id="the-clean-restart-contract"></a>

### The clean-restart contract

The contract is: restore only what is trusted, otherwise start cold, never resurrect.

- **Cold start.** A start that finds no trusted snapshot begins with a fresh ten-digit epoch from the OS CSPRNG. Every existing cache file of the namespace stays unreachable until it is requested again, so the origin sees misses for the whole namespace until the cache is warm. Invalidated entries never come back: their files carry the old epoch or a generation below the restored baseline.
- **Warm restore.** The master restores `<hex(name)>.state` only when all of these hold: no `<hex(name)>.running` dirty marker; a CLEAN restore lease in `/var/lib/ngx-cache-purge` naming exactly this state path, epoch, serial and baseline; a parent directory of the state directory that is master-owned and not writable by group or others; a snapshot and a lineage record that are regular master-owned single-link files with no group/other permissions; a lineage record whose SHA-1 digest of the complete snapshot bytes and header fields matches; and a snapshot that passes the complete format validation into a private temporary model before any shared state is touched. Any failure is logged with its reason and the namespace starts cold; nothing is partially restored.
- **Untrusted state never resurrects.** A degraded run revokes automatic restore before it serves by poisoning the lineage record; a run that cannot publish a RUNNING lease before its first mutation does not cache at all. The module never deletes the snapshot or the lineage record.
- **No safe epoch, no caching.** When no safe epoch can be established — no OS randomness, a state directory it cannot use durably, a second live master holding the lock, an untrusted lineage parent or control directory, or a run that was to be degraded but could not revoke the trusted lineage record (for example `same-uid` or `watchdog` under a parent directory that is not master-private) — the namespace cache is disabled and every request passes through to the origin until nginx is restarted. There is no predictable-counter fallback.
- **Persistence never stops nginx.** Every case above is logged and shown in the [status reply](DIRECTIVES.md#cache_purge_queue_status) as `persistence: degraded` or `disabled` with a `degraded_reason`; see the [reason table](DIRECTIVES.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Shutdown: early and final snapshots

| Deployment | What happens on SIGTERM/SIGQUIT | After a forced kill |
|---|---|---|
| Foreground master (`daemon off`, for example a container running nginx in the foreground) and single-process mode | A master-owned watchdog thread observes the shutdown and takes a bounded, best-effort early snapshot while workers are still exiting; the final master exit commits again | The early CLEAN survives if it completed; otherwise the dirty marker stays and the next start is cold |
| Default `daemon on` | The module deliberately starts no watchdog in a daemon master, so no early snapshot is taken; only the final master exit commits. On a reload it attaches only while a watchdog thread from a previous incarnation is still running | The next start is cold |

The early snapshot is bounded in its retries: at most 50 attempts about 100 ms apart, so the pauses between them add up to roughly five seconds. Each attempt also includes the writes and fsyncs of one snapshot, which have no time limit. There is no unbounded retry and no file I/O in the signal handler. The first attempt marks the namespace draining: every later PURGE or REFRESH invalidation is rejected and logged, and the client gets no success response, so no mutation can follow the snapshot that drops the dirty marker.

Both snapshots use one publication order: snapshot → trusted lineage record → CLEAN lease → running-marker removal with its directory fsync. Every window before the marker removal — write, fsync, close, rename, directory fsync, lineage or lease publish — fails closed: the dirty marker stays or is restored, and a failed publication never reports a clean committed state. The marker removal is the last step and has one exception: when the marker is removed but the directory fsync that follows fails, the error is logged and the marker is not recreated. This is still safe, because the snapshot, the lineage record and the CLEAN lease were committed before the removal, and a removal that did not reach the disk only brings the marker back, which starts cold.

| Early snapshot | Final snapshot | Result for the next start |
|---|---|---|
| ok | ok | normal CLEAN restart |
| ok | fail | the early CLEAN is kept; the dirty marker is not recreated |
| fail | ok | the final snapshot covers it |
| fail | fail | no trusted CLEAN; the next start rotates the epoch |

A stale `<hex(name)>.*.tmp` left by a crash is swept by the next boot under the state lock. An arbitrary SIGKILL is not covered by any promise: a kill during a snapshot leaves at worst a temporary file and the dirty marker, and the next start is cold. Only the tested commit points and failure timings are fail-closed.

`nginx -t` and `nginx -T` never create a watchdog, register atfork handlers or write persisted state. A reload keeps the namespace state in shared memory, the master keeps its descriptors, new workers and cache helpers close their inherited descriptors again, and in a run that has a watchdog (a foreground master or single-process mode) the newest cycle is published to it. A runtime demote, for example a watchdog that cannot be restarted after a fork, revokes restore for the rest of the run: it degrades the namespace, or disables its cache when the lineage record cannot be revoked, and in both cases no early or final snapshot is taken for it any more.

One narrow exception to "persistence never stops nginx": the master blocks all signals only around the creation of the watchdog thread and always restores the previous mask. If the mask still cannot be restored after one bounded retry, the process logs `[emerg]` and exits with status 2, because a single-process nginx that kept running with TERM/HUP blocked could never be stopped or reloaded again. This is unrecoverable process-control state, not a persistence failure policy; ordinary watchdog unavailability still degrades and keeps serving.

<a id="mutation-commits-and-snapshots"></a>

### Mutation commits and snapshots

One generation invalidation is a durable sequence, not a single store: it begins under the namespace lock, advances the serial, applies the rule change (an exact or prefix rule or the namespace-wide reset), publishes the generation that makes the rule visible to lookups, and commits. The shared state records the commit evidence — `committed_serial`, `mutation_in_progress`, `poisoned`, visible in the [status reply](DIRECTIVES.md#cache_purge_queue_status) — and every snapshot consults it before publishing: while a mutation is unfinished, no snapshot may publish clean. The early attempt only refuses; the final attempt refuses and latches `poisoned`, because the workers are gone and unfinished evidence means a dead mutator. A worker killed between the durable steps therefore leaves evidence that keeps the dirty marker in place, and the next start rotates the epoch instead of ever revoking an invalidated entry.

The steps re-acquire the namespace lock between them, so a worker killed mid-mutation releases the lock instead of wedging the namespace. One wedge is out of scope by design: nginx shared-zone mutexes are not robust, so a process killed while it holds the admission or namespace mutex leaves that mutex locked until a full restart. That state is not recovered and is not claimed to be; the dirty marker still fails the next boot closed.

<a id="trust-model"></a>

### Trust model

- **Actual privileges, not labels.** Trust is decided from the effective UID of the master and the worker user of the core configuration. A non-root master cannot switch users, so its workers always share its UID; a root master with `user root` shares it too. A same-UID master and workers have no separate trust domain, and there is no opt-in: such a run never restores or publishes a snapshot. It runs non-persistent (a fresh in-memory epoch, invalidation kept in memory, no restorable state written) only while the lineage record can be revoked, i.e. while the parent of the state directory is owned by the master and not writable by group or others. Otherwise the cache is disabled and requests pass through, with the reason still shown as `same-uid` and `persistence: "disabled"`. A fully compromised ordinary worker gets no channel to a root master: it holds no descriptor into the state directory after `init_process`, cannot unlock what it no longer holds and cannot keep the lock alive after the master exits.
- **Protected paths.** The state directory, its parent (which holds the lineage record), the control directory `/var/lib/ngx-cache-purge` and its parent, and every relevant ancestor must remain non-attacker-writable for the entire lifetime of the cache. The code rejects currently untrusted paths; it does not and cannot detect a complete rollback performed outside the assumed boundary. After any such violation the operator must reset the state or use a new path (see [migration](MIGRATION.md#resetting-and-recovering-namespace-state)); permission repair alone is not a recovery procedure, and a non-rollbackable trust anchor is out of scope.
- **Lineage integrity, not authentication.** The lineage record binds the complete snapshot with a single-buffer SHA-1 chain. It detects a replaced or rolled-back body written from inside the state directory; it is not authentication against a malicious same-UID writer, who never gets a restorable namespace in the first place.
- **What the boundary does not protect: the rules themselves.** The rules, the epoch and the generation counters live in shared memory that every worker can write. A clean shutdown persists them as they are, and the master cannot tell a legitimate PURGE from a change made by a compromised worker. Reset the state after any worker compromise (see [migration](MIGRATION.md#resetting-and-recovering-namespace-state)); otherwise the next restart restores the changed rules as trusted.
- **Linux OFD locks.** The master takes an exclusive open-file-description lock on `<state-directory>/.lock` and keeps the state directory and lock descriptors for the whole run; workers, the cache manager and the cache loader only close inherited descriptors. OFD covers locking and open-file-descriptor lifetime only and gives no wider platform guarantee. There is no legacy process-lock fallback and no separate lock process: without the anchored descriptor backend or the OFD backend the namespace runs non-persistent. A second live master (binary upgrade, second container) disables the namespace cache for the whole life of that master instead of risking two writers. Nothing re-enables it at runtime, not even after the first master has exited and released the lock; only a master that starts after the previous one has exited restores normally (see [migration](MIGRATION.md#binary-upgrade)).
- **Retained descriptors.** A worker that somehow kept a copy of the inherited lock descriptor before `init_process` runs could keep the lock alive after the master exits. The lock then stays held until that process is gone; a master that starts meanwhile finds it held and runs with its cache disabled (`lock-contention`) for its whole life, so a complete restart is still needed. That window runs before any request is processed, and a container's cgroup reclaims leftover processes; a deployment on a host accepts this as a residual risk.
- **Platform scope.** Persistence is implemented for Linux with the descriptor-relative backend and OFD locks. On other POSIX platforms a namespace runs non-persistent. On Windows the trust preflight, the lock step, the lineage and lease checks and the restore are compiled out, and Windows is outside the supported persistence contract. As built, a Windows namespace therefore comes up as active and its status entry shows no `persistence` field, yet nothing is ever restored, while a snapshot is still written at shutdown. This describes the build, not a supported behaviour.
- **Exclusions.** Shared state between different module versions and network filesystems are outside the trusted guarantee; a reload that meets a different shared-state layout or a snapshot of another format version is refused rather than interpreted.

<a id="origin-load"></a>

### Origin load

- A cold start, for whatever reason (first start, unclean shutdown, failed or untrusted snapshot, degraded run), changes the epoch: every existing cache file of the namespace becomes unreachable and every request is a MISS at the origin until the cache is warm again. Schedule restarts accordingly and expect origin traffic proportional to the namespace size.
- A disabled namespace passes every request through to the origin until nginx is restarted; the module never flips back at runtime, so a flapping environment cannot oscillate the cache on and off.
- A warm restore keeps the epoch and the rules, and HITs resume as soon as nginx accepts requests. The native cache loader still rebuilds its own shared-memory index from disk, but nginx opens a cache file by name for a key that is not in that index yet, so a warm restore does not wait for the loader. The loader only delays cache management, such as the `inactive` cleanup, until it has finished. In one local measurement (100,000 objects, 200 requests per second, a single container, loopback network) every request after a graceful restart was a HIT for 120 seconds and the origin received no request, while the loader needed about 111 seconds; the same run with a rotated epoch sent 21,349 requests to the origin. The test suite does not repeat this measurement.
- A persist failure during shutdown lets the early snapshot retry before the final snapshot runs: at most 50 attempts, whose pauses add up to about five seconds, plus the writes and fsyncs of each attempt, which have no time limit. Five seconds is not a limit on the total delay. Give the stop timeout room for the retries and for the final snapshot; a kill that arrives before any snapshot completes leaves the next start cold.

<a id="reading-cache-files"></a>

### Reading cache files in generation mode

A tool that reads cache files itself (a cache browser, a preloader, a usage report) cannot tell stale files from live ones by looking at the directory: after an invalidation both exist until cleanup removes the old ones, and a key that was invalidated but not yet requested again has only a stale file. The `KEY:` line of a generation file is `p4:<namespace>:<epoch>:<generation>:<logical key>`, and the [status endpoint](DIRECTIVES.md#cache_purge_queue_status) reports the namespace state needed to judge it. A file is stale when its epoch differs from the live epoch or its generation is below the live generation of its logical key; this is the test the cleanup applies. The live generation of a key is `baseline`, unless an exact or prefix invalidation raised it, and the status reply does not list those rules.

| Status of the file's namespace | Verdict |
|---|---|
| Namespace missing from the list | `unknown` |
| File epoch differs from `epoch` | `stale` |
| Epoch matches; file generation is below `baseline` | `stale` |
| Epoch matches; generation is at least `baseline`; `rules` is `false` | `live` |
| Epoch matches; generation is at least `baseline`; `rules` is `true` | `unknown` |

Here, **live** means not stale by namespace generation; it does not establish freshness, TTL validity or an NGINX cache HIT. `namespaces_complete=false` leaves returned entries usable and makes omitted namespaces unknown.

An unknown file can still be settled from the files alone in one case: if another file has the same namespace, epoch and logical key and a higher generation, the lower one is stale, because the live generation of a key never decreases within an epoch. Treat everything else as unknown; do not guess live or stale.

Read status before and after the scan, matching entries by namespace name. Use status-based verdicts for a namespace only if it appears in both replies and `epoch`, `baseline` and `serial` are unchanged. Missing or changed state invalidates that namespace's verdicts. Compare epochs only for equality. These observations do not prevent later invalidations.

Do not use an idle cleanup queue as a replacement for these verdicts. A request that began before an invalidation can still write an old-generation file after the cleanup of that invalidation has finished, and that file stays until a later cleanup or native cache eviction. Cleanup also addresses only the cache path of the purge location, while a namespace can be shared by several cache paths.

<a id="performance-tuning"></a>

## Performance tuning

The three controls address different limits: `queue_size` bounds outstanding work, `batch_size` groups tasks per worker, and `throttle_ms` spaces those groups. Measure request latency, disk contention and queue age before and after changing them. More queue capacity does not increase drain throughput.

These presets are starting configurations, not hardware performance claims. Column names omit the common `cache_purge_` prefix.

| Workload / storage budget | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Constrained host or storage | 512 | 5 | 25ms |
| General starting point | 2048 | 20 | 10ms |
| Fast storage with measured spare capacity | 8192 | 50 | 5ms |
| Short bursts with conservative background drain | 8192 | 5 | 50ms |

For example, the general preset is:

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

A larger queue can absorb a burst, but sustained arrivals above completion capacity will still fill it. Approximate burst headroom as `max(0, arrival_rate - completion_rate) * burst_seconds` additional pending tasks, using rates measured in tasks/s after duplicate coalescing. Leave headroom for uneven task duration and existing backlog. Admission waiting adds open requests and connections; account for their memory and FD budget when storage is saturated.

### Memory sizing

Queue capacity counts pending and assigned tasks together. The queue zone also needs per-path metadata and per-worker metrics, so its size depends on the build, cache paths and native structure sizes. Allocation can fail before the task limit. Namespace memory is configured separately.

Measure the target build and leave room for waiting requests, traversal buffers, thread stacks and REFRESH pages in process memory. The queue sizing calculation is documented beside its implementation in [`ngx_cache_purge_init_main_conf()`](../ngx_cache_purge_module.c).

### Throughput and latency

For a continuously busy worker, a useful approximation is:

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Ignoring `D` gives the scheduling-only ceiling `1000 * B / T`: at defaults, 1000 tasks/s per worker. It is not a file-deletion rate or a measured result. If ten tasks take 200 ms in total, the same 10 ms pause gives about 47.6 tasks/s. Workers share storage, so multiplying by worker count is not a throughput guarantee. An idle worker may take up to `10 * T` before checking for new work, plus event-loop delay.

Decrease batch size or increase the pause to reduce work between rest periods. For lower worker latency during disk operations, use the optional pool. Neither setting bounds one syscall or splits a threaded task into batches.

<a id="cache-rollout-checks"></a>

## Cache rollout checks

Add this diagnostic header only to cache-enabled locations where operators
need it. It reports NGINX's upstream cache decision; it is not an authorization
signal or proof that PURGE completed:

```nginx
# Inside the cache-enabled location; remove or restrict it if clients should not see it.
add_header X-Cache-Status $upstream_cache_status always;
```

Before enabling shared caching for live traffic, verify the observed behavior:

1. Request the same public object twice and confirm the expected MISS then HIT.
   Repeat with another host, query string and representation header to confirm
   that distinct representations do not collide.
2. Send authenticated and session-bearing requests. Confirm they bypass cache
   reads and their responses are not stored for later anonymous requests.
3. Exercise PURGE from an allowed and a denied client. Confirm that the
   intended key is removed and unrelated keys remain available. For queued
   wildcard or full-cache operations, distinguish 202 accepted from completion;
   use the status endpoint for aggregate progress.
4. Send a non-PURGE method to a dedicated zone/key purge location. Confirm
   405 Method Not Allowed and Allow: PURGE.
5. Test origin timeout and error behavior with stale serving enabled. Confirm
   that the selected stale policy matches the application's consistency needs.
6. Monitor $upstream_cache_status, origin request rate and latency, cache
   filesystem usage, and the protected queue status endpoint.

<a id="monitoring-and-debugging"></a>

## Monitoring and debugging

Use the [status endpoint](DIRECTIVES.md#cache_purge_queue_status) to observe pending work, active tasks, admission waiters, duplicates, unlink results and cache HIT/MISS. `202 Accepted` confirms queue admission or coalescing; it does not prove deletion or immediate logical invalidation. Monitor request latency alongside queue age and storage contention.

| Level | Condition |
|---|---|
| `warn` | Excessive key length, removed task pool, clamped setting or traffic classes without a status location |
| `error` | Access denied, cache lookup or REFRESH profile failure, exhausted cleanup retries; core pool or Windows read failure |
| `crit` | File open/stat/deletion or directory operation failure; POSIX core read failure |
| `alert` | File close failure; same-UID master and workers (`same-uid`); an epoch marker that cannot be made durable; no safe epoch (cache disabled); a snapshot that does not fit the shared zone; watchdog unavailable |
| `emerg` | Invalid configuration, incompatible SHM, resizing or reload metadata allocation failure; an unrestorable signal mask, followed by `exit(2)`. Namespace persistence: a dirty marker that cannot be created, synced or replaced, or an epoch marker that cannot be created; a rollback step that fails while an aborted boot is undone; two namespaces that resolve to the same state directory or use the same lock inode; a reload that finds no usable shared state or a changed namespace identity |
| `debug` | Additional request and traversal context |

Namespace persistence diagnostics (all with the `ngx_cache_purge: ` prefix; namespace-level messages also name the namespace):

| Message theme | Level | Meaning |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Non-persistent run while the lineage record can be revoked, `same-uid`; otherwise the `no safe cache epoch` alert follows and the cache is disabled with the same reason |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Non-persistent run, `state-directory`; fix owner and mode and restart |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Non-persistent run, `state-lock` |
| `is locked by another live nginx master` | `warn` | Cache disabled, `lock-contention`; a second master is not supported |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Cache disabled, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Cache disabled, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | The dirty marker could not be created or made durable; the namespace cache is disabled (`state-directory`) and the `no safe cache epoch` alert follows |
| `cannot create a new epoch` | `emerg` | An epoch marker could not be created (I/O error); the run is degraded (`state-directory`) or, when the lineage record cannot be revoked, disabled |
| `no safe cache epoch can be established` | `alert` | Cache disabled: `no-entropy` when the OS CSPRNG is unavailable, otherwise the persistent state is unusable (a marker that could not be made durable, an untrusted parent or control directory, or a degraded result whose lineage record could not be revoked); restart after fixing the cause |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Two namespaces alias one directory or lock inode; the whole boot aborts with a rollback |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | A reload found no usable shared state or a changed namespace identity; a full restart is required |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | A rollback step failed while an aborted boot was undone; inspect the state directory before restarting |
| `refusing to restore the persisted state` | `warn` | Cold start with a new epoch; the message names the lease, lineage or format contract that failed and the operator reset |
| `was not shut down cleanly; rotating its epoch` | `warn` | Dirty marker found; cold start |
| `running non-persistent for this run` | `warn` | Degraded mode with the reason; invalidation keeps working in memory, but no early or final snapshot is taken for the namespace and the next start is cold |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | A late PURGE/REFRESH during shutdown was rejected |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | The dirty marker is kept; the next start rotates |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | The final snapshot retries once |
| `cannot restore the master signal mask ... exits now` | `emerg` | The process exits with status 2; fix the environment that made `pthread_sigmask` fail |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH answered `500 cache_unavailable` |

Module diagnostics use native NGINX logging functions and start with `ngx_cache_purge: `. NGINX supplies severity, timestamp, process/thread IDs, errno text and request or configuration context for the configured output. Filesystem messages identify the actual failed operation and quote its path; namespace and REFRESH failures identify the affected object and rejection reason. Use a standard NGINX error-log parser and filter the message prefix.

Debug messages use `NGX_LOG_DEBUG_HTTP` and require both a `--with-debug` build and `error_log /var/log/nginx/error.log debug;`.

Queue pressure is represented by admission-wait metrics instead of one warning per retry. An already vanished file is an expected race and does not produce a module diagnostic. Messages from NGINX core helpers, including the configuration parser, allocator, I/O and thread pools, retain the core format; inspect the full log when diagnosing failures.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

See [logging checks](../t/TESTING.md#logging-contracts) for tested diagnostics.

<a id="troubleshooting"></a>

## Troubleshooting

| Symptom | Check or adjustment |
|---|---|
| Worker latency during large walks | Enable the background queue; use the optional pool for disk I/O. Exact/Vary and background-off operations remain synchronous. |
| Admission waiters grow | Check arrival rate, queue age, pool capacity and disk load. Extra task capacity absorbs bursts; resizing requires restart. |
| High iowait | Reduce `cache_purge_batch_size`, increase `cache_purge_throttle_ms`, and limit incoming purges. |
| Queue drains slowly | Measure task duration and storage contention before increasing batch size or reducing the pause. |
| Clients expect the former `412`/`404` miss status | Remove `cache_purge_legacy_status`; handle `200` with `Cache-Purge-Code: no_match`. |
| Vary variants remain | Enable `cache_purge_vary_aware`; check the primary purge result and the 511-byte variant-key limit. |
| Reload refused: `cache_purge_traffic_class needs more distinct class names` | The zone keeps three class slots until a full restart, and a name keeps its slot even when dropped. A fourth distinct name is refused at reload, and `nginx -t` cannot detect it. Reuse existing names or restart NGINX. |
| Accepted work appears incomplete | Check active tasks, recovery and file errors. `202` is not a completion receipt; suspected SHM corruption requires a restart. |
| Status shows `persistence: "degraded"`, `degraded_reason: "same-uid"` | The master and its workers share one UID. Run the workers as a different user (`user ...;` under a root master) and restart; a reload does not re-evaluate. Until then invalidation works in memory and every restart is cold. This degraded mode exists only while the parent of the state directory is master-private; with the same reason and `persistence: "disabled"`, the lineage record could not be revoked and the cache is off instead. |
| `degraded_reason: "state-directory"` | Check that the state directory exists, is a directory, is owned by the master user and is not writable by group or others (`chown`, `chmod 0700`), then restart. |
| `degraded_reason: "state-lock"` | The platform has no OFD lock backend, or `.lock` is not a master-owned regular single-link file with mode `0600`. Persistence needs Linux. |
| `degraded_reason: "watchdog"` | The shutdown watchdog could not be created or restarted, so the namespace was demoted for this run. Neither an early nor the final snapshot is taken for it any more: the lineage record is poisoned, the next start is cold, and invalidation keeps working in memory. Check the preceding `alert` for `pthread_create`, `pthread_atfork` or signal-mask errors. |
| `persistence: "disabled"`, every request is a MISS at the origin | Read `degraded_reason`: `no-entropy` (OS randomness), `lock-contention` (a second live master), `parent-directory` (fix the parent of the state directory), `control-directory` (fix `/var/lib/ngx-cache-purge` and its parent), `state-directory` (a marker could not be made durable), or `same-uid` and `watchdog`: the run was to be degraded, but the lineage record could not be revoked because the parent of the state directory is not master-private or the record could not be written, so the cache was disabled instead. Fix the cause and that parent, then restart; nothing re-enables caching at runtime. |
| Everything is a MISS after a restart | Expected after a cold start: an unclean shutdown, a failed or untrusted snapshot, or a previous degraded run rotates the epoch. Check the log for `was not shut down cleanly` or `refusing to restore`, and the status reply for a degraded mode. |
| `committed_serial` lags `serial` or `mutation_in_progress: true` in the status reply | In an active namespace (no `persistence` field) a mutation is in flight; the three fields disappear once it commits. If they persist, a worker died between the mutation steps: every snapshot refuses to publish clean and the next start rotates the epoch. A `degraded` or `disabled` entry always carries the three fields, even at these healthy values: their mere presence means nothing there, only `committed_serial` below `serial` or `mutation_in_progress: true` does. |
| The final shutdown logs `refusing to publish a clean snapshot because a generation mutation is unfinished` | The dirty marker is kept and the next start rotates the epoch; no action is needed beyond the origin load of a cold start. `poisoned` is latched only by that final snapshot, while the workers are already gone, so a status reply normally cannot show `poisoned: true`; do not look for it there. |
| PURGE or REFRESH gets no response during a shutdown | Expected: once the early snapshot has started, invalidations are rejected and logged. Retry after the restart. |
| PURGE or REFRESH returns `500 cache_unavailable` | The namespace cache is disabled; see the `persistence: "disabled"` row. |

<a id="temporary-directories"></a>

## Temporary directories

Walks skip configured temporary directories nested below the cache root, using complete path-component comparisons. Names such as `proxy_temp` are not reserved when they are not configured temporary paths. Only regular files with exactly 32 hexadecimal filename characters are deletion candidates; numeric and suffixed cache-write temporary files are skipped, including writes with `use_temp_path=off`.

Every walk also validates the native header version, offsets, complete `KEY: ` marker, CRC32 and key/variant filename hash with a fixed 8192-byte key limit. Malformed, truncated, foreign-version or mismatched files are skipped even by purge-all. ETag/Vary lengths equal to the core maximum are accepted. Header validation detects format errors; it does not authenticate a malicious file.

The configured cache root may be a symlink or Windows junction. Descendant symlinks/reparse points are skipped. On POSIX with the complete descriptor-relative feature probe, child directories and files use core `ngx_openat_file`/`ngx_file_at_info` with no-follow flags and deletion is relative to the held parent directory. This prevents redirection through a replaced descendant symlink; it is not a sandbox against moving an already-open directory. Windows and older Unix use core full-path operations with link checks and retain a path-replacement race. Legacy exact-key core lookup/deletion also uses full paths. Keep cache roots private and do not allow untrusted writers.

Use consistent canonical spelling for configured paths. Comparisons do not resolve symlink, mount or Unicode aliases. Queued tasks retain their protection set; a newer duplicate updates pending work or the next replay. A running pass keeps its existing set. This is not a union of all live worker generations. Do not repurpose paths while affected tasks are pending or active.

<a id="security"></a>

## Security

- Restrict purge endpoints with `allow` / `deny` directives or an upstream authentication layer. Never expose them publicly.
- Set `cache_purge_queue_size` to a value appropriate for your traffic to limit shared memory consumption under request floods.
- Consider pairing purge locations with `limit_req` to rate-limit purge requests independently of normal traffic.
- Generation mode: the state directory must belong to the user that runs the nginx master and must not be writable by its group or by others, and persistence requires different master and worker users on Linux. A violation, a same-UID deployment, a second live master or a missing OS CSPRNG degrades or disables the namespace with a visible status and log instead of stopping nginx; see the [trust model](#trust-model) and the [reason table](DIRECTIVES.md#namespace-degraded-and-disabled-modes). Keep the control path, the state path and every ancestor non-attacker-writable for the lifetime of the cache, and [reset the state](MIGRATION.md#resetting-and-recovering-namespace-state) after any violation: the module rejects currently untrusted paths but cannot detect a historical rollback.
- Generation mode: every distinct purge selector can add rules, and a selector may be up to 8096 bytes. Exhausting `cache_purge_namespace` resets the namespace, invalidates all of its entries and returns `507`. Restrict who may send PURGE and REFRESH, and alert on a growing `full` counter in the status reply.
