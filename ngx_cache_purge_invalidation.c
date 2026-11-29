/*
 * Copyright (C) 2026, Denys Denysov
 * Distributed under the same BSD license as ngx_cache_purge_module.c.
 */
#include <ngx_config.h>
#include "ngx_cache_purge.h"

#if (NGX_HTTP_CACHE)

#if !(NGX_WIN32)
#include <unistd.h>
#if (NGX_LINUX) || defined(__linux__)
#include <sys/random.h>
#endif
#endif

#include <ngx_sha1.h>

extern ngx_module_t ngx_http_cache_purge_module;

typedef struct ngx_http_cache_purge_rule_s ngx_http_cache_purge_rule_t;
struct ngx_http_cache_purge_rule_s {
    ngx_http_cache_purge_rule_t  *child, *sibling, *allocated;
    uint64_t                     generation;
    u_char                       byte;
};

struct ngx_http_cache_purge_generation_s {
    ngx_uint_t                   version;
    ngx_flag_t                   draining;
    uint64_t                     serial, baseline, full;
    u_char                       epoch[10];
    /*
     * Mirror of the namespace persistence mode and degraded reason.  Boot
     * decides them once per run; a reload never re-evaluates, it inherits
     * them from here so a degraded or disabled namespace can never silently
     * resume persistence or caching.
     */
    ngx_uint_t                   persistence;
    ngx_uint_t                   degraded_reason;
    ngx_uint_t                   quarantine;
    ngx_str_t                    state_path;
    ngx_http_cache_purge_rule_t  *exact, *prefix, *allocated, *tail, *garbage;
};

/*
 * Namespace state that outlives a worker: the epoch, the generation
 * counters and the rule trie.  Losing them on a full restart resets every
 * key to the baseline generation, which makes all existing cache files
 * unreachable.  Persisting them keeps the reachable set identical while
 * still leaving invalidated files unreachable, because their generation
 * stays below the restored value.
 *
 * The snapshot is written as soon as a shutdown signal is observed and again
 * on final exit.  A run killed before a successful snapshot leaves the
 * "running" marker behind, and the next start rotates the epoch instead of
 * trusting a stale snapshot.
 */
typedef struct ngx_http_cache_purge_snapshot_s ngx_http_cache_purge_snapshot_t;
struct ngx_http_cache_purge_snapshot_s {
    ngx_http_cache_purge_snapshot_t   *next;
    ngx_http_cache_purge_namespace_t  *ns;
    ngx_str_t                         logical, encoded;
};

typedef struct {
    ngx_http_request_t               *request;
    ngx_http_cache_purge_snapshot_t  *snapshots;
    ngx_flag_t                        evaluating;
} ngx_http_cache_purge_generation_request_t;

/* Set once the master has acquired every namespace state lock. */
static ngx_flag_t ngx_cache_purge_state_booted;

static void ngx_http_cache_purge_generation_reset(
    ngx_http_cache_purge_generation_t *state);


/* -- persisted namespace state ----------------------------------------- */

/*
 * Namespace state that outlives a worker: the epoch, the generation
 * counters and the rule trie.  Losing them on a full restart resets every
 * key to the baseline generation, which makes all existing cache files
 * unreachable.  Persisting them keeps the reachable set identical while
 * still leaving invalidated files unreachable, because their generation
 * stays below the restored value.
 *
 * The snapshot is written as soon as a shutdown signal is observed and again
 * on final exit.  A run killed before a successful snapshot leaves the
 * running marker behind, and the next start rotates the epoch instead of
 * trusting a stale snapshot.
 *
 * Every artifact is namespace-specific: a state directory may be shared by
 * several namespaces, and they must not overwrite each other.
 */
#define NGX_CACHE_PURGE_STATE_SUFFIX   "state"
#define NGX_CACHE_PURGE_TMP_SUFFIX     "tmp"
#define NGX_CACHE_PURGE_RUNNING_SUFFIX "running"
#define NGX_CACHE_PURGE_LOCK_NAME      ".lock"
#define NGX_CACHE_PURGE_STATE_MAGIC    0x4e435047u  /* "NCPG" */
#define NGX_CACHE_PURGE_STATE_VERSION  2
#define NGX_CACHE_PURGE_NAMESPACE_VERSION  7
#define NGX_CACHE_PURGE_STATE_MAX      (64 * 1024 * 1024)
#define NGX_CACHE_PURGE_STATE_HEADER   64
#define NGX_CACHE_PURGE_STATE_CRC      56

typedef ngx_int_t (*ngx_http_cache_purge_rule_visit_pt)(void *ctx,
    const u_char *key, size_t len, uint64_t generation);

typedef struct {
    ngx_http_cache_purge_rule_t  *node;
    size_t                        depth;
} ngx_http_cache_purge_rule_frame_t;

typedef struct {
    u_char      *p;
    uint64_t     size;
    ngx_uint_t   count;
    u_char       kind;
} ngx_http_cache_purge_rule_write_t;


static u_char *
ngx_http_cache_purge_put32(u_char *p, uint32_t v)
{
    *p++ = (u_char) (v >> 24);
    *p++ = (u_char) (v >> 16);
    *p++ = (u_char) (v >> 8);
    *p++ = (u_char) v;
    return p;
}


static u_char *
ngx_http_cache_purge_put64(u_char *p, uint64_t v)
{
    p = ngx_http_cache_purge_put32(p, (uint32_t) (v >> 32));
    return ngx_http_cache_purge_put32(p, (uint32_t) v);
}


static uint32_t
ngx_http_cache_purge_get32(const u_char *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
           | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}


static uint64_t
ngx_http_cache_purge_get64(const u_char *p)
{
    return ((uint64_t) ngx_http_cache_purge_get32(p) << 32)
           | ngx_http_cache_purge_get32(p + 4);
}


/*
 * Iterative pre-order walk over one rule trie.  An explicit frame array
 * keeps the stack bounded by the longest stored selector, which can reach
 * the logical key limit, so recursion is not safe here.
 */
static ngx_int_t
ngx_http_cache_purge_rule_walk(ngx_http_cache_purge_generation_t *state,
    ngx_http_cache_purge_rule_t *root, u_char *path, size_t capacity,
    ngx_http_cache_purge_rule_visit_pt visit, void *ctx, ngx_log_t *log)
{
    ngx_http_cache_purge_rule_frame_t  *frames, *frame;
    ngx_http_cache_purge_rule_t        *node;
    size_t                              depth, sp;
    ngx_int_t                           rc;

    if (root == NULL) {
        return NGX_OK;
    }

    frames = ngx_alloc((capacity + 2) * sizeof(*frames), log);
    if (frames == NULL) {
        return NGX_ERROR;
    }

    frames[0].node = root;
    frames[0].depth = 0;
    sp = 1;

    for ( ;; ) {
        if (sp == 0) {
            break;
        }

        frame = &frames[sp - 1];
        node = frame->node;

        if (node == NULL) {
            sp--;
            continue;
        }

        frame->node = node->sibling;
        depth = frame->depth;

        if (depth >= capacity) {
            ngx_free(frames);
            return NGX_ERROR;
        }

        path[depth] = node->byte;

        if (node->generation > state->baseline) {
            rc = visit(ctx, path, depth + 1, node->generation);
            if (rc != NGX_OK) {
                ngx_free(frames);
                return rc;
            }
        }

        if (node->child != NULL) {
            if (sp + 1 >= capacity + 2) {
                ngx_free(frames);
                return NGX_ERROR;
            }
            frames[sp].node = node->child;
            frames[sp].depth = depth + 1;
            sp++;
        }
    }

    ngx_free(frames);
    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_rule_write(void *data, const u_char *key, size_t len,
    uint64_t generation)
{
    ngx_http_cache_purge_rule_write_t *ctx = data;

    if (ctx->size > NGX_CACHE_PURGE_STATE_MAX) {
        return NGX_ERROR;
    }

    ctx->size += 1 + 2 + 8 + len;
    ctx->count++;

    if (ctx->p == NULL) {
        return NGX_OK;
    }

    *ctx->p++ = ctx->kind;
    *ctx->p++ = (u_char) (len >> 8);
    *ctx->p++ = (u_char) len;
    ctx->p = ngx_http_cache_purge_put64(ctx->p, generation);
    ngx_memcpy(ctx->p, key, len);
    ctx->p += len;

    return NGX_OK;
}


/*
 * Hex-encode the namespace name: it is case-sensitive, but the state
 * directory may live on a case-insensitive filesystem.
 */
static size_t
ngx_http_cache_purge_state_token(ngx_http_cache_purge_namespace_t *ns,
    u_char *token)
{
    static const u_char  hex[] = "0123456789abcdef";
    size_t         i;

    for (i = 0; i < ns->name.len; i++) {
        token[i * 2] = hex[ns->name.data[i] >> 4];
        token[i * 2 + 1] = hex[ns->name.data[i] & 0x0f];
    }

    return ns->name.len * 2;
}


static ngx_int_t
ngx_http_cache_purge_state_path(ngx_http_cache_purge_namespace_t *ns,
    const char *suffix, ngx_pid_t pid, u_char *buf, size_t size)
{
    u_char  token[65];
    size_t  len;
    u_char *p;

    len = ngx_http_cache_purge_state_token(ns, token);

    if (pid == 0) {
        p = ngx_snprintf(buf, size, "%V/%*s.%s", &ns->state_path->name,
                         len, token, suffix);
    } else {
        p = ngx_snprintf(buf, size, "%V/%*s.%P.%s", &ns->state_path->name,
                         len, token, pid, suffix);
    }

    if (p == buf + size) {
        return NGX_ERROR;
    }

    *p = '\0';
    return NGX_OK;
}


/*
 * A rename or a marker creation is only durable once the directory entry
 * itself is on disk.  Without this sync a power loss can leave an older
 * snapshot with no running marker, which would restore stale rules.
 */
static ngx_int_t
ngx_http_cache_purge_sync_state_dir(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_WIN32)
    (void) ns;
    return NGX_OK;
#else
    u_char    path[NGX_MAX_PATH + 1];
    ngx_fd_t  fd;
    ngx_int_t rc;

    if (ns->state_path->name.len + 1 > sizeof(path)) {
        return NGX_ERROR;
    }

    ngx_memcpy(path, ns->state_path->name.data, ns->state_path->name.len);
    path[ns->state_path->name.len] = '\0';

    fd = ngx_open_file(path, NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot open state directory \"%s\"",
                      path);
        return NGX_ERROR;
    }

    rc = fsync(fd) == -1 ? NGX_ERROR : NGX_OK;

    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        rc = NGX_ERROR;
    }

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot sync state directory \"%s\"",
                      path);
    }

    return rc;
#endif
}


/*
 * open(O_NOFOLLOW) on a symbolic link fails with ELOOP on Linux, macOS and
 * the other POSIX systems, with EMLINK on FreeBSD and with EFTYPE on NetBSD.
 * On Windows the C library errno values collide with system error codes, so
 * no link is ever reported there.
 */
static ngx_flag_t
ngx_http_cache_purge_open_refused_link(ngx_err_t err)
{
#if (NGX_WIN32)
    (void) err;
    return 0;
#else
    if (err == NGX_ELOOP) {
        return 1;
    }
#ifdef EMLINK
    if (err == EMLINK) {
        return 1;
    }
#endif
#ifdef EFTYPE
    if (err == EFTYPE) {
        return 1;
    }
#endif
    return 0;
#endif
}


/*
 * One process-wide lock per state directory.  fcntl record locks are owned
 * by the process, not the descriptor, so forked workers inheriting the
 * descriptor cannot keep the lock after the master exits.  flock on the
 * directory itself would outlive the master through those inherited fds.
 * A failure sets *reason for the degraded boot that follows: without a
 * trustworthy lock there is no exclusive ownership of the state files.
 */
static ngx_int_t
ngx_http_cache_purge_state_lock(ngx_http_cache_purge_namespace_t *ns,
    ngx_uint_t *reason)
{
#if (NGX_WIN32)
    ns->lock_fd = NGX_INVALID_FILE;
    return NGX_OK;
#else
    u_char      path[NGX_MAX_PATH + 1];
    u_char     *p;
    ngx_fd_t    fd;
    ngx_file_info_t  fi;
    struct flock fl;

    if (ns->state_path->name.len + sizeof("/" NGX_CACHE_PURGE_LOCK_NAME)
        > sizeof(path))
    {
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }
    p = ngx_snprintf(path, sizeof(path) - 1, "%V/%s",
                     &ns->state_path->name, NGX_CACHE_PURGE_LOCK_NAME);
    *p = '\0';

    /* A link at the lock name must not redirect the open or the lock. */
    fd = ngx_open_file(path,
                       NGX_FILE_RDWR|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot open namespace lock \"%s\"; "
                      "running the namespace non-persistent for this run",
                      path);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR || !ngx_is_file(&fi)) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: namespace lock \"%s\" is not a "
                      "regular file; running the namespace non-persistent "
                      "for this run", path);
        (void) ngx_close_file(fd);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }

    ngx_memzero(&fl, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;

    if (fcntl(fd, F_SETLK, &fl) == -1) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: namespace \"%V\" is locked by another "
                      "live nginx master; a binary upgrade or a second "
                      "container using the same state directory is not "
                      "supported; running the namespace non-persistent for "
                      "this run", &ns->name);
        (void) ngx_close_file(fd);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION;
        return NGX_ERROR;
    }

    ns->lock_fd = fd;
    return NGX_OK;
#endif
}


static void
ngx_http_cache_purge_state_unlock(ngx_http_cache_purge_namespace_t *ns)
{
#if !(NGX_WIN32)
    struct flock fl;
#endif

    if (ns->lock_fd == NGX_INVALID_FILE) {
        return;
    }

#if !(NGX_WIN32)
    ngx_memzero(&fl, sizeof(fl));
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    (void) fcntl(ns->lock_fd, F_SETLK, &fl);
#endif

    if (ngx_close_file(ns->lock_fd) == NGX_FILE_ERROR) {
        ngx_log_error(NGX_LOG_ALERT, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot close the state lock for "
                      "namespace \"%V\"", &ns->name);
    }
    ns->lock_fd = NGX_INVALID_FILE;
}


static ngx_int_t
ngx_http_cache_purge_running_create(ngx_http_cache_purge_namespace_t *ns)
{
    u_char      path[NGX_MAX_PATH + 1];
    ngx_file_t  file;

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_RUNNING_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    /*
     * Publish the dirty marker atomically: a crash must leave the previous
     * marker in place, never a half-created or deleted one.  The temporary
     * file is created with O_EXCL and renamed over the destination, so a
     * planted symlink cannot redirect the write either.
     */
    ngx_memzero(&file, sizeof(file));
    file.fd = NGX_INVALID_FILE;
    file.log = ns->pool->log;

    if (ngx_create_temp_file(&file, ns->state_path, ns->pool, 1, 0,
                             NGX_FILE_OWNER_ACCESS)
        != NGX_OK)
    {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create a running marker for "
                      "namespace \"%V\" in \"%V\"", &ns->name,
                      &ns->state_path->name);
        return NGX_ERROR;
    }

#if !(NGX_WIN32)
    if (fsync(file.fd) == -1) {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot sync \"%V\"", &file.name);
        goto failed;
    }
#endif

    ngx_pool_run_cleanup_file(ns->pool, file.fd);
    file.fd = NGX_INVALID_FILE;

    if (ngx_rename_file(file.name.data, path) == NGX_FILE_ERROR) {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot replace \"%s\"", path);
        goto failed;
    }

    return ngx_http_cache_purge_sync_state_dir(ns);

