# Operating the cache purge module

Configuration reference: [directives](DIRECTIVES.md).

<a id="generation-invalidation"></a>

## Generation-key invalidation

Use generation keys when newly arriving requests must stop using stale content as soon as PURGE completes. A request already fetching from the origin may finish later, but its old cache write cannot become a HIT for new requests. Physical files are deleted separately.

A namespace groups keys that share invalidation rules. Keep its state directory with the cache across restarts. The master process opens and authenticates the state directory itself (no-follow, directory-only, owner and mode checked, device and inode recorded) and anchors every state operation to that verified descriptor; it recreates the dirty marker at startup, takes an exclusive Linux open-file-description lock on `<state-directory>/.lock`, and restores the previous snapshot only while the trusted lineage record outside the directory matches it. Workers, the cache manager and the cache loader close their inherited state descriptors in the module `init_process` hook (close-only: never unlocking, unlinking or rewriting), so a fully compromised worker holds no path into the master's persistence control plane and cannot keep the lock alive after the master exits; the master, and a single-process nginx, retain their descriptors for the whole run. Multi-namespace startup is two-phase: all fallible verification, locking and snapshot validation completes before one commit point publishes every outcome, and a precommit failure rolls all namespaces back in reverse order, removing artifacts the boot created, restoring directory modes and preserving dirty evidence, so a partial success is never exposed as active. In `daemon off` mode, including the Docker deployment, SIGTERM or SIGQUIT starts an early watchdog snapshot and marks the namespace as draining; late PURGE/REFRESH invalidations are rejected and logged so no mutation can follow the snapshot. The watchdog writes and fsyncs the state, commits the trusted lineage record and the clean restore lease, and then removes the marker while workers are still exiting; final shutdown repeats the atomic commit order before releasing the lock. The early snapshot is a bounded best-effort attempt: at most 50 tries 100ms apart (roughly five seconds), with no unbounded retry. An early success is never undone by a redundant final failure -- the marker is not recreated and the already published clean lease and lineage record stay authoritative. An early failure keeps the dirty marker and leaves the final exit snapshot able to commit normally; only when both fail does the namespace stay dirty and rotate on the next start. Every snapshot, early or final, first consults the mutation commit evidence: an invalidation runs as an explicit begin/change/publish/commit sequence under the namespace lock and the shared state records `committed_serial` plus an in-progress flag, so a worker killed between those steps leaves evidence that makes every snapshot refuse to publish clean -- an interrupted mutation can never end up behind a clean lease, and the next start rotates instead. The watchdog never releases the directory lock, never performs file I/O in a signal handler, and only the master process ever snapshots.  It blocks all signals only around thread creation and always restores the caller's previous mask before returning: if the mask still cannot be restored after one bounded retry, the process exits explicitly with a fatal log -- a single-process nginx that kept running with a blocked mask could never receive TERM or HUP again, which is unrecoverable process-control state, not a persistence problem.  Ordinary watchdog unavailability (registration, thread creation, a failed first mask block) still degrades the run non-persistent and keeps serving, exactly like every other persistence failure; `nginx -t`/`-T` never touch the watchdog lifecycle at all. Snapshot publication is exclusive and unpredictable: the bytes are written to `<namespace-token>.<16 random hex>.tmp`, created with `O_EXCL|O_NOFOLLOW` at owner-only mode below the verified directory descriptor and never pre-unlinked, then written completely, file-fsynced, closed with its result checked, renamed over the snapshot, and directory-fsynced; the lineage record and the restore lease use the same ordered create/write/fsync/close/rename/directory-fsync pattern. A failure before the rename removes only the temporary, a failure after it never deletes the committed bytes, and every window -- failed write, fsync, close, rename, directory fsync, lineage or lease publish, marker removal, final directory fsync -- keeps or restores the dirty evidence and never reports a clean committed state falsely; the next start rotates instead of restoring. A stale `<token>.*.tmp` left by a crash is swept by the next boot under the exclusive state lock, namespace-only and best-effort; a zero-progress snapshot write is a hard error that aborts the publication instead of renaming a truncated file, and a directory iteration failure during any state-dir scan is warned about loudly -- an incomplete dirty-marker scan reads as dirty and rotates, never trusting a half-read directory. If the early snapshot fails, exhausts its attempt budget, or its shared-memory lock remains busy, the marker stays in place and the final exit snapshot retries once; if that fails too, the next start rotates the epoch. With the default `daemon on`, nginx has no post-daemonization module hook to retain the watchdog, so only final master shutdown persists state and a forced kill may still start cold. Consequently `nginx -t`/`-T` are pure configuration checks, a reload keeps the existing namespace (the master keeps its state descriptors across it; new workers and helpers abandon theirs again), and a second live master cannot share the same state directory while the first is alive — it runs with its cache disabled until the first master's final close releases the lock, after which a successor owns and restores the state normally. Sharing a namespace across cache paths shares invalidation, while cleanup only targets the addressed path. See [performance tuning](#performance-tuning) before deployment.

