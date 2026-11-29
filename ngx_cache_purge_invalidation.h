#ifndef _NGX_CACHE_PURGE_INVALIDATION_H_INCLUDED_
#define _NGX_CACHE_PURGE_INVALIDATION_H_INCLUDED_

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

/* Generation state is separate from the task deduplication rbtree. */
typedef struct ngx_http_cache_purge_generation_s
    ngx_http_cache_purge_generation_t;

typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;

typedef struct ngx_http_cache_purge_namespace_s {
    ngx_str_t                           name;
    ngx_shm_zone_t                     *zone;
    ngx_path_t                         *state_path;
    ngx_pool_t                         *pool;
    ngx_http_cache_purge_generation_t  *shared;
    /*
     * Master-owned persistence registry entry (heap lifetime, survives
     * reloads).  Owns the verified state directory descriptor and the OFD
     * lock descriptor; workers and cache helpers hold none after their
     * init_process close-only abandonment.
     */
    ngx_http_cache_purge_persistence_t *registry;
    /*
     * Persistence health decided once per master run in generation_boot().
     * Immutable afterwards: workers inherit the flag, reload never re-runs
     * boot, and only a restart re-evaluates the environment.
     */
    ngx_uint_t                          persistence;
    ngx_uint_t                          degraded_reason;
    /*
     * Set when a runtime demote could not revoke durable state: the
     * precommitted running restore lease (written before the run accepted
     * its first mutation) is left in place, so no future boot can restore
     * mutations this run accepted but never committed.  Boot-time disables
     * never set this: they accepted no mutations, so the previous committed
     * state stays restorable.
     */
    ngx_flag_t                          quarantine;
} ngx_http_cache_purge_namespace_t;

#define NGX_CACHE_PURGE_LOGICAL_KEY_MAX  8096

/*
 * Flag that makes open() fail with ELOOP on a symbolic link.  Older nginx
 * releases do not define NGX_FILE_NOFOLLOW and some platforms lack
 * O_NOFOLLOW; there the flag is zero and callers rely on O_EXCL or fstat().
 */
#ifdef O_NOFOLLOW
#define NGX_CACHE_PURGE_OPEN_NOFOLLOW  O_NOFOLLOW
#else
#define NGX_CACHE_PURGE_OPEN_NOFOLLOW  0
#endif

/* Close-on-exec for publication descriptors that nginx does not set it on. */
#ifdef O_CLOEXEC
#define NGX_CACHE_PURGE_OPEN_CLOEXEC  O_CLOEXEC
#else
#define NGX_CACHE_PURGE_OPEN_CLOEXEC  0
#endif

/*
 * Opening a FIFO blocks until a peer appears, which would hang the master at
 * startup if one is planted at a state file name.  Regular files ignore the
 * flag; the descriptor is checked with fstat() right after the open.
 */
#ifdef O_NONBLOCK
#define NGX_CACHE_PURGE_OPEN_NONBLOCK  O_NONBLOCK
#else
#define NGX_CACHE_PURGE_OPEN_NONBLOCK  0
#endif

/* A rule allocation failed after the namespace was reset. */
#define NGX_CACHE_PURGE_NAMESPACE_FULL   -100

ngx_http_cache_purge_namespace_t *ngx_http_cache_purge_namespace_create(
    ngx_conf_t *cf, ngx_str_t *name, size_t size, const ngx_str_t *state_path);
ngx_int_t ngx_http_cache_purge_generation_key(ngx_http_request_t *r,
    ngx_http_cache_purge_namespace_t *ns, ngx_http_complex_value_t *expression,
    ngx_str_t *logical, ngx_str_t *encoded);
ngx_int_t ngx_http_cache_purge_generation_invalidate(
    ngx_http_cache_purge_namespace_t *ns, ngx_str_t *key, ngx_flag_t all, ngx_str_t *expected);
ngx_int_t ngx_http_cache_purge_generation_stale(
    ngx_http_cache_purge_namespace_t *ns, ngx_str_t *key);

ngx_int_t ngx_http_cache_purge_generation_current(
    ngx_http_cache_purge_namespace_t *ns, ngx_str_t *key, ngx_str_t *logical);

/*
 * Persistent namespace ownership belongs to the master lifecycle only.
 * Boot runs once after the shared zones are initialized; shutdown persists
 * the snapshot, removes the dirty marker and releases the state lock.
 * Both are no-ops after an nginx -t/-T configuration check.
 */
ngx_int_t ngx_http_cache_purge_generation_boot(ngx_cycle_t *cycle);
void ngx_http_cache_purge_generation_shutdown(ngx_cycle_t *cycle);
ngx_int_t ngx_http_cache_purge_generation_persist_early(ngx_cycle_t *cycle);
ngx_int_t ngx_http_cache_purge_generation_persist(
    ngx_http_cache_purge_namespace_t *ns);

/* Consistent copy of the namespace generation state, for status reporting. */
typedef struct {
    u_char      epoch[10];
    uint64_t    serial;
    uint64_t    baseline;
    uint64_t    full;
    uint64_t    committed_serial;
    ngx_flag_t  rules;
    ngx_flag_t  mutation_in_progress;
    ngx_flag_t  poisoned;
    ngx_uint_t  persistence;
    ngx_uint_t  degraded_reason;
} ngx_http_cache_purge_generation_view_t;

void ngx_http_cache_purge_generation_view(
    ngx_http_cache_purge_namespace_t *ns,
    ngx_http_cache_purge_generation_view_t *view);

/*
 * Persistence health of a namespace for one master run. A persistence
 * failure never aborts startup: the run is explicitly degraded instead and
 * the reason is exposed through the status view. Only a restart re-evaluates
 * the environment; in particular a degraded namespace never recovers at
 * runtime and a disabled one never starts caching again on its own.
 */
#define NGX_CACHE_PURGE_PERSISTENCE_ACTIVE    0
/* No snapshot restore/write, no state lock, no epoch marker, no watchdog
 * persistence for this run; the namespace still serves with an in-memory
 * epoch, so invalidation keeps working. */
#define NGX_CACHE_PURGE_PERSISTENCE_DEGRADED  1
/* No safe new epoch could be established: the namespace cache is disabled
 * and every request passes through to the origin without reading or
 * writing cache entries. */
#define NGX_CACHE_PURGE_PERSISTENCE_DISABLED  2

/* Why a namespace runs without full persistence; shown in the status view. */
#define NGX_CACHE_PURGE_DEGRADED_NONE              0
#define NGX_CACHE_PURGE_DEGRADED_SAME_UID          1
#define NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY   2
#define NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE  3
#define NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION   4
#define NGX_CACHE_PURGE_DEGRADED_SNAPSHOT_IO       5
#define NGX_CACHE_PURGE_DEGRADED_NO_ENTROPY        6
#define NGX_CACHE_PURGE_DEGRADED_WATCHDOG          7
#define NGX_CACHE_PURGE_DEGRADED_PARENT_DIRECTORY  8
#define NGX_CACHE_PURGE_DEGRADED_CONTROL_DIRECTORY 9

ngx_uint_t ngx_http_cache_purge_namespace_persistence(
    ngx_http_cache_purge_namespace_t *ns);
ngx_flag_t ngx_http_cache_purge_namespace_bypassed(
    ngx_http_cache_purge_namespace_t *ns);
void ngx_http_cache_purge_namespace_demote(
    ngx_http_cache_purge_namespace_t *ns, ngx_uint_t reason);
ngx_flag_t ngx_http_cache_purge_persistence_active(ngx_array_t *namespaces);

#endif