failed:
    if (file.fd != NGX_INVALID_FILE) {
        ngx_pool_run_cleanup_file(ns->pool, file.fd);
    }
    (void) ngx_delete_file(file.name.data);
    return NGX_ERROR;
}


static ngx_int_t
ngx_http_cache_purge_running_remove(ngx_http_cache_purge_namespace_t *ns)
{
    u_char  path[NGX_MAX_PATH + 1];

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_RUNNING_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    if (ngx_delete_file(path) == NGX_FILE_ERROR) {
        return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
    }

    return ngx_http_cache_purge_sync_state_dir(ns);
}


static ngx_int_t
ngx_http_cache_purge_running_exists(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_dir_t  dir;
    u_char     token[65];
    u_char    *name;
    size_t     len, nlen, tlen;
    ngx_int_t  found;

    if (ngx_open_dir(&ns->state_path->name, &dir) == NGX_ERROR) {
        return ngx_errno == NGX_ENOENT ? 0 : 1;
    }

    tlen = ngx_http_cache_purge_state_token(ns, token);
    len = sizeof(".running") - 1;
    found = 0;

    for ( ;; ) {
        if (ngx_read_dir(&dir) == NGX_ERROR) {
            break;
        }

        name = ngx_de_name(&dir);
        nlen = ngx_de_namelen(&dir);

        /* Accept the current <namespace>.running marker and the legacy
         * <namespace>.<pid>.running form left by older releases. */
        if (nlen < tlen + len
            || ngx_memcmp(name, token, tlen) != 0
            || name[tlen] != '.'
            || ngx_memcmp(name + nlen - len, ".running", len) != 0)
        {
            continue;
        }

        found = 1;
        break;
    }

    (void) ngx_close_dir(&dir);
    return found;
}


/*
 * A marker left by a crashed master is never removed by that master, so a
 * start that decides to rotate clears every marker of this namespace first.
 */
static void
ngx_http_cache_purge_running_clear_all(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_dir_t  dir;
    u_char     token[65];
    u_char     path[NGX_MAX_PATH + 1];
    u_char    *name;
    size_t     len, nlen, tlen;

    if (ngx_open_dir(&ns->state_path->name, &dir) == NGX_ERROR) {
        return;
    }

    tlen = ngx_http_cache_purge_state_token(ns, token);
    len = sizeof(".running") - 1;

    for ( ;; ) {
        if (ngx_read_dir(&dir) == NGX_ERROR) {
            break;
        }

        name = ngx_de_name(&dir);
        nlen = ngx_de_namelen(&dir);

        if (nlen < tlen + len
            || ngx_memcmp(name, token, tlen) != 0
            || name[tlen] != '.'
            || ngx_memcmp(name + nlen - len, ".running", len) != 0)
        {
            continue;
        }

        /* The current marker is recreated before this sweep so a crash
         * during boot still leaves a dirty namespace behind. */
        if (nlen == tlen + len) {
            continue;
        }

        if (ns->state_path->name.len + 1 + nlen + 1 <= sizeof(path)) {
            ngx_memcpy(path, ns->state_path->name.data,
                       ns->state_path->name.len);
            path[ns->state_path->name.len] = '/';
            ngx_memcpy(path + ns->state_path->name.len + 1, name, nlen);
            path[ns->state_path->name.len + 1 + nlen] = '\0';
            (void) ngx_delete_file(path);
        }
    }

    (void) ngx_close_dir(&dir);
    (void) ngx_http_cache_purge_sync_state_dir(ns);
}


#if !(NGX_WIN32)
/*
 * Trusted-side lineage record.  Everything inside the state directory can
 * be rolled back by whoever had write access during an untrusted run, so
 * the directory can never prove that no degraded run happened since the
 * snapshot was committed.  This record lives OUTSIDE the directory (a
 * sibling file owned by the master), where only master-privilege attackers
 * can touch it; such an attacker equals full control per the documented
 * threat model, and the same-UID deployment never persists anyway.
 *
 * A clean trusted shutdown writes the epoch, serial and baseline it just
 * committed; a trusted boot restores the snapshot only while the record
 * matches it.  A degraded run poisons the record, which forbids automatic
 * restore until the operator resets the state (deletes the state files or
 * configures a new state path) and a fresh trusted run rebuilds it.
 */
#define NGX_CACHE_PURGE_LINEAGE_SUFFIX   ".p4-lineage"
#define NGX_CACHE_PURGE_LINEAGE_MAGIC    0x50344c47u  /* "P4LG" */
#define NGX_CACHE_PURGE_LINEAGE_VERSION  2
/*
 * magic u32 | version u32 | epoch 10 | serial u64 | baseline u64
 * | snapshot SHA-1 20 | record CRC32 u32
 *
 * The SHA-1 digest binds the WHOLE snapshot, not just its header: the
 * snapshot's own CRC32 is recomputable by whoever can write the
 * directory, so it cannot authenticate rule bodies.  The digest uses the
 * nginx core SHA-1 (no new dependency); second-preimage resistance is
 * what matters here and SHA-1 remains strong for it.
 */
#define NGX_CACHE_PURGE_LINEAGE_SIZE     58
#define NGX_CACHE_PURGE_LINEAGE_DIGEST   (NGX_CACHE_PURGE_LINEAGE_SIZE - 24)

/*
 * Precommitted restore lease.  Every persistent run must publish a RUNNING
 * lease in the master-private control directory BEFORE it accepts its first
 * mutation; only a fully committed snapshot may transition the lease to
 * CLEAN.  A boot therefore never has to trust evidence written after a
 * failure: a missing, running, invalid, or mismatched lease simply forbids
 * the restore, and the module never deletes any durable state.  Recovery
 * is the documented operator reset: delete the persisted state files AND
 * the lease record (or configure a genuinely fresh state path).
 *
 * The lease binds exactly one state path plus the epoch, serial and
 * baseline of the snapshot it authorizes, so a record moved from another
 * namespace or another generation cannot authorize a restore.
 */
#define NGX_CACHE_PURGE_CONTROL_DIR      "/var/lib/ngx-cache-purge"
#define NGX_CACHE_PURGE_LEASE_SUFFIX     ".lease"
#define NGX_CACHE_PURGE_LEASE_MAGIC      0x50344c53u  /* "P4LS" */
#define NGX_CACHE_PURGE_LEASE_VERSION    2
#define NGX_CACHE_PURGE_LEASE_RUNNING    1
#define NGX_CACHE_PURGE_LEASE_CLEAN      2
/*
 * magic u32 | version u32 | status u32 | path length u32 | epoch 10
 * | serial u64 | baseline u64 | parent mtime sec u64 | parent mtime nsec u64
 * | state path bytes | record CRC32 u32
 *
 * The parent mtime binds the lease to the parent directory timeline of
 * the control directory: the supported trust chain requires the control
 * path, its parent and the relevant ancestors to never be
 * attacker-writable, so a clean lease can only authorize a restore while
 * the parent directory is still the same timeline the lease was committed
 * on.  An attacker who saves the whole authentic control directory and
 * restores it later cannot also restore the parent timestamp, so a saved
 * CLEAN directory cannot roll back a later run.
 */
#define NGX_CACHE_PURGE_LEASE_FIXED      (4 + 4 + 4 + 4 + 10 + 8 + 8 + 8 + 8)

static ngx_int_t
ngx_http_cache_purge_lineage_path(ngx_http_cache_purge_namespace_t *ns,
    u_char *buf, size_t size)
{
    u_char  *p;

    if (ns->state_path->name.len + sizeof(NGX_CACHE_PURGE_LINEAGE_SUFFIX)
        > size)
    {
        return NGX_ERROR;
    }

    p = ngx_cpymem(buf, ns->state_path->name.data, ns->state_path->name.len);
    p = ngx_cpymem(p, NGX_CACHE_PURGE_LINEAGE_SUFFIX,
                   sizeof(NGX_CACHE_PURGE_LINEAGE_SUFFIX) - 1);
    *p = '\0';
    return NGX_OK;
}


/*
 * The lineage file is only trustworthy while its parent directory cannot
 * be rewritten by workers or outsiders: otherwise a degraded-era attacker
 * could roll the record back together with the rest of the directory.
 */
static ngx_int_t
ngx_http_cache_purge_state_parent_trusted(ngx_http_cache_purge_namespace_t *ns)
{
    u_char           path[NGX_MAX_PATH + 1];
    size_t           len;
    ngx_file_info_t  fi;

    len = ns->state_path->name.len;
    while (len > 0 && ns->state_path->name.data[len - 1] == '/') {
        len--;
    }
    while (len > 0 && ns->state_path->name.data[len - 1] != '/') {
        len--;
    }
    if (len == 0) {
        return NGX_ERROR;
    }
    if (len > sizeof(path) - 1) {
        return NGX_ERROR;
    }

    ngx_memcpy(path, ns->state_path->name.data, len);
    path[len] = '\0';

    if (ngx_file_info(path, &fi) == NGX_FILE_ERROR || !ngx_is_dir(&fi)) {
        return NGX_ERROR;
    }

    if (fi.st_uid != geteuid() || (fi.st_mode & (S_IWGRP|S_IWOTH)) != 0) {
        return NGX_ERROR;
    }

    return NGX_OK;
}


/*
 * SHA-1 over the namespace name and the complete snapshot bytes.  The
 * name separates namespaces that share a state directory.  The snapshot
 * must be a regular master-owned file within the size limit; read
 * errors propagate so a broken commit is reported, not silently bound.
 */
static ngx_int_t
ngx_http_cache_purge_lineage_digest(ngx_http_cache_purge_namespace_t *ns,
    u_char digest[20])
{
    u_char           path[NGX_MAX_PATH + 1];
    u_char           buf[4096];
    ngx_sha1_t       sha;
    ngx_fd_t         fd;
    ssize_t          n;
    ngx_file_info_t  fi;
    size_t           remaining;

    ngx_sha1_init(&sha);
    ngx_sha1_update(&sha, ns->name.data, ns->name.len);

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path)) != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_open_file(path,
                       NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_file(&fi)
        || ngx_file_size(&fi) > NGX_CACHE_PURGE_STATE_MAX)
    {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    remaining = (size_t) ngx_file_size(&fi);
    while (remaining > 0) {
        size_t want = remaining < sizeof(buf) ? remaining : sizeof(buf);

        n = ngx_read_fd(fd, buf, want);
        if (n <= 0) {
            (void) ngx_close_file(fd);
            return NGX_ERROR;
        }
        ngx_sha1_update(&sha, buf, (size_t) n);
        remaining -= (size_t) n;
    }

    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        return NGX_ERROR;
    }

    ngx_sha1_final(digest, &sha);
    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_lineage_publish(ngx_http_cache_purge_namespace_t *ns,
    u_char epoch[10], uint64_t serial, uint64_t baseline, u_char digest[20])
{
    u_char      path[NGX_MAX_PATH + 1];
    u_char      tmp[NGX_MAX_PATH + 1];
    u_char      buf[NGX_CACHE_PURGE_LINEAGE_SIZE];
    u_char     *p;
    uint32_t    crc;
    ngx_fd_t    fd;
    ssize_t     n;

    if (ngx_http_cache_purge_lineage_path(ns, path, sizeof(path)) != NGX_OK) {
        return NGX_ERROR;
    }
    /* The temporary sibling is exclusive and renamed over the record. */
    p = ngx_snprintf(tmp, sizeof(tmp) - 1, "%s.%P.tmp", path, ngx_pid);
    if (p >= tmp + sizeof(tmp) - 1) {
        return NGX_ERROR;
    }
    *p = '\0';

    if (digest != NULL) {
        ngx_memcpy(buf + 34, digest, 20);
    } else {
        /* A poisoned record never authorizes restore (serial == 0), so
         * it must not read the snapshot at all. */
        ngx_memzero(buf + 34, 20);
    }

    p = ngx_http_cache_purge_put32(buf, NGX_CACHE_PURGE_LINEAGE_MAGIC);
    p = ngx_http_cache_purge_put32(p, NGX_CACHE_PURGE_LINEAGE_VERSION);
    p = ngx_cpymem(p, epoch, 10);
    p = ngx_http_cache_purge_put64(p, serial);
    p = ngx_http_cache_purge_put64(p, baseline);
    p += 20;
    (void) ngx_http_cache_purge_put32(p, 0);

    ngx_crc32_init(crc);
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_LINEAGE_SIZE - 4,
                                      0);
    ngx_crc32_update(&crc, buf, NGX_CACHE_PURGE_LINEAGE_SIZE);
    ngx_crc32_final(crc);
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_LINEAGE_SIZE - 4,
                                      crc);

    (void) ngx_delete_file(tmp);
    fd = ngx_open_file(tmp, NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }

    n = ngx_write_fd(fd, buf, NGX_CACHE_PURGE_LINEAGE_SIZE);
    if (n != (ssize_t) NGX_CACHE_PURGE_LINEAGE_SIZE || fsync(fd) == -1) {
        (void) ngx_close_file(fd);
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }
    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    if (ngx_rename_file(tmp, path) == NGX_FILE_ERROR) {
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    {
        u_char           dir[NGX_MAX_PATH + 1];
        size_t           len = ns->state_path->name.len;
        ngx_fd_t         pfd;
        ngx_int_t        rc = NGX_OK;

        while (len > 0 && ns->state_path->name.data[len - 1] == '/') {
            len--;
        }
        while (len > 0 && ns->state_path->name.data[len - 1] != '/') {
            len--;
        }
        if (len == 0 || len >= sizeof(dir)) {
            return NGX_ERROR;
        }
        ngx_memcpy(dir, ns->state_path->name.data, len);
        dir[len] = '\0';

        pfd = ngx_open_file(dir, NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);
        if (pfd == NGX_INVALID_FILE) {
            return NGX_ERROR;
        }
        if (fsync(pfd) == -1) {
            rc = NGX_ERROR;
        }
        if (ngx_close_file(pfd) == NGX_FILE_ERROR) {
            rc = NGX_ERROR;
        }
        return rc;
    }
}


/* A degraded run revokes automatic restore; it never writes restorable state. */
static ngx_int_t
ngx_http_cache_purge_lineage_poison(ngx_http_cache_purge_namespace_t *ns)
{
    u_char  epoch[10];

    ngx_memset(epoch, '0', 10);
    return ngx_http_cache_purge_lineage_publish(ns, epoch, 0, 0, NULL);
}


/*
 * NGX_OK: the trusted lineage record is valid and binds exactly the
 * snapshot bytes the caller loaded: the record's full-snapshot SHA-1 is
 * recomputed over that same buffer, and the header fields it carries
 * come from it as well.  Because the digest and the eventual parsing
 * consume one byte source, a body swapped in after validation cannot be
 * parsed unvalidated.  NGX_DECLINED: the record is missing, poisoned,
 * mismatched, or the directory was manipulated.
 */
