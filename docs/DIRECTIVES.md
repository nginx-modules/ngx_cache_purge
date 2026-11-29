[ngx_cache_purge](../README.md)

# Directives

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Inline form** (`from …`) — intercepts the named HTTP method on a proxy location and purges the matching cache entry. `on` is a shorthand for method `PURGE`; `off` disables purging. Optionally restrict to a list of CIDR ranges or use `from all` to allow from any address. Adding `purge_all` before `from` empties the entire cache zone regardless of the request URI.

**Separate-location form** (zone and key arguments) — allowed only inside a purge location (typically a regex location capturing the cache key). Looks up the cache zone by name and purges the compiled key expression. This form is incompatible with `proxy_cache` and `proxy_pass` in the same location.

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivalent to `proxy_cache_purge` but for FastCGI cache zones configured with `fastcgi_cache` / `fastcgi_cache_path`.

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivalent to `proxy_cache_purge` but for SCGI cache zones configured with `scgi_cache` / `scgi_cache_path`.

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Equivalent to `proxy_cache_purge` but for uWSGI cache zones configured with `uwsgi_cache` / `uwsgi_cache_path`.

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Selects the successful PURGE body format. `Cache-Purge-Code` and the body result code agree; all module responses include `Cache-Control: no-store`. Errors use `application/problem+json` (RFC 9457). Binary or nonrepresentable keys use Base64 with an explicit encoding field; text keys are escaped.

`none` suppresses PURGE bodies: completed success becomes `204`, accepted work stays `202`, and errors retain 4xx/5xx. Status and REFRESH keep structured JSON. See the [HTTP contract](HTTP_RESPONSES.md) for the catalog, fields, examples and limits.

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Enables deferred wildcard and `purge_all` processing. A request returns `202 Accepted` after enqueueing or coalescing with an identical pending or running task. Exact-key purges are unaffected.

This switch controls legacy wildcard/all behavior. A `cache_purge_key` binding always uses deferred physical cleanup and logical `200` responses, even when this switch is off.

If the queue is full or a task allocation fails, the request stays open until admission succeeds. It performs no directory walk while waiting. A duplicate of an existing pending or running task can be accepted at capacity. Failure to allocate the request's small wait state returns `500`. Disconnect cleanup cancels the timer and releases the waiting gauge.

