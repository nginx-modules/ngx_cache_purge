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
| `epoch` | String / 10 digits | Epoch of the running namespace state; kept across a clean, trusted restart and rotated otherwise |
| `baseline` | String / 16 lowercase hex digits | Live generation of every key that no rule has raised; a namespace-wide invalidation sets it to `serial` |
| `serial` | String / 16 lowercase hex digits | Sequence number starting at 1, advanced by every published invalidation in this epoch |
| `committed_serial` | String / 16 lowercase hex digits | Present only while the evidence is loud in an active namespace, and always in a degraded or disabled entry (see below): sequence number of the last fully committed invalidation; a snapshot refuses to publish clean while this lags `serial` or a mutation is in flight, so an interrupted mutation can never sit behind a clean lease |
| `mutation_in_progress` | Boolean | Present only while the evidence is loud in an active namespace, and always in a degraded or disabled entry (see below): `true` while one invalidation is between its durable mutation steps; the namespace keeps serving, but no snapshot may publish clean until the mutation commits |
| `poisoned` | Boolean | Present only while the evidence is loud in an active namespace, and always in a degraded or disabled entry (see below): `true` once the final shutdown snapshot observed an unfinished mutation (a dead mutator): every snapshot of this run refuses to publish clean and the next start rotates instead of restoring |
| `full` | Integer / events | Rule-allocation failures that reset this namespace; nonzero means `cache_purge_namespace` was exhausted |
| `rules` | Boolean | `true` while an exact or prefix invalidation is active, until the next namespace-wide invalidation (shared-memory pressure can broaden an invalidation to the whole namespace as well) |
| `persistence` | String | Present only when the run is not fully persistent: `degraded` runs non-persistent (in-memory epoch), `disabled` runs with the cache turned off and passes every request through to the origin |
| `degraded_reason` | String | Present with `persistence`: `same-uid` (master and workers share one UID; non-persistent only while the lineage record can be revoked, otherwise the cache is disabled), `state-directory` (the state directory, a dirty marker or an epoch marker could not be created, verified or proven durable), `state-lock` (no OFD lock backend, or the lock file is not a trusted regular file), `lock-contention` (another live master holds the state lock; the cache is disabled), `snapshot-io` (an allocation failed while a snapshot that had passed the lease and lineage checks was parsed into memory), `no-entropy` (the operating system CSPRNG was unavailable; the cache is disabled), `watchdog` (the shutdown watchdog could not be created or restarted; no snapshot is taken for this run), `parent-directory` (the lineage parent directory is not master-private; the cache is disabled), `control-directory` (a running restore lease could not be published in the control directory; the cache is disabled). See [degraded and disabled modes](#namespace-degraded-and-disabled-modes) |

The three mutation-evidence fields are omitted only by an active namespace while they would just restate the healthy default (a fully committed namespace); they appear as soon as one is `true`, while a mutation is in flight, or when `committed_serial` lags `serial`. Every `degraded` or `disabled` entry carries all three, together with `persistence` and `degraded_reason`, even at their healthy values, so their mere presence means nothing in such an entry. `baseline` and `serial` use the 16-digit form of the generation in a cache key, so they compare as plain strings. `namespaces_complete` is `false` when the list was cut short to fit the reply. Returned entries remain usable; treat a missing namespace as unknown. See [reading cache files in generation mode](OPERATIONS.md#reading-cache-files) for how to use these fields.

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

Groups logical keys that share invalidation rules. Declare the namespace before using it in `cache_purge_key`. Its name must contain 1–32 ASCII letters, digits, `_` or `-`. The shared-memory size must be at least eight system memory pages; this allocation is separate from the cleanup queue, and declaring a namespace also creates the task queue. Each namespace must use a distinct state directory: a duplicate spelling is rejected at configuration time, and two namespaces that resolve to the same directory (through a symbolic link or a bind mount) abort the startup with a rollback. Changing the size, path or name, or adding or removing a namespace, requires a full restart; a reload that tries it is refused and the old configuration keeps serving.

The state directory keeps the namespace epoch and rules across restarts. It is used only while the master can trust it; see [trust requirements](#namespace-trust-requirements) and [degraded and disabled modes](#namespace-degraded-and-disabled-modes). The restart contract itself is described in [generation-key operation](OPERATIONS.md#generation-invalidation).

<a id="namespace-state-directory-layout"></a>

### State directory layout

The path is normalized at configuration time: repeated separators collapse, trailing separators are removed and `.` or `..` components are rejected, so the lineage record is always a true sibling of the directory. On POSIX the master creates the directory with mode `0700` when it is missing and never registers it with the paths NGINX hands to the worker user. On Windows the directory is created through NGINX paths instead.

| File | Owner and mode | Purpose |
|---|---|---|
| `<state-directory>/` | master, `0700` | Directory; every file inside it is reached relative to the descriptor the master verified at startup |
| `<state-directory>/<hex(name)>.state` | master, `0600` | Snapshot of the epoch, counters and rules; the name is the hex-encoded namespace name |
| `<state-directory>/<hex(name)>.running` | master, `0600` | Dirty marker: present while a run is active or was not shut down cleanly |
| `<state-directory>/<10 decimal digits>` | master, `0600` | Epoch marker, created with `O_EXCL` and fsynced before a new epoch is used |
| `<state-directory>/.lock` | master, `0600` | Linux open-file-description write lock held by the live master |
| `<state-directory>.p4-lineage` | master, `0600` | Trusted-side lineage record in the parent directory |
| `/var/lib/ngx-cache-purge/<sha1-hex of the state path>.lease` | master, `0600` | Precommitted restore lease in the module control directory |

The two files outside the state directory are not reached through that descriptor. The lineage record is opened by its absolute path, but only after the parent of the state directory has passed the master-private check, with `O_NOFOLLOW`, and is checked with `fstat` (a regular file owned by the master, a single link, no group/other permissions, the exact record size). The lease is protected the same way after the control directory passed its trust check.

The control directory `/var/lib/ngx-cache-purge` is created with mode `0700` on first use, is independent of the state directory and must live on the master's local host. Keep the state directory outside cache and temporary directories and retain it for as long as the cache may exist. Retain the epoch marker files in particular: they are what stops a later cold start from drawing an epoch that older cache files still carry.

<a id="namespace-trust-requirements"></a>

### Trust requirements

Trust is decided from the actual privileges at startup, never from a label such as "rootless":

- **Different users.** The master and its workers must run as different users. A non-root master cannot switch users, so its workers always share its UID; a root master with `user root` shares it as well. In a same-UID deployment a worker can forge the snapshot, the epoch markers and their checksums, so the namespace never restores or publishes a snapshot. It runs non-persistent (a fresh random epoch in memory, invalidation kept in memory, no restorable state written) only while the trusted lineage record can be revoked, i.e. while the parent of the state directory is master-private; otherwise the cache is disabled and requests pass through. The reason is `same-uid` in both cases, with `persistence: "degraded"` or `"disabled"`. There is no opt-in.
- **State directory.** Owned by the user running the master and not writable by group or others. The master opens it without following a symbolic link, records its device and inode and anchors every later operation on its files to that descriptor; other permission bits are tightened to `0700`. A violation degrades the namespace (`state-directory`); fix the owner and mode and restart. Move a directory that an older release left owned by the worker user back to the master user once, for example `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Mounted volumes that remap owners need the same ownership as seen by the master.
- **Parent directory.** The parent of the state directory holds the lineage record and must itself be owned by the master and not writable by group or others. Otherwise automatic restore can never be revoked, and the namespace cache is disabled (`parent-directory`) instead of serving state that cannot be trusted.
- **Control directory.** `/var/lib/ngx-cache-purge` and its parent must be master-owned and not writable by group or others. The run must publish a RUNNING lease there before it accepts its first mutation; if it cannot, the cache is disabled (`control-directory`).
- **Lock file.** `.lock` must be a regular file owned by the master with no hard links and no group/other permissions; anything else degrades the namespace (`state-lock`).
- **Ancestors.** The control path, the state path, their parents and every relevant ancestor must remain non-attacker-writable for the entire lifetime of the cache. A fully compromised ordinary worker must get no path to write them.
- **Rules in shared memory.** The epoch, the generation counters and the rule trie live in shared memory, which every worker can write. The master writes them to the snapshot as they are at shutdown and cannot tell a legitimate PURGE from a change made by a compromised worker, so the requirements above protect the persisted files, not their content. After a worker compromise, reset the state (see [migration](MIGRATION.md#resetting-and-recovering-namespace-state)): otherwise the next clean shutdown persists whatever the worker changed there, and the next start restores it as trusted.

The code rejects currently untrusted paths and serves degraded or disabled. It does not detect a historical rollback: a snapshot-and-record pair rewritten by a master-equivalent attacker, or a complete state rolled back outside the assumed boundary, is not noticed, and automatic restore trusts a path again once its permissions look right. Permission repair is therefore not a recovery procedure; after any such violation reset the state or configure a genuinely fresh state path (see [migration](MIGRATION.md#resetting-and-recovering-namespace-state)). A non-rollbackable trust anchor is out of scope for this module.

<a id="namespace-degraded-and-disabled-modes"></a>

### Degraded and disabled modes

Persistence problems never stop NGINX, with one narrow exception that is not a persistence problem: when the master signal mask cannot be restored after signals were blocked for the watchdog, the process logs `[emerg]` and exits with status 2 (see [operations](OPERATIONS.md#shutdown-early-and-final-snapshots)). Each namespace reports its mode in the [status reply](#cache_purge_queue_status): a healthy namespace shows neither field; otherwise `persistence` is `degraded` or `disabled` and `degraded_reason` names the cause.

| `degraded_reason` | Trigger | Effect |
|---|---|---|
| `same-uid` | Master and workers share one UID | Never restores or publishes a snapshot; non-persistent with a fresh in-memory epoch while the lineage record can be revoked, otherwise cache disabled with the reason unchanged |
| `state-directory` | The state directory cannot be created or opened, is not a directory, or its owner or mode is wrong; or a dirty marker or epoch marker could not be created or proven durable | Non-persistent; cache disabled when a marker could not be proven durable |
| `state-lock` | No OFD lock backend on this platform, or the lock file is not a trusted regular master-owned single-link file | Non-persistent. A Windows build never reports this reason: its preflight and lock step are compiled out and the namespace is reported as active without ever restoring (see [platform scope](OPERATIONS.md#trust-model)) |
| `lock-contention` | Another live master holds the state lock (binary upgrade, second container) | Cache disabled for the rest of that master's life; requests pass through; only a full restart re-enables it (see [migration](MIGRATION.md#binary-upgrade)) |
| `no-entropy` | The OS CSPRNG delivered no randomness | Cache disabled; requests pass through |
| `parent-directory` | The parent of the state directory is not master-private | Cache disabled; requests pass through; a dirty marker is left so that a later permission repair cannot restore the old snapshot |
| `control-directory` | A RUNNING lease could not be published in the control directory | Cache disabled; requests pass through |
| `snapshot-io` | An allocation failed while a snapshot that had passed the lease and lineage checks was parsed into memory | Non-persistent. A snapshot that fails a link, owner, mode, length, format or checksum check is refused with a `[warn]` and a cold start instead and never produces this reason; no test covers this reason |
| `watchdog` | The shutdown watchdog could not be created or restarted | Non-persistent: neither an early nor a final snapshot is taken and the next start is cold; cache disabled instead when the lineage record cannot be revoked |

Every `degraded` outcome, at boot or from a runtime demote, passes the same revocation step before the namespace serves: the run poisons the lineage record, and when it cannot — the parent of the state directory is not master-private, or the record cannot be written — the cache is disabled instead and the reason is kept. `same-uid`, `watchdog` and every other degraded reason can therefore also appear with `persistence: "disabled"`. In `degraded` mode the namespace serves and invalidates from memory: PURGE and REFRESH keep working, no snapshot is taken, and the next start is cold. In `disabled` mode the namespace cache is turned off: the module adds `$cache_purge_namespace_bypass` to `proxy_cache_bypass` and `proxy_cache_no_cache` (and the FastCGI, SCGI and uWSGI equivalents) of every location that binds a namespace with a cache, the value is `1` only while the namespace is disabled, and every request then passes through to the origin without reading or writing cache entries. PURGE and REFRESH answer `500 cache_unavailable`. The origin sees every request until nginx is restarted. A mode decided at startup stays for the whole run, including across reloads: a reload never re-evaluates the environment, so a same-UID, untrusted-directory or no-entropy namespace keeps its mode, reason and in-memory epoch and never resumes snapshot writes or caching until a full restart decides again.

<a id="namespace-restore-rotation-and-reset"></a>

### Restore, rotation and reset

At startup the master restores `<hex(name)>.state` only while all of these hold: no dirty marker exists; a CLEAN lease in the control directory names exactly this state path, epoch, serial and baseline; the parent directory is master-private; the snapshot and the lineage record are regular master-owned single-link files without group/other permissions; the record's SHA-1 digest of the complete snapshot and its header fields match; and the snapshot passes the full format validation into a private temporary model before any shared state is touched. A violation, even one whose CRC32 was recomputed, is refused loudly with the named contract, starts cold with a fresh epoch and never partially restores. Otherwise the namespace starts cold, keeps serving and logs a `[warn]` that names the operator recovery. A dirty marker means the previous run did not commit: the epoch rotates so every existing cache entry becomes unreachable, and invalidated entries stay unreachable. When both exclusive epoch candidates collide with pre-existing markers, the cache is disabled rather than caching under a conflicting epoch.

The snapshot detects corruption with a CRC32 but cannot detect forgery; the lineage record's SHA-1 binds the complete snapshot so that a body replacement cannot pass while the record stays trusted. Neither is authentication against a same-UID writer: that deployment never persists, and a master-equivalent attacker is outside the boundary. A degraded run revokes automatic restore before it serves by poisoning the lineage record (a record that never authorizes restore); when it cannot, the cache is disabled instead. The module never deletes the snapshot or the lineage record.

The reset boundary is uniform: deleting only the state files or only the lease never restores the old snapshot (the refused run starts cold and warm restarts resume after its own clean commit), while deleting the state files and the lease record, or configuring a genuinely fresh state path, resets everything immediately. The procedure is in [migration](MIGRATION.md#resetting-and-recovering-namespace-state).

### Shutdown

The restart contract is documented in [operations](OPERATIONS.md#the-clean-restart-contract): a bounded, best-effort early snapshot in a foreground master or single-process mode, a final snapshot at master exit, and no promise for an arbitrary SIGKILL. `nginx -t` and `nginx -T` only validate the configuration: they do not lock, restore, rotate, create or remove any state and do not start the watchdog.

A snapshot whose rules do not fit the configured shared zone keeps the namespace persistent, rotates the epoch so every existing cache entry is invalidated, and logs an `[alert]`; increase `cache_purge_namespace` and restart nginx. Rule-allocation failure at runtime resets the namespace and returns `507 namespace_full` (`refresh_namespace_full` for REFRESH).

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Binds the location to an existing namespace and exposes `$cache_purge_key`. Set the entire `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key` or `uwsgi_cache_key` to that variable, including the corresponding separate PURGE location. A PURGE whose expanded native key differs from the generated key fails with `500` instead of claiming strict invalidation. Do not refer to `$cache_purge_key` inside its own logical expression. Logical keys have a maximum of 8096 bytes. A PURGE whose expression expands to an empty string (for example `"$arg_v"` without the argument) is rejected with `400 empty_selector`; only `*` and `purge_all` select the whole namespace. Every request whose expression is empty also shares one cache entry, so include a non-empty part such as the URI in the expression. Bind only participating locations when other locations need legacy semantics; there is no `off` form to cancel an inherited binding.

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