static ngx_int_t
ngx_http_cache_purge_lineage_check(ngx_http_cache_purge_namespace_t *ns,
    u_char *snap, size_t snap_len)
{
    u_char           path[NGX_MAX_PATH + 1];
    u_char           buf[NGX_CACHE_PURGE_LINEAGE_SIZE];
    uint64_t         serial, baseline;
    uint32_t         crc, stored;
    ngx_fd_t         fd;
    ssize_t          n;
    ngx_file_info_t  fi;
    u_char           digest[20];
    ngx_sha1_t       sha;

    if (snap_len < NGX_CACHE_PURGE_STATE_HEADER) {
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_lineage_path(ns, path, sizeof(path)) != NGX_OK) {
        return NGX_DECLINED;
    }

    fd = ngx_open_file(path,
                       NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        /*
         * No record at all is expected only on a fresh directory, which
         * the caller handles through the snapshot load; with a loaded
         * snapshot the missing record refuses loudly.
         */
        return NGX_DECLINED;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_file(&fi) || ngx_file_size(&fi) != NGX_CACHE_PURGE_LINEAGE_SIZE
        || fi.st_uid != geteuid()
        || (fi.st_mode & (S_IRWXG|S_IRWXO)) != 0)
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    n = ngx_read_fd(fd, buf, NGX_CACHE_PURGE_LINEAGE_SIZE);
    (void) ngx_close_file(fd);
    if (n != (ssize_t) NGX_CACHE_PURGE_LINEAGE_SIZE) {
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_get32(buf) != NGX_CACHE_PURGE_LINEAGE_MAGIC
        || ngx_http_cache_purge_get32(buf + 4) != NGX_CACHE_PURGE_LINEAGE_VERSION)
    {
        return NGX_DECLINED;
    }

    stored = ngx_http_cache_purge_get32(buf + NGX_CACHE_PURGE_LINEAGE_SIZE - 4);
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_LINEAGE_SIZE - 4, 0);
    ngx_crc32_init(crc);
    ngx_crc32_update(&crc, buf, NGX_CACHE_PURGE_LINEAGE_SIZE);
    ngx_crc32_final(crc);
    if (crc != stored) {
        return NGX_DECLINED;
    }

    /* A poisoned record (or an all-zero forgery) never authorizes restore. */
    serial = ngx_http_cache_purge_get64(buf + 18);
    baseline = ngx_http_cache_purge_get64(buf + 26);
    if (serial == 0 || baseline == 0 || serial < baseline) {
        return NGX_DECLINED;
    }

    /*
     * Bind the record to the exact loaded bytes: the trusted SHA-1 is
     * recomputed over the same buffer the restore will parse, so a body
     * replacement that keeps the header and recomputes the snapshot's
     * own CRC32 still fails this binding.
     */
    ngx_sha1_init(&sha);
    ngx_sha1_update(&sha, ns->name.data, ns->name.len);
    ngx_sha1_update(&sha, snap, snap_len);
    ngx_sha1_final(digest, &sha);

    if (ngx_memcmp(digest, buf + 34, 20) != 0
        || ngx_memcmp(snap + 24, buf + 8, 10) != 0
        || ngx_http_cache_purge_get64(snap + 48) != serial
        || ngx_http_cache_purge_get64(snap + 40) != baseline)
    {
        return NGX_DECLINED;
    }

    return NGX_OK;
}

/*
 * The control directory is only trustworthy while its parent cannot be
 * rewritten by workers or outsiders: otherwise whoever made it untrusted
 * could rename the whole directory away and make the missing record look
 * like "nothing was ever revoked".  The parent is opened with O_NOFOLLOW
 * and authenticated by fstat, so a planted symlink is refused too.
 */
static ngx_int_t
ngx_http_cache_purge_control_parent_ready(time_t *mtime_sec,
    long *mtime_nsec)
{
    u_char           path[NGX_MAX_PATH + 1];
    size_t           len;
    ngx_fd_t         fd;
    ngx_file_info_t  fi;

    len = sizeof(NGX_CACHE_PURGE_CONTROL_DIR) - 1;
    while (len > 0 && NGX_CACHE_PURGE_CONTROL_DIR[len - 1] != '/') {
        len--;
    }
    if (len <= 1 || len >= sizeof(path)) {
        return NGX_ERROR;
    }
    ngx_memcpy(path, NGX_CACHE_PURGE_CONTROL_DIR, len);
    path[len] = '\0';

    fd = ngx_open_file(path, NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_dir(&fi) || fi.st_uid != geteuid()
        || (fi.st_mode & (S_IWGRP|S_IWOTH)) != 0)
    {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    /*
     * The parent timeline anchors the trust chain: whoever can rename or
     * recreate the control directory always moves this timestamp, and an
     * attacker without the parent ownership cannot move it back.
     */
    *mtime_sec = fi.st_mtim.tv_sec;
    *mtime_nsec = fi.st_mtim.tv_nsec;
    (void) ngx_close_file(fd);
    return NGX_OK;
}


/*
 * Open the control directory only after its parent proved master-private;
 * the descriptor is authenticated by fstat.  With create set, a missing
 * directory is created 0700 first.  NGX_DECLINED marks a missing directory
 * with create clear, so callers can tell "no control state yet" apart from
 * a trust failure.  The caller owns the returned descriptor; the parent
 * timeline is returned for the lease binding.
 */
static ngx_int_t
ngx_http_cache_purge_control_dir_open(ngx_uint_t create, ngx_fd_t *out,
    time_t *mtime_sec, long *mtime_nsec)
{
    ngx_fd_t         fd;
    ngx_file_info_t  fi;

    *out = NGX_INVALID_FILE;

    if (ngx_http_cache_purge_control_parent_ready(mtime_sec, mtime_nsec)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_open_file((u_char *) NGX_CACHE_PURGE_CONTROL_DIR,
                       NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        if (ngx_errno != NGX_ENOENT || !create) {
            return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
        }
        if (ngx_create_dir((u_char *) NGX_CACHE_PURGE_CONTROL_DIR, 0700)
            == NGX_FILE_ERROR)
        {
            return NGX_ERROR;
        }
        fd = ngx_open_file((u_char *) NGX_CACHE_PURGE_CONTROL_DIR,
                           NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                           NGX_FILE_OPEN, 0);
        if (fd == NGX_INVALID_FILE) {
            return NGX_ERROR;
        }
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_dir(&fi) || fi.st_uid != geteuid()
        || (fi.st_mode & (S_IWGRP|S_IWOTH)) != 0)
    {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    /*
     * Creating the directory moved the parent timeline; the anchor must
     * describe the timeline the lease will be committed on.
     */
    if (ngx_http_cache_purge_control_parent_ready(mtime_sec, mtime_nsec)
        != NGX_OK)
    {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    *out = fd;
    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_lease_path(ngx_http_cache_purge_namespace_t *ns,
    u_char *buf, size_t size)
{
    u_char      hash[20];
    ngx_sha1_t  sha;
    u_char     *p, *last;

    if (sizeof(NGX_CACHE_PURGE_CONTROL_DIR) - 1 + 1 + 40
        + sizeof(NGX_CACHE_PURGE_LEASE_SUFFIX) > size)
    {
        return NGX_ERROR;
    }

    ngx_sha1_init(&sha);
    ngx_sha1_update(&sha, ns->state_path->name.data, ns->state_path->name.len);
    ngx_sha1_final(hash, &sha);

    last = buf + size;
    p = ngx_cpymem(buf, NGX_CACHE_PURGE_CONTROL_DIR,
                   sizeof(NGX_CACHE_PURGE_CONTROL_DIR) - 1);
    *p++ = '/';
    p = ngx_hex_dump(p, hash, 20);
    p = ngx_cpymem(p, NGX_CACHE_PURGE_LEASE_SUFFIX,
                   sizeof(NGX_CACHE_PURGE_LEASE_SUFFIX) - 1);
    if (p >= last) {
        return NGX_ERROR;
    }
    *p = '\0';
    return NGX_OK;
}


/*
 * Publish the lease durably: an exclusive temporary file, one write, a
 * file fsync, close, rename, and a control-directory fsync.  Every step
 * must succeed.  A RUNNING lease that did not survive leaves the next
 * boot free to restore the previous snapshot -- resurrecting objects a
 * crashed run had already purged -- and a CLEAN transition that never
 * reached disk makes the next boot refuse a snapshot that was in fact
 * committed; an unpublished record states nothing at all, so both cases
 * are hard errors.
 */
static ngx_int_t
ngx_http_cache_purge_lease_publish(ngx_http_cache_purge_namespace_t *ns,
    uint32_t status, u_char epoch[10], uint64_t serial, uint64_t baseline)
{
    u_char      path[NGX_MAX_PATH + 1];
    u_char      tmp[NGX_MAX_PATH + 1];
    u_char      record[NGX_CACHE_PURGE_LEASE_FIXED + NGX_MAX_PATH + 4];
    u_char     *p;
    uint32_t    crc;
    ngx_fd_t    fd, dfd;
    ssize_t     n;
    size_t      total;
    ngx_int_t   rc;
    time_t      parent_sec;
    long        parent_nsec;

    /*
     * The publish goes through the same trust chain as the boot check:
     * the parent must be master-private and the directory itself is
     * opened with O_NOFOLLOW and authenticated by fstat.  The first
     * publish creates the directory.  The parent timeline is bound into
     * the record: a later rename or recreation of the control directory
     * moves it and invalidates the lease.
     */
    rc = ngx_http_cache_purge_control_dir_open(1, &dfd, &parent_sec,
                                               &parent_nsec);
    if (rc != NGX_OK) {
        return NGX_ERROR;
    }
    (void) ngx_close_file(dfd);

    if (ngx_http_cache_purge_lease_path(ns, path, sizeof(path)) != NGX_OK) {
        return NGX_ERROR;
    }

    p = ngx_snprintf(tmp, sizeof(tmp) - 1, "%s.%P.tmp", path, ngx_pid);
    if (p >= tmp + sizeof(tmp) - 1) {
        return NGX_ERROR;
    }
    *p = '\0';

    /* A stale tmp from an earlier attempt must not fail the publish. */
    (void) ngx_delete_file(tmp);

    fd = ngx_open_file(tmp, NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }

    p = ngx_http_cache_purge_put32(record, NGX_CACHE_PURGE_LEASE_MAGIC);
    p = ngx_http_cache_purge_put32(p, NGX_CACHE_PURGE_LEASE_VERSION);
    p = ngx_http_cache_purge_put32(p, status);
    p = ngx_http_cache_purge_put32(p, (uint32_t) ns->state_path->name.len);
    p = ngx_cpymem(p, epoch, 10);
    p = ngx_http_cache_purge_put64(p, serial);
    p = ngx_http_cache_purge_put64(p, baseline);
    p = ngx_http_cache_purge_put64(p, (uint64_t) parent_sec);
    p = ngx_http_cache_purge_put64(p, (uint64_t) parent_nsec);
    p = ngx_cpymem(p, ns->state_path->name.data, ns->state_path->name.len);

    total = NGX_CACHE_PURGE_LEASE_FIXED + ns->state_path->name.len;

    ngx_crc32_init(crc);
    (void) ngx_crc32_update(&crc, record, total);
    ngx_crc32_final(crc);
    p = ngx_http_cache_purge_put32(p, crc);
    total += 4;

    n = ngx_write_fd(fd, record, total);
    if (n != (ssize_t) total || fsync(fd) == -1) {
        (void) ngx_close_file(fd);
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }
    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    if (ngx_rename_file(tmp, path) == NGX_FILE_ERROR) {
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    /*
     * The parent was trusted before the write, so the path still binds to
     * the authenticated directory; the fsync must survive a host crash.
     */
    rc = ngx_http_cache_purge_control_dir_open(0, &dfd, &parent_sec,
                                               &parent_nsec);
    if (rc != NGX_OK) {
        return NGX_ERROR;
    }
    if (fsync(dfd) == -1) {
        rc = NGX_ERROR;
    }
    if (ngx_close_file(dfd) == NGX_FILE_ERROR) {
        rc = NGX_ERROR;
    }
    return rc;
}


/*
 * NGX_OK: a CLEAN lease exists, names this state path, and was committed
 * on the current parent directory timeline; the committed epoch, serial
 * and baseline are returned, and the caller binds them to the snapshot
 * it loads.  NGX_DECLINED: prior persistent state exists but the lease
 * is missing, running, invalid, mismatched, or the control location is
 * untrusted -- automatic restore must not happen.  NGX_AGAIN: there is
 * no persistent state at all (a genuinely fresh namespace), so the boot
 * starts cold silently and precommits its own lease.
 */
static ngx_int_t
ngx_http_cache_purge_lease_check(ngx_http_cache_purge_namespace_t *ns,
    u_char epoch[10], uint64_t *serial, uint64_t *baseline)
{
    u_char           path[NGX_MAX_PATH + 1];
    u_char           record[NGX_CACHE_PURGE_LEASE_FIXED + NGX_MAX_PATH + 4];
    uint32_t         crc, stored, status, len;
    uint64_t         lserial, lbaseline, msec, mnsec;
    ngx_fd_t         fd, dfd;
    ssize_t          n;
    size_t           total;
    ngx_file_info_t  fi;
    ngx_flag_t       has_state;
    time_t           parent_sec;
    long             parent_nsec;
    ngx_int_t        rc;

    /* Prior persistent state means a missing lease is not proof of safety. */
    has_state = 0;
    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path)) == NGX_OK)
    {
        fd = ngx_open_file(path,
                           NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                           |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                           NGX_FILE_OPEN, 0);
        if (fd != NGX_INVALID_FILE) {
            (void) ngx_close_file(fd);
            has_state = 1;
        } else if (ngx_errno != NGX_ENOENT) {
            has_state = 1;
        }
    }
    if (!has_state
        && ngx_http_cache_purge_lineage_path(ns, path, sizeof(path)) == NGX_OK)
    {
        fd = ngx_open_file(path,
                           NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                           |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                           NGX_FILE_OPEN, 0);
        if (fd != NGX_INVALID_FILE) {
            (void) ngx_close_file(fd);
            has_state = 1;
        } else if (ngx_errno != NGX_ENOENT) {
            has_state = 1;
        }
    }

    /*
     * The control directory itself must pass the trust chain before its
     * records mean anything; the parent timeline is the anchor the lease
     * is bound to.
     */
    rc = ngx_http_cache_purge_control_dir_open(0, &dfd, &parent_sec,
                                               &parent_nsec);
    if (rc != NGX_OK) {
        return (rc == NGX_DECLINED && !has_state) ? NGX_AGAIN : NGX_DECLINED;
    }
    (void) ngx_close_file(dfd);

    if (ngx_http_cache_purge_lease_path(ns, path, sizeof(path)) != NGX_OK) {
        return has_state ? NGX_DECLINED : NGX_AGAIN;
    }

    fd = ngx_open_file(path, NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        return ngx_errno == NGX_ENOENT && !has_state ? NGX_AGAIN : NGX_DECLINED;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_file(&fi) || fi.st_uid != geteuid()
        || (fi.st_mode & (S_IRWXG|S_IRWXO)) != 0
        || ngx_file_size(&fi) < (off_t) NGX_CACHE_PURGE_LEASE_FIXED + 4
        || ngx_file_size(&fi) > (off_t) sizeof(record))
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    n = ngx_read_fd(fd, record, NGX_CACHE_PURGE_LEASE_FIXED);
    if (n != (ssize_t) NGX_CACHE_PURGE_LEASE_FIXED
        || ngx_http_cache_purge_get32(record) != NGX_CACHE_PURGE_LEASE_MAGIC
        || ngx_http_cache_purge_get32(record + 4) != NGX_CACHE_PURGE_LEASE_VERSION)
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    status = ngx_http_cache_purge_get32(record + 8);
    len = ngx_http_cache_purge_get32(record + 12);
    total = NGX_CACHE_PURGE_LEASE_FIXED + len + 4;
    if (status != NGX_CACHE_PURGE_LEASE_RUNNING
        && status != NGX_CACHE_PURGE_LEASE_CLEAN)
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }
    if (len == 0 || len != ns->state_path->name.len
        || (size_t) ngx_file_size(&fi) != total
        || total > sizeof(record))
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    n = ngx_read_fd(fd, record + NGX_CACHE_PURGE_LEASE_FIXED, len + 4);
    (void) ngx_close_file(fd);
    if (n != (ssize_t) (len + 4)
        || ngx_memcmp(record + NGX_CACHE_PURGE_LEASE_FIXED,
                      ns->state_path->name.data, len) != 0)
    {
        return NGX_DECLINED;
    }

    stored = ngx_http_cache_purge_get32(record + total - 4);
    (void) ngx_http_cache_purge_put32(record + total - 4, 0);
    ngx_crc32_init(crc);
    (void) ngx_crc32_update(&crc, record, total - 4);
    ngx_crc32_final(crc);
    if (crc != stored) {
        return NGX_DECLINED;
    }

    /* A running lease proves the previous run never committed: refuse. */
    if (status != NGX_CACHE_PURGE_LEASE_CLEAN) {
        return NGX_DECLINED;
    }

    /*
     * The supported trust chain requires the control path, its parent
     * and the relevant ancestors to never be attacker-writable.  A clean
     * lease therefore authorizes a restore only while the parent
     * directory is still the same timeline it was committed on: whoever
     * saves the whole authentic control directory and restores it later
     * always moves the parent timestamp, and without the parent
     * ownership that timestamp cannot be moved back.
     */
    msec = ngx_http_cache_purge_get64(record + 42);
    mnsec = ngx_http_cache_purge_get64(record + 50);
    if ((time_t) msec != parent_sec || (long) mnsec != parent_nsec) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": the parent "
                      "directory of the control path changed since the "
                      "restore lease was committed; the control directory "
                      "was renamed, recreated or compromised, so the lease "
                      "cannot prove continuity and automatic restore is "
                      "refused until the operator deletes the persisted "
                      "state files and the lease record, or configures a "
                      "genuinely fresh state path", &ns->name);
        return NGX_DECLINED;
    }

    lserial = ngx_http_cache_purge_get64(record + 26);
    lbaseline = ngx_http_cache_purge_get64(record + 34);
    ngx_memcpy(epoch, record + 16, 10);
    *serial = lserial;
    *baseline = lbaseline;
    return NGX_OK;
}


