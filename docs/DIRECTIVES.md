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

Maximum number of outstanding tasks across all cache paths. Both pending and assigned tasks consume capacity. Key index builds do not. Duplicates reuse one allocation; a replay keeps that allocation and credit. Distinct tasks wait for a free credit.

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

NGINX validates named pools and delivers completion through the native task event. No private thread-pool layout or completion queue is copied. Custom pool names must exist when threads are supported. Without thread support or on Windows the directive is accepted and execution uses bounded event-loop slices. A full selected pool delays execution; it does not move I/O back into the event loop. Dedicated pools add thread stacks and context-switch costs. A pool other than `default` named at `http` level also runs the [key index](#cache_purge_index) build as up to 4 tasks at once.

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
| `full` | Boolean | Sampled pending plus assigned count, without key index builds, has reached capacity |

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
| `files.bytes` | Integer / bytes | Estimated logical sizes of successfully unlinked files; for a purge served by `cache_purge_index`, the size the cache zone accounted for, 0 for a file it had not loaded |
| `responses.hit`, `responses.miss` | Integer / main requests | Core HIT and MISS decisions observed in log phase |
| `responses.hit_ratio` | Number / 0..1 | HIT / (HIT + MISS), or zero without either observation |
| `responses.by_class.<name>.hit`, `.miss` | Integer / main requests | HIT and MISS decisions of requests classified as `<name>` by `cache_purge_traffic_class`; a subset of `responses.hit` and `responses.miss` |
| `responses.by_class.<name>.hit_ratio` | Number / 0..1 | HIT / (HIT + MISS) of that class, or zero without either observation |
| `logical.invalidations` | Integer / decisions | Published generation invalidations, including duplicates and REFRESH decisions |
| `cleanup.scan_errors` | Integer / errors | Background metadata/open/read/close/allocation errors |
| `cleanup.retries` | Integer / passes | Additional passes scheduled because cleanup failed |
| `cleanup.exhausted` | Integer / tasks | Cleanup tasks retired after three failed retries |

`responses.by_class` appears only when `cache_purge_traffic_class` is configured, so existing replies are unchanged. It lists the names in directive order, for example `"by_class": { "bot": { "hit": 12, "miss": 3, "hit_ratio": 0.800000 } }`.

`cache.index` appears only when `cache_purge_index` keeps an index for this cache, for example `"index": { "state": "ready", "entries": 1024, "size": 1048576, "free": 917504, "builds": 1, "resets": 0, "dropped": 0, "generation": 0 }`. It is one snapshot taken under the index lock, and the error log names the cause of a `failed` state:

| Field | Type / unit | Meaning |
|---|---|---|
| `state` | String | `empty` before a build, `building`, `ready` while purges use it, `failed` after it ran out of memory or its build could not read the cache, `resetting` while a failed index is emptied |
| `entries` | Integer / keys | Keys in the index |
| `size` | Integer / bytes | Shared memory of the index |
| `free` | Integer / bytes | Whole free pages of that memory; partly used pages are not counted |
| `builds` | Integer / builds | Completed builds since the zone was created |
| `resets` | Integer / resets | Times the index was emptied to be rebuilt: after it ran full or its build failed, after a reload changed the temporary directories that walks skip, or, on Windows, when a reload reopened a mapping that older processes still held |
| `dropped` | Integer / keys | Entries reconciliation dropped because NGINX evicted or purged their file |
| `generation` | Integer | Advances with every reset; a purge that sees it change mid-sweep walks the directory instead |

The counters survive reloads and reset on restart.

`namespaces` lists the configured `cache_purge_namespace` entries, whichever cache this location selects, because the generation state of a namespace is shared by every cache path that uses it. Each entry is one consistent snapshot taken under that namespace's lock. Entries are sampled separately; the list is not a global snapshot:

| Field | Type / unit | Meaning |
|---|---|---|
| `name` | String | Namespace name, as it appears in the `p4:<name>:` prefix of a generation cache key |
| `epoch` | String / 10 digits | Epoch of the running namespace state; a full restart starts a new one |
| `baseline` | String / 16 lowercase hex digits | Live generation of every key that no rule has raised; a namespace-wide invalidation sets it to `serial` |
| `serial` | String / 16 lowercase hex digits | Sequence number starting at 1, advanced by every published invalidation in this epoch |
| `rules` | Boolean | `true` while an exact or prefix invalidation is active, until the next namespace-wide invalidation (shared-memory pressure can broaden an invalidation to the whole namespace as well) |

`baseline` and `serial` use the 16-digit form of the generation in a cache key, so they compare as plain strings. `namespaces_complete` is `false` when the list was cut short to fit the reply. Returned entries remain usable; treat a missing namespace as unknown. See [reading cache files in generation mode](OPERATIONS.md#reading-cache-files) for how to use these fields.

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

Disabled by default because each exact purge adds a full directory walk, unless `cache_purge_index` serves it. Enable it for multiple `Vary`/`gzip_vary` representations. The walk also runs when the primary entry is already absent. Wildcard and `purge_all` already cover variants. Exact Vary keys are case-sensitive and limited to 511 bytes; longer keys return `400 invalid_selector` before any deletion.

Generation invalidation covers every representation of the logical key without this option.

## `cache_purge_index`

```
Syntax:  cache_purge_index <size> [<zone>=<size> ...];
Default: -
Context: http
```

Keeps the key of every cached file in shared memory, one index per cache zone, so that a wildcard or `purge_all` purge, the `Vary` walk of `cache_purge_vary_aware` and the cleanup after a `cache_purge_namespace` invalidation look up the matching keys and delete those files instead of walking the cache directory. Its cost follows the number of files it matches, not the size of the cache.

`<size>` is the total. `<zone>=<size>` sets the share of one `keys_zone`, and the rest is divided among the other cache zones in proportion to their `keys_zone` sizes. Every share must be at least eight pages. An entry takes about 70 bytes plus its key, rounded up to a power of two; keys longer than 511 bytes are stored truncated.

- A key is recorded when an upstream response is about to be stored, for subrequests too, under both file names a `Vary` response may use. If the body then fails and leaves no cache file, the key is removed when the request ends, or by reconciliation if the index or the cache was still loading.
- After a start the index is built from the files on disk by a task in the purge queue. If NGINX has threads, it runs in the thread pool of the HTTP-level `cache_purge_thread_pool`: as one task in `default`, which `aio threads` uses unless it names a pool, and as up to 4 tasks at once in any other pool. There the entries of the cache directory are split into 16 parts by the last hex digit of their names: one first-level directory each with `levels=1:2`, 16 each with `levels=2`. A task reads one part and the next is queued when it ends, behind the work the pool already holds. Without `levels` each task lists the whole cache directory and reads only the files of its part, which is no faster than one task. Name a pool that `aio threads` does not use, so the build takes no threads from request processing. A reload keeps the index unless it changes its size, the size of the `keys_zone`, or the [temporary directories](OPERATIONS.md#temporary-directories) that walks skip; a reload that adds the index or changes any of these builds it once the processes from before the reload have exited. Until it is built, purges walk the directory as they do without it.
- Only files at their hashed path are indexed. Files elsewhere below the cache directory are never served by NGINX and are not purged through the index.
- While it runs, such a purge keeps the cache directory and each first-level directory it has visited open: at most 17 descriptors with `levels=1:2`, 257 with `levels=2`. It gives them up when the worker runs out of descriptors.
- During a [binary upgrade](https://nginx.org/en/docs/control.html#upgrade) both masters store files in the cache. Purges walk the directory until one of them has exited, and the index is then built again. Workers detect this by the `.oldbin` file next to the [`pid`](https://nginx.org/en/docs/ngx_core_module.html#pid) file. If they may not read it, they log an error and purges keep walking.
- Files that anything else adds to the cache directory are not indexed until the next build. Stop NGINX completely before starting another instance on the same directory.
- An index that runs out of memory, or whose build still cannot read the whole cache directory after its retries, logs a `crit` message, and purges of that cache walk the directory. After `cache_purge_index_reconcile` it is emptied and built again from the disk.
- Entries of files that NGINX has evicted or purged are dropped by reconciliation, see `cache_purge_index_reconcile`.

Wildcards match case-insensitively, as in the walk. The directive creates the purge queue zone. The build task does not count against `cache_purge_queue_size`, so it never delays the admission of a PURGE or REFRESH, nor the invalidation a namespace PURGE or REFRESH publishes on admission. A worker runs one queue task at a time, though: with one worker, cleanup admitted during a build runs after it, and the files of a wildcard PURGE outside a namespace are served until then.

## `cache_purge_index_reconcile`

```
Syntax:  cache_purge_index_reconcile <time>;
Default: 10m
Context: http
```

How often each key index is checked against its cache zone, and how long an index that ran out of memory or could not be built waits before it is rebuilt. A check drops the entries whose cache node is gone, or holds no file and is not in use, a few hundred per purge queue tick. Only for an entry that a purge was deleting does it look at the disk, and it keeps the entry while the file is still there because that deletion failed or was interrupted. It starts once the index is built and the cache loader has finished, because until then a missing node does not mean a missing file. Each check that drops entries logs how many at `notice`.

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Groups logical keys that share invalidation rules. Declare the namespace before using it in `cache_purge_key`. Its name must contain 1–32 ASCII letters, digits, `_` or `-`. The shared-memory size must be at least eight system memory pages; this allocation is separate from the cleanup queue.

The state directory stores small marker files that distinguish full restarts. Keep it outside cache and temporary directories, and retain it for as long as the cache may exist. Creating a marker exclusively prevents reuse of an existing restart identifier. Deleting these markers while keeping cache files can make stale versions reachable again. No fsync/power-loss durability is promised.

An ordinary reload retains the namespace state. Changing its size or path, or removing the namespace, requires a full restart.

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