### Mutation commits, shutdown snapshots and late purges

One generation invalidation is a durable sequence, not a single store: it begins under the namespace lock, advances the serial, applies the rule change (an exact/prefix trie insertion or the namespace-wide reset), publishes the generation that makes the rule visible to lookups, and commits. The shared state records the commit evidence (`committed_serial` plus an in-progress flag, both visible in the status view next to `serial`), and every snapshot -- the bounded early attempt and the final exit snapshot alike -- consults it before publishing: while a mutation is unfinished, no snapshot may publish clean. A worker killed between the durable steps therefore leaves evidence that keeps the dirty marker in place, and the next start rotates the epoch instead of ever revoking an invalidated entry. The steps deliberately re-acquire the namespace lock between them, so a worker killed mid-mutation releases the lock instead of wedging the namespace; the one state recovery does not attempt is a process killed while still holding the lock itself, because nginx shared-zone mutexes are not robust -- that namespace stays wedged until a restart, exactly as any wedged shared zone would.

Once a shutdown signal starts the early snapshot, the namespace freezes (`draining`): every late PURGE/REFRESH is rejected and logged instead of silently succeeding, so nothing can mutate the state after the snapshot that drops the dirty marker. The early snapshot is best-effort with a hard bound -- at most 50 attempts about 100ms apart (roughly five seconds) -- and it only runs in the master-owned `daemon off` control flow where the watchdog thread can observe `ngx_quit`/`ngx_terminate`; with the default `daemon on`, or under an arbitrary SIGKILL, only the final exit snapshot runs and a forced kill still starts cold. Four outcomes define the contract: early success followed by a redundant final failure never resurrects dirty state (the marker is not recreated and the published clean lease stays authoritative); early failure followed by final success commits normally; early and final success is the ordinary clean restart; both failed leaves fail-closed dirty evidence and the epoch rotates. None of this promises recovery from an arbitrary SIGKILL: a clean restart after one is only possible when the previously committed snapshot, the authenticated lineage record, the CLEAN lease and the absent marker still prove each other.

One wedge is out of scope by design: nginx shared-zone mutexes are not robust, so a worker killed while it holds the admission or namespace mutex leaves that mutex locked until a full restart wedges every queue and status operation with it. The steps between the durable mutation boundaries re-acquire the namespace lock precisely so a kill there never holds it; the admission mutex is a second, pre-existing instance of the same platform limitation, and it changes no guarantee here -- the dirty marker still fails the next boot closed.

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

<a id="monitoring-and-debugging"></a>

## Monitoring and debugging