/*
 * Read the bounded snapshot exactly once.  Header checks, the trusted
 * full-snapshot digest and the restore parsing must all consume the same
 * byte source: opening the snapshot again after the digest check would
 * leave a window in which a different body with a recomputed CRC32 could
 * be parsed unvalidated.  NGX_AGAIN marks a genuinely absent snapshot;
 * a planted link is reported and refused.
 */
static ngx_int_t
ngx_http_cache_purge_snapshot_load(ngx_http_cache_purge_namespace_t *ns,
    u_char **out, size_t *out_len)
{
    u_char           path[NGX_MAX_PATH + 1];
    u_char          *buf;
    ngx_fd_t         fd;
    ssize_t          n;
    size_t           offset, want;
    off_t            file_size;
    ngx_file_info_t  fi;

    *out = NULL;
    *out_len = 0;

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path)) != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_open_file(path,
                       NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        if (ngx_http_cache_purge_open_refused_link(ngx_errno)) {
            ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                          "ngx_cache_purge: \"%s\" is a symbolic link; "
                          "ignoring it and rotating the epoch of namespace "
                          "\"%V\"", path, &ns->name);
            return NGX_DECLINED;
        }
        return ngx_errno == NGX_ENOENT ? NGX_AGAIN : NGX_DECLINED;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_is_file(&fi) || fi.st_uid != geteuid()
        || (fi.st_mode & (S_IRWXG|S_IRWXO)) != 0)
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    file_size = ngx_file_size(&fi);
    if (file_size < NGX_CACHE_PURGE_STATE_HEADER
        || file_size > NGX_CACHE_PURGE_STATE_MAX)
    {
        (void) ngx_close_file(fd);
        return NGX_DECLINED;
    }

    buf = ngx_alloc((size_t) file_size, ns->zone->shm.log);
    if (buf == NULL) {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    offset = 0;
    want = (size_t) file_size;
    while (offset < want) {
        n = ngx_read_fd(fd, buf + offset, want - offset);
        if (n <= 0) {
            break;
        }
        offset += (size_t) n;
    }

    (void) ngx_close_file(fd);

    if (offset != want) {
        ngx_free(buf);
        return NGX_DECLINED;
    }

    *out = buf;
    *out_len = want;
    return NGX_OK;
}
#endif


static ngx_int_t
ngx_http_cache_purge_insert_rule(ngx_slab_pool_t *slab,
    ngx_http_cache_purge_generation_t *state, ngx_str_t *key,
    ngx_flag_t prefix, uint64_t generation)
{
    ngx_http_cache_purge_rule_t  *node, **link;
    size_t                        i;
    u_char                        c;

    if (key->len == 0) {
        return NGX_DECLINED;
    }

    link = prefix ? &state->prefix : &state->exact;
    node = NULL;

    for (i = 0; i < key->len; i++) {
        c = prefix ? ngx_tolower(key->data[i]) : key->data[i];

        while (*link != NULL && (*link)->byte != c) {
            link = &(*link)->sibling;
        }

        if (*link == NULL) {
            node = ngx_slab_calloc_locked(slab, sizeof(*node));
            if (node == NULL) {
                return NGX_ERROR;
            }
            node->byte = c;
            node->allocated = state->allocated;
            state->allocated = node;
            if (state->tail == NULL) {
                state->tail = node;
            }
            *link = node;
        }

        node = *link;
        link = &node->child;
    }

    if (node == NULL) {
        return NGX_DECLINED;
    }

    node->generation = generation;
    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_generation_restore(ngx_http_cache_purge_namespace_t *ns,
    ngx_slab_pool_t *slab, u_char *buf, size_t file_size, ngx_flag_t *too_large)
{
    ngx_http_cache_purge_generation_t *state = ns->shared;
    ngx_str_t                          key;
    uint64_t                           baseline, serial, generation;
    uint32_t                           count, kind, crc, stored;
    size_t                             len, ns_len;
    u_char                            *p, *end;
    ngx_int_t                          rc;

    *too_large = 0;

    /*
     * The caller loaded these exact bytes once and bound them to the
     * trusted lineage record, so the header checks, the full-snapshot
     * digest and this parsing share one byte source.
     */
    if (ngx_http_cache_purge_get32(buf) != NGX_CACHE_PURGE_STATE_MAGIC
        || ngx_http_cache_purge_get32(buf + 4)
           != NGX_CACHE_PURGE_STATE_VERSION)
    {
        return NGX_DECLINED;
    }

    ns_len = ngx_http_cache_purge_get32(buf + 8);
    count = ngx_http_cache_purge_get32(buf + 12);
    baseline = ngx_http_cache_purge_get64(buf + 40);
    serial = ngx_http_cache_purge_get64(buf + 48);
    stored = ngx_http_cache_purge_get32(buf + NGX_CACHE_PURGE_STATE_CRC);

    if (ns_len != ns->name.len
        || NGX_CACHE_PURGE_STATE_HEADER + ns_len > (size_t) file_size
        || ngx_memcmp(buf + NGX_CACHE_PURGE_STATE_HEADER, ns->name.data,
                      ns_len)
           != 0
        || baseline == 0 || serial < baseline)
    {
        return NGX_DECLINED;
    }

    /* Recompute with the checksum field cleared, over the whole image. */
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_STATE_CRC, 0);
    ngx_crc32_init(crc);
    (void) ngx_crc32_update(&crc, buf, (size_t) file_size);
    ngx_crc32_final(crc);

    if (crc != stored) {
        return NGX_DECLINED;
    }

    state->baseline = baseline;
    state->serial = serial;
    ngx_memcpy(state->epoch, buf + 24, 10);

    p = buf + NGX_CACHE_PURGE_STATE_HEADER + ns_len;
    end = buf + (size_t) file_size;
    rc = NGX_OK;

    ngx_shmtx_lock(&slab->mutex);

    for ( ;; ) {
        if (count-- == 0) {
            break;
        }

        if (p + 1 + 2 + 8 > end) {
            rc = NGX_DECLINED;
            break;
        }

        kind = *p++;
        len = ((size_t) p[0] << 8) | (size_t) p[1];
        p += 2;
        generation = ngx_http_cache_purge_get64(p);
        p += 8;

        if (len == 0 || p + len > end || generation == 0) {
            rc = NGX_DECLINED;
            break;
        }

        key.data = p;
        key.len = len;
        p += len;

        if (ngx_http_cache_purge_insert_rule(slab, state, &key,
                                             kind == 1, generation)
            != NGX_OK)
        {
            rc = NGX_ERROR;
            *too_large = 1;
            break;
        }
    }

    if (rc == NGX_OK && p != end) {
        rc = NGX_DECLINED;
    }

    ngx_shmtx_unlock(&slab->mutex);

    if (rc != NGX_OK) {
        /* Never leave a half-restored trie behind. */
        if (state->allocated != NULL) {
            state->tail->allocated = state->garbage;
            state->garbage = state->allocated;
            state->allocated = state->tail = NULL;
        }
        state->exact = state->prefix = NULL;
        state->baseline = 1;
        state->serial = 1;
        ngx_memzero(state->epoch, 10);
        return rc;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_generation_persist_locked(
    ngx_http_cache_purge_namespace_t *ns, ngx_flag_t trylock)
{
    ngx_http_cache_purge_generation_t *state;
    ngx_http_cache_purge_rule_write_t  sizing, writing;
    ngx_slab_pool_t                   *slab;
    uint64_t                           serial;
    uint32_t                           crc;
    uint64_t                           overflow;
    size_t                             total, written;
    u_char                             path[NGX_MAX_PATH + 1];
    u_char                             tmp[NGX_MAX_PATH + 1];
    u_char                             keybuf[NGX_CACHE_PURGE_LOGICAL_KEY_MAX + 1];
    u_char                            *buf, *p;
    ngx_fd_t                           fd;
    ngx_int_t                          rc;
    ssize_t                            n;

    if (ns->shared == NULL) {
        return NGX_OK;
    }

    state = ns->shared;
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

    if (trylock) {
        if (!ngx_shmtx_trylock(&slab->mutex)) {
            return NGX_AGAIN;
        }
    } else {
        ngx_shmtx_lock(&slab->mutex);
    }
    if (trylock) {
        /* No mutation may follow the snapshot that drops the dirty marker. */
        state->draining = 1;
    }
    serial = state->serial;

    ngx_memzero(&sizing, sizeof(sizing));
    sizing.kind = 0;

    rc = ngx_http_cache_purge_rule_walk(state, state->exact, keybuf,
                                        NGX_CACHE_PURGE_LOGICAL_KEY_MAX,
                                        ngx_http_cache_purge_rule_write,
                                        &sizing, ns->pool->log);
    if (rc == NGX_OK) {
        sizing.kind = 1;
        rc = ngx_http_cache_purge_rule_walk(state, state->prefix, keybuf,
                                            NGX_CACHE_PURGE_LOGICAL_KEY_MAX,
                                            ngx_http_cache_purge_rule_write,
                                            &sizing, ns->pool->log);
    }

    if (rc != NGX_OK) {
        ngx_shmtx_unlock(&slab->mutex);
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, 0,
                      "ngx_cache_purge: cannot size the namespace snapshot "
                      "for \"%V\"", &ns->name);
        return NGX_ERROR;
    }

    overflow = (uint64_t) NGX_CACHE_PURGE_STATE_HEADER + ns->name.len
               + sizing.size;

    if (overflow > NGX_CACHE_PURGE_STATE_MAX) {
        ngx_shmtx_unlock(&slab->mutex);
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, 0,
                      "ngx_cache_purge: namespace snapshot for \"%V\" is %uz "
                      "bytes, above the %uz byte limit; keeping the previous "
                      "snapshot", &ns->name, (size_t) overflow,
                      (size_t) NGX_CACHE_PURGE_STATE_MAX);
        return NGX_ERROR;
    }

    total = (size_t) overflow;

    buf = ngx_alloc(total, ns->pool->log);
    if (buf == NULL) {
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_ERROR;
    }

    p = ngx_http_cache_purge_put32(buf, NGX_CACHE_PURGE_STATE_MAGIC);
    p = ngx_http_cache_purge_put32(p, NGX_CACHE_PURGE_STATE_VERSION);
    p = ngx_http_cache_purge_put32(p, (uint32_t) ns->name.len);
    p = ngx_http_cache_purge_put32(p, sizing.count);
    p = ngx_http_cache_purge_put32(p, 0);
    p = ngx_http_cache_purge_put32(p, 0);
    ngx_memcpy(p, state->epoch, 10);
    p += 10;
    ngx_memzero(p, 6);
    p += 6;
    p = ngx_http_cache_purge_put64(p, state->baseline);
    p = ngx_http_cache_purge_put64(p, state->serial);
    p = ngx_http_cache_purge_put32(p, 0);   /* checksum, filled below */
    p = ngx_http_cache_purge_put32(p, 0);
    ngx_memcpy(p, ns->name.data, ns->name.len);
    p += ns->name.len;

    ngx_memzero(&writing, sizeof(writing));
    writing.p = p;

    rc = ngx_http_cache_purge_rule_walk(state, state->exact, keybuf,
                                        NGX_CACHE_PURGE_LOGICAL_KEY_MAX,
                                        ngx_http_cache_purge_rule_write,
                                        &writing, ns->pool->log);
    if (rc == NGX_OK) {
        writing.kind = 1;
        rc = ngx_http_cache_purge_rule_walk(state, state->prefix, keybuf,
                                            NGX_CACHE_PURGE_LOGICAL_KEY_MAX,
                                            ngx_http_cache_purge_rule_write,
                                            &writing, ns->pool->log);
    }

    ngx_shmtx_unlock(&slab->mutex);

    if (rc != NGX_OK || (size_t) (writing.p - buf) != total) {
        ngx_free(buf);
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, 0,
                      "ngx_cache_purge: cannot serialize the namespace "
                      "snapshot for \"%V\"", &ns->name);
        return NGX_ERROR;
    }

    ngx_crc32_init(crc);
    (void) ngx_crc32_update(&crc, buf, (size_t) (writing.p - buf));
    ngx_crc32_final(crc);
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_STATE_CRC, crc);

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK
        || ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_TMP_SUFFIX,
                                           ngx_pid, tmp, sizeof(tmp) - 1)
        != NGX_OK)
    {
        ngx_free(buf);
        return NGX_ERROR;
    }

#if (NGX_WIN32)
    fd = ngx_open_file(tmp, NGX_FILE_WRONLY|NGX_FILE_TRUNCATE,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
#else
    /*
     * The master may run as root while the state directory is writable by
     * the worker user.  The temporary name is predictable, so it must never
     * be opened with O_TRUNC: a planted symbolic link would truncate and
     * overwrite its target.  Unlink removes a stale file or a link itself
     * without following it, and O_EXCL then refuses to follow or reuse
     * anything that appears in between; that race can only fail the
     * snapshot, which leaves the dirty marker for the next start.
     */
    (void) ngx_delete_file(tmp);
    fd = ngx_open_file(tmp,
                       NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
#endif
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create \"%s\"", tmp);
        ngx_free(buf);
        return NGX_ERROR;
    }

    written = 0;
    rc = NGX_OK;

    while (written < total) {
        n = ngx_write_fd(fd, buf + written, total - written);
        if (n <= 0) {
            rc = NGX_ERROR;
            break;
        }
        written += (size_t) n;
    }

    if (rc == NGX_OK) {
#if !(NGX_WIN32)
        if (fsync(fd) == -1) {
            rc = NGX_ERROR;
        }
#endif
    }

    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        rc = NGX_ERROR;
    }

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot write \"%s\"", tmp);
        (void) ngx_delete_file(tmp);
        ngx_free(buf);
        return NGX_ERROR;
    }

    ngx_free(buf);

    if (trylock) {
        if (!ngx_shmtx_trylock(&slab->mutex)) {
            (void) ngx_delete_file(tmp);
            return NGX_AGAIN;
        }
    } else {
        ngx_shmtx_lock(&slab->mutex);
    }

    if (state->serial != serial) {
        /* A newer invalidation owns the snapshot. */
        ngx_shmtx_unlock(&slab->mutex);
        (void) ngx_delete_file(tmp);
        return trylock ? NGX_AGAIN : NGX_OK;
    }

    rc = ngx_rename_file(tmp, path) != NGX_FILE_ERROR ? NGX_OK : NGX_ERROR;

    ngx_shmtx_unlock(&slab->mutex);

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot replace \"%s\"", path);
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    return ngx_http_cache_purge_sync_state_dir(ns);
}


