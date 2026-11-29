#ifndef _NGX_CACHE_PURGE_PERSISTENCE_H_INCLUDED_
#define _NGX_CACHE_PURGE_PERSISTENCE_H_INCLUDED_

#include <ngx_config.h>
#include <ngx_core.h>

/*
 * The only supported lock backend is the Linux open-file-description lock:
 * it is anchored to the descriptor, forked workers and helpers inherit only
 * a reference, and closing every inherited descriptor releases nothing the
 * master still holds.  Legacy process-associated fcntl locks are never
 * substituted silently: without an OFD backend a namespace simply runs the
 * explicit non-persistent degraded path.
 */
#if !defined(NGX_WIN32) && defined(__linux__) && defined(F_OFD_SETLK)
#define NGX_CACHE_PURGE_HAVE_OFD_LOCK  1
#else
#define NGX_CACHE_PURGE_HAVE_OFD_LOCK  0
#endif

typedef struct ngx_http_cache_purge_namespace_s
    ngx_http_cache_purge_namespace_t;
typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;

/*
 * Explicit lifecycle phases of the master-owned persistence registry.
 * Transitions are enforced by ngx_http_cache_purge_persistence_transition():
 *
 *   NEW -> VERIFIED -> LOCKED -> ACTIVE -> FINALIZING -> RELEASED
 *                    \-> FAILED (rollback, terminal for this boot)
 *   ACTIVE -> POISONED (degraded run: deliberately owns no lock and no
 *            restorable state; still a legal reload attachment point)
 *
 * A reload only attaches to an entry; it never re-runs verification,
 * re-acquires locks or replaces descriptors.
 */
typedef enum {
    NGX_CACHE_PURGE_REGISTRY_NEW = 0,
    NGX_CACHE_PURGE_REGISTRY_VERIFIED,
    NGX_CACHE_PURGE_REGISTRY_LOCKED,
    NGX_CACHE_PURGE_REGISTRY_ACTIVE,
    NGX_CACHE_PURGE_REGISTRY_FINALIZING,
    NGX_CACHE_PURGE_REGISTRY_RELEASED,
    NGX_CACHE_PURGE_REGISTRY_FAILED,
    NGX_CACHE_PURGE_REGISTRY_POISONED
} ngx_http_cache_purge_persistence_phase_t;

/*
 * Master-process lifetime registry entry, deliberately allocated from the
 * process heap and never from a cycle pool: its identity, descriptors and
 * dirty/poisoned evidence survive every reload until the final master exit.
 * The descriptor backend anchors state_dir_fd to the verified state
 * directory (device/inode recorded at verification); state_lock_fd is the
 * OFD-locked lock file (device/inode recorded so aliases are detectable).
 * Workers, the cache manager and the cache loader hold no references after
 * their init_process close-only abandonment.
 */
struct ngx_http_cache_purge_persistence_s {
    ngx_http_cache_purge_persistence_t  *next;
    ngx_str_t                            identity;
    void                                *shared;
    ngx_fd_t                             state_dir_fd;
    ngx_fd_t                             state_lock_fd;
    uint64_t                             dev;
    uint64_t                             ino;
    uint64_t                             lock_dev;
    uint64_t                             lock_ino;
    uint64_t                             cookie;
    void                                *plan;
    uint32_t                             dir_mode;
    u_char                               epoch_name[11];
    /*
     * SHA-1 over "namespace name + committed snapshot bytes", computed by
     * the persist path from the same serialization buffer it wrote, so the
     * shutdown commit never has to reopen the snapshot through any path.
     */
    u_char                               snapshot_digest[20];
    ngx_http_cache_purge_persistence_phase_t  phase;
    ngx_flag_t                           persistent;
    ngx_flag_t                           restore_valid;
    ngx_flag_t                           boot_dirty;
    ngx_flag_t                           snapshot_digest_valid;
    ngx_flag_t                           dir_created;
    ngx_flag_t                           dir_mode_changed;
    ngx_flag_t                           lock_created;
    ngx_flag_t                           running_created;
    ngx_flag_t                           epoch_created;
};

ngx_http_cache_purge_persistence_t *
ngx_http_cache_purge_persistence_acquire(
    ngx_http_cache_purge_namespace_t *ns, ngx_log_t *log);

/*
 * Close only this forked process's inherited descriptors.  This never
 * explicitly unlocks, removes markers, or changes master lifecycle
 * evidence: descriptor closure is the whole operation.  Processes that own
 * the persistence control plane (the daemon or foreground master, and the
 * single-process nginx) never call this.
 */
ngx_int_t ngx_http_cache_purge_persistence_abandon(ngx_log_t *log);

ngx_int_t ngx_http_cache_purge_persistence_transition(
    ngx_http_cache_purge_persistence_t *persistence,
    ngx_http_cache_purge_persistence_phase_t expected,
    ngx_http_cache_purge_persistence_phase_t next);

#endif
