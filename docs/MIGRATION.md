# Migrating to v4

## Queue and status changes

Deploy changes to the shared-memory layout with a full restart. Existing method/ACL syntax and protocol handlers remain available. HTTP behavior changes in v4: JSON is the default, result codes are shared by headers/bodies, misses return `200 no_match`, and `cache_purge_legacy_status` warns and is ignored. Update clients using the [HTTP migration notes](HTTP_RESPONSES.md#migration-from-v2v3). Queue capacity now includes assigned tasks; overload waits for admission and then returns `202`, instead of running a request-bound walk. Active duplicates may schedule a replay in the same task allocation.

Status adds fields while retaining existing field names. `requests.overflow` now counts admission waiters. Metrics are approximate and use 64-bit cumulative counters. A threaded build automatically registers `default` when referenced; use a named pool to isolate purge I/O. Status-only configurations allocate SHM.

Generation invalidation and REFRESH are explicit opt-ins in v4.0. Bind `cache_purge_key` and use `$cache_purge_key` as the entire native cache key in every participating location. This changes physical filenames; existing legacy files are cold and remain for core expiry or an explicit legacy cleanup. Keep state markers with the cache. Existing PURGE locations do not gain REFRESH.

<a id="enabling-namespace-persistence"></a>

## Enabling namespace persistence

Generation keys are opt-in (see above). Persisting a namespace's epoch and rules across graceful restarts is a further opt-in with prerequisites. The contract is in [generation-key operation](OPERATIONS.md#generation-invalidation); the reference is in [directives](DIRECTIVES.md#cache_purge_namespace).

1. Run the master and its workers as different users. A root master with `user nobody;` (or any other worker user) qualifies. A non-root master, `user root` and rootless nginx do not: such a run never restores or publishes a snapshot, and there is no opt-in. It runs non-persistent (`degraded_reason: same-uid`) only while the lineage record can be revoked, i.e. while the parent of the state directory is owned by the master and not writable by group or others; otherwise its cache is disabled and requests pass through with the same reason. Only Linux provides the required lock and descriptor backends.
2. Prepare the parent of the state directory. It must be owned by the master user and not writable by group or others, because the lineage record is written next to the directory. For a root master and the state directory `/var/lib/nginx/cache-purge`:
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   The master creates the state directory itself with mode `0700` when it is missing. If an older release left it owned by the worker user, give it back once: `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. A mounted volume must present the same ownership to the master.
3. Prepare the control directory location. The module creates `/var/lib/ngx-cache-purge` with mode `0700` on first use; its parent (`/var/lib`) must be owned by the master user and not writable by group or others, and the location must be writable by the master. In a container, make sure it is not a read-only or worker-owned mount. If a lease cannot be published there, the namespace cache is disabled (`control-directory`).
4. Keep the directory local. Network filesystems, and a state directory shared between hosts or between different module versions, are outside the trusted guarantee.
5. Declare the namespace, bind it with `cache_purge_key`, use `$cache_purge_key` as the native cache key and start nginx. Check the log and the status reply: a healthy namespace shows no `persistence` field. The first start is a cold start by definition, because no snapshot exists yet.
6. Stop nginx gracefully so that the first snapshot is committed, then start again: the status reply keeps the same `epoch` and untouched entries are HIT again. An unclean shutdown, a kill before the snapshot completed, or a degraded run rotates the epoch on the next start, and every entry is a MISS again.

A reload never re-evaluates the environment: changing the worker user or fixing a directory takes effect only after a full restart. Changing the namespace size, path or name requires a full restart anyway.

Behavior that comes with the persistence build: PURGE and REFRESH answer `500 cache_unavailable` while a namespace cache is disabled; invalidations that arrive after a shutdown snapshot has started are rejected, the client gets no success response and the log names the rejection; and `namespaces[].epoch` in the status reply is kept across a clean trusted restart instead of changing on every full restart. See [HTTP responses](HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

## Resetting and recovering namespace state

The module never deletes a snapshot or a lineage record, and it cannot detect a complete rollback performed outside the assumed boundary. A reset is therefore an operator action with a defined boundary:

| Action | Effect |
|---|---|
| Delete only the state files (`<hex(name)>.state`, markers, epoch files) or only the lease record | The old snapshot is never restored: the next start is cold, writes a fresh snapshot and lease, and warm restarts resume after its own clean commit |
| Delete the state files and the lease record, or configure a genuinely fresh state path | Everything is reset immediately: the next start is a silent cold start |
| Repair permissions only | Not a recovery. Automatic restore trusts a repaired path again; after any violation use one of the rows above |

Use the reset when the state directory, its parent, the control directory or an ancestor was writable by an attacker or by the worker user at any time; when a worker was compromised, even if no attacker ever wrote the state directory, because the rules live in shared memory and the next clean shutdown persists whatever a hostile worker changed there; when a snapshot or lineage record was replaced outside the module; after a degraded run when no old state may remain; before upgrading back to a build with persistence after a build without it has run (see [rolling back](#rolling-back)); or when the log names a refused restore and a clean state is preferred over waiting for the next clean commit.

A refused or degraded start is never a reason to clear the NGINX cache directory: cache files are keyed by the epoch, so a rotated epoch makes them unreachable on its own, and they expire through the normal cache manager.

<a id="binary-upgrade"></a>

## Binary upgrades

A master that starts while the previous one is still alive finds the state lock held and disables the cache of every persistent namespace for its whole life, with the reason `lock-contention`: requests pass through to the origin and PURGE and REFRESH answer `500 cache_unavailable`. Nothing re-enables the cache at runtime; neither a reload nor the exit of the old master changes that. After a binary upgrade (`USR2`) restart nginx completely to get the cache back. A master that starts only after the previous one has exited restores normally, which is what an ordered stop and start does.

<a id="rolling-back"></a>

## Rolling back

A build without namespace persistence leaves the state directory untouched. If such a build runs on a cache that this build persisted and you upgrade again later, the last clean snapshot is restored as it was. Its epoch makes every cache file from before the rollback reachable again, including objects that were purged while the other build was running, because that build could not record those purges. Reset the state before upgrading back: delete the state files and the lease record, or configure a fresh state path. The next start is then a cold start with a new epoch.

## From the original FRiCKLE module

The method/access-list and zone/key forms remain available. Missing entries return `200 no_match`. Remove `cache_purge_legacy_status` and update clients for the [v4 HTTP contract](HTTP_RESPONSES.md). To opt in to background processing, add:

```nginx
http {
    cache_purge_background_queue on;
}
```

## From nginx-selective-cache-purge-module

Replace the module. Background queue functionality is now built in. Map your previous queue parameters to `cache_purge_queue_size`, `cache_purge_batch_size`, and `cache_purge_throttle_ms`.