ngx_int_t
ngx_http_cache_purge_generation_persist(ngx_http_cache_purge_namespace_t *ns)
{
    return ngx_http_cache_purge_generation_persist_locked(ns, 0);
}


/*
 * A new epoch is a persistent O_EXCL marker.  Keeping the marker files with
 * the cache prevents an old epoch value from becoming reachable again.
 * The epoch value itself comes from the operating system CSPRNG; the marker
 * name keeps the historic ten decimal digits, so on-disk state and cache
 * keys keep their existing format.  There is deliberately no predictable
 * counter fallback: when the CSPRNG cannot deliver, NGX_ABORT is returned
 * so the caller disables the namespace cache instead of minting a
 * guessable epoch.
 */
#define NGX_CACHE_PURGE_EPOCH_RETRIES    16
#define NGX_CACHE_PURGE_ENTROPY_TRIES    100
#define NGX_CACHE_PURGE_ENTROPY_WAIT_MS  10
#define NGX_CACHE_PURGE_EPOCH_MODULO     10000000000ULL


#if !(NGX_WIN32)
/*
 * Fill a buffer from the operating system CSPRNG.  On Linux getrandom() is
 * used with a bounded wait for the entropy pool: startup never blocks
 * forever, it degrades after roughly one second instead.  The BSDs expose
 * the same OS CSPRNG through getentropy().
 */
static ngx_int_t
ngx_http_cache_purge_entropy(u_char *buf, size_t len, ngx_log_t *log)
{
# if (NGX_LINUX) || defined(__linux__)
    size_t      done;
    unsigned    tries;
    ssize_t     n;
    ngx_err_t   err;

    done = 0;
    tries = 0;

    while (done < len) {
        n = getrandom(buf + done, len - done, GRND_NONBLOCK);
        if (n > 0) {
            done += (size_t) n;
            continue;
        }
        if (n == 0) {
            ngx_log_error(NGX_LOG_ALERT, log, 0,
                          "ngx_cache_purge: the operating system returned no "
                          "random bytes");
            return NGX_ERROR;
        }
        err = ngx_errno;
        if (err == NGX_EINTR) {
            continue;
        }
        if (err == NGX_EAGAIN && ++tries < NGX_CACHE_PURGE_ENTROPY_TRIES) {
            ngx_msleep(NGX_CACHE_PURGE_ENTROPY_WAIT_MS);
            continue;
        }
        ngx_log_error(NGX_LOG_ALERT, log, err,
                      "ngx_cache_purge: cannot obtain random bytes from the "
                      "operating system (getrandom)");
        return NGX_ERROR;
    }

    return NGX_OK;

# elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) \
       || defined(__NetBSD__)
    if (getentropy(buf, len) == -1) {
        ngx_log_error(NGX_LOG_ALERT, log, ngx_errno,
                      "ngx_cache_purge: cannot obtain random bytes from the "
                      "operating system (getentropy)");
        return NGX_ERROR;
    }
    return NGX_OK;

# else
    /*
     * Generic POSIX fallback: /dev/urandom is the same OS CSPRNG behind
     * getrandom(2).  One short read is enough for the small buffers here.
     */
    ssize_t    n;
    ngx_fd_t   fd;

    fd = ngx_open_file("/dev/urandom", NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ALERT, log, ngx_errno,
                      "ngx_cache_purge: cannot open /dev/urandom");
        return NGX_ERROR;
    }
    n = ngx_read_fd(fd, buf, len);
    if (ngx_close_file(fd) == NGX_FILE_ERROR || n != (ssize_t) len) {
        ngx_log_error(NGX_LOG_ALERT, log, ngx_errno,
                      "ngx_cache_purge: cannot read random bytes from "
                      "/dev/urandom");
        return NGX_ERROR;
    }
    return NGX_OK;
# endif
}


/* Ten decimal digits from the OS CSPRNG, in the historic epoch format. */
static ngx_int_t
ngx_http_cache_purge_epoch_digits(u_char epoch[10], ngx_log_t *log)
{
    u_char    rnd[8];
    uint64_t  v;
    ngx_int_t i;

    if (ngx_http_cache_purge_entropy(rnd, sizeof(rnd), log) != NGX_OK) {
        return NGX_ERROR;
    }

    v = ngx_http_cache_purge_get64(rnd) % NGX_CACHE_PURGE_EPOCH_MODULO;
    for (i = 9; i >= 0; i--) {
        epoch[i] = (u_char) ('0' + (v % 10));
        v /= 10;
    }

    return NGX_OK;
}
#endif


static ngx_int_t
ngx_http_cache_purge_generation_new_epoch(
    ngx_http_cache_purge_namespace_t *ns, u_char epoch[10], u_char spare[10])
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    u_char                              path[NGX_MAX_PATH + 1];
    ngx_fd_t                            fd;
    ngx_int_t                           rc;
    unsigned                            tries;

#if (NGX_WIN32)
    ngx_file_t  file;

    ngx_memzero(&file, sizeof(file));
    file.fd = NGX_INVALID_FILE;
    file.log = ns->pool->log;

    if (ngx_create_temp_file(&file, ns->state_path, ns->pool, 1, 0,
                             NGX_FILE_OWNER_ACCESS)
        != NGX_OK)
    {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, 0,
                      "ngx_cache_purge: cannot create a new epoch for "
                      "namespace \"%V\" in \"%V\"; check the state directory "
                      "and restart nginx", &ns->name, &ns->state_path->name);
        return NGX_ERROR;
    }

    if (ngx_http_cache_purge_sync_state_dir(ns) != NGX_OK) {
        return NGX_ERROR;
    }

    ngx_memcpy(state->epoch, file.name.data + file.name.len - 10, 10);
    return NGX_OK;
#else
    /*
     * Both epoch candidates were drawn before anything touched the state
     * directory, so no entropy source is needed here: the primary name is
     * tried first and the spare covers an O_EXCL collision.  O_EXCL plus
     * O_NOFOLLOW refuses links and races.
     */
    if (ns->state_path->name.len + 1 + 10 + 1 > sizeof(path)) {
        return NGX_ERROR;
    }
    ngx_memcpy(path, ns->state_path->name.data, ns->state_path->name.len);
    path[ns->state_path->name.len] = '/';
    ngx_memcpy(path + ns->state_path->name.len + 1, epoch, 10);
    path[ns->state_path->name.len + 11] = '\0';

    for (tries = 0; ; ) {
        fd = ngx_open_file(path,
                           NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                           NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
        if (fd != NGX_INVALID_FILE) {
            break;
        }
        if (tries != 0) {
            /*
             * The primary candidate already collided, so the caller's
             * buffer holds a known-conflicting epoch.  Any further
             * failure -- a second collision or an ordinary I/O error on
             * the spare -- means no candidate can be proven safe to use.
             * Refuse to cache instead of reusing the conflicting value.
             */
            ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                          "ngx_cache_purge: namespace \"%V\": no safe "
                          "epoch candidate remains in \"%V\" after a "
                          "collision (existing marker or I/O error); the "
                          "directory is being manipulated, the cache is "
                          "disabled and requests pass through without "
                          "caching until nginx is restarted",
                          &ns->name, &ns->state_path->name);
            return NGX_ABORT;
        }
        if (ngx_errno != NGX_EEXIST) {
            ngx_log_error(NGX_LOG_EMERG, ns->zone->shm.log, ngx_errno,
                          "ngx_cache_purge: cannot create a new epoch for "
                          "namespace \"%V\" in \"%V\"; check the state "
                          "directory and restart nginx", &ns->name,
                          &ns->state_path->name);
            return NGX_ERROR;
        }
        tries++;
        ngx_memcpy(path + ns->state_path->name.len + 1, spare, 10);
    }

    if (tries != 0) {
        /* the spare marker was the one created */
        ngx_memcpy(epoch, spare, 10);
    }

    /*
     * A cold rotation is only safe once the new epoch survives a crash:
     * if the marker vanished, a later start could hand out the same epoch
     * again and make invalidated cache entries reachable.  Any failure
     * to prove durability -- file fsync, close, or directory fsync --
     * disables the cache instead of using an unproven epoch, and the
     * unproven marker is removed so its name cannot linger either.
     */
    if (fsync(fd) == -1) {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot sync the new epoch \"%s\" of "
                      "namespace \"%V\"; the cache is disabled and "
                      "requests pass through without caching until nginx "
                      "is restarted", path, &ns->name);
        (void) ngx_close_file(fd);
        (void) ngx_delete_file(path);
        return NGX_ABORT;
    }

    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot close the new epoch \"%s\" "
                      "of namespace \"%V\"; the cache is disabled and "
                      "requests pass through without caching until nginx "
                      "is restarted", path, &ns->name);
        (void) ngx_delete_file(path);
        return NGX_ABORT;
    }

    rc = ngx_http_cache_purge_sync_state_dir(ns);
    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot sync the state directory of "
                      "namespace \"%V\" after creating the new epoch; the "
                      "cache is disabled and requests pass through without "
                      "caching until nginx is restarted", &ns->name);
        (void) ngx_delete_file(path);
        return NGX_ABORT;
    }

    ngx_memcpy(state->epoch, epoch, 10);
    return NGX_OK;
#endif
}


#if !(NGX_WIN32)
/*
 * The snapshot and the dirty marker decide which cache entries stay
 * reachable, and the master writes them with its own privileges.  Only the
 * master user may therefore own or write the directory.  The path itself may
 * be a symbolic link or a mount point, so it is checked, not resolved.
 */
static ngx_int_t
ngx_http_cache_purge_state_dir_prepare(ngx_http_cache_purge_namespace_t *ns)
{
    u_char           path[NGX_MAX_PATH + 1];
    ngx_file_info_t  fi;

    if (ns->state_path->name.len + 1 > sizeof(path)) {
        return NGX_ERROR;
    }

    ngx_memcpy(path, ns->state_path->name.data, ns->state_path->name.len);
    path[ns->state_path->name.len] = '\0';

    if (ngx_create_dir(path, 0700) == NGX_FILE_ERROR
        && ngx_errno != NGX_EEXIST)
    {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot create state directory \"%s\" "
                      "of namespace \"%V\"; running the namespace "
                      "non-persistent for this run", path, &ns->name);
        return NGX_ERROR;
    }

    if (ngx_file_info(path, &fi) == NGX_FILE_ERROR || !ngx_is_dir(&fi)) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: state path \"%s\" of namespace \"%V\" "
                      "is not a directory; running the namespace "
                      "non-persistent for this run", path, &ns->name);
        return NGX_ERROR;
    }

    if (fi.st_uid != geteuid() || (fi.st_mode & (S_IWGRP|S_IWOTH)) != 0) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: state directory \"%s\" of namespace "
                      "\"%V\" must be owned by the user running the nginx "
                      "master (uid %ui) and not be writable by its group or "
                      "others; running the namespace non-persistent for this "
                      "run, fix the owner and mode and restart nginx to "
                      "re-enable persistence", path, &ns->name,
                      (ngx_uint_t) geteuid());
        return NGX_ERROR;
    }

    return NGX_OK;
}
#endif


/*
 * The namespace cannot establish any safe epoch, so its cache is disabled
 * for this run: every request passes through to the origin without reading
 * or writing cache entries, and purge/refresh are refused explicitly.  The
 * state still resets so in-memory bookkeeping stays consistent, and the
 * epoch is the unmistakable zero value.  Recovery is a manual restart;
 * nothing here re-enables caching at runtime, so a flapping environment
 * cannot oscillate the namespace between caching and bypass.
 */
static ngx_int_t
ngx_http_cache_purge_namespace_disable_cache(
    ngx_http_cache_purge_namespace_t *ns, ngx_uint_t reason)
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    ngx_slab_pool_t                    *slab;

    /* Runtime demotions can happen while workers are running; the state
     * reset and the mode change must be atomic against request reads. */
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);

    ngx_http_cache_purge_generation_reset(state);
    state->baseline = state->serial = 1;
    state->full = 0;
    ngx_memset(state->epoch, '0', 10);

    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    ns->degraded_reason = reason;
    state->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    state->degraded_reason = reason;

    ngx_shmtx_unlock(&slab->mutex);

    ngx_log_error(NGX_LOG_ALERT, ns->pool->log, 0,
                  "ngx_cache_purge: namespace \"%V\": no safe cache epoch can "
                  "be established (%s); the cache is disabled and requests "
                  "pass through without caching until nginx is restarted",
                  &ns->name,
                  reason == NGX_CACHE_PURGE_DEGRADED_NO_ENTROPY
                      ? "no operating system randomness available"
                      : "persistent state is unusable");
    return NGX_OK;
}


static const ngx_str_t  ngx_http_cache_purge_degraded_reasons[] = {
    ngx_string("none"),
    ngx_string("same-uid"),
    ngx_string("state-directory"),
    ngx_string("state-lock"),
    ngx_string("lock-contention"),
    ngx_string("snapshot-io"),
    ngx_string("no-entropy"),
    ngx_string("watchdog"),
    ngx_string("parent-directory"),
    ngx_string("control-directory"),
    ngx_string("unknown")
};


/*
 * Run without persistence: no state lock, no snapshot restore or write, and
 * no watchdog persistence for this namespace.  The in-memory epoch keeps
 * invalidation semantics intact.
 *
 * Recovery is the operator's boundary, not the untrusted directory's: a
 * degraded run invalidates in memory only, so automatic restore must stay
 * forbidden after it.  The run revokes restore by poisoning the trusted
 * lineage record, which lives outside the state directory and cannot be
 * rolled back by whoever made the directory untrusted.  When that record
 * cannot be written reliably (the parent directory is not provably
 * master-private), the namespace is disabled and passes through instead:
 * nothing mutates, so the previous snapshot stays safe to restore.
 *
 * The epoch was drawn before any state-directory writes (no entropy source
 * is touched here).  On Windows there is no CSPRNG epoch source in this
 * module, and caching under a predictable epoch would make previously
 * invalidated entries reachable again, so a degraded namespace disables
 * its cache and passes through instead.
 */
static ngx_int_t
ngx_http_cache_purge_namespace_degraded_boot(ngx_http_cache_purge_namespace_t *ns,
    ngx_uint_t reason, u_char epoch[10])
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;

#if (NGX_WIN32)
    return ngx_http_cache_purge_namespace_disable_cache(ns, reason);
#else
    if (ngx_http_cache_purge_state_parent_trusted(ns) != NGX_OK
        || ngx_http_cache_purge_lineage_poison(ns) != NGX_OK)
    {
        return ngx_http_cache_purge_namespace_disable_cache(ns, reason);
    }