Use the [status endpoint](DIRECTIVES.md#cache_purge_queue_status) to observe pending work, active tasks, admission waiters, duplicates, unlink results and cache HIT/MISS. `202 Accepted` confirms queue admission or coalescing; it does not prove deletion or immediate logical invalidation. Monitor request latency alongside queue age and storage contention.

| Level | Condition |
|---|---|
| `warn` | Excessive key length, removed task pool, clamped setting or traffic classes without a status location |
| `error` | Access denied, cache lookup or REFRESH profile failure, exhausted cleanup retries; core pool or Windows read failure |
| `crit` | File open/stat/deletion or directory operation failure; POSIX core read failure |
| `alert` | File close failure |
| `emerg` | Invalid configuration, incompatible SHM, resizing or reload metadata allocation failure |
| `debug` | Additional request and traversal context |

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
- Generation mode: the state directory must belong to the user that runs the nginx master and must not be writable by its group or by others. The master creates it with mode `0700`, nginx does not hand it to the worker user, and an owner or mode violation demotes the namespace to non-persistent with a `[warn]` (`persistence: degraded`, `degraded_reason: state-directory`) instead of stopping nginx; fix the owner and mode and restart to re-enable persistence. Move a directory that an older release left owned by the worker user back to the master user once. The snapshot carries a CRC32 that detects corruption, not forgery, so write access to the directory is write access to which cache entries stay reachable. Files in it are created with mode `0600`. Owner and mode checks only separate the master from workers that run as a different user. When the master and its workers share one UID (rootless nginx, or `user root`), they cannot tell who wrote a state file: a worker can forge the epoch, rules and CRC32 and make invalidated entries reachable again. That deployment therefore runs non-persistent automatically (`degraded_reason: same-uid`): no snapshot is restored or written and the epoch is a fresh random value each run; there is no opt-in that would make an untrusted same-UID snapshot restorable. Automatic restore is decided by the trusted-side lineage record `<state-directory>.p4-lineage` in the parent directory (master-owned `0600`), never by evidence inside the directory, which a degraded-era writer can roll back: a clean trusted shutdown commits the record after the snapshot, and a startup restores only while the record matches the snapshot -- a SHA-1 digest binds the whole snapshot, so replacing rule bodies and recomputing the snapshot CRC does not fool it while the record stays trusted -- both files are regular, master-owned, and group/other-permission free, and the parent directory is master-private. A state path is normalized (repeated separators collapse, no trailing separator, no `.` or `..` components) so the record always sits next to the directory. A trusted startup additionally validates the loaded snapshot through a private temporary model before any shared state is touched: the header magic and version, the exact namespace identity, the generation counters, every rule kind, key length and generation relationship, duplicate rules and the exact image length must all satisfy the committed format, and any violation -- even with a recomputed CRC32 -- is refused loudly, starts cold with a fresh epoch, and never partially restores. A parent that fails the check disables the cache visibly (`parent-directory`) and skips persistence commits with an explicit warning rather than silently. A runtime demote that cannot revoke durable state needs no post-failure write: every persistent run publishes a RUNNING restore lease in the module control directory `/var/lib/ngx-cache-purge` (outside the state directory; the lease name is the SHA-1 hex digest of the state path) before it accepts its first mutation, and only a fully committed snapshot turns that lease CLEAN, in the order snapshot, trusted lineage record, CLEAN lease, running-marker removal. The module never deletes the snapshot or the lineage record, and a lease left RUNNING by a demote, a crash, or a failed clean transition forbids any later boot from restoring the previous snapshot -- deleting the running marker cannot bring the pre-demote state back, and neither a renamed-away, linked, or untrusted control directory nor a missing record after prior persistent state counts as proof of safety. Restoring warm restarts after such a run goes through the documented operator reset boundary: deleting only the state files or only the lease never restores the OLD snapshot -- the refused run starts cold and, after its own clean commit, warm restarts resume on their own -- while deleting the persisted state files AND the restore-lease record, or configuring a genuinely fresh state path, resets everything immediately; a permission repair alone is not proof. The supported trust chain is a lifetime contract, not a runtime heuristic: the control path, the state path, their parents, and every relevant ancestor must remain non-attacker-writable for the entire supported lifetime. Any compromise, rename, recreation, loss, or trust violation of either path invalidates its restoration lineage and requires the documented operator reset boundary or a genuinely fresh state path; permission repair alone is not a recovery procedure, because automatic restore cannot detect the violation and will trust the repaired path again, which is why such a deployment is unsupported. The code rejects currently untrusted paths and serves degraded or disabled without restoration, and it does not and cannot claim to detect a historical rollback. Deployments that must keep warm restore safe under this attacker model need a non-rollbackable trust anchor, which is out of scope for this module. A degraded run poisons that record before serving, so a later start rotates instead of restoring a snapshot whose continuity a degraded run broke; deleting or forging the in-directory marker changes nothing. The same revocation applies to runtime demotions such as a shutdown-watchdog failure, and when the record cannot be poisoned the namespace is disabled and passes through instead of caching. The state path is stored without a trailing separator so the record always sits next to the directory, and exhausted epoch candidates (both colliding with pre-existing markers) disable the cache rather than reusing a conflicting epoch. If the record cannot be written reliably the namespace is disabled and passes through instead. Recovery after an untrusted run is an explicit operator reset — delete the state files or configure a new state path and restart; until then the run starts cold and keeps serving. A reload inherits the mode, reason and epoch without re-evaluating. On Windows, where there is no CSPRNG epoch source, a degraded namespace disables its cache and passes through rather than caching under a predictable epoch; lock contention from a second live master disables the namespace the same way, and it stays disabled until the owning master exits; the lock is an OFD lock, so it survives daemonization and releases exactly on the owning master's final descriptor close. Where no OFD lock backend exists (not Linux), the namespace runs the explicit non-persistent degraded path instead of substituting a weaker process-associated lock. Epochs are ten CSPRNG digits created with `O_EXCL` and fsynced, together with the directory, before use, and only while the directory is trusted. If the operating system CSPRNG is unavailable, the namespace cannot mint a safe epoch: its cache is disabled (`persistence: disabled`, `degraded_reason: no-entropy`), every request passes through to the origin without touching the cache, purge/REFRESH answer `cache_unavailable`, and recovery is a manual restart. There is no predictable-counter fallback.
- Generation mode: every distinct purge selector can add rules, and a selector may be up to 8096 bytes. Exhausting `cache_purge_namespace` resets the namespace, invalidates all of its entries and returns `507`. Restrict who may send PURGE and REFRESH, and alert on a growing `full` counter in the status reply.