See [execution model](ARCHITECTURE.md#execution-model) for threads, reload and shutdown. For this flag and `cache_purge_vary_aware`, a repeated directive keeps the last value. `cache_purge_legacy_status` is obsolete and ignored. Invalid flag values are rejected.

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Maximum number of outstanding tasks across all cache paths. Both pending and assigned tasks consume capacity. Duplicates reuse one allocation; a replay keeps that allocation and credit. Distinct tasks wait for a free credit.

The shared zone is created when background processing or a status endpoint is configured. Capacity changes require a restart, even when they round to the same zone size. Reload rejects resizing to retain accepted work. Adding cache roots can also require more zone memory and a restart. Drain pending and active work first when it must complete.

Declaring a namespace also creates the task queue.

Zone size includes task storage, path metadata and aligned worker metrics. It depends on the build and number of cache paths; see [memory sizing](OPERATIONS.md#memory-sizing).

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Selects the executor for accepted background tasks, with normal inheritance. For example:

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX validates named pools and delivers completion through the native task event. No private thread-pool layout or completion queue is copied. Custom pool names must exist when threads are supported. Without thread support or on Windows the directive is accepted and execution uses bounded event-loop slices. A full selected pool delays execution; it does not move I/O back into the event loop. Dedicated pools add thread stacks and context-switch costs.

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Maximum tasks processed by each worker between throttle pauses. Progress is retained across traversal slices and thread completions. An empty queue ends the current batch. Values above 64 are clamped with a configuration warning; zero is rejected.

This controls tasks, not files or callback duration. Lower values introduce more pauses between tasks; they do not interrupt an active threaded walk. Use it together with `cache_purge_throttle_ms` when tuning disk load.

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Delay between background task batches. Accepts `10ms`, `500ms`, `1s` and quoted compound values such as `"2s 500ms"`. A bare integer means milliseconds: `10` and `10ms` are equivalent. Bare values produce a configuration warning; an explicit unit avoids it.

An idle worker checks again after ten times this interval. Incomplete slices and busy-mutex retries use 1 ms timers. Timer delays are minimum scheduling intervals, not deadlines. Zero and values exceeding the platform's safe timer range are rejected.

Admission, pool pressure and delayed cleanup retries use 10 ms polling.

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Serves a GET/HEAD JSON snapshot with `Cache-Control: no-store`. The path must identify a configured cache root; unknown paths fail configuration loading, even with background processing off. Restrict access to the endpoint:

```nginx
location = /cache_purge_queue_status {
    allow 127.0.0.1;
    deny  all;
    cache_purge_queue_status /var/cache/nginx;
}
```

```json
{
  "code": "status",
  "queue": { "size": 0, "running": 0, "max_size": 1024, "wait_time": 0, "full": false },
  "cache": {
    "pending": { "total": 0, "full": 0 },
    "active": 0,
    "requests": { "overflow": 0, "deduplicated": 0, "waiting": 0 },
    "files": { "deleted": 0, "errors": 0, "bytes": 0 },
    "logical": { "invalidations": 0 },
    "cleanup": { "scan_errors": 0, "retries": 0, "exhausted": 0 },
    "responses": { "hit": 0, "miss": 0, "hit_ratio": 0.000000 }
  }
}
```

`queue` describes the shared queue across all cache paths:

| Field | Type / unit | Meaning |
|---|---|---|
| `size` | Integer / tasks | Tasks waiting for a worker |
| `running` | Integer / tasks | Assigned tasks, including those waiting for a pool |
| `max_size` | Integer / tasks | Capacity for pending plus assigned tasks |
| `wait_time` | Integer / milliseconds | Oldest pending age; zero when empty |
| `full` | Boolean | Sampled pending plus assigned count has reached capacity |

`cache` describes the cache root selected by this location:

| Field | Type / unit | Meaning |
|---|---|---|
| `pending.total` | Integer / tasks | Pending tasks for this cache |
| `pending.full` | Integer / tasks | Pending `purge_all` tasks, included in `pending.total` |
| `active` | Integer / tasks | Assigned tasks until completion accounting finishes |
| `requests.overflow` | Integer / requests | Requests that entered admission waiting, including lock/allocation pressure |
| `requests.deduplicated` | Integer / requests | Requests coalesced with pending or running work |
| `requests.waiting` | Integer / requests | Current admission waiters for this cache |
| `files.deleted` | Integer / files | Successful background unlinks reported at pass completion |
| `files.errors` | Integer / errors | Background unlink failures other than an already missing file |
| `files.bytes` | Integer / bytes | Estimated logical sizes of successfully unlinked files |
| `responses.hit`, `responses.miss` | Integer / main requests | Core HIT and MISS decisions observed in log phase |
| `responses.hit_ratio` | Number / 0..1 | HIT / (HIT + MISS), or zero without either observation |
| `responses.by_class.<name>.hit`, `.miss` | Integer / main requests | HIT and MISS decisions of requests classified as `<name>` by `cache_purge_traffic_class`; a subset of `responses.hit` and `responses.miss` |
| `responses.by_class.<name>.hit_ratio` | Number / 0..1 | HIT / (HIT + MISS) of that class, or zero without either observation |
| `logical.invalidations` | Integer / decisions | Published generation invalidations, including duplicates and REFRESH decisions |
| `cleanup.scan_errors` | Integer / errors | Background metadata/open/read/close/allocation errors |
| `cleanup.retries` | Integer / passes | Additional passes scheduled because cleanup failed |
| `cleanup.exhausted` | Integer / tasks | Cleanup tasks retired after three failed retries |

`responses.by_class` appears only when `cache_purge_traffic_class` is configured, so existing replies are unchanged. It lists the names in directive order, for example `"by_class": { "bot": { "hit": 12, "miss": 3, "hit_ratio": 0.800000 } }`.

`namespaces` lists the configured `cache_purge_namespace` entries, whichever cache this location selects, because the generation state of a namespace is shared by every cache path that uses it. Each entry is one consistent snapshot taken under that namespace's lock. Entries are sampled separately; the list is not a global snapshot:

| Field | Type / unit | Meaning |
|---|---|---|
| `name` | String | Namespace name, as it appears in the `p4:<name>:` prefix of a generation cache key |
| `epoch` | String / 10 digits | Epoch of the running namespace state; a full restart starts a new one |
| `baseline` | String / 16 lowercase hex digits | Live generation of every key that no rule has raised; a namespace-wide invalidation sets it to `serial` |
| `serial` | String / 16 lowercase hex digits | Sequence number starting at 1, advanced by every published invalidation in this epoch |
| `committed_serial` | String / 16 lowercase hex digits | Present only while the evidence is loud (see below): sequence number of the last fully committed invalidation; a snapshot refuses to publish clean while this lags `serial` or a mutation is in flight, so an interrupted mutation can never sit behind a clean lease |
| `mutation_in_progress` | Boolean | Present only while the evidence is loud: `true` while one invalidation is between its durable mutation steps; the namespace keeps serving, but no snapshot may publish clean until the mutation commits |
| `poisoned` | Boolean | Present only while the evidence is loud: `true` once the final shutdown snapshot observed an unfinished mutation (a dead mutator): every snapshot of this run refuses to publish clean and the next start rotates instead of restoring |
| `full` | Integer / events | Rule-allocation failures that reset this namespace; nonzero means `cache_purge_namespace` was exhausted |
| `rules` | Boolean | `true` while an exact or prefix invalidation is active, until the next namespace-wide invalidation (shared-memory pressure can broaden an invalidation to the whole namespace as well) |
| `persistence` | String | Present only when the run is not fully persistent: `degraded` runs non-persistent (in-memory epoch), `disabled` runs with the cache turned off and passes every request through to the origin |
| `degraded_reason` | String | Present with `persistence`: `same-uid` (master and workers share one UID), `state-directory` (owner or mode violation), `state-lock` or `lock-contention` (no exclusive state lock), `snapshot-io` (the persisted state could not be read), `no-entropy` (the operating system CSPRNG was unavailable), `watchdog` (early shutdown snapshots unavailable), `parent-directory` (the lineage parent directory is not master-private; warm restarts and persistence commits are skipped), `control-directory` (a running restore lease could not be precommitted or published in the control directory; the run may not accept restorable invalidations) |

The three mutation-evidence fields are omitted whenever they would only restate the healthy default (a fully committed namespace), exactly like the degraded fields; they appear as soon as one is `true`, while a mutation is in flight, or when `committed_serial` lags `serial`. `baseline` and `serial` use the 16-digit form of the generation in a cache key, so they compare as plain strings. `namespaces_complete` is `false` when the list was cut short to fit the reply. Returned entries remain usable; treat a missing namespace as unknown. See [reading cache files in generation mode](OPERATIONS.md#reading-cache-files) for how to use these fields.

`pending.full` counts full-cache operations. A wildcard whose key is `*` is a separate operation type. `active` includes pool waiters; active tasks are excluded from `queue.size` and `pending.total` but occupy admission capacity.

For a coalesced namespace sweep, `pending.full` reflects the first accepted task classification. REFRESH scans/probes are not included in the purge queue depth or deletion error counters. A rotated delayed retry can make `wait_time` a sampled head age rather than the maximum pending age.

Counters have one event-loop writer per process slot, with cache-line-aligned starts and strides. Threads return results through completion events. The status reader takes no queue mutex and performs no atomic fetch-add, including zero increments. On 64-bit builds, counters use plain aligned volatile loads and stores. On 32-bit builds, bounded sequence checks protect 64-bit reads; a busy shard may be omitted from one sample. Fields are approximate and are not a transaction across workers. Admission always uses locked control state, never monitoring values.

Cumulative counters saturate at the unsigned 64-bit maximum, survive ordinary reloads and reset on restart. The waiting gauge follows request cleanup. Synchronous operations and core cache-manager deletions are excluded from background deletion totals. Bytes are file-length estimates, not filesystem blocks or proof of disk space reclaimed: open readers and concurrent writes can change the result. Partial pass results are counted; crashed-worker results can be missing. These metrics are not an audit log.

HIT/MISS observation counts only main requests with a native cache decision. A missing upstream, cache status zero, BYPASS, EXPIRED, STALE, UPDATING and REVALIDATED are excluded from this ratio. Ordinary uncached requests do not become MISS. Monitoring alone can create the SHM zone even with background purging off. On 32-bit systems, queue age covers intervals below about 24.9 days; a negative signed clock difference is reported as zero.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

Splits the `responses.hit` and `responses.miss` counters of `cache_purge_queue_status` by traffic class. The variable is refreshed and read once per counted request in the log phase. This also supports non-cacheable variables such as `$upstream_http_*`, whose values are available after the upstream response headers arrive. When its value equals one of the names, that class's counter is incremented in addition to the totals. Classification is left to NGINX (`map`, `geo`, a header, the client address), so any variable can drive it:

```nginx
http {
    map $http_user_agent $traffic {
        default       other;
        ~*bot|spider  bot;
        ~*mobile      mobile;
    }

    cache_purge_traffic_class $traffic bot mobile other;
}
```

Classes are subsets of the totals. A request whose value matches none of the names is counted only in the totals, so class counters need not add up to `responses.hit` and `responses.miss`. Only main requests with a native `HIT` or `MISS` cache decision are counted.

The first parameter must be a plain `$variable` or `${variable}`; constants and composite values such as `"$a-$b"` are refused. Names are 1 to 32 characters (letters, digits, `_` and `-`), unique, and at most three are allowed. A value matches a name only when it is identical, including letter case. The directive may appear once. A warning is logged when no `cache_purge_queue_status` location exists, since the counters then cannot be read.

The shared zone keeps three class slots that survive reloads. A name keeps the slot it was first given, so reordering or dropping names does not show old counts under another name. A dropped name stops counting, and its old counts return if it is added back. A configuration that needs more distinct names than free slots is refused at reload and the old configuration keeps serving. `nginx -t` does not check this limit, so a reload can be refused after `nginx -t` succeeded. Restart NGINX to start over.

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Accepted for configuration migration only. Both values emit a warning and have no effect. Remove the directive; invalid values still fail validation. A synchronous miss returns `200 no_match`; accepted physical cleanup returns `202 accepted`; published generation invalidation returns `200 invalidated`. The former `412`/`404` switch is gone. See the [HTTP contract](HTTP_RESPONSES.md).

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

When `on`, a successful exact-key purge walks the cache directory after deleting the primary file and removes any remaining files that carry the same `KEY:` string. This covers all `Vary` and `gzip_vary` variants of a cached response, which are stored at different filesystem paths but share one logical key. The byte immediately after the key string in each file is verified to be `\n`, preventing false matches against keys that share only a common prefix.

Disabled by default because each exact purge adds a full directory walk. Enable it for multiple `Vary`/`gzip_vary` representations. The walk also runs when the primary entry is already absent. Wildcard and `purge_all` already cover variants. Exact Vary keys are case-sensitive and limited to 511 bytes; longer keys return `400 invalid_selector` before any deletion.

Generation invalidation covers every representation of the logical key without this option.

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Groups logical keys that share invalidation rules. Declare the namespace before using it in `cache_purge_key`. Its name must contain 1–32 ASCII letters, digits, `_` or `-`. The shared-memory size must be at least eight system memory pages; this allocation is separate from the cleanup queue. Each namespace must use a distinct state directory; sharing one is rejected because the lock and crash markers are directory-scoped.

The master process owns the state directory and every descriptor into it. At startup it opens the directory itself with no-follow and directory-only flags, authenticates the opened descriptor by `fstat` (owner, no group/other write access, device and inode recorded), tightens group/other permission bits to the master-only form when present, and anchors every later state operation — the lock, the snapshot, the epoch markers, the dirty marker and the directory fsync — to that verified descriptor, so a path swapped in below the configured path cannot redirect a state operation. Two namespaces that resolve to the same state directory (for example through a symbolic link or bind mount in the middle of one path) are refused at startup: a plain duplicate spelling is already a configuration error, and an aliased pair aborts the boot with a rollback that removes every artifact the boot created and restores the directory mode, because two namespaces must never share one set of state files. Multi-namespace startup is genuinely two-phase: every fallible decision (directory verification, lock acquisition, snapshot validation) completes for all namespaces before the single commit point that publishes the outcomes into shared memory; nothing fallible follows the commit, so a partial success is never exposed as active, and a precommit failure rolls every namespace back in reverse order while preserving dirty evidence (a pre-existing dirty marker stays in place and any running restore lease this boot published stays running, so the next start still refuses to restore).

The master takes an exclusive Linux open-file-description write lock (`F_OFD_SETLK`) on `<state-directory>/.lock`. OFD locks are anchored to the open file description, not the process: the daemon fork, and later every forked worker and cache helper, inherit only a reference, and the lock lives until the last descriptor for that open file description closes. Workers, the cache manager and the cache loader therefore abandon their inherited state descriptors in the module `init_process` hook — close-only, never unlocking, unlinking, rewriting or publishing anything — while the daemon or foreground master, and a single-process nginx, keep their own descriptors for the whole run. This is what closes the fully-compromised-worker threat: a worker has no descriptor with which to reach the state directory outside the path checks, cannot unlock what it no longer holds, and cannot keep the lock alive after the master exits, so a successor master starts cleanly once the previous master's final close releases the lock. The lock file must be a regular file owned by the master with master-only permissions and no hard links; anything else runs the namespace non-persistent. Where no OFD lock backend exists (not Linux), the namespace takes the explicit non-persistent degraded path instead of substituting a weaker process-associated lock. At startup the master restores `<namespace>.state` only while the trusted lineage record matches it (see below), creates `<namespace>.running` as an empty dirty marker for crash detection, and creates a new 10-digit epoch file from the operating system CSPRNG when it must start cold. In `daemon off` mode, including the Docker deployment, SIGTERM or SIGQUIT starts an early watchdog snapshot and marks the namespace as draining; late PURGE/REFRESH invalidations are rejected so no mutation can follow the snapshot. The watchdog persists and fsyncs the snapshot, then removes the dirty marker before workers finish exiting. The publication itself is durable and exclusive: the snapshot is written to an unpredictable temporary name below the verified directory descriptor -- `<namespace-token>.<16 random hex>.tmp`, created with `O_EXCL|O_NOFOLLOW` at owner-only mode and never pre-unlinked -- then written completely, file-fsynced, closed with its result checked, renamed over `<namespace>.state`, and directory-fsynced; the trusted lineage record and the restore lease are published through the same ordered create/write/fsync/close/rename/directory-fsync pattern through their own trust chains. A write that makes no progress is a hard error even when it sets no errno: zero bytes written on a positive-length request stops the publication with a deterministic I/O error, so a truncated temporary can never be renamed, checksummed into the lineage record and reported clean. Any failure before the rename removes only the temporary; after the rename the committed bytes are never deleted as a shortcut. Every publication failure keeps the dirty marker in place and the lease non-clean, so a failed publication can never report a clean committed state; if the marker removal or its directory fsync fails, the error is logged and the next start still rotates rather than trusting a state whose commit-complete signal did not durably land. A crash can leave a stale `<token>.*.tmp`; the next boot, holding the exclusive state lock, sweeps only its own namespace's temporary names, best-effort. Directory iteration failure during the sweep or the dirty-marker scan is a loud warning, not a silent stop: an incomplete marker scan reads as dirty so the epoch rotates instead of trusting a half-read directory, and a failed sweep leaves the leftovers for the next boot rather than claiming a clean sweep. Final shutdown repeats the atomic snapshot and releases the lock. If the early snapshot fails or cannot acquire the shared-memory lock, it leaves the marker so the next startup rotates the epoch. With the default `daemon on`, nginx has no post-daemonization module hook to retain the watchdog, so only final master shutdown persists state and a forced kill may still start cold.

The directory is created with mode `0700` if it is missing and must be owned by the user that runs the nginx master and not be writable by group or others. A violation does not stop nginx: startup logs a `[warn]`, the namespace runs non-persistent for that run (`persistence: degraded`, `degraded_reason: state-directory`), and full persistence comes back once the directory is fixed and nginx is restarted. nginx does not hand the directory to the worker user, and workers never use it. A directory that an older release left owned by the worker user must be given back to the master user once, for example with `chown <master-user> <state-directory> && chmod 0700 <state-directory>`; mounted volumes and network file systems that remap owners need the same ownership as seen by the master. The snapshot detects corruption with a CRC32 but cannot detect forgery, so treat write access to the directory as control over which cache entries are reachable. Files in it are created with mode `0600`. Owner and mode checks only separate the master from workers that run as a different user. When the master and its workers share one UID (rootless nginx, or `user root`), they cannot tell who wrote a state file: a worker can forge the epoch, rules and CRC32 and make invalidated entries reachable again. That deployment therefore runs non-persistent automatically (`degraded_reason: same-uid`): snapshots are never restored and never written, the epoch is a fresh random value in memory, and only a restart re-evaluates the environment. There is no opt-in that would make an untrusted same-UID snapshot restorable.

Automatic restore must be provably safe, and nothing inside the state directory can prove it: whoever made the directory untrusted can delete or roll back any evidence kept there, including the dirty marker, and can even rewrite rule bodies and recompute the snapshot's own CRC32. Restoration is therefore decided by a trusted-side lineage record, `<state-directory>.p4-lineage` in the parent directory, owned by the master with mode `0600` and written only by a clean trusted shutdown (after the snapshot, before the clean lease transition and the marker removal, with file and directory fsync). The record binds the whole snapshot with a SHA-1 digest (nginx core, no extra dependency), not just its header, so a body replacement cannot pass while the record itself stays trusted. The snapshot must also satisfy every contract of the committed format: before any shared state is touched, the single loaded byte source is validated into a private temporary model -- header magic and version, the exact namespace identity, the generation counters, every rule kind, key length and generation relationship, duplicate rules, and the exact image length with no trailing bytes. A violation, even one whose CRC32 was recomputed so the image is internally consistent, is refused loudly with the named contract, starts cold with a fresh epoch, and never partially restores; allocation failure while building the model takes the same explicit degraded path without touching shared state or reusing the epoch. Both the record and the snapshot must also be regular files owned by the master with no group or other permissions: in the supported different-user model an attacker cannot forge that ownership, so a snapshot-and-record pair rewritten during an untrusted window is detected and refused. Only a master-equivalent attacker (same UID or root workers, unsupported for persistence) could forge the pair; recovery after such a window requires the operator to reset the state or configure a new state path. The state path must be normalized: trailing separators are removed and `.` or `..` components are rejected at configuration time, keeping the record a true sibling of the directory for every trust check, rename, and fsync. When the lineage parent itself is not master-private, revocation is impossible: the cache is disabled and requests pass through, a dirty marker keeps the old snapshot from coming back after a mere permission repair, and the run exposes the `parent-directory` reason. A trusted startup restores the snapshot only while the record is intact, the parent directory is itself owned by the master and not writable by its group or others, and the record's epoch, serial and baseline match the snapshot it claims; otherwise it starts cold with a fresh epoch, keeps serving, and logs a `[warn]` that names the operator recovery. A startup whose lineage parent fails those checks disables the cache with the `parent-directory` reason instead of serving stale state silently: warm restarts and persistence commits are unavailable until the parent is fixed and the state reset. A run may not accept its first mutation before it has durably published a RUNNING restore lease in the module control directory (`/var/lib/ngx-cache-purge`, independent of the state directory; the lease file name is the SHA-1 hex digest of the state path, and the record binds that path plus the epoch, serial and baseline of the snapshot it authorizes). Only a fully committed early or final snapshot may transition the lease to CLEAN, and the commit order is snapshot, trusted lineage record, CLEAN lease, running-marker removal -- the marker removal is the final observable commit-complete signal, so a snapshot alone is not a clean state. A failure or crash leaves the lease RUNNING, and the next boot refuses to restore prior persistent state whose lease is missing, running, invalid, mismatched, or whose control directory or parent directory is untrusted -- after prior persistent state, a missing control record is not proof of safety, and the control location is opened with no-follow flags and authenticated by fstat against its master-private parent. A genuinely fresh namespace with no state starts cold silently and precommits its own lease. A runtime demote (for example a watchdog failure) that cannot revoke durable state needs no post-failure write at all: the precommitted RUNNING lease already forbids restore of the previous snapshot, the shutdown never transitions it, and the module never deletes the snapshot or the lineage record. The operator reset boundary is uniform: deleting only the state files or only the lease never restores the OLD snapshot -- the refused run starts cold and, after its own clean commit, warm restarts resume on their own -- while deleting the persisted state files AND the restore-lease record (or configuring a genuinely fresh state path) resets everything immediately. The supported trust chain is a lifetime contract, not a runtime heuristic: the control path, its parent directory, and every relevant ancestor must remain non-attacker-writable for the entire supported lifetime. Any compromise, rename, recreation, loss, or trust violation of the control or state path invalidates its restoration lineage and requires the explicit operator reset above or a genuinely fresh state path before that state may be trusted again. The code rejects currently untrusted paths and preserves service via cold start or pass-through, but it does not and cannot claim to detect a historical rollback -- no local metadata proves that no compromise ever happened. Be explicit about the consequence: once the permissions are repaired, automatic restore will treat the path as trusted again, so a deployment that ever let an attacker write these paths is unsupported, permission repair is NOT a recovery procedure, and the mandatory reset is the only supported recovery. Deployments that must keep warm restore safe under this attacker model need a non-rollbackable trust anchor (for example a TPM or remote attestation), which is out of scope for this module. When the snapshot exists but is truncated, oversized, not a regular file, or unreadable, or the record is missing while a snapshot (or link) exists, the startup refuses to restore with an explicit warning instead of treating it as absent; only a genuinely fresh directory is silent. Poisoning the lineage record never reads the snapshot. A degraded run invalidates in memory only and revokes automatic restore by poisoning the lineage record before serving — the one write a degraded run ever makes, and a revocation rather than restorable state. Anyone who made the directory untrusted cannot roll that record back, so deleting or forging in-directory evidence no longer enables restore. This applies to runtime demotions (for example a shutdown-watchdog failure) exactly as it does to a degraded boot: when the record cannot be poisoned reliably (the parent directory is not provably master-private), the namespace is disabled and passes through instead of continuing to cache, and when a degraded run cannot be ruled out the old snapshot is simply never restored. The state path is canonicalized: repeated separators collapse, trailing separators are removed, and `.` or `..` components are rejected, so the record is always a true sibling of the directory. When both exclusive epoch candidates collide with pre-existing markers, neither candidate is safe to reuse: the candidates are exhausted and the cache is disabled rather than caching under a conflicting epoch. An attacker with master-equivalent privileges (a same-UID/root worker) is outside this boundary per the threat model: that deployment never persists, and such an attacker equals full control of the host state. On Windows, where this module has no CSPRNG epoch source, a degraded namespace disables its cache and passes through rather than caching under a predictable epoch. A second live master (lock contention) is handled the same way: the namespace is disabled rather than risking two writers, and it stays disabled while the first master lives; once the first master exits and its final descriptor close releases the OFD lock, a successor master acquires the state and restores the committed snapshot normally. A new epoch is ten decimal digits from the operating system CSPRNG, created with `O_EXCL` and fsynced, together with the directory, before it is used; epoch markers exist only while the directory is trusted. If the CSPRNG cannot deliver randomness, no safe epoch can be established: the namespace cache is disabled instead (`persistence: disabled`, `degraded_reason: no-entropy`), every request passes through to the origin without reading or writing cache entries, and purge/REFRESH are refused with `cache_unavailable` until nginx is restarted. There is no predictable-counter fallback. Symbolic links at the snapshot or lock name are not followed. Keep the directory outside cache and temporary directories, and retain it for as long as the cache may exist. Deleting the state or epoch files while keeping cache files can make stale versions reachable again. `nginx -t` and `nginx -T` only validate the configuration; they do not lock, restore, rotate, create or remove any state. Two live masters (a second container or a binary upgrade) cannot share one state directory while the first is alive: the second start logs a `[warn]` and runs with its cache disabled rather than refusing startup or writing into the first master's state; after the first master exits, a new master owns the directory again. The lock is OFD-based, so it survives daemonization and is released exactly when the owning master's last descriptor closes; a binary upgrade with two running masters is still not supported, exactly as before. A snapshot whose rules do not fit the shared zone keeps the namespace persistent, rotates the epoch so every existing cache entry is invalidated, and logs an `[alert]` instead of serving potentially stale content.

An ordinary reload retains the namespace state, including a degraded or disabled persistence mode: a reload never re-evaluates the environment, so a same-UID, untrusted-directory or no-entropy namespace keeps its mode, reason and in-memory epoch, keeps refusing PURGE/REFRESH while disabled, and never resumes snapshot writes or caching until a full restart decides again. Changing the namespace size, path or name, or adding/removing a namespace, requires a full restart. A snapshot whose rules do not fit the configured shared zone starts with everything invalidated and the epoch rotated (see above), and rule-allocation failure at runtime resets the namespace and returns `507 namespace_full` (`refresh_namespace_full` for REFRESH).

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Binds the location to an existing namespace and exposes `$cache_purge_key`. Set the entire `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` or `uwsgi_cache_key` to that variable, including the corresponding separate PURGE location. A PURGE whose expanded native key differs from the generated key fails with `500` instead of claiming strict invalidation. Do not refer to `$cache_purge_key` inside its own logical expression. Logical keys have a maximum of 8096 bytes. Bind only participating locations when other locations need legacy semantics; there is no `off` form to cancel an inherited binding.

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Creates an explicit main-request-only REFRESH endpoint; other methods return `405`. It requires a `cache_purge_key` binding, `$cache_purge_key` as its native expression, and a refresh profile. The expanded logical key selects an exact key, a trailing-`*` prefix or `*` for the namespace in this cache path. Protect the location with core access/authentication rules. Only proxy caches support REFRESH; PURGE remains available for all four protocols.

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Defines where HEAD probes go and how a logical cache key becomes an origin URI. The first argument is a literal internal proxy location. The second is the exact, case-sensitive prefix to remove from the logical key. The remainder must begin with `/`; query strings and escapes are retained. For example, prefix `catalog:` maps `catalog:/products/42?currency=EUR` to `/products/42?currency=EUR`.

The profile must check the same representation as the cached GET. Set `internal`, `proxy_cache off`, `proxy_intercept_errors off`, `proxy_pass_request_headers off`, `proxy_pass_request_body off` and `proxy_method HEAD`. Use a nonempty literal `Host` and literal representation headers. A client-controlled language, cookie or credential must not change what is being checked.

Set `If-None-Match` to exactly `$cache_purge_refresh_etag` and `If-Modified-Since` to exactly `$cache_purge_refresh_last_modified`. Use `$cache_purge_refresh_uri` in `proxy_pass` for the mapped URI. These variables provide probe data and are only meaningful in probe subrequests.

The module validates the actual target before access checks, including after internal redirects. It does not infer a host from a key or search for `://`. The administrator remains responsible for correct mapping. Vary entries are skipped because their original request headers are unavailable.

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Sets how long a page may keep starting new scan/probe work, including time spent waiting for its worker's scanner. On expiry, the page stops dispatching and reports incomplete work.

An active HEAD still finishes under `proxy_connect_timeout`, `proxy_send_timeout` and `proxy_read_timeout`; set those explicitly in the profile. This directive is not a hard response deadline and cannot interrupt a filesystem syscall.

Client disconnect and graceful shutdown stop further dispatch. If an I/O thread is still running, its storage remains allocated until NGINX reports completion.

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Sets how many matching entries one REFRESH page may collect before it replies.

A page always starts its scan at the cache root, so a selector that spans many
entries is delivered through several pages and the pending directories are
walked again on each one. A larger batch lowers the number of pages, and
therefore the amount of repeated traversal, for the same selector.

The trade-off is per-request memory: every collected entry reserves a fixed
native key buffer, so the allocation grows linearly with the batch size. Keep
the default for small or interactive selectors and raise it for unattended
whole-prefix refreshes over large cache trees, where fewer and longer pages
cost less than many short ones.