#endif

    ngx_http_cache_purge_generation_reset(state);
    state->baseline = state->serial = 1;
    state->full = 0;
    ngx_memcpy(state->epoch, epoch, 10);

    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
    ns->degraded_reason = reason;
    state->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
    state->degraded_reason = reason;

    ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                  "ngx_cache_purge: namespace \"%V\": running "
                  "non-persistent for this run (%V); snapshot restore and "
                  "write, the state lock and the shutdown watchdog are "
                  "skipped, the trusted lineage record now forbids "
                  "automatic restore until the operator resets the state, "
                  "cache invalidation keeps working in memory",
                  &ns->name,
                  &ngx_http_cache_purge_degraded_reasons[
                      reason < sizeof(ngx_http_cache_purge_degraded_reasons)
                                 / sizeof(ngx_http_cache_purge_degraded_reasons[0]) - 1
                      ? reason
                      : sizeof(ngx_http_cache_purge_degraded_reasons)
                        / sizeof(ngx_http_cache_purge_degraded_reasons[0]) - 1]);
    return NGX_OK;
}


/*
 * A trusted-path failure after the state lock was taken: release the lock
 * and fall back to a non-persistent run with the epoch candidates that
 * were drawn before any state-directory writes.
 */
static ngx_int_t
ngx_http_cache_purge_namespace_boot_fail(ngx_http_cache_purge_namespace_t *ns,
    ngx_uint_t reason, u_char epoch[10])
{
    ngx_http_cache_purge_state_unlock(ns);
    return ngx_http_cache_purge_namespace_degraded_boot(ns, reason, epoch);
}


static ngx_int_t
ngx_http_cache_purge_generation_boot_namespace(
    ngx_http_cache_purge_namespace_t *ns, ngx_flag_t same_uid)
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    ngx_slab_pool_t                    *slab;
    ngx_flag_t                          too_large;
    ngx_uint_t                          reason;
    /* Epoch candidates; drawn from the OS CSPRNG on POSIX before any
     * state-directory write.  Unused on Windows, where epoch naming keeps
     * the legacy temp-file form and a degraded run disables the cache. */
    u_char                              probe[10];
    u_char                              spare[10];
#if !(NGX_WIN32)
    ngx_int_t                           lineage;
    u_char                              lease_epoch[10];
    uint64_t                            lease_serial, lease_baseline;
#endif
    ngx_int_t                           rc;

    if (state == NULL) {
        ngx_log_error(NGX_LOG_EMERG, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" has no shared state; "
                      "restart nginx", &ns->name);
        return NGX_ERROR;
    }

    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

    too_large = 0;

#if !(NGX_WIN32)
    /*
     * Draw every epoch candidate before anything touches the state
     * directory: without randomness no safe epoch exists, and the
     * namespace is disabled without leaving a single artifact on disk.
     * The spare covers an O_EXCL collision; no later step needs entropy.
     */
    if (ngx_http_cache_purge_epoch_digits(probe, ns->zone->shm.log) != NGX_OK
        || ngx_http_cache_purge_epoch_digits(spare, ns->zone->shm.log)
           != NGX_OK)
    {
        return ngx_http_cache_purge_namespace_disable_cache(
            ns, NGX_CACHE_PURGE_DEGRADED_NO_ENTROPY);
    }

    if (same_uid) {
        /*
         * The owner/mode checks cannot separate a compromised worker from
         * the master here: same-UID workers can forge the snapshot, the
         * epoch markers and the CRC32.  Never restore or persist state in
         * this deployment; there is deliberately no opt-in.
         */
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": master and worker "
                      "processes run as the same user (uid %ui), so persisted "
                      "state cannot be trusted; running non-persistent for "
                      "this run", &ns->name, (ngx_uint_t) geteuid());
        return ngx_http_cache_purge_namespace_degraded_boot(
            ns, NGX_CACHE_PURGE_DEGRADED_SAME_UID, probe);
    }

    if (ngx_http_cache_purge_state_parent_trusted(ns) != NGX_OK) {
        /*
         * The lineage record lives in the parent directory.  When the
         * parent is not master-private, automatic restore can never be
         * revoked, so the run must not cache or accept invalidations:
         * the cache is disabled and requests pass through.  A dirty
         * marker is left best-effort so that even a later repair cannot
         * silently restore the unrevoked snapshot.
         */
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": the parent "
                      "directory of the state path must be owned by the "
                      "user running the nginx master (uid %ui) and not be "
                      "writable by its group or others; the cache is "
                      "disabled and requests pass through, warm restarts "
                      "and persistence commits are skipped, fix the parent "
                      "directory and reset the state to re-enable them",
                      &ns->name, (ngx_uint_t) geteuid());
        (void) ngx_http_cache_purge_state_dir_prepare(ns);
        (void) ngx_http_cache_purge_running_create(ns);
        return ngx_http_cache_purge_namespace_disable_cache(
            ns, NGX_CACHE_PURGE_DEGRADED_PARENT_DIRECTORY);
    }

    if (ngx_http_cache_purge_state_dir_prepare(ns) != NGX_OK) {
        return ngx_http_cache_purge_namespace_degraded_boot(
            ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY, probe);
    }

    if (ngx_http_cache_purge_state_lock(ns, &reason) != NGX_OK) {
        if (reason == NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION) {
            /*
             * Another live master owns the state: refuse to mutate at all
             * and pass through instead.
             */
            return ngx_http_cache_purge_namespace_disable_cache(
                ns, NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION);
        }
        return ngx_http_cache_purge_namespace_degraded_boot(ns, reason,
                                                            probe);
    }
#endif

    ns->boot_dirty = ngx_http_cache_purge_running_exists(ns);

    if (ns->boot_dirty) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" was not shut down "
                      "cleanly; rotating its epoch", &ns->name);

        /*
         * Recreate the current marker before sweeping legacy markers.  A
         * crash anywhere below must still leave a dirty namespace so the
         * next start rotates instead of restoring the pre-crash snapshot.
         */
        if (ngx_http_cache_purge_running_create(ns) != NGX_OK) {
            ngx_http_cache_purge_state_unlock(ns);
            return ngx_http_cache_purge_namespace_disable_cache(
                ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY);
        }
        ngx_http_cache_purge_running_clear_all(ns);
        ngx_http_cache_purge_generation_reset(state);
        state->baseline = state->serial = 1;
        state->full = 0;

        rc = ngx_http_cache_purge_generation_new_epoch(ns, probe, spare);
        if (rc == NGX_ABORT) {
            ngx_http_cache_purge_state_unlock(ns);
            return ngx_http_cache_purge_namespace_disable_cache(
                ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY);
        }
        if (rc != NGX_OK) {
            return ngx_http_cache_purge_namespace_boot_fail(
                ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY, probe);
        }

    } else {
        rc = NGX_DECLINED;
#if !(NGX_WIN32)
        /*
         * Restoration must be provably safe.  The directory itself cannot
         * prove it (a degraded-era writer can roll any in-directory
         * evidence back), so the trusted-side lineage record and the
         * precommitted lease decide.  The snapshot is loaded exactly once:
         * the lease is bound to its header, the trusted record's
         * full-snapshot SHA-1 is recomputed over the same bytes, and the
         * restore parses them, so validation and parsing can never
         * disagree about which snapshot body they saw.
         */
        lineage = ns->quarantine || state->quarantine
                  ? NGX_DECLINED
                  : ngx_http_cache_purge_lease_check(ns, lease_epoch,
                                                     &lease_serial,
                                                     &lease_baseline);
        if (lineage == NGX_OK) {
            /*
             * Precommit: this run may not accept a single mutation before
             * its running lease is durable.  Without it a crash after a
             * PURGE would restore the previous snapshot and resurrect the
             * purged object; failing here drops to the cold start below,
             * whose own precommit decides whether the run may cache at
             * all.
             */
            if (ngx_http_cache_purge_lease_publish(
                    ns, NGX_CACHE_PURGE_LEASE_RUNNING,
                    lease_epoch, lease_serial, lease_baseline)
                != NGX_OK)
            {
                lineage = NGX_DECLINED;
            }
        }
        if (lineage == NGX_OK) {
            u_char  *snap = NULL;
            size_t   snap_len = 0;

            lineage = ngx_http_cache_purge_state_parent_trusted(ns);
            if (lineage == NGX_OK) {
                lineage = ngx_http_cache_purge_snapshot_load(ns, &snap,
                                                             &snap_len);
            }
            if (lineage == NGX_OK
                && (ngx_memcmp(snap + 24, lease_epoch, 10) != 0
                    || ngx_http_cache_purge_get64(snap + 40) != lease_baseline
                    || ngx_http_cache_purge_get64(snap + 48) != lease_serial))
            {
                /* A clean lease must name exactly this snapshot. */
                lineage = NGX_DECLINED;
            }
            if (lineage == NGX_OK) {
                lineage = ngx_http_cache_purge_lineage_check(ns, snap,
                                                             snap_len);
            }
            if (lineage == NGX_OK) {
                rc = ngx_http_cache_purge_generation_restore(ns, slab, snap,
                                                             snap_len,
                                                             &too_large);
            }
            if (snap != NULL) {
                ngx_free(snap);
            }
        }
        if (lineage == NGX_DECLINED) {
            ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\": refusing to "
                          "restore the persisted state; it has no clean "
                          "precommitted restore lease (the control record "
                          "is missing, still running, invalid, mismatched, "
                          "its control directory or parent is untrusted, "
                          "or the parent timeline changed since the lease "
                          "was committed), or the trusted lineage record "
                          "does not match the loaded snapshot; starting "
                          "cold with a new epoch; deleting only the state "
                          "files or only the lease never restores the OLD "
                          "snapshot -- the next clean run rebuilds a fresh "
                          "lease state and warm restarts resume on their "
                          "own -- while deleting the state files AND the "
                          "lease record in \"" NGX_CACHE_PURGE_CONTROL_DIR
                          "\" (the lease name is the SHA-1 hex digest of "
                          "the state path), or configuring a genuinely "
                          "fresh state path, resets immediately",
                          &ns->name);
        }
        /* NGX_AGAIN: nothing committed yet; start cold silently. */
#endif

        if (rc == NGX_DECLINED) {
            state->baseline = state->serial = 1;
            state->full = 0;

            rc = ngx_http_cache_purge_generation_new_epoch(ns, probe, spare);
            if (rc == NGX_ABORT) {
                ngx_http_cache_purge_state_unlock(ns);
                return ngx_http_cache_purge_namespace_disable_cache(
                    ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY);
            }
            if (rc != NGX_OK) {
                return ngx_http_cache_purge_namespace_boot_fail(
                    ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY, probe);
            }

        } else if (rc != NGX_OK) {
            if (too_large) {
                /*
                 * The snapshot does not fit the shared zone, so it cannot
                 * be restored; its epoch was already dropped by the failed
                 * restore.  Keep persistence and rotate to a fresh epoch,
                 * which invalidates every existing cache entry exactly
                 * like a namespace-wide purge, and let the next shutdown
                 * persist the reset state.
                 */
                ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, 0,
                              "ngx_cache_purge: namespace \"%V\" persisted "
                              "rules do not fit its %uz byte shared zone; all "
                              "cache entries were invalidated and the epoch "
                              "rotated; increase cache_purge_namespace and "
                              "restart nginx", &ns->name, ns->zone->shm.size);
                state->baseline = state->serial = 1;
                state->full = 0;

                rc = ngx_http_cache_purge_generation_new_epoch(ns,
                                                               probe, spare);
                if (rc == NGX_ABORT) {
                    ngx_http_cache_purge_state_unlock(ns);
                    return ngx_http_cache_purge_namespace_disable_cache(
                        ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY);
                }
                if (rc != NGX_OK) {
                    return ngx_http_cache_purge_namespace_boot_fail(
                        ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY, probe);
                }

            } else {
                return ngx_http_cache_purge_namespace_boot_fail(
                    ns, NGX_CACHE_PURGE_DEGRADED_SNAPSHOT_IO, probe);
            }
        }

        if (ngx_http_cache_purge_running_create(ns) != NGX_OK) {
            ngx_http_cache_purge_state_unlock(ns);
            return ngx_http_cache_purge_namespace_disable_cache(
                ns, NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY);
        }
    }

#if !(NGX_WIN32)
    /*
     * The run is about to accept mutations, so its running lease must be
     * durable first; restore-path runs already republished it above, and
     * the idempotent rewrite keeps one code path.  Without the precommit
     * neither a restored nor a freshly rotated epoch could be proven
     * non-restorable after a crash, so the run is disabled instead.
     */
    if (ngx_http_cache_purge_lease_publish(ns, NGX_CACHE_PURGE_LEASE_RUNNING,
                                           state->epoch, state->serial,
                                           state->baseline)
        != NGX_OK)
    {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": cannot precommit "
                      "a running restore lease in the control directory "
                      "(\"" NGX_CACHE_PURGE_CONTROL_DIR "\"); the run may "
                      "not accept restorable invalidations, so the cache "
                      "is disabled and requests pass through until the "
                      "operator repairs the control directory or "
                      "configures a fresh state path", &ns->name);
        ngx_http_cache_purge_state_unlock(ns);
        return ngx_http_cache_purge_namespace_disable_cache(
            ns, NGX_CACHE_PURGE_DEGRADED_CONTROL_DIRECTORY);
    }
#endif

    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_ACTIVE;
    ns->degraded_reason = NGX_CACHE_PURGE_DEGRADED_NONE;
    state->persistence = NGX_CACHE_PURGE_PERSISTENCE_ACTIVE;
    state->degraded_reason = NGX_CACHE_PURGE_DEGRADED_NONE;
    return NGX_OK;
}


ngx_int_t
ngx_http_cache_purge_generation_boot(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t   *cmcf;
    ngx_http_cache_purge_namespace_t  **namespaces;
    ngx_uint_t                          i, j;
    ngx_flag_t                          same_uid = 0;

    if (ngx_test_config) {
        return NGX_OK;
    }
#if (nginx_version >= 1009002)
    if (ngx_dump_config) {
        return NGX_OK;
    }
#endif
    if (ngx_cache_purge_state_booted) {
        return NGX_OK;
    }

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf == NULL) {
        ngx_cache_purge_state_booted = 1;
        return NGX_OK;
    }

    namespaces = cmcf->namespaces.elts;

#if !(NGX_WIN32)
    /*
     * Trust in persisted state derives from the actual privilege boundary
     * between the master and the workers.  A master that is not root cannot
     * switch users, so its workers always share its UID; a root master
     * takes the worker user from the core configuration.
     */
    same_uid = 1;
    if (geteuid() == 0) {
        ngx_core_conf_t  *ccf;
        ngx_uid_t         worker_uid;

        ccf = (ngx_core_conf_t *) ngx_get_conf(cycle->conf_ctx,
                                               ngx_core_module);
        if (ccf != NULL && ccf->user != (uid_t) NGX_CONF_UNSET_UINT) {
            worker_uid = ccf->user;
        } else {
            worker_uid = geteuid();
        }
        same_uid = worker_uid == geteuid();
    }
#endif

    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ngx_http_cache_purge_generation_boot_namespace(namespaces[i],
                                                           same_uid)
            != NGX_OK)
        {
            for (j = 0; j <= i; j++) {
                if (namespaces[j]->lock_fd == NGX_INVALID_FILE) {
                    continue;
                }
                if (!namespaces[j]->boot_dirty) {
                    (void) ngx_http_cache_purge_running_remove(namespaces[j]);
                }
                ngx_http_cache_purge_state_unlock(namespaces[j]);
            }
            return NGX_ERROR;
        }
    }

    ngx_cache_purge_state_booted = 1;
    return NGX_OK;
}


