# What the v4 tests cover

The suite checks the main v4 workflows, but it does not prove complete coverage.
There is no collected line/branch coverage percentage. A passing helper test is
not the same as a passing HTTP request through a real NGINX worker. A green CI
run covers only the versions, build options and cases selected for that run.

The missing-ETag runtime cases expose an upstream NGINX zero-length `memcpy`
nonnull diagnostic under UBSan, recorded as a narrowly scoped TODO. See
[sanitizer details](TESTING.md#additional-v4-regression-cases).

Use this map when deciding which checks a change needs. Commands and the CI
matrix are in [the testing guide](TESTING.md).

| Behavior | Existing evidence | Limits |
|---|---|---|
| Exact, prefix and full PURGE | `basic.t`, `background_queue.t`, `purge_runtime.t`: real cache files, HIT/MISS, missing entries, Vary and both configuration forms; `basic.t` also covers exact PURGE of cached upstream errors (`error_page`, 502) and of an expired file under one | Proxy has the broadest runtime coverage. FastCGI/SCGI/uWSGI now exercise real local origins, native cache fills, exact/prefix PURGE and generation keys; their full Vary/reload/failure matrix is not duplicated |
| Generation keys | `generation_main.c`: exact/prefix/namespace rules, selector bounds, allocation pressure, reclamation, counter saturation, the staged mutation with its commit evidence and conditional invalidation; `mutation_evidence_main.c`: the snapshot evidence gate; `purge_runtime.t`: late writes, shared namespaces across two cache paths, reload, restart epoch and deferred deletion | Power-loss behavior is not qualified; fsync durability is not promised |
| Namespace persistence | `persistence_registry_main.c`: registry identity, phase transitions, close-only descriptor abandonment by a forked child, staged rollback; `purge_runtime.t`: graceful restore, unclean-shutdown rotation, same-UID and worker-user trust decisions, state-directory owner and mode, links and FIFOs at the snapshot and lock names, second-master exclusion and successor restore in both daemon modes, workers and helpers abandoning descriptors, aliased directories refused with rollback, no-entropy pass-through before any state write, untrusted lineage parent and control directory, the operator reset boundary, contradictory lineage/snapshot states and malformed snapshots refused loudly, `nginx -t`/`-T` purity, runtime demotes | Linux only, with the test image's root master and `nobody` workers; rootless or unprivileged real-process runs, a real binary upgrade with two masters, state shared between module versions, network filesystems and large warm caches are not covered |
| Shutdown snapshots and mutation evidence | `purge_runtime.t`: the four early/final outcomes, SIGKILL at the serial, trie, publication and reset steps of a mutation, a late PURGE after the freeze rejected, committed invalidations surviving a restart, a foreground reload handing the watchdog to the newest cycle, consecutive reloads keeping one watchdog thread, the loud status shape; `watchdog_real_main.c` (native, real thread): no join under the mutex, bounded mask retry with the `exit(2)` observation, the `-t/-T` guard; `daemon_watchdog_main.c`: a daemonized master starts no watchdog; `generation_main.c`: a cycle planted in a rule trie fails the snapshot walk boundedly and leaves the committed snapshot untouched | Timing-based on one image; a kill during every possible commit window is not covered and arbitrary SIGKILL recovery is not claimed; a worker killed while holding a shared mutex is not recovered |
| Native cache policies | `purge_runtime.t`: lock owner/timeout/age, 503 stale fallback, minimum-use warmup and bypass/no-store separation for all four upstream protocols; proxy 304 revalidation and background updating across PURGE | These are selected interactions, not the complete directive cross-product; see the [directive map](PERFORMANCE.md#directive-coverage-map) |
| Vary publication | Proxy tests populate 66 representations across two axes in legacy and generation modes, repeat after reload, retain case/prefix neighbors, and finish a held body after generation cleanup | Gateway-specific Vary, changing axes, `Vary: *` and index-loss behavior need separate scenarios; v4 has no variant index |
| Queue and overload | `queue_state_main.c`, `batch_scheduler_main.c`, `purge_runtime.t`: pending/running deduplication, replay, capacity, waiting, disconnect and batch pauses | No live multi-stream HTTP/2 or HTTP/3 pressure/disconnect test |
| Retry and worker lifecycle | Helper-injected allocation/submission/scan failures; live reload, graceful exit and worker termination in `purge_runtime.t` | Killing a process during every possible slab/list mutation is not tested; the queue is not a durable or crash-transactional journal |
| File safety | `cache_entry_main.c`, directory/path fixtures and runtime walks: header layout, key/CRC/hash bounds, short reads, temporary paths, links and replacement races | Real filesystems, mount types, permission failures and storage faults are not an exhaustive matrix; BSD has no native CI job |
| Snapshot validation and publication | `snapshot_validate_main.c`: every committed-format contract (header, namespace identity, counters, rule kind, key length, generation relationships, duplicates, exact length) through the temporary model, with allocation-failure cleanup; `snapshot_fuzz_main.c`: a seeded mutation fuzz over the same validator, 200,000 mutants of five valid images with the CRC mostly resealed, every accepted model committed and its lookups checked against an independent reference, every refusal named and logged once; `state_publish_main.c`: the ordered publication windows (exclusive create, write -- including zero-progress and short-then-zero writes, file fsync, close, rename, directory fsync) under syscall fault injection with honest counters; `snapshot_load_main.c`: boot-time load under fstat/fstat64 and read faults with hit, bounded-buffer and descriptor-cleanup evidence; `purge_runtime.t`: the malformed-snapshot corpus refused loudly and rotated, publication failure windows preserving dirty evidence, snapshot fstat/read faults refusing the restore, the fdopendir and real readdir/readdir64 iteration failures kept distinct (the latter warns loudly, preserves service and cleans up later), stale temporary sweep, and a failed-commit restart chain proving no resurrection | Power-loss durability itself is not qualified; the fault injection names each window but does not exhaust errno values per syscall |
| REFRESH decisions | `purge_runtime.t`: weak ETag, date-only/both/missing validators, unchanged file metadata on 304, 200/404/410, redirects, origin errors, transport failure, Vary, URI/query mapping, late-probe races, deadlines, disconnect and more than 32 entries; `refresh_completion_main.c`: terminal callback state | The production credit helper is tested at the 16-probe boundary, under lock contention, on release and dead/orphan-owner recovery. Sustained multiworker saturation, disconnect during an active scan and directory churn during pagination still need stress tests |
| REFRESH profile isolation | `purge_runtime.t`: in-flight refill versus a ready candidate; dynamic/empty Host, forwarding of headers/body, cache on, error interception, wrong method, public target, missing validator expressions, dynamic representation headers and internal redirects | Tests assert that rejected profiles send no origin HEAD and leave a HIT usable; correct origin/representation mapping remains the administrator’s responsibility |
| HTTP result contract | `basic.t`, `config.t`, `purge_runtime.t`: JSON defaults, ignored legacy flags, `200`/`202`/`204`, problem details, header/body agreement, escaping, binary keys, method/access errors, malformed/duplicate cursors and live PURGE/REFRESH scan faults | Not every terminal result has a live fault-injection test. In particular, `delete_failed` and `internal_error` still lack live HTTP fault-injection cases |
| Builds and platforms | Strict GNU89 GCC/Clang and feature guards; real core metadata layouts; native macOS; MSVC x86/x64 build and selected Windows runtime cases | The real-process persistence path (OFD locks, descriptor-relative backend) is exercised only by the Linux container suites; the macOS job runs the native fixtures that need neither GNU ld `--wrap` nor the Linux lock backend, and runs the runtime suite without the subtests that need a trusted namespace, because its runner is neither root nor Linux; neither macOS nor Windows is part of the verification record for this design. No dynamic-module load/ABI matrix, native BSD run, or claim that every intermediate NGINX release is tested |
| Traffic class counters | `config.t` (directive grammar, limits, context, warning); `traffic_class_bind` native fixture (slot stability, refusal, no slot consumed); `shm_zone_guard_main.c` (layout fingerprint, other-version refusal); `queue_state_main.c` (stride, snapshot, scoping, saturation); `purge_runtime.t` (class subsets of totals, map variable, absent directive, reload reorder/drop/re-add, refused reload, status budget) | A reload that fails after the zone is attached (a listener that cannot be bound) is exercised in `purge_runtime.t`. Refusal of a zone of another version is checked against a synthetic zone (`shm_zone_guard_main.c`); a real two-binary v7-to-v8 upgrade is not automated |
| Memory and performance | ASan/UBSan; Linux LSan controls; optional extended Valgrind; memory/load smoke suites; manual [Actions experiment](PERFORMANCE.md) with real cache files, raw responsiveness probes, worker snapshots and ABI/stack reports | Measurements exist only after a run. Closed-loop probes do not establish offered-load tail latency; no sustained RSS/FD ceiling, multi-day soak or production throughput guarantee |

Paths ending in `.c` above refer to [test fixtures](fixtures/).
The corresponding [native helper runner](native_helpers.t) compiles
production helper bodies with controlled inputs; it does not replace the live
[runtime suite](purge_runtime.t).

## Interpreting failures

A failed image build means its tests did not run. A failed `CI` gate can be the
consequence of one earlier job; it is not a second module defect. Read the first
failing assertion and its prerequisites before changing production behavior.

For example, the REFRESH profile test must first establish a current cache
entry. After a `410`-driven invalidation, one completed GET is not proof that
NGINX has finished publishing its cache file. An empty REFRESH result then says
there was no current candidate; it says nothing about profile validation.
The tests now wait for HIT and exercise blocked refill separately from unsafe
profiles. They retain the expected rejection and diagnostic checks.

## Remaining qualification work

Before relying on a specific untested deployment path, add an observable
end-to-end case for it. The highest-value gaps are HTTP/2/3 concurrency, the
missing HTTP error cases, protocol-specific Vary/reload failures, REFRESH budget
and scan-cancellation stress, and dynamic-module loading. For persistence they
are the real-process trust matrix (root/different-UID, rootless same-UID, daemon
on/off, single-process, binary upgrade, SIGKILL timing) and the large
warm-cache restart: the suite does not measure native cache-loader recovery
time, HIT/MISS behavior or origin request amplification during and after a
restart, so no statement about origin load at production scale follows from
it. One manual measurement of a warm restart is quoted in the
[operations guide](../docs/OPERATIONS.md#origin-load).
Storage-specific soak and failure testing belongs to the target deployment as
well.

The cache-manager callback fixture is a compatibility prototype. It does not
mean v4 has a production tag index or a cache-loader indexing backend; those
features are not implemented and are not included in this coverage map.