void
ngx_http_cache_purge_generation_shutdown(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t   *cmcf;
    ngx_http_cache_purge_namespace_t  **namespaces;
    ngx_uint_t                          i;

    if (!ngx_cache_purge_state_booted) {
        return;
    }

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf != NULL) {
        namespaces = cmcf->namespaces.elts;

        for (i = 0; i < cmcf->namespaces.nelts; i++) {
            /* Degraded and disabled namespaces own no on-disk artifacts. */
            if (namespaces[i]->persistence != NGX_CACHE_PURGE_PERSISTENCE_ACTIVE)
            {
                continue;
            }

            if (ngx_http_cache_purge_generation_persist(namespaces[i])
                == NGX_OK)
            {
                /*
                 * The clean claim the next boot will check is committed
                 * first: the trusted lineage record binds the snapshot
                 * this shutdown committed, and the restore lease may turn
                 * clean only after that.  Only the completed commit may
                 * drop the dirty marker: a crash between the marker
                 * removal and the lease commit must not look clean.
                 */
                ngx_flag_t  committed = 1;

#if !(NGX_WIN32)
                u_char  digest[20];

                if (ngx_http_cache_purge_state_parent_trusted(namespaces[i])
                    != NGX_OK)
                {
                    ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log,
                                  0,
                                  "ngx_cache_purge: cannot commit the "
                                  "trusted lineage record of namespace "
                                  "\"%V\": the parent directory is not "
                                  "master-private; the next start will "
                                  "refuse to restore its snapshot",
                                  &namespaces[i]->name);
                    committed = 0;
                } else if (ngx_http_cache_purge_lineage_digest(
                               namespaces[i], digest)
                           != NGX_OK
                           || ngx_http_cache_purge_lineage_publish(
                               namespaces[i], namespaces[i]->shared->epoch,
                               namespaces[i]->shared->serial,
                               namespaces[i]->shared->baseline, digest)
                              != NGX_OK)
                {
                    ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log,
                                  0,
                                  "ngx_cache_purge: cannot commit the "
                                  "trusted lineage record of namespace "
                                  "\"%V\"; the next start will refuse to "
                                  "restore its snapshot",
                                  &namespaces[i]->name);
                    committed = 0;
                } else if (ngx_http_cache_purge_lease_publish(
                               namespaces[i],
                               NGX_CACHE_PURGE_LEASE_CLEAN,
                               namespaces[i]->shared->epoch,
                               namespaces[i]->shared->serial,
                               namespaces[i]->shared->baseline)
                           != NGX_OK)
                {
                    ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log,
                                  0,
                                  "ngx_cache_purge: cannot commit the "
                                  "clean restore lease of namespace "
                                  "\"%V\"; the next start will refuse "
                                  "to restore its snapshot",
                                  &namespaces[i]->name);
                    committed = 0;
                }
#endif

                if (committed
                    && ngx_http_cache_purge_running_remove(namespaces[i])
                       == NGX_ERROR)
                {
                    ngx_log_error(NGX_LOG_ERR, namespaces[i]->pool->log,
                                  ngx_errno,
                                  "ngx_cache_purge: cannot remove the running "
                                  "marker of namespace \"%V\"",
                                  &namespaces[i]->name);
                }
            }

            ngx_http_cache_purge_state_unlock(namespaces[i]);
        }
    }

    ngx_cache_purge_state_booted = 0;
}


/*
 * Persist the current generation rules and drop dirty markers, but keep every
 * directory lock until the master actually exits.  A busy shared-zone mutex
 * or an I/O error leaves the corresponding marker in place for crash-safe
 * epoch rotation on the next boot.
 */
ngx_int_t
ngx_http_cache_purge_generation_persist_early(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t   *cmcf;
    ngx_http_cache_purge_namespace_t  **namespaces;
    ngx_uint_t                          i;
    ngx_int_t                           rc, result;

    if (!ngx_cache_purge_state_booted) {
        return NGX_OK;
    }

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf == NULL) {
        return NGX_OK;
    }

    result = NGX_OK;
    namespaces = cmcf->namespaces.elts;

    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        /* Nothing to persist early for a namespace without persistence. */
        if (namespaces[i]->persistence != NGX_CACHE_PURGE_PERSISTENCE_ACTIVE)
        {
            continue;
        }

        rc = ngx_http_cache_purge_generation_persist_locked(namespaces[i], 1);

        if (rc == NGX_OK) {
            /*
             * Commit the clean claim before dropping the dirty marker,
             * exactly like the final shutdown: the marker removal is the
             * observable "commit complete" signal, so the lease must
             * already be clean by then.
             */
            ngx_flag_t  committed = 1;

#if !(NGX_WIN32)
            u_char  digest[20];

            if (ngx_http_cache_purge_state_parent_trusted(namespaces[i])
                != NGX_OK)
            {
                ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log, 0,
                              "ngx_cache_purge: cannot commit the trusted "
                              "lineage record of namespace \"%V\" during "
                              "the early snapshot: the parent directory "
                              "is not master-private",
                              &namespaces[i]->name);
                committed = 0;
                result = NGX_ERROR;
            } else if (ngx_http_cache_purge_lineage_digest(
                           namespaces[i], digest)
                       != NGX_OK
                       || ngx_http_cache_purge_lineage_publish(
                           namespaces[i], namespaces[i]->shared->epoch,
                           namespaces[i]->shared->serial,
                           namespaces[i]->shared->baseline, digest)
                          != NGX_OK)
            {
                ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log, 0,
                              "ngx_cache_purge: cannot commit the trusted "
                              "lineage record of namespace \"%V\" during "
                              "the early snapshot",
                              &namespaces[i]->name);
                committed = 0;
                result = NGX_ERROR;
            } else if (ngx_http_cache_purge_lease_publish(
                           namespaces[i], NGX_CACHE_PURGE_LEASE_CLEAN,
                           namespaces[i]->shared->epoch,
                           namespaces[i]->shared->serial,
                           namespaces[i]->shared->baseline)
                       != NGX_OK)
            {
                ngx_log_error(NGX_LOG_ERR, namespaces[i]->zone->shm.log, 0,
                              "ngx_cache_purge: cannot commit the clean "
                              "restore lease of namespace \"%V\" during "
                              "the early snapshot",
                              &namespaces[i]->name);
                committed = 0;
                result = NGX_ERROR;
            }
#endif

            if (committed) {
                rc = ngx_http_cache_purge_running_remove(namespaces[i]);
                if (rc == NGX_ERROR) {
                    ngx_log_error(NGX_LOG_ERR, namespaces[i]->pool->log,
                                  ngx_errno,
                                  "ngx_cache_purge: cannot remove the running "
                                  "marker of namespace \"%V\"",
                                  &namespaces[i]->name);
                    result = NGX_ERROR;
                }
            }
        } else if (rc == NGX_ERROR) {
            result = NGX_ERROR;
        } else if (rc == NGX_AGAIN && result == NGX_OK) {
            result = NGX_AGAIN;
        }
    }

    return result;
}


/*
 * Shared-zone initialization runs while nginx parses a configuration, which
 * includes -t/-T, reload and the new master of a binary upgrade.  It must
 * therefore stay purely in memory; the master lifecycle owns every
 * persistent artifact and creates/restores it once in generation_boot().
 */
static ngx_int_t
ngx_http_cache_purge_generation_init(ngx_shm_zone_t *zone, void *data)
{
    ngx_http_cache_purge_namespace_t *old = data, *ns = zone->data;
    ngx_http_cache_purge_generation_t *state;
    ngx_slab_pool_t                    *slab;

    slab = (ngx_slab_pool_t *) zone->shm.addr;
    if (old != NULL || zone->shm.exists) {
        state = old != NULL ? old->shared : slab->data;
        if (state == NULL) {
            ngx_log_error(NGX_LOG_EMERG, zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\" has no "
                          "initialized "
                          "shared state; restart nginx", &ns->name);
            return NGX_ERROR;
        }
        if (state->version != NGX_CACHE_PURGE_NAMESPACE_VERSION) {
            ngx_log_error(NGX_LOG_EMERG, zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\" has shared state "
                          "version %ui, expected %d; restart nginx",
                          &ns->name, state->version,
                          NGX_CACHE_PURGE_NAMESPACE_VERSION);
            return NGX_ERROR;
        }
        if (state->state_path.len != ns->state_path->name.len
            || ngx_memcmp(state->state_path.data, ns->state_path->name.data,
                          state->state_path.len))
        {
            ngx_log_error(NGX_LOG_EMERG, zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\" changes state "
                          "path from \"%V\" to \"%V\"; restart nginx",
                          &ns->name, &state->state_path, &ns->state_path->name);
            return NGX_ERROR;
        }
        ns->shared = state;
        if (old != NULL) {
            /* The lock outlives the old cycle that owns its descriptor. */
            ns->lock_fd = old->lock_fd;
        }
        /*
         * A reload never re-evaluates the environment: the mode and reason
         * decided at boot live in the shared state and are inherited here,
         * so a degraded or disabled namespace cannot silently resume
         * persistence, snapshot writes or caching.
         */
        ns->persistence = state->persistence;
        ns->degraded_reason = state->degraded_reason;
        ns->quarantine = state->quarantine;
        return NGX_OK;
    }

    if (ngx_cache_purge_state_booted) {
        ngx_log_error(NGX_LOG_EMERG, zone->shm.log, 0,
                      "ngx_cache_purge: cache purge namespace zone identity "
                      "changed; full restart required (zone \"%V\")",
                      &zone->shm.name);
        return NGX_ERROR;
    }

    state = ngx_slab_calloc(slab, sizeof(*state) + ns->state_path->name.len);
    if (state == NULL) {
        return NGX_ERROR;
    }
    state->version = NGX_CACHE_PURGE_NAMESPACE_VERSION;
    state->serial = state->baseline = 1;
    state->state_path.len = ns->state_path->name.len;
    state->state_path.data = (u_char *) (state + 1);
    ngx_memcpy(state->state_path.data, ns->state_path->name.data,
               state->state_path.len);

    slab->data = state;
    ns->shared = state;
    ns->persistence = state->persistence;
    ns->degraded_reason = state->degraded_reason;
    return NGX_OK;
}


ngx_http_cache_purge_namespace_t *
ngx_http_cache_purge_namespace_create(ngx_conf_t *cf, ngx_str_t *name,
    size_t size, const ngx_str_t *state_path)
{
    ngx_http_cache_purge_namespace_t  *ns;
    ngx_http_cache_purge_main_conf_t  *cmcf;
    ngx_http_cache_purge_namespace_t  **existing;
    ngx_str_t                         zone_name;
    ngx_list_part_t                  *part;
    size_t                            i;
    u_char                            c;

    if (name->len == 0 || name->len > 32 || size < 8 * ngx_pagesize) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: namespace \"%V\" has name length "
                          "%uz and shared memory size %uz bytes; expected "
                          "1 to 32 name bytes and at least %uz shared bytes",
                          name, name->len, size, (size_t) (8 * ngx_pagesize));
        return NULL;
    }
    for (i = 0; i < name->len; i++) {
        c = name->data[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z')
            && !(c >= '0' && c <= '9') && c != '_' && c != '-')
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                              "ngx_cache_purge: invalid namespace name "
                              "\"%V\"; "
                              "expected ASCII letters, digits, \"_\" or \"-\"",
                              name);
            return NULL;
        }
    }
    ns = ngx_pcalloc(cf->pool, sizeof(*ns));
    if (ns == NULL) {
        return NULL;
    }
    ns->name = *name;
    ns->pool = cf->pool;
    ns->lock_fd = NGX_INVALID_FILE;
    ns->boot_dirty = 0;
    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_ACTIVE;
    ns->degraded_reason = NGX_CACHE_PURGE_DEGRADED_NONE;
    ns->state_path = ngx_pcalloc(cf->pool, sizeof(ngx_path_t));
    if (ns->state_path == NULL) {
        return NULL;
    }
    ns->state_path->name = *state_path;
    if (ngx_conf_full_name(cf->cycle, &ns->state_path->name, 0) != NGX_OK) {
        return NULL;
    }
    /*
     * Canonical form collapses repeated separators and has no trailing
     * separator: dedup, reload identity, and the trusted lineage record
     * must all bind to the same real directory.
     */
    {
        u_char  *data = ns->state_path->name.data;
        size_t   i, w;

        w = 0;
        for (i = 0; i < ns->state_path->name.len; i++) {
            if (data[i] == '/' && w > 0 && data[w - 1] == '/') {
                continue;
            }
            data[w++] = data[i];
        }
        ns->state_path->name.len = w;
    }

    while (ns->state_path->name.len > 1
           && ns->state_path->name.data[ns->state_path->name.len - 1] == '/')
    {
        ns->state_path->name.len--;
    }

    /*
     * "." and ".." components would misplace the lineage record or the
     * parent trust checks (for example "<state>/." derives a record
     * inside the state directory).  Require a normalized path.
     */
    {
        size_t  off, comp;

        off = 0;
        while (off < ns->state_path->name.len) {
            comp = off;
            while (comp < ns->state_path->name.len
                   && ns->state_path->name.data[comp] != '/')
            {
                comp++;
            }
            if ((comp - off == 1 && ns->state_path->name.data[off] == '.')
                || (comp - off == 2 && ns->state_path->name.data[off] == '.'
                    && ns->state_path->name.data[off + 1] == '.'))
            {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "ngx_cache_purge: state path \"%V\" of "
                                   "namespace \"%V\" must not contain "
                                   "\".\" or \"..\" components",
                                   &ns->state_path->name, name);
                return NULL;
            }
            off = comp + 1;
        }
    }

#if (NGX_WIN32)
    if (ngx_add_path(cf, &ns->state_path) != NGX_OK) {
        return NULL;
    }
#endif
    /*
     * On POSIX the directory is deliberately not registered with
     * ngx_add_path(): nginx would chown it to the worker user, who could
     * then plant links or rewrite the snapshot that the master persists
     * and trusts.  The master creates and verifies it itself, see
     * ngx_http_cache_purge_state_dir_prepare().
     */

    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_cache_purge_module);
    existing = cmcf->namespaces.elts;
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (existing[i]->state_path->name.len == ns->state_path->name.len
            && ngx_memcmp(existing[i]->state_path->name.data,
                          ns->state_path->name.data,
                          ns->state_path->name.len) == 0)
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                "ngx_cache_purge: namespaces \"%V\" and \"%V\" use the same "
                "state directory \"%V\"; use a separate directory per "
                "namespace", &existing[i]->name, name, &ns->state_path->name);
            return NULL;
        }
    }

    zone_name.len = sizeof("cache_purge_namespace:") - 1 + name->len;
    zone_name.data = ngx_pnalloc(cf->pool, zone_name.len);
    if (zone_name.data == NULL) {
        return NULL;
    }
    ngx_sprintf(zone_name.data, "cache_purge_namespace:%V", name);
    if (cf->cycle->old_cycle != NULL) {
        part = &cf->cycle->old_cycle->shared_memory.part;
        for ( ;; part = part->next) {
            ngx_shm_zone_t  *zones = part->elts;
            for (i = 0; i < part->nelts; i++) {
                if (zones[i].tag == &ngx_http_cache_purge_module
                    && zones[i].shm.name.len == zone_name.len
                    && ngx_memcmp(zones[i].shm.name.data, zone_name.data,
                                  zone_name.len) == 0
                    && zones[i].shm.size != size)
                {
                    ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                        "ngx_cache_purge: namespace \"%V\" changes shared "
                        "memory size from %uz to %uz bytes; restart nginx",
                        name, zones[i].shm.size, size);
                    return NULL;
                }
            }
            if (part->next == NULL) {
                break;
            }
        }
    }
    ns->zone = ngx_shared_memory_add(cf, &zone_name, size,
                                    &ngx_http_cache_purge_module);
    if (ns->zone == NULL) {
        return NULL;
    }
    if (ns->zone->data != NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: duplicate namespace \"%V\"", name);
        return NULL;
    }
    ns->zone->data = ns;
    ns->zone->init = ngx_http_cache_purge_generation_init;
    return ns;
}


/* Byte tries have at most 256 siblings per level, independent of cache size. */
static uint64_t
ngx_http_cache_purge_generation_lookup(ngx_http_cache_purge_generation_t *state,
    ngx_str_t *key)
{
    ngx_http_cache_purge_rule_t  *node;
    uint64_t                     generation;
    size_t                       i;
    ngx_uint_t                   prefix;
    u_char                       c;

    generation = state->baseline;
    for (prefix = 0; prefix != 2; prefix++) {
        node = prefix ? state->prefix : state->exact;
        for (i = 0; i < key->len && node != NULL; i++) {
            c = prefix ? ngx_tolower(key->data[i]) : key->data[i];
            while (node != NULL && node->byte != c) {
                node = node->sibling;
            }
            if (node == NULL) {
                break;
            }
            if ((prefix || i + 1 == key->len)
                && node->generation > generation)
            {
                generation = node->generation;
            }
            node = node->child;
        }
    }
    return generation;
}


/* Reset in constant time; reclaim detached nodes in bounded subsequent calls. */
static void
ngx_http_cache_purge_generation_reset(ngx_http_cache_purge_generation_t *state)
{
    state->baseline = state->serial;
    state->exact = state->prefix = NULL;
    if (state->allocated != NULL) {
        state->tail->allocated = state->garbage;
        state->garbage = state->allocated;
        state->allocated = state->tail = NULL;
    }
}


static ngx_int_t
ngx_http_cache_purge_generation_decode(ngx_http_cache_purge_namespace_t *ns,
    ngx_str_t *key, ngx_str_t *logical, u_char **epoch, uint64_t *generation)
{
    u_char          *p;
    size_t           i, offset;
    ngx_int_t        digit;

    offset = 3 + ns->name.len + 1 + 10 + 1 + 16 + 1;
    if (key->len < offset || ngx_memcmp(key->data, "p4:", 3)
        || ngx_memcmp(key->data + 3, ns->name.data, ns->name.len)
        || key->data[3 + ns->name.len] != ':')
    {
        return NGX_DECLINED;
    }
    *epoch = key->data + 3 + ns->name.len + 1;
    if ((*epoch)[10] != ':' || (*epoch)[27] != ':') {
        return NGX_DECLINED;
    }
    for (i = 0; i < 10; i++) {
        if ((*epoch)[i] < '0' || (*epoch)[i] > '9') {
            return NGX_DECLINED;
        }
    }
    p = *epoch + 11;
    *generation = 0;
    for (i = 0; i < 16; i++) {
        digit = ngx_hextoi(p + i, 1);
        if (digit == NGX_ERROR) {
            return NGX_DECLINED;
        }
        *generation = (*generation << 4) | (uint64_t) digit;
    }
    logical->data = key->data + offset;
    logical->len = key->len - offset;
    return NGX_OK;
}


ngx_int_t
ngx_http_cache_purge_generation_invalidate(ngx_http_cache_purge_namespace_t *ns,
    ngx_str_t *key, ngx_flag_t all, ngx_str_t *expected)
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    ngx_http_cache_purge_rule_t        *node, **link;
    ngx_slab_pool_t                    *slab;
    ngx_uint_t                         n;
    size_t                             i, len;
    ngx_flag_t                         prefix;
    u_char                             c, *epoch;
    ngx_str_t                          logical;
    uint64_t                           generation;

    if (key->len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX) {
        return NGX_ERROR;
    }
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    /* Admission holds its own lock. This nested acquisition never waits;
     * no code acquires the admission lock while holding a namespace lock. */
    if (!ngx_shmtx_trylock(&slab->mutex)) {
        return NGX_AGAIN;
    }
    if (state->draining) {
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_ABORT;
    }
    if (expected != NULL
        && (ngx_http_cache_purge_generation_decode(ns, expected, &logical,
                                                   &epoch, &generation) != NGX_OK
            || logical.len != key->len
            || ngx_memcmp(logical.data, key->data, key->len)
            || ngx_memcmp(epoch, state->epoch, 10)
            || generation != ngx_http_cache_purge_generation_lookup(state, key)))
    {
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_DECLINED;
    }
    if (state->serial == (uint64_t) -1) {
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_ERROR;
    }

    for (n = 0; n < 64 && state->garbage != NULL; n++) {
        node = state->garbage;
        state->garbage = node->allocated;
        ngx_slab_free_locked(slab, node);
    }
    state->serial++;
    len = key->len;
    prefix = expected == NULL && len != 0 && key->data[len - 1] == '*';
    if (prefix) {
        len--;
    }
    if (all || len == 0) {
        ngx_http_cache_purge_generation_reset(state);
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_OK;
    }
    link = prefix ? &state->prefix : &state->exact;
    /* Empty selectors returned above; at least one trie node is visited. */
    i = 0;
    do {
        c = prefix ? ngx_tolower(key->data[i]) : key->data[i];
        while (*link != NULL && (*link)->byte != c) {
            link = &(*link)->sibling;
        }
        if (*link == NULL) {
            node = ngx_slab_calloc_locked(slab, sizeof(*node));
            if (node == NULL) {
                /*
                 * Bounded memory: pressure broadens invalidation to the
                 * namespace so an invalidated key never becomes reachable.
                 * Report it explicitly instead of claiming success.
                 */
                ngx_http_cache_purge_generation_reset(state);
                state->full++;
                ngx_shmtx_unlock(&slab->mutex);
                return NGX_CACHE_PURGE_NAMESPACE_FULL;
            }
            node->byte = c;
            node->allocated = state->allocated;
            state->allocated = node;
            if (state->tail == NULL) {
                state->tail = node;
            }
            *link = node;
        }
        node = *link;
        link = &node->child;
    } while (++i < len);
    node->generation = state->serial;
    ngx_shmtx_unlock(&slab->mutex);
    return NGX_OK;
}


static void
ngx_http_cache_purge_generation_cleanup(void *data)
{
    (void) data;
}


ngx_int_t
ngx_http_cache_purge_generation_key(ngx_http_request_t *r,
    ngx_http_cache_purge_namespace_t *ns, ngx_http_complex_value_t *expression,
    ngx_str_t *logical, ngx_str_t *encoded)
{
    ngx_pool_cleanup_t                        *cln;
    ngx_http_cache_purge_generation_request_t *ctx;
    ngx_http_cache_purge_snapshot_t           *snap;
    ngx_slab_pool_t                           *slab;
    ngx_str_t                                 key;
    uint64_t                                  generation;
    u_char                                   *p;
    ngx_int_t                                 rc;

    ctx = NULL;
    for (cln = r->pool->cleanup; cln != NULL; cln = cln->next) {
        if (cln->handler == ngx_http_cache_purge_generation_cleanup) {
            ctx = cln->data;
            if (ctx->request == r) {
                break;
            }
            ctx = NULL;
        }
    }
    if (ctx == NULL) {
        cln = ngx_pool_cleanup_add(r->pool, sizeof(*ctx));
        if (cln == NULL) {
            return NGX_ERROR;
        }
        ctx = cln->data;
        ngx_memzero(ctx, sizeof(*ctx));
        ctx->request = r;
        cln->handler = ngx_http_cache_purge_generation_cleanup;
    }
    if (ctx->evaluating) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "ngx_cache_purge: \"cache_purge_key\" for namespace "
                      "\"%V\" recursively refers to itself", &ns->name);
        return NGX_ERROR;
    }
    ctx->evaluating = 1;
    rc = ngx_http_complex_value(r, expression, &key);
    ctx->evaluating = 0;
    if (rc != NGX_OK) {
        return NGX_ERROR;
    }
    if (key.len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX) {
        return NGX_DECLINED;
    }
    for (snap = ctx->snapshots; snap != NULL; snap = snap->next) {
        if (snap->ns == ns && snap->logical.len == key.len
            && ngx_memcmp(snap->logical.data, key.data, key.len) == 0)
        {
            *logical = snap->logical;
            *encoded = snap->encoded;
            return NGX_OK;
        }
    }
    snap = ngx_pcalloc(r->pool, sizeof(*snap));
    if (snap == NULL) {
        return NGX_ERROR;
    }
    snap->encoded.data = ngx_pnalloc(r->pool, key.len + ns->name.len + 32);
    if (snap->encoded.data == NULL) {
        return NGX_ERROR;
    }
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    generation = ngx_http_cache_purge_generation_lookup(ns->shared, &key);
    p = ngx_sprintf(snap->encoded.data, "p4:%V:%*s:%016xL:", &ns->name,
                    (size_t) 10, ns->shared->epoch, generation);
    ngx_shmtx_unlock(&slab->mutex);
    snap->logical.data = p;
    snap->logical.len = key.len;
    p = ngx_cpymem(p, key.data, key.len);
    snap->encoded.len = p - snap->encoded.data;
    snap->ns = ns;
    snap->next = ctx->snapshots;
    ctx->snapshots = snap;
    *logical = snap->logical;
    *encoded = snap->encoded;
    return NGX_OK;
}


ngx_int_t
ngx_http_cache_purge_generation_stale(ngx_http_cache_purge_namespace_t *ns,
    ngx_str_t *key)
{
    ngx_slab_pool_t *slab;
    ngx_str_t logical;
    u_char *epoch;
    uint64_t generation, current;
    ngx_flag_t stale;

    if (ngx_http_cache_purge_generation_decode(ns, key, &logical, &epoch,
                                               &generation) != NGX_OK)
    {
        return NGX_DECLINED;
    }
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    current = ngx_http_cache_purge_generation_lookup(ns->shared, &logical);
    stale = ngx_memcmp(epoch, ns->shared->epoch, 10) != 0 || generation < current;
    ngx_shmtx_unlock(&slab->mutex);
    return stale ? NGX_OK : NGX_DECLINED;
}


/* Everything an external file scanner needs to apply the same predicate as
 * ngx_http_cache_purge_generation_stale() to files it reads from disk, except
 * the per-key rules. A file is stale when its epoch differs from "epoch" or its
 * generation is below "baseline". When "rules" is false the live generation of
 * every key equals "baseline", so any other file is live. When "rules" is true
 * a file at or above "baseline" may still be stale through an exact or prefix
 * rule. One short critical section, the same lock the request path takes. */
void
ngx_http_cache_purge_generation_view(ngx_http_cache_purge_namespace_t *ns,
    ngx_http_cache_purge_generation_view_t *view)
{
    ngx_slab_pool_t  *slab;

    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    ngx_memcpy(view->epoch, ns->shared->epoch, 10);
    view->serial = ns->shared->serial;
    view->baseline = ns->shared->baseline;
    view->full = ns->shared->full;
    view->rules = ns->shared->exact != NULL || ns->shared->prefix != NULL;
    /* The shared mode: runtime demotes must be visible in every worker. */
    view->persistence = ns->shared->persistence;
    view->degraded_reason = ns->shared->degraded_reason;
    ngx_shmtx_unlock(&slab->mutex);
}


ngx_uint_t
ngx_http_cache_purge_namespace_persistence(ngx_http_cache_purge_namespace_t *ns)
{
    return ns->persistence;
}


/*
 * Request and status paths read the mode from the shared state under the
 * namespace lock: a runtime demote (for example an atfork watchdog
 * restart failure) then reaches every existing worker immediately,
 * instead of only the master that performed the demotion.
 */
ngx_flag_t
ngx_http_cache_purge_namespace_bypassed(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_slab_pool_t  *slab;
    ngx_flag_t        disabled;

    if (ns->shared == NULL) {
        return 0;
    }

    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    disabled = ns->shared->persistence == NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    ngx_shmtx_unlock(&slab->mutex);

    return disabled;
}


void
ngx_http_cache_purge_namespace_demote(ngx_http_cache_purge_namespace_t *ns,
    ngx_uint_t reason)
{
    if (ns->persistence == NGX_CACHE_PURGE_PERSISTENCE_DISABLED) {
        return;
    }
#if !(NGX_WIN32)
    /*
     * The run continues with in-memory invalidations that the shutdown
     * will not persist.  Automatic restore must be revoked: when the
     * lineage record cannot be poisoned, degraded caching would leave the
     * old snapshot restorable, so the cache is disabled instead.
     */
    if (ngx_http_cache_purge_state_parent_trusted(ns) != NGX_OK
        || ngx_http_cache_purge_lineage_poison(ns) != NGX_OK)
    {
        /*
         * The run already accepted uncommitted invalidations, and no
         * post-failure write is needed to revoke them: the running lease
         * was published before the first mutation, and the disabled
         * shutdown never transitions it to clean, so the next boot
         * refuses to restore the previous snapshot.  The quarantine
         * flag mirrors the revocation into shared memory for reloads.
         */
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": a runtime demote "
                      "revoked automatic restore; the precommitted running "
                      "lease in \"" NGX_CACHE_PURGE_CONTROL_DIR "\" now "
                      "forbids restore of the previous snapshot until the "
                      "operator deletes the persisted state files and the "
                      "lease record, or configures a fresh state path",
                      &ns->name);
        ns->quarantine = 1;
        if (ns->shared != NULL) {
            ngx_slab_pool_t  *slab;

            slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
            ngx_shmtx_lock(&slab->mutex);
            ns->shared->quarantine = 1;
            ngx_shmtx_unlock(&slab->mutex);
        }
        (void) ngx_http_cache_purge_namespace_disable_cache(ns, reason);
        return;
    }
#endif
    if (ns->shared != NULL) {
        ngx_slab_pool_t  *slab;

        slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
        ngx_shmtx_lock(&slab->mutex);
        ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
        ns->degraded_reason = reason;
        ns->shared->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
        ns->shared->degraded_reason = reason;
        ngx_shmtx_unlock(&slab->mutex);
    }
}


ngx_flag_t
ngx_http_cache_purge_persistence_active(ngx_array_t *namespaces)
{
    ngx_http_cache_purge_namespace_t  **ns;
    ngx_uint_t                          i;

    ns = namespaces->elts;
    for (i = 0; i < namespaces->nelts; i++) {
        if (ns[i]->persistence == NGX_CACHE_PURGE_PERSISTENCE_ACTIVE) {
            return 1;
        }
    }
    return 0;
}


ngx_int_t
ngx_http_cache_purge_generation_current(ngx_http_cache_purge_namespace_t *ns,
    ngx_str_t *key, ngx_str_t *logical)
{
    ngx_slab_pool_t *slab;
    u_char *epoch;
    uint64_t generation, current;
    ngx_flag_t matches;

    if (ngx_http_cache_purge_generation_decode(ns, key, logical, &epoch,
                                               &generation) != NGX_OK)
    {
        return NGX_DECLINED;
    }
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    current = ngx_http_cache_purge_generation_lookup(ns->shared, logical);
    matches = ngx_memcmp(epoch, ns->shared->epoch, 10) == 0 && generation == current;
    ngx_shmtx_unlock(&slab->mutex);
    return matches ? NGX_OK : NGX_DECLINED;
}


#endif
