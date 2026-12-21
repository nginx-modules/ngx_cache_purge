/*
 * Copyright (C) 2026, Denys Denysov
 * Distributed under the same BSD license as ngx_cache_purge_module.c.
 */
#include <ngx_config.h>
#include "ngx_cache_purge.h"

#if (NGX_HTTP_CACHE)

#if !(NGX_WIN32)
#include <unistd.h>
/* getrandom and getentropy are declared here on Linux, macOS and FreeBSD. */
#if (NGX_LINUX) || defined(__linux__) || defined(__APPLE__) \
    || (defined(__FreeBSD__) && __FreeBSD_version >= 1200000)
#include <sys/random.h>
#endif
#endif

#include <ngx_sha1.h>

#include "ngx_cache_purge_persistence.h"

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
    /*
     * Mutation commit evidence.  A mutation runs as an explicit
     * begin/change/publish/commit sequence (see
     * ngx_http_cache_purge_generation_invalidate); mutation_in_progress is
     * set from the first externally visible step until the commit record,
     * committed_serial always names the serial of the last fully committed
     * mutation, and poisoned latches once a snapshot observes an interrupted
     * mutation with no live mutator left to finish it.  While the evidence
     * says a mutation is unfinished no snapshot may be published as clean:
     * a killed worker must never leave a half-mutation behind a clean lease.
     */
    uint64_t                     committed_serial;
    ngx_uint_t                   mutation_in_progress;
    ngx_uint_t                   poisoned;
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

/*
 * Per-boot plan for one namespace.  Lives in the registry until the global
 * commit point; every fallible decision and every durable precommit artifact
 * is prepared before any namespace becomes visible as active.
 */
#define NGX_CACHE_PURGE_BOOT_PERSISTENT  0
#define NGX_CACHE_PURGE_BOOT_DEGRADED    1
#define NGX_CACHE_PURGE_BOOT_DISABLED    2

typedef struct {
    ngx_uint_t                          outcome;
    ngx_uint_t                          reason;
    ngx_flag_t                          too_large;
    ngx_flag_t                          restore_valid;
    u_char                              probe[10];
    u_char                              spare[10];
    ngx_http_cache_purge_generation_t  *restore;
} ngx_http_cache_purge_boot_plan_t;

static void ngx_http_cache_purge_generation_reset(
    ngx_http_cache_purge_generation_t *state);

#if !(NGX_WIN32)
static ngx_int_t ngx_http_cache_purge_entropy(u_char *buf, size_t len,
    ngx_log_t *log);
static ngx_int_t ngx_http_cache_purge_tmp_random(u_char hex[16],
    ngx_log_t *log);
#endif

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
static ngx_int_t ngx_http_cache_purge_state_dir_open(
    ngx_http_cache_purge_namespace_t *ns, ngx_dir_t *dir);
#endif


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
#define NGX_CACHE_PURGE_NAMESPACE_VERSION  8
#define NGX_CACHE_PURGE_STATE_MAX      (64 * 1024 * 1024)
#define NGX_CACHE_PURGE_STATE_HEADER   64
#define NGX_CACHE_PURGE_STATE_CRC      56
/* Exclusive-create retries for an unpredictable temporary name.  A fresh
 * name is drawn from the OS CSPRNG on every attempt; the bound only caps a
 * pathological EEXIST loop, it is never a predictable fallback. */
#define NGX_CACHE_PURGE_TMP_RETRIES    8

/*
 * Bound on the nodes one rule-trie walk visits.  The trie is shared memory
 * any worker can write, so a planted cycle must not spin the master's
 * snapshot forever.  Every node on the path of a published rule stands for
 * at least one byte of the snapshot, and a snapshot above
 * NGX_CACHE_PURGE_STATE_MAX is never published, so published rules alone
 * stay well below this bound.  A tree that reaches it is corrupted, hostile
 * or overgrown; the failed walk keeps the dirty marker for a cold start.
 */
#define NGX_CACHE_PURGE_RULE_WALK_MAX  NGX_CACHE_PURGE_STATE_MAX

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

/*
 * Restorable snapshot, validated into a private temporary model before any
 * shared state or slab memory is touched.  Every field a committed snapshot
 * must have -- header, namespace identity, counters, rule kind, key length,
 * generation relationships, duplicates and exact length -- is checked here;
 * only a model that validates in full reaches the commit phase.  Entry keys
 * borrow the caller's single bounded snapshot buffer, which the trusted
 * lineage digest was computed over, so validation and parsing can never
 * disagree about which body they saw.
 */
typedef struct {
    u_char      kind;    /* 0 = exact rule, 1 = prefix rule */
    u_char     *key;     /* borrowed: points into the snapshot buffer */
    uint32_t    len;     /* 1..NGX_CACHE_PURGE_LOGICAL_KEY_MAX */
    uint64_t    generation;
} ngx_http_cache_purge_snapshot_entry_t;

typedef struct {
    u_char                               epoch[10];
    uint64_t                             baseline;
    uint64_t                             serial;
    ngx_uint_t                           count;
    ngx_http_cache_purge_snapshot_entry_t  *entries;
    ngx_uint_t                           capacity;
} ngx_http_cache_purge_snapshot_model_t;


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
    size_t                              visited = 0;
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

        if (++visited > NGX_CACHE_PURGE_RULE_WALK_MAX) {
            ngx_free(frames);
            return NGX_ERROR;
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


#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
/*
 * Relative name of a state file below the verified directory descriptor.
 * Every persistent file operation resolves through the descriptor with
 * ngx_openat_file()/unlinkat()/renameat(); the configured path is only a
 * label once the descriptor is anchored.
 */
static ngx_int_t
ngx_http_cache_purge_state_name(ngx_http_cache_purge_namespace_t *ns,
    const char *suffix, ngx_pid_t pid, u_char *buf, size_t size)
{
    size_t  len;
    u_char  token[65];
    u_char *p;

    len = ngx_http_cache_purge_state_token(ns, token);

    if (pid == 0) {
        p = ngx_snprintf(buf, size, "%*s.%s", len, token, suffix);
    } else {
        p = ngx_snprintf(buf, size, "%*s.%P.%s", len, token, pid, suffix);
    }

    if (p == buf + size) {
        return NGX_ERROR;
    }

    *p = '\0';
    return NGX_OK;
}


/*
 * Open a state file relative to the verified state directory descriptor.
 * The descriptor is anchored to the device/inode proved master-private at
 * boot, so a path swapped in below the configured path cannot redirect the
 * operation.  The descriptor is close-on-exec so a future exec'd helper
 * never inherits it.
 */
static ngx_fd_t
ngx_http_cache_purge_state_open_at(ngx_http_cache_purge_namespace_t *ns,
    u_char *name, ngx_uint_t mode, ngx_uint_t create, ngx_uint_t access)
{
    ngx_fd_t  fd;

#ifdef O_CLOEXEC
    mode |= O_CLOEXEC;
#endif
    fd = ngx_openat_file(ns->registry->state_dir_fd, name, mode, create,
                         access);
    if (fd == NGX_INVALID_FILE) {
        return fd;
    }

    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) {
        (void) ngx_close_file(fd);
        return NGX_INVALID_FILE;
    }

    return fd;
}


#if !(NGX_WIN32) && (NGX_CACHE_PURGE_HAVE_OFD_LOCK && NGX_HAVE_OPENAT \
                     && NGX_CACHE_PURGE_HAVE_AT)
/*
 * A state file is trusted only while it is a regular file owned by the
 * master, has no aliases (a hardlink would let another directory entry keep
 * a replaced file alive), and grants no group/other access.
 */
static ngx_flag_t
ngx_http_cache_purge_state_file_trusted(ngx_file_info_t *fi)
{
    return ngx_is_file(fi) && fi->st_uid == geteuid() && fi->st_nlink == 1
           && (fi->st_mode & 077) == 0;
}
#endif


static ngx_int_t
ngx_http_cache_purge_state_unlink(ngx_http_cache_purge_namespace_t *ns,
    u_char *name)
{
    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
    return unlinkat(ns->registry->state_dir_fd, (char *) name, 0) == 0
           ? NGX_OK : NGX_ERROR;
}


static ngx_int_t
ngx_http_cache_purge_state_rename(ngx_http_cache_purge_namespace_t *ns,
    u_char *old, u_char *new)
{
    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
    return renameat(ns->registry->state_dir_fd, (char *) old,
                    ns->registry->state_dir_fd, (char *) new) == 0
           ? NGX_OK : NGX_ERROR;
}
#endif


/*
 * A rename or a marker creation is only durable once the directory entry
 * itself is on disk.  Without this sync a power loss can leave an older
 * snapshot with no running marker, which would restore stale rules.
 */
static ngx_int_t
ngx_http_cache_purge_sync_state_dir(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ns->registry != NULL
        && ns->registry->state_dir_fd != NGX_INVALID_FILE)
    {
        if (fsync(ns->registry->state_dir_fd) == -1) {
            ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                          "ngx_cache_purge: cannot sync the state directory "
                          "of namespace \"%V\"", &ns->name);
            return NGX_ERROR;
        }

        return NGX_OK;
    }
#endif

    /*
     * No descriptor-relative backend: there is no directory descriptor to
     * sync, and the Windows C library has no fsync at all.
     */
    (void) ns;
    return NGX_OK;
}


#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
/*
 * Unpredictable exclusive temporary name below the verified state
 * directory: <namespace-token>.<16 CSPRNG hex>.tmp.  The name is never
 * pre-unlinked and never predictable, so nothing can be planted at it and
 * no stale file is removed behind a racing peer; O_EXCL creation either
 * succeeds on a fresh name or the publication fails, which leaves the dirty
 * marker for the next start.
 */
static ngx_int_t
ngx_http_cache_purge_state_tmp_name(ngx_http_cache_purge_namespace_t *ns,
    u_char hex[16], u_char *buf, size_t size)
{
    u_char  token[65];
    size_t  len;
    u_char *p;

    if (ngx_http_cache_purge_tmp_random(hex, ns->pool->log) != NGX_OK) {
        return NGX_ERROR;
    }

    len = ngx_http_cache_purge_state_token(ns, token);

    if (len + 1 + 16 + 1 + sizeof(NGX_CACHE_PURGE_TMP_SUFFIX) > size) {
        return NGX_ERROR;
    }

    p = ngx_cpymem(buf, token, len);
    *p++ = '.';
    p = ngx_cpymem(p, hex, 16);
    *p++ = '.';
    p = ngx_cpymem(p, NGX_CACHE_PURGE_TMP_SUFFIX,
                   sizeof(NGX_CACHE_PURGE_TMP_SUFFIX) - 1);
    *p = '\0';

    return NGX_OK;
}


/*
 * Create the exclusive temporary file of a snapshot publication.  Every
 * attempt draws a fresh unpredictable name and opens it with
 * O_WRONLY|O_EXCL|O_NOFOLLOW (plus close-on-exec) at owner-only mode below
 * the verified directory descriptor; a collision only retries with a new
 * name, and any other failure, including a missing entropy source, fails
 * the publication outright.
 */
static ngx_fd_t
ngx_http_cache_purge_state_tmp_create(
    ngx_http_cache_purge_namespace_t *ns, u_char *tmpname, size_t size)
{
    ngx_fd_t  fd;
    unsigned  tries;
    u_char    hex[16];

    for (tries = 0; tries < NGX_CACHE_PURGE_TMP_RETRIES; tries++) {
        if (ngx_http_cache_purge_state_tmp_name(ns, hex, tmpname, size)
            != NGX_OK)
        {
            return NGX_INVALID_FILE;
        }

        fd = ngx_http_cache_purge_state_open_at(
                 ns, tmpname,
                 NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                 NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
        if (fd != NGX_INVALID_FILE) {
            return fd;
        }

        if (ngx_errno != NGX_EEXIST) {
            return NGX_INVALID_FILE;
        }
    }

    ngx_set_errno(NGX_EEXIST);
    return NGX_INVALID_FILE;
}


/*
 * Ordered durability for the serialized snapshot bytes: complete writes,
 * file fsync, and a checked close.  The descriptor is closed exactly once
 * on every path and the first failure's errno is kept, so a failed close
 * cannot mask a failed fsync.  A zero-progress write on a positive-length
 * request need not set errno, so it is a deterministic hard error: an
 * incomplete temporary must never reach the rename and be published as a
 * clean snapshot.
 */
static ngx_int_t
ngx_http_cache_purge_state_tmp_commit(ngx_http_cache_purge_namespace_t *ns,
    ngx_fd_t fd, u_char *buf, size_t total)
{
    size_t   written;
    ssize_t  n;
    ngx_err_t  err;

    written = 0;
    err = 0;

    while (written < total) {
        n = ngx_write_fd(fd, buf + written, total - written);
        if (n < 0) {
            err = ngx_errno;
            if (err == 0) {
                err = EIO;
            }
            break;
        }
        if (n == 0) {
            err = EIO;
            break;
        }
        written += (size_t) n;
    }

#if !(NGX_WIN32)
    if (err == 0 && fsync(fd) == -1) {
        err = ngx_errno;
    }
#endif

    if (ngx_close_file(fd) == NGX_FILE_ERROR && err == 0) {
        err = ngx_errno;
    }

    if (err != 0) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, err,
                      "ngx_cache_purge: cannot publish the snapshot "
                      "temporary file of namespace \"%V\" in \"%V\"",
                      &ns->name, &ns->state_path->name);
        ngx_set_errno(err);
        return NGX_ERROR;
    }

    return NGX_OK;
}


/*
 * Atomic publication of the committed temporary file and the durability of
 * the replacement itself: a descriptor-relative rename over the snapshot
 * name, then the directory fsync that makes the rename survive a crash.
 * The temporary name is gone once the rename succeeds, so failures after
 * this point never touch it and never delete authentic state.
 */
static ngx_int_t
ngx_http_cache_purge_state_tmp_install(ngx_http_cache_purge_namespace_t *ns,
    u_char *tmpname, u_char *name)
{
    if (ngx_http_cache_purge_state_rename(ns, tmpname, name) != NGX_OK) {
        return NGX_ERROR;
    }

    return ngx_http_cache_purge_sync_state_dir(ns);
}
#endif


/*
 * Best-effort sweep of crashed snapshot publications: any leftover
 * <namespace-token>.*.tmp name below the verified directory.  Called with
 * the exclusive state lock held, so no other master can be writing a
 * temporary file here; the leftovers are pure garbage and removing them
 * loses no evidence.  A failed sweep must not fail the boot.
 */
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
static void
ngx_http_cache_purge_state_tmp_clear_all(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_dir_t  dir;
    u_char     token[65];
    u_char     namebuf[96];
    u_char    *name;
    size_t     len, nlen, tlen;

    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return;
    }
    if (ngx_http_cache_purge_state_dir_open(ns, &dir) == NGX_ERROR) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot sweep stale snapshot "
                      "temporary files of namespace \"%V\"", &ns->name);
        return;
    }

    tlen = ngx_http_cache_purge_state_token(ns, token);
    len = sizeof(".tmp") - 1;

    for ( ;; ) {
        /*
         * The end of a directory is told through errno, which is left
         * untouched by readdir(2) and set to NGX_ENOMOREFILES on Windows;
         * errno is cleared first so that any other value is an iteration
         * error that must never be mistaken for a completed sweep.
         */
        ngx_set_errno(0);
        if (ngx_read_dir(&dir) == NGX_ERROR) {
            if (ngx_errno != NGX_ENOMOREFILES) {
                ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                              "ngx_cache_purge: cannot iterate the state "
                              "directory while sweeping stale snapshot "
                              "temporary files of namespace \"%V\"",
                              &ns->name);
            }
            break;
        }

        name = ngx_de_name(&dir);
        nlen = ngx_de_namelen(&dir);

        if (nlen <= tlen + len
            || ngx_memcmp(name, token, tlen) != 0
            || name[tlen] != '.'
            || ngx_memcmp(name + nlen - len, ".tmp", len) != 0)
        {
            continue;
        }

        if (nlen + 1 <= sizeof(namebuf)) {
            ngx_memcpy(namebuf, name, nlen);
            namebuf[nlen] = '\0';
            if (ngx_http_cache_purge_state_unlink(ns, namebuf) != NGX_OK) {
                ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                              "ngx_cache_purge: cannot remove a stale "
                              "snapshot temporary file of namespace \"%V\"",
                              &ns->name);
            }
        }
    }

    (void) ngx_close_dir(&dir);
}
#endif


#if !(NGX_WIN32)
/*
 * open(O_NOFOLLOW) on a symbolic link fails with ELOOP on Linux, macOS and
 * the other POSIX systems, with EMLINK on FreeBSD and with EFTYPE on NetBSD.
 */
static ngx_flag_t
ngx_http_cache_purge_open_refused_link(ngx_err_t err)
{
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
}
#endif


/*
 * One open-file-description lock per state directory, acquired by the
 * master on the descriptor anchored to the verified state directory.
 * Linux OFD locks are inherited by the daemon fork and remain held until
 * the final descriptor for that open file description closes: forked
 * workers and cache helpers inherit only a reference, which their
 * init_process close-only abandonment drops, while the daemon or
 * foreground master keeps its own reference for the whole run.  A failure
 * sets *reason for the degraded boot that follows; without a trustworthy
 * lock there is no exclusive ownership of the state files.
 */
static ngx_int_t
ngx_http_cache_purge_state_lock(ngx_http_cache_purge_namespace_t *ns,
    ngx_uint_t *reason)
{
#if (NGX_WIN32)
    ns->registry->state_lock_fd = NGX_INVALID_FILE;
    return NGX_OK;
#elif !(NGX_CACHE_PURGE_HAVE_OFD_LOCK && NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    (void) ns;
    /*
     * Never substitute legacy process-associated fcntl locks or an
     * unverified flock backend, and never take the lock through absolute
     * paths when the verified descriptor backend is missing: without the
     * complete anchored backend the namespace runs the explicit
     * non-persistent degraded path.
     */
    ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                  "ngx_cache_purge: namespace \"%V\" has no fork-safe "
                  "open-file-description lock backend on this platform; "
                  "running the namespace non-persistent for this run",
                  &ns->name);
    *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
    return NGX_ERROR;
#else
    ngx_fd_t    fd;
    ngx_file_info_t  fi;
    struct flock fl;
    ngx_flag_t  created;

    /* A link at the lock name must not redirect the open or the lock. */
    fd = ngx_http_cache_purge_state_open_at(
             ns, (u_char *) NGX_CACHE_PURGE_LOCK_NAME,
             NGX_FILE_RDWR|NGX_CACHE_PURGE_OPEN_NOFOLLOW
             |NGX_CACHE_PURGE_OPEN_NONBLOCK|O_EXCL,
             NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
    created = fd != NGX_INVALID_FILE;
    if (!created && ngx_errno == NGX_EEXIST) {
        fd = ngx_http_cache_purge_state_open_at(
                 ns, (u_char *) NGX_CACHE_PURGE_LOCK_NAME,
                 NGX_FILE_RDWR|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                 |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                 NGX_FILE_OPEN, 0);
    }
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot open namespace lock; "
                      "running the namespace non-persistent for this run");
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR
        || !ngx_http_cache_purge_state_file_trusted(&fi))
    {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: namespace lock file is not a regular "
                      "file owned by the nginx master with master-only "
                      "access and no hard links; running the namespace "
                      "non-persistent for this run");
        (void) ngx_close_file(fd);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }

    if (fchmod(fd, 0600) == -1) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot restrict namespace lock; "
                      "running the namespace non-persistent for this run");
        (void) ngx_close_file(fd);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_ERROR;
    }

    ngx_memzero(&fl, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;

    if (fcntl(fd, F_OFD_SETLK, &fl) == -1) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: namespace \"%V\" is locked by another "
                      "live nginx master; a binary upgrade or a second "
                      "container using the same state directory is not "
                      "supported; the cache is disabled and requests pass "
                      "through", &ns->name);
        (void) ngx_close_file(fd);
        *reason = NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION;
        return NGX_ERROR;
    }

    ns->registry->lock_created = created;
    ns->registry->lock_dev = (uint64_t) fi.st_dev;
    ns->registry->lock_ino = (uint64_t) fi.st_ino;
    ns->registry->state_lock_fd = fd;
    return NGX_OK;
#endif
}


static void
ngx_http_cache_purge_state_unlock(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_CACHE_PURGE_HAVE_OFD_LOCK)
    struct flock fl;
#endif

    if (ns->registry == NULL
        || ns->registry->state_lock_fd == NGX_INVALID_FILE)
    {
        return;
    }

#if (NGX_CACHE_PURGE_HAVE_OFD_LOCK)
    ngx_memzero(&fl, sizeof(fl));
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    (void) fcntl(ns->registry->state_lock_fd, F_OFD_SETLK, &fl);
#endif

    if (ngx_close_file(ns->registry->state_lock_fd) == NGX_FILE_ERROR) {
        ngx_log_error(NGX_LOG_ALERT, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot close the state lock for "
                      "namespace \"%V\"", &ns->name);
    }
    ns->registry->state_lock_fd = NGX_INVALID_FILE;
    ns->registry->lock_dev = 0;
    ns->registry->lock_ino = 0;
}


#if !(NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
/*
 * Rename over an existing destination.  POSIX renames over it; MoveFile on
 * Windows does not, so the file is replaced there the way the core renames
 * over a cache entry, in two steps: if the second one fails, the old
 * destination is already gone.  Nothing is ever restored on Windows (see
 * boot_plan, which needs the trusted lease), so no later start can pay for
 * that.
 */
static ngx_int_t
ngx_http_cache_purge_replace_file(u_char *from, u_char *to, ngx_log_t *log)
{
#if (NGX_WIN32)
    ngx_str_t   from_s, to_s;
    ngx_err_t   err;
#endif

    if (ngx_rename_file(from, to) != NGX_FILE_ERROR) {
        return NGX_OK;
    }

#if !(NGX_WIN32)
    (void) log;
    return NGX_ERROR;
#else
    err = ngx_errno;
    if (err != NGX_EEXIST && err != NGX_EEXIST_FILE) {
        return NGX_ERROR;
    }

    from_s.data = from;
    from_s.len = ngx_strlen(from);
    to_s.data = to;
    to_s.len = ngx_strlen(to);

    /* The first error is the expected one; the second names the failure. */
    err = ngx_win32_rename_file(&from_s, &to_s, log);
    if (err != 0) {
        ngx_set_errno(err);
        return NGX_ERROR;
    }

    return NGX_OK;
#endif
}
#endif


static ngx_int_t
ngx_http_cache_purge_running_create(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char           path[96], tmp[128];
    ngx_fd_t         fd;
    ngx_int_t        rc;

    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return NGX_OK;
    }

    if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_RUNNING_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    /*
     * Publish the dirty marker atomically: a crash must leave the previous
     * marker in place, never a half-created or deleted one.  Both names are
     * resolved only below the verified directory descriptor, the temporary
     * file is created with O_EXCL, and the rename is descriptor-relative
     * and replaces whatever sits at the marker name (a planted link
     * included), so nothing can redirect the write.
     */
    if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_TMP_SUFFIX,
                                        ngx_pid, tmp, sizeof(tmp) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_http_cache_purge_state_open_at(
             ns, tmp, NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
             NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create a running marker for "
                      "namespace \"%V\" in \"%V\"", &ns->name,
                      &ns->state_path->name);
        return NGX_ERROR;
    }

    /*
     * The descriptor is closed exactly once on every path.  The first
     * failing call's errno is kept for the log: a failed fchmod or fsync
     * must not be masked by the close result, and a failed close must not
     * leak the descriptor through a short-circuited condition.
     */
    rc = 0;
    if (fchmod(fd, 0600) == -1) {
        rc = ngx_errno;
    }
    if (fsync(fd) == -1 && rc == 0) {
        rc = ngx_errno;
    }
    if (ngx_close_file(fd) == NGX_FILE_ERROR && rc == 0) {
        rc = ngx_errno;
    }

    if (rc != 0) {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, rc,
                      "ngx_cache_purge: cannot sync the running marker of "
                      "namespace \"%V\"", &ns->name);
        (void) ngx_http_cache_purge_state_unlink(ns, tmp);
        return NGX_ERROR;
    }

    if (ngx_http_cache_purge_state_rename(ns, tmp, path) != NGX_OK) {
        ngx_log_error(NGX_LOG_EMERG, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot replace \"%s\"", path);
        (void) ngx_http_cache_purge_state_unlink(ns, tmp);
        return NGX_ERROR;
    }

    ns->registry->running_created = 1;
    return ngx_http_cache_purge_sync_state_dir(ns);
#else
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

    if (ngx_http_cache_purge_replace_file(file.name.data, path,
                                          ns->pool->log) != NGX_OK)
    {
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
#endif
}


static ngx_int_t
ngx_http_cache_purge_running_remove(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char  path[96];

    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_RUNNING_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    if (unlinkat(ns->registry->state_dir_fd, (char *) path, 0) == -1) {
        return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
    }

    return ngx_http_cache_purge_sync_state_dir(ns);
#else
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
#endif
}


#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
/*
 * Iterate the state directory through a private duplicate of the anchored
 * descriptor; the held descriptor's offset is untouched and the duplicate
 * is close-on-exec.  The caller closes the ngx_dir_t as usual.
 */
static ngx_int_t
ngx_http_cache_purge_state_dir_open(ngx_http_cache_purge_namespace_t *ns,
    ngx_dir_t *dir)
{
    ngx_fd_t  fd;

#ifdef F_DUPFD_CLOEXEC
    fd = fcntl(ns->registry->state_dir_fd, F_DUPFD_CLOEXEC, 0);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
#else
    fd = fcntl(ns->registry->state_dir_fd, F_DUPFD, 0);
    if (fd == NGX_INVALID_FILE
        || fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
    {
        if (fd != NGX_INVALID_FILE) {
            (void) ngx_close_file(fd);
        }
        return NGX_ERROR;
    }
#endif

    ngx_memzero(dir, sizeof(*dir));
    dir->dir = fdopendir(fd);
    if (dir->dir == NULL) {
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    rewinddir(dir->dir);
    return NGX_OK;
}
#endif


static ngx_int_t
ngx_http_cache_purge_running_exists(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_dir_t  dir;
    u_char     token[65];
    u_char    *name;
    size_t     len, nlen, tlen;
    ngx_int_t  found;

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return 0;
    }
    if (ngx_http_cache_purge_state_dir_open(ns, &dir) == NGX_ERROR) {
        return 1;
    }
#else
    if (ngx_open_dir(&ns->state_path->name, &dir) == NGX_ERROR) {
        return ngx_errno == NGX_ENOENT ? 0 : 1;
    }
#endif

    tlen = ngx_http_cache_purge_state_token(ns, token);
    len = sizeof(".running") - 1;
    found = 0;

    for ( ;; ) {
        /*
         * The end of a directory is told through errno, which is left
         * untouched by readdir(2) and set to NGX_ENOMOREFILES on Windows;
         * errno is cleared first so that any other value means the scan is
         * incomplete, which must read as dirty -- never as a clean
         * namespace -- and is reported loudly.
         */
        ngx_set_errno(0);
        if (ngx_read_dir(&dir) == NGX_ERROR) {
            if (ngx_errno != NGX_ENOMOREFILES) {
                ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                              "ngx_cache_purge: cannot iterate the state "
                              "directory while checking the running marker "
                              "of namespace \"%V\"; treating it as dirty",
                              &ns->name);
                (void) ngx_close_dir(&dir);
                return 1;
            }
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
    u_char     namebuf[96];
    u_char    *name;
    size_t     len, nlen, tlen;

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return;
    }
    if (ngx_http_cache_purge_state_dir_open(ns, &dir) == NGX_ERROR) {
        return;
    }
#else
    if (ngx_open_dir(&ns->state_path->name, &dir) == NGX_ERROR) {
        return;
    }
#endif

    tlen = ngx_http_cache_purge_state_token(ns, token);
    len = sizeof(".running") - 1;

    for ( ;; ) {
        /*
         * The end of a directory is told through errno, which is left
         * untouched by readdir(2) and set to NGX_ENOMOREFILES on Windows;
         * errno is cleared first so that any other value is an iteration
         * error.  It is reported loudly; the legacy markers not yet scanned
         * simply stay for the next boot, which recreates the current marker
         * before sweeping again anyway.
         */
        ngx_set_errno(0);
        if (ngx_read_dir(&dir) == NGX_ERROR) {
            if (ngx_errno != NGX_ENOMOREFILES) {
                ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                              "ngx_cache_purge: cannot iterate the state "
                              "directory while clearing running markers "
                              "of namespace \"%V\"", &ns->name);
            }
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

        if (nlen + 1 <= sizeof(namebuf)) {
            ngx_memcpy(namebuf, name, nlen);
            namebuf[nlen] = '\0';
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
            (void) ngx_http_cache_purge_state_unlink(ns, namebuf);
#else
            if (ns->state_path->name.len + 1 + nlen + 1
                <= sizeof(namebuf) + NGX_MAX_PATH)
            {
                u_char  path[NGX_MAX_PATH + 1];

                if (ns->state_path->name.len + 1 + nlen + 1
                    <= sizeof(path))
                {
                    ngx_memcpy(path, ns->state_path->name.data,
                               ns->state_path->name.len);
                    path[ns->state_path->name.len] = '/';
                    ngx_memcpy(path + ns->state_path->name.len + 1, name,
                               nlen);
                    path[ns->state_path->name.len + 1 + nlen] = '\0';
                    (void) ngx_delete_file(path);
                }
            }
#endif
        }
    }

    (void) ngx_close_dir(&dir);
    (void) ngx_http_cache_purge_sync_state_dir(ns);
}


#if !(NGX_WIN32)
/* Only the POSIX-side state records are ever read back. */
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
 * Sixteen hex characters from eight OS CSPRNG bytes: the unpredictable
 * temporary part of a publication name.  A publication that cannot draw
 * randomness fails instead of falling back to a guessable name.
 */
static ngx_int_t
ngx_http_cache_purge_tmp_random(u_char hex[16], ngx_log_t *log)
{
    u_char     rnd[8];
    uint64_t   v;
    ngx_uint_t i;
    static const u_char  digits[] = "0123456789abcdef";

    if (ngx_http_cache_purge_entropy(rnd, sizeof(rnd), log) != NGX_OK) {
        return NGX_ERROR;
    }

    v = ngx_http_cache_purge_get64(rnd);
    for (i = 0; i < 16; i++) {
        hex[i] = digits[(v >> (60 - i * 4)) & 0xf];
    }

    return NGX_OK;
}


/*
 * Build "<base>.<16 CSPRNG hex>.tmp" and open it exclusively at owner-only
 * mode.  Used for trusted-side publications (the lineage record and the
 * restore lease) whose base path already passed the control/parent trust
 * chain.  The name is never pre-unlinked: O_EXCL on an unpredictable name
 * either creates a fresh file or the publication fails, which keeps the
 * previous authentic state in place.
 */
static ngx_fd_t
ngx_http_cache_purge_tmp_open(const u_char *base, u_char *tmp, size_t size,
    ngx_log_t *log)
{
    size_t   len;
    u_char   hex[16];
    u_char  *p;
    unsigned tries;
    ngx_fd_t fd;

    len = ngx_strlen(base);

    for (tries = 0; tries < NGX_CACHE_PURGE_TMP_RETRIES; tries++) {
        if (ngx_http_cache_purge_tmp_random(hex, log) != NGX_OK) {
            return NGX_INVALID_FILE;
        }

        if (len + 1 + 16 + 1 + sizeof("tmp") > size) {
            ngx_set_errno(NGX_ENAMETOOLONG);
            return NGX_INVALID_FILE;
        }

        p = ngx_cpymem(tmp, base, len);
        *p++ = '.';
        p = ngx_cpymem(p, hex, 16);
        *p++ = '.';
        p = ngx_cpymem(p, "tmp", sizeof("tmp") - 1);
        *p = '\0';

        fd = ngx_open_file(tmp,
                           NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                           |NGX_CACHE_PURGE_OPEN_CLOEXEC,
                           NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
        if (fd != NGX_INVALID_FILE) {
            return fd;
        }

        if (ngx_errno != NGX_EEXIST) {
            return NGX_INVALID_FILE;
        }
    }

    ngx_set_errno(NGX_EEXIST);
    return NGX_INVALID_FILE;
}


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
#define NGX_CACHE_PURGE_LEASE_VERSION    1
#define NGX_CACHE_PURGE_LEASE_RUNNING    1
#define NGX_CACHE_PURGE_LEASE_CLEAN      2
/*
 * magic u32 | version u32 | status u32 | path length u32 | epoch 10
 * | serial u64 | baseline u64 | state path bytes | record CRC32 u32
 */
#define NGX_CACHE_PURGE_LEASE_FIXED      (4 + 4 + 4 + 4 + 10 + 8 + 8)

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


#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
/*
 * The trusted lineage record is a sibling of the state directory, i.e.
 * one level above the verified descriptor.  Resolve it relative to that
 * descriptor ("../<dir-name>.p4-lineage") so a swapped configured path
 * cannot redirect the probe; the descriptor anchors to the real parent
 * even if the directory is renamed underneath.
 */
static ngx_int_t
ngx_http_cache_purge_lineage_name_at(ngx_http_cache_purge_namespace_t *ns,
    u_char *buf, size_t size)
{
    u_char  *base, *last;
    size_t   len;

    last = ns->state_path->name.data + ns->state_path->name.len;
    base = last;
    while (base > ns->state_path->name.data && base[-1] != '/') {
        base--;
    }
    len = (size_t) (last - base);

    if (len == 0
        || 3 + len + sizeof(NGX_CACHE_PURGE_LINEAGE_SUFFIX) > size)
    {
        return NGX_ERROR;
    }

    buf[0] = '.';
    buf[1] = '.';
    buf[2] = '/';
    ngx_memcpy(buf + 3, base, len);
    ngx_memcpy(buf + 3 + len, NGX_CACHE_PURGE_LINEAGE_SUFFIX,
               sizeof(NGX_CACHE_PURGE_LINEAGE_SUFFIX) - 1);
    buf[3 + len + sizeof(NGX_CACHE_PURGE_LINEAGE_SUFFIX) - 1] = '\0';
    return NGX_OK;
}
#endif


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
 * name separates namespaces that share a state directory.  The commit
 * path normally passes the digest it computed from the exact bytes it
 * wrote (single-buffer binding, no reopen at all); the descriptor-
 * anchored read below remains only for the edge where the final snapshot
 * was not committed by this process.
 */
static ngx_int_t
ngx_http_cache_purge_lineage_digest(ngx_http_cache_purge_namespace_t *ns,
    u_char digest[20])
{
#if !(NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char           path[NGX_MAX_PATH + 1];
#endif
    u_char           buf[4096];
    ngx_sha1_t       sha;
    ngx_fd_t         fd;
    ssize_t          n;
    ngx_file_info_t  fi;
    size_t           remaining;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char           name[96];
#endif

    if (ns->registry != NULL && ns->registry->snapshot_digest_valid) {
        ngx_memcpy(digest, ns->registry->snapshot_digest, 20);
        return NGX_OK;
    }

    ngx_sha1_init(&sha);
    ngx_sha1_update(&sha, ns->name.data, ns->name.len);

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, name, sizeof(name) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_http_cache_purge_state_open_at(
             ns, name, NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
             |NGX_CACHE_PURGE_OPEN_NONBLOCK,
             NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
#else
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
#endif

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
    const u_char epoch[10], uint64_t serial, uint64_t baseline,
    const u_char digest[20])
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

    /* The temporary sibling is an unpredictable exclusive file renamed over
     * the record; nothing is pre-unlinked and nothing predictable is opened.
     */
    fd = ngx_http_cache_purge_tmp_open(path, tmp, sizeof(tmp), ns->pool->log);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create the lineage record "
                      "temporary file \"%s\" of namespace \"%V\"",
                      path, &ns->name);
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
        || fi.st_uid != geteuid() || fi.st_nlink != 1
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
ngx_http_cache_purge_control_parent_ready(void)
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
    (void) ngx_close_file(fd);
    return NGX_OK;
}


/*
 * Open the control directory only after its parent proved master-private;
 * the descriptor is authenticated by fstat.  With create set, a missing
 * directory is created 0700 first.  NGX_DECLINED marks a missing directory
 * with create clear, so callers can tell "no control state yet" apart from
 * a trust failure.  The caller owns the returned descriptor.
 */
static ngx_int_t
ngx_http_cache_purge_control_dir_open(ngx_uint_t create, ngx_fd_t *out)
{
    ngx_fd_t         fd;
    ngx_file_info_t  fi;

    *out = NGX_INVALID_FILE;

    if (ngx_http_cache_purge_control_parent_ready() != NGX_OK) {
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
    uint32_t status, const u_char epoch[10], uint64_t serial,
    uint64_t baseline)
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

    /*
     * The publish goes through the same trust chain as the boot check:
     * the parent must be master-private and the directory itself is
     * opened with O_NOFOLLOW and authenticated by fstat.  The first
     * publish creates the directory.
     */
    rc = ngx_http_cache_purge_control_dir_open(1, &dfd);
    if (rc != NGX_OK) {
        return NGX_ERROR;
    }
    (void) ngx_close_file(dfd);

    if (ngx_http_cache_purge_lease_path(ns, path, sizeof(path)) != NGX_OK) {
        return NGX_ERROR;
    }

    /*
     * The temporary name is unpredictable and exclusively created; nothing
     * is pre-unlinked, so an unexpected file at a guessed name can only fail
     * this publish, never redirect it.
     */
    fd = ngx_http_cache_purge_tmp_open(path, tmp, sizeof(tmp), ns->pool->log);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create the restore lease "
                      "temporary file for namespace \"%V\"", &ns->name);
        return NGX_ERROR;
    }

    p = ngx_http_cache_purge_put32(record, NGX_CACHE_PURGE_LEASE_MAGIC);
    p = ngx_http_cache_purge_put32(p, NGX_CACHE_PURGE_LEASE_VERSION);
    p = ngx_http_cache_purge_put32(p, status);
    p = ngx_http_cache_purge_put32(p, (uint32_t) ns->state_path->name.len);
    p = ngx_cpymem(p, epoch, 10);
    p = ngx_http_cache_purge_put64(p, serial);
    p = ngx_http_cache_purge_put64(p, baseline);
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
    rc = ngx_http_cache_purge_control_dir_open(0, &dfd);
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
 * NGX_OK: a CLEAN lease exists and names this state path; the committed
 * epoch, serial and baseline are returned, and the caller binds them to
 * the snapshot it loads.  NGX_DECLINED: prior persistent state exists
 * but the lease is missing, running, invalid, mismatched, or the control
 * location is untrusted -- automatic restore must not happen.  NGX_AGAIN:
 * there is no persistent state at all (a genuinely fresh namespace), so
 * the boot starts cold silently and precommits its own lease.
 */
static ngx_int_t
ngx_http_cache_purge_lease_check(ngx_http_cache_purge_namespace_t *ns,
    u_char epoch[10], uint64_t *serial, uint64_t *baseline)
{
    u_char           path[NGX_MAX_PATH + 1];
    u_char           record[NGX_CACHE_PURGE_LEASE_FIXED + NGX_MAX_PATH + 4];
    uint32_t         crc, stored, status, len;
    uint64_t         lserial, lbaseline;
    ngx_fd_t         fd, dfd;
    ssize_t          n;
    size_t           total;
    ngx_file_info_t  fi;
    ngx_flag_t       has_state;
    ngx_int_t        rc;

    /* Prior persistent state means a missing lease is not proof of safety. */
    has_state = 0;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    /*
     * Both probes resolve through the verified directory descriptor: the
     * snapshot by its relative name and the lineage record one level up,
     * so a swapped configured path cannot fake "no prior state" and let a
     * missing lease authorize a restore.
     */
    if (ns->registry->state_dir_fd != NGX_INVALID_FILE) {
        if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                            0, path, sizeof(path) - 1)
            == NGX_OK)
        {
            if (ngx_file_at_info(ns->registry->state_dir_fd, (char *) path,
                                 &fi, AT_SYMLINK_NOFOLLOW) == 0
                || ngx_errno != NGX_ENOENT)
            {
                has_state = 1;
            }
        }
        if (!has_state
            && ngx_http_cache_purge_lineage_name_at(ns, path, sizeof(path))
               == NGX_OK)
        {
            if (ngx_file_at_info(ns->registry->state_dir_fd, (char *) path,
                                 &fi, AT_SYMLINK_NOFOLLOW) == 0
                || ngx_errno != NGX_ENOENT)
            {
                has_state = 1;
            }
        }
    }
#else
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
#endif

    /*
     * The control directory itself must pass the trust chain before its
     * records mean anything.
     */
    rc = ngx_http_cache_purge_control_dir_open(0, &dfd);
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
        || !ngx_is_file(&fi) || fi.st_uid != geteuid() || fi.st_nlink != 1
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
     * A clean lease proves the current artifacts form a committed state.
     * It cannot prove that no compromise ever happened: the supported
     * trust chain is a lifetime contract on the control and state paths,
     * and any compromise, rename, recreation or loss of either path
     * invalidates the lineage and mandates the documented operator reset
     * or a genuinely fresh state path.  No local heuristic (timestamps
     * included) is claimed to detect a historical rollback after the
     * operator merely repairs permissions.
     */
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
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char           name[96];
#endif

    *out = NULL;
    *out_len = 0;

    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path)) != NGX_OK)
    {
        return NGX_ERROR;
    }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, name, sizeof(name) - 1)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    fd = ngx_http_cache_purge_state_open_at(
             ns, name,
             NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
             |NGX_CACHE_PURGE_OPEN_NONBLOCK,
             NGX_FILE_OPEN, 0);
#else
    fd = ngx_open_file(path,
                       NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
                       |NGX_CACHE_PURGE_OPEN_NONBLOCK,
                       NGX_FILE_OPEN, 0);
#endif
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
        || fi.st_nlink != 1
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


#if !(NGX_WIN32)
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


static void
ngx_http_cache_purge_snapshot_model_free(
    ngx_http_cache_purge_snapshot_model_t *model, ngx_log_t *log)
{
    if (model->entries != NULL) {
        ngx_free(model->entries);
        model->entries = NULL;
    }
    model->count = 0;
    model->capacity = 0;
    (void) log;
}


/*
 * Order by (kind, key), so equal neighbours expose duplicates exactly. A
 * prefix rule is matched without regard to letter case: two prefix rules that
 * differ only in case are one selector, and the trie keeps one generation for
 * it, so committing both would silently drop one. They must compare equal.
 */
static int
ngx_http_cache_purge_snapshot_entry_cmp(const void *a, const void *b)
{
    const ngx_http_cache_purge_snapshot_entry_t  *ea = a, *eb = b;
    size_t                                        i;
    u_char                                        ca, cb;

    if (ea->kind != eb->kind) {
        return ea->kind < eb->kind ? -1 : 1;
    }

    if (ea->len != eb->len) {
        return ea->len < eb->len ? -1 : 1;
    }

    for (i = 0; i < ea->len; i++) {
        ca = ea->key[i];
        cb = eb->key[i];
        if (ea->kind == 1) {
            ca = ngx_tolower(ca);
            cb = ngx_tolower(cb);
        }
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }

    return 0;
}


/*
 * Validate one loaded snapshot byte source into a temporary model.  Returns
 * NGX_OK only when the entire image satisfies every contract of the committed
 * format; NGX_DECLINED names the violated contract in *refusal (a static
 * string, also logged); NGX_ERROR is reserved for model allocation failure,
 * which the caller treats exactly like a snapshot I/O failure: no shared
 * state is touched, the run takes the explicit degraded/cold path and never
 * partially restores or reuses the epoch.  The caller loaded these exact
 * bytes once and the trusted lineage record bound them, so header checks,
 * the full-snapshot digest and this validation share one byte source.
 */
static ngx_int_t
ngx_http_cache_purge_snapshot_validate_model(
    ngx_http_cache_purge_namespace_t *ns, u_char *buf, size_t len,
    ngx_http_cache_purge_snapshot_model_t *model, const char **refusal)
{
    uint64_t      baseline, serial, generation;
    uint32_t      count, stored, crc;
    size_t        ns_len, key_len, i;
    u_char       *p, *end, *key;
    ngx_uint_t    capacity;

    *refusal = NULL;
    ngx_memzero(model, sizeof(*model));

    if (len < NGX_CACHE_PURGE_STATE_HEADER + 1) {
        *refusal = "snapshot shorter than the format header";
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_get32(buf) != NGX_CACHE_PURGE_STATE_MAGIC) {
        *refusal = "bad snapshot magic";
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_get32(buf + 4) != NGX_CACHE_PURGE_STATE_VERSION) {
        *refusal = "unsupported snapshot version";
        return NGX_DECLINED;
    }

    ns_len = ngx_http_cache_purge_get32(buf + 8);
    count = ngx_http_cache_purge_get32(buf + 12);
    baseline = ngx_http_cache_purge_get64(buf + 40);
    serial = ngx_http_cache_purge_get64(buf + 48);
    stored = ngx_http_cache_purge_get32(buf + NGX_CACHE_PURGE_STATE_CRC);

    if (ns_len != ns->name.len) {
        *refusal = "snapshot namespace length mismatch";
        return NGX_DECLINED;
    }

    if (NGX_CACHE_PURGE_STATE_HEADER + ns_len > len) {
        *refusal = "snapshot namespace overruns the image";
        return NGX_DECLINED;
    }

    if (ngx_memcmp(buf + NGX_CACHE_PURGE_STATE_HEADER, ns->name.data, ns_len)
        != 0)
    {
        *refusal = "snapshot namespace identity mismatch";
        return NGX_DECLINED;
    }

    if (ngx_http_cache_purge_get32(buf + 16) != 0
        || ngx_http_cache_purge_get32(buf + 20) != 0
        || (buf[34] | buf[35] | buf[36] | buf[37] | buf[38] | buf[39]) != 0
        || ngx_http_cache_purge_get32(buf + 60) != 0)
    {
        *refusal = "snapshot reserved header fields are not zero";
        return NGX_DECLINED;
    }

    for (i = 24; i < 34; i++) {
        if (buf[i] < '0' || buf[i] > '9') {
            *refusal = "snapshot epoch is not ten decimal digits";
            return NGX_DECLINED;
        }
    }

    if (baseline == 0 || serial < baseline) {
        *refusal = "snapshot generation counters are inconsistent";
        return NGX_DECLINED;
    }

    /* Every entry costs at least 11 bytes; bound the count before trusting it. */
    if (count > (len - NGX_CACHE_PURGE_STATE_HEADER - ns_len) / 11) {
        *refusal = "snapshot rule count exceeds the image";
        return NGX_DECLINED;
    }

    /*
     * Recompute the CRC32 exactly as the writer did: the checksum field
     * contributes four zero bytes.  It is zeroed only for the computation
     * and restored before anything returns, so the buffer stays
     * byte-identical for the digest that already bound it and for any
     * later use; skipping the field would change the checksum, which
     * depends on the position of every byte.
     */
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_STATE_CRC, 0);
    ngx_crc32_init(crc);
    (void) ngx_crc32_update(&crc, buf, len);
    ngx_crc32_final(crc);
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_STATE_CRC,
                                      stored);

    if (crc != stored) {
        *refusal = "snapshot CRC32 mismatch";
        return NGX_DECLINED;
    }

    p = buf + NGX_CACHE_PURGE_STATE_HEADER + ns_len;
    end = buf + len;

    for (i = 0; i < count; i++) {
        u_char  kind;

        if ((size_t) (end - p) < 1 + 2 + 8) {
            *refusal = "snapshot rule is truncated";
            return NGX_DECLINED;
        }

        kind = *p++;
        key_len = ((size_t) p[0] << 8) | (size_t) p[1];
        p += 2;
        generation = ngx_http_cache_purge_get64(p);
        p += 8;

        if (kind > 1) {
            *refusal = "snapshot rule kind is unknown";
            return NGX_DECLINED;
        }

        if (key_len == 0 || key_len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX) {
            *refusal = "snapshot rule key length is out of range";
            return NGX_DECLINED;
        }

        if ((size_t) (end - p) < key_len) {
            *refusal = "snapshot rule key is truncated";
            return NGX_DECLINED;
        }

        /* The writer only persists rules with baseline < generation <= serial. */
        if (generation <= baseline || generation > serial) {
            *refusal = "snapshot rule generation is outside the persisted range";
            return NGX_DECLINED;
        }

        key = p;
        p += key_len;

        if (model->count == model->capacity) {
            ngx_http_cache_purge_snapshot_entry_t  *grown;

            capacity = model->capacity ? model->capacity * 2 : 16;

            if (capacity > NGX_CACHE_PURGE_STATE_MAX
                           / sizeof(ngx_http_cache_purge_snapshot_entry_t))
            {
                *refusal = "snapshot rule count overflows the model bound";
                return NGX_DECLINED;
            }

            grown = ngx_alloc(capacity * sizeof(*grown), ns->zone->shm.log);
            if (grown == NULL) {
                return NGX_ERROR;
            }
            if (model->entries != NULL) {
                ngx_memcpy(grown, model->entries,
                           model->count * sizeof(*grown));
                ngx_free(model->entries);
            }
            model->entries = grown;
            model->capacity = capacity;
        }

        model->entries[model->count].kind = kind;
        model->entries[model->count].key = key;
        model->entries[model->count].len = (uint32_t) key_len;
        model->entries[model->count].generation = generation;
        model->count++;
    }

    if (p != end) {
        *refusal = "snapshot has trailing bytes after its rules";
        return NGX_DECLINED;
    }

    model->baseline = baseline;
    model->serial = serial;
    ngx_memcpy(model->epoch, buf + 24, 10);

    /*
     * The writer emits each stored selector once, so a restorable image has
     * no duplicate rules.  Sort by (kind, key): the commit phase is order
     * independent, and equal neighbors expose duplicates exactly.
     */
    if (model->count > 1) {
        ngx_qsort(model->entries, model->count, sizeof(*model->entries),
                  ngx_http_cache_purge_snapshot_entry_cmp);

        for (i = 1; i < model->count; i++) {
            if (ngx_http_cache_purge_snapshot_entry_cmp(&model->entries[i - 1],
                                                        &model->entries[i])
                == 0)
            {
                *refusal = "snapshot has duplicate rules";
                return NGX_DECLINED;
            }
        }
    }

    return NGX_OK;
}


/*
 * Validate one loaded snapshot byte source into a temporary model.  On any
 * failure the model is left empty: a refused or unallocatable snapshot
 * never hands a partially built model to its caller, so no partial state
 * of any kind survives a failed validation.  Every refusal is logged with
 * its named contract, so an unrestorable snapshot is always loud.
 */
static ngx_int_t
ngx_http_cache_purge_snapshot_validate(
    ngx_http_cache_purge_namespace_t *ns, u_char *buf, size_t len,
    ngx_http_cache_purge_snapshot_model_t *model, const char **refusal)
{
    ngx_int_t  rc;

    rc = ngx_http_cache_purge_snapshot_validate_model(ns, buf, len, model,
                                                      refusal);
    if (rc != NGX_OK) {
        ngx_http_cache_purge_snapshot_model_free(model, ns->zone->shm.log);
        if (refusal != NULL && *refusal != NULL) {
            ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\": refusing to "
                          "restore the persisted state: %s", &ns->name,
                          *refusal);
        }
        return rc;
    }

    return NGX_OK;
}


/*
 * Commit a fully validated temporary model into one generation state.  This
 * is the first moment shared slab state is touched: validation already
 * proved the whole image, so a failure here can only be shared-zone capacity,
 * which the caller reports through *too_large and rolls back exactly like a
 * fresh reset, never as a partial restore.
 */
static ngx_int_t
ngx_http_cache_purge_snapshot_commit(ngx_slab_pool_t *slab,
    ngx_http_cache_purge_snapshot_model_t *model,
    ngx_http_cache_purge_generation_t *target, ngx_flag_t *too_large)
{
    ngx_http_cache_purge_generation_t *state = target;
    ngx_str_t                          key;
    ngx_uint_t                         i;
    ngx_int_t                          rc;

    *too_large = 0;

    state->baseline = model->baseline;
    state->serial = model->serial;
    ngx_memcpy(state->epoch, model->epoch, 10);

    rc = NGX_OK;

    ngx_shmtx_lock(&slab->mutex);

    for (i = 0; i < model->count; i++) {
        key.data = model->entries[i].key;
        key.len = model->entries[i].len;

        if (ngx_http_cache_purge_insert_rule(slab, state, &key,
                                             model->entries[i].kind == 1,
                                             model->entries[i].generation)
            != NGX_OK)
        {
            rc = NGX_ERROR;
            *too_large = 1;
            break;
        }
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
ngx_http_cache_purge_generation_restore(ngx_http_cache_purge_namespace_t *ns,
    ngx_slab_pool_t *slab, u_char *buf, size_t file_size, ngx_flag_t *too_large,
    ngx_http_cache_purge_generation_t *target)
{
    ngx_http_cache_purge_snapshot_model_t  model;
    const char                            *refusal;
    ngx_int_t                              rc;

    /*
     * The temporary model validates the whole image first: nothing is
     * committed to shared state until every header field, the namespace
     * identity, the counters, every rule kind, key length, generation
     * relationship, duplicate check and the exact length have passed.
     */
    rc = ngx_http_cache_purge_snapshot_validate(ns, buf, file_size, &model,
                                                &refusal);
    if (rc != NGX_OK) {
        ngx_http_cache_purge_snapshot_model_free(&model, ns->zone->shm.log);
        return rc;
    }

    rc = ngx_http_cache_purge_snapshot_commit(slab, &model, target, too_large);

    ngx_http_cache_purge_snapshot_model_free(&model, ns->zone->shm.log);

    return rc;
}
#endif


/*
 * The mutation evidence gate: a snapshot is the clean claim the next boot
 * will trust, so it may only serialize a namespace whose every accepted
 * mutation committed.  An early attempt refuses without latching (a live
 * mutator may still finish); the final attempt runs after the workers are
 * gone, so unfinished evidence there means a dead mutator, and the caller
 * latches the namespace poisoned for the rest of the run.
 */
static ngx_flag_t
ngx_http_cache_purge_generation_evidence_refused(
    ngx_http_cache_purge_generation_t *state)
{
    return state->poisoned || state->mutation_in_progress
           || state->committed_serial != state->serial;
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
    size_t                             total;
    u_char                             path[NGX_MAX_PATH + 1];
    u_char                             keybuf[NGX_CACHE_PURGE_LOGICAL_KEY_MAX + 1];
    u_char                             commit_digest[20];
    ngx_sha1_t                         sha;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char                             name[96];
    u_char                             tmpname[128];
#else
    size_t                             written;
    ssize_t                            n;
    u_char                             tmp[NGX_MAX_PATH + 1];
#endif
    u_char                            *buf, *p;
    ngx_fd_t                           fd;
    ngx_int_t                          rc;

    if (ns->shared == NULL) {
        return NGX_OK;
    }

    state = ns->shared;
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

    if (ns->registry != NULL) {
        /* A fresh attempt invalidates the previous commit's digest. */
        ns->registry->snapshot_digest_valid = 0;
    }

    if (trylock) {
        if (!ngx_shmtx_trylock(&slab->mutex)) {
            return NGX_AGAIN;
        }
    } else {
        ngx_shmtx_lock(&slab->mutex);
    }

    /*
     * The mutation evidence gate (see
     * ngx_http_cache_purge_generation_evidence_refused).  A final snapshot
     * latches poisoned: at this point the workers are gone, so unfinished
     * evidence can only mean a dead mutator.
     */
    if (ngx_http_cache_purge_generation_evidence_refused(state)) {
        if (!trylock) {
            state->poisoned = 1;
        }
        ngx_shmtx_unlock(&slab->mutex);
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, 0,
                      "ngx_cache_purge: namespace \"%V\": refusing to publish "
                      "a clean snapshot because a generation mutation is "
                      "unfinished or interrupted; keeping the dirty marker",
                      &ns->name);
        return NGX_ERROR;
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

    /*
     * Bind the trusted lineage digest to the exact bytes being committed,
     * so the shutdown and early-persist paths never reopen the snapshot
     * through any path: one buffer is serialized, checksummed, digested
     * and written.
     */
    ngx_sha1_init(&sha);
    ngx_sha1_update(&sha, ns->name.data, ns->name.len);
    ngx_sha1_update(&sha, buf, (size_t) (writing.p - buf));
    ngx_sha1_final(commit_digest, &sha);

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ngx_http_cache_purge_state_path(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                        0, path, sizeof(path) - 1)
        != NGX_OK
        || ngx_http_cache_purge_state_name(ns, NGX_CACHE_PURGE_STATE_SUFFIX,
                                           0, name, sizeof(name) - 1)
        != NGX_OK)
    {
        ngx_free(buf);
        return NGX_ERROR;
    }

    /*
     * Durable publication through the verified directory descriptor: an
     * unpredictable exclusive temporary file (never pre-unlinked, never a
     * predictable name, so nothing planted can redirect the write), the
     * complete ordered write, file fsync and checked close, the atomic
     * rename, and the directory fsync that makes the replacement survive a
     * crash.  Both names resolve only below the anchored descriptor.
     */
    fd = ngx_http_cache_purge_state_tmp_create(ns, tmpname,
                                               sizeof(tmpname) - 1);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot create an exclusive snapshot "
                      "temporary file for namespace \"%V\" in \"%V\"",
                      &ns->name, &ns->state_path->name);
        ngx_free(buf);
        return NGX_ERROR;
    }

    rc = ngx_http_cache_purge_state_tmp_commit(ns, fd, buf, total);
    if (rc != NGX_OK) {
        (void) ngx_http_cache_purge_state_unlink(ns, tmpname);
        ngx_free(buf);
        return NGX_ERROR;
    }

    ngx_free(buf);
    buf = NULL;

    if (trylock) {
        if (!ngx_shmtx_trylock(&slab->mutex)) {
            (void) ngx_http_cache_purge_state_unlink(ns, tmpname);
            return NGX_AGAIN;
        }
    } else {
        ngx_shmtx_lock(&slab->mutex);
    }

    if (state->serial != serial) {
        /* A newer invalidation owns the snapshot. */
        ngx_shmtx_unlock(&slab->mutex);
        (void) ngx_http_cache_purge_state_unlink(ns, tmpname);
        return trylock ? NGX_AGAIN : NGX_OK;
    }

    rc = ngx_http_cache_purge_state_tmp_install(ns, tmpname, name);

    ngx_shmtx_unlock(&slab->mutex);

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot replace \"%s\"", path);
        (void) ngx_http_cache_purge_state_unlink(ns, tmpname);
        return NGX_ERROR;
    }

    if (ns->registry != NULL) {
        ngx_memcpy(ns->registry->snapshot_digest, commit_digest, 20);
        ns->registry->snapshot_digest_valid = 1;
    }

    return NGX_OK;
#else
    /*
     * Without the anchored descriptor backend no POSIX namespace is ever
     * persistent (the boot preflight degrades every one), so on POSIX this
     * path only keeps the translation unit compiling. Windows takes no
     * state lock, comes up as active and publishes here at every graceful
     * shutdown. Nothing is ever restored there.
     */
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

# if (NGX_WIN32)
    fd = ngx_open_file(tmp, NGX_FILE_WRONLY|NGX_FILE_TRUNCATE,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
# else
    /* See the anchored backend above: never pre-unlink a predictable name
     * where this path is actually reachable. */
    (void) ngx_delete_file(tmp);
    fd = ngx_open_file(tmp,
                       NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                       NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
# endif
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
# if !(NGX_WIN32)
        if (fsync(fd) == -1) {
            rc = NGX_ERROR;
        }
# endif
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

    rc = ngx_http_cache_purge_replace_file(tmp, path, ns->pool->log);

    ngx_shmtx_unlock(&slab->mutex);

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, ns->pool->log, ngx_errno,
                      "ngx_cache_purge: cannot replace \"%s\"", path);
        (void) ngx_delete_file(tmp);
        return NGX_ERROR;
    }

    rc = ngx_http_cache_purge_sync_state_dir(ns);
    if (rc == NGX_OK && ns->registry != NULL) {
        ngx_memcpy(ns->registry->snapshot_digest, commit_digest, 20);
        ns->registry->snapshot_digest_valid = 1;
    }

    return rc;
#endif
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
    ngx_http_cache_purge_namespace_t *ns, u_char epoch[10],
    const u_char spare[10], ngx_http_cache_purge_generation_t *target)
{
#if (NGX_WIN32)
    ngx_file_t  file;
#else
    u_char                              path[NGX_MAX_PATH + 1];
    ngx_fd_t                            fd;
    ngx_int_t                           rc;
    unsigned                            tries;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char                             *p;
    u_char                              name[16];
#endif
#endif

#if (NGX_WIN32)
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

    ngx_memcpy(target->epoch, file.name.data + file.name.len - 10, 10);
    return NGX_OK;
#else
    /*
     * Both epoch candidates were drawn before anything touched the state
     * directory, so no entropy source is needed here: the primary name is
     * tried first and the spare covers an O_EXCL collision.  O_EXCL plus
     * O_NOFOLLOW refuses links and races.
     */
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    if (ns->registry->state_dir_fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }
    ngx_memcpy(name, epoch, 10);
    name[10] = '\0';

    for (tries = 0; ; ) {
        fd = ngx_http_cache_purge_state_open_at(
                 ns, name, NGX_FILE_WRONLY|O_EXCL|NGX_CACHE_PURGE_OPEN_NOFOLLOW,
                 NGX_FILE_CREATE_OR_OPEN, NGX_FILE_OWNER_ACCESS);
        if (fd != NGX_INVALID_FILE) {
            break;
        }
#else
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
#endif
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
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        ngx_memcpy(name, spare, 10);
    }
#else
        ngx_memcpy(path + ns->state_path->name.len + 1, spare, 10);
    }
#endif

    if (tries != 0) {
        /* the spare marker was the one created */
        ngx_memcpy(epoch, spare, 10);
    }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    /*
     * The create resolved the relative epoch name through the verified
     * directory descriptor; build the absolute path as a log label only,
     * so every durability-failure branch below prints initialized bytes.
     */
    if (ns->state_path->name.len + 12 > sizeof(path)) {
        (void) ngx_close_file(fd);
        (void) ngx_http_cache_purge_state_unlink(ns, name);
        return NGX_ERROR;
    }
    p = ngx_snprintf(path, sizeof(path), "%V/%*s",
                     &ns->state_path->name, (size_t) 10, epoch);
    *p = '\0';
#endif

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
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        (void) ngx_http_cache_purge_state_unlink(ns, name);
#else
        (void) ngx_delete_file(path);
#endif
        return NGX_ABORT;
    }

    if (ngx_close_file(fd) == NGX_FILE_ERROR) {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot close the new epoch \"%s\" "
                      "of namespace \"%V\"; the cache is disabled and "
                      "requests pass through without caching until nginx "
                      "is restarted", path, &ns->name);
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        (void) ngx_http_cache_purge_state_unlink(ns, name);
#else
        (void) ngx_delete_file(path);
#endif
        return NGX_ABORT;
    }

    rc = ngx_http_cache_purge_sync_state_dir(ns);
    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot sync the state directory of "
                      "namespace \"%V\" after creating the new epoch; the "
                      "cache is disabled and requests pass through without "
                      "caching until nginx is restarted", &ns->name);
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        (void) ngx_http_cache_purge_state_unlink(ns, name);
#else
        (void) ngx_delete_file(path);
#endif
        return NGX_ABORT;
    }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    ns->registry->epoch_created = 1;
    ngx_memcpy(ns->registry->epoch_name, epoch, 10);
    ns->registry->epoch_name[10] = '\0';
#endif

    ngx_memcpy(target->epoch, epoch, 10);
    return NGX_OK;
#endif
}


#if !(NGX_WIN32)
/*
 * The snapshot and the dirty marker decide which cache entries stay
 * reachable, and the master writes them with its own privileges.  Only the
 * master user may therefore own or write the directory.  The configured
 * path may be a symbolic link or a mount point, so it is used only for
 * this initial open: everything later resolves through the verified
 * directory descriptor, whose device and identity were authenticated here.
 */
static ngx_int_t
ngx_http_cache_purge_state_dir_prepare(ngx_http_cache_purge_namespace_t *ns)
{
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char           path[NGX_MAX_PATH + 1];
    size_t           len;
    ngx_fd_t         fd;
    ngx_file_info_t  fi;
    ngx_uint_t       mode;

    if (ns->registry == NULL) {
        return NGX_ERROR;
    }

    len = ns->state_path->name.len;
    if (len == 0 || len + 1 > sizeof(path)) {
        return NGX_ERROR;
    }

    ngx_memcpy(path, ns->state_path->name.data, len);
    path[len] = '\0';

    if (ngx_create_dir(path, 0700) == NGX_FILE_ERROR) {
        if (ngx_errno != NGX_EEXIST) {
            ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                          "ngx_cache_purge: cannot create state directory "
                          "\"%s\" of namespace \"%V\"; running the namespace "
                          "non-persistent for this run", path, &ns->name);
            return NGX_ERROR;
        }
    } else {
        ns->registry->dir_created = 1;
    }

    mode = NGX_FILE_RDONLY|NGX_CACHE_PURGE_OPEN_NOFOLLOW
           |NGX_CACHE_PURGE_OPEN_NONBLOCK|O_DIRECTORY;
#ifdef O_CLOEXEC
    mode |= O_CLOEXEC;
#endif
    fd = ngx_openat_file(NGX_AT_FDCWD, path, mode, NGX_FILE_OPEN, 0);
    if (fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: cannot open state path \"%s\" of "
                      "namespace \"%V\" as a directory without following a "
                      "symbolic link; running the namespace non-persistent "
                      "for this run", path, &ns->name);
        return NGX_ERROR;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR || !ngx_is_dir(&fi)) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                      "ngx_cache_purge: state path \"%s\" of namespace "
                      "\"%V\" is not a directory; running the namespace "
                      "non-persistent for this run", path, &ns->name);
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    if (fi.st_uid != geteuid() || (fi.st_mode & (S_IWGRP|S_IWOTH)) != 0) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: state directory \"%s\" of namespace "
                      "\"%V\" must be owned by the user running the nginx "
                      "master (uid %ui) and not be writable by its group or "
                      "others; running the namespace non-persistent for "
                      "this run, fix the owner and mode and restart nginx to "
                      "re-enable persistence", path, &ns->name,
                      (ngx_uint_t) geteuid());
        (void) ngx_close_file(fd);
        return NGX_ERROR;
    }

    ns->registry->dev = (uint64_t) fi.st_dev;
    ns->registry->ino = (uint64_t) fi.st_ino;
    ns->registry->dir_mode = (uint32_t) (fi.st_mode & 0777);
    ns->registry->state_dir_fd = fd;

    if ((fi.st_mode & 077) != 0) {
        /*
         * Group/other access is not required for any supported use and only
         * widens the window in which an unrelated process can observe or
         * reach the directory entries; tighten it to the master-only form
         * and remember the original mode for rollback.
         */
        if (fchmod(fd, 0700) == -1) {
            ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, ngx_errno,
                          "ngx_cache_purge: cannot restrict the state "
                          "directory of namespace \"%V\"; running the "
                          "namespace non-persistent for this run", &ns->name);
            (void) ngx_close_file(fd);
            ns->registry->state_dir_fd = NGX_INVALID_FILE;
            ns->registry->dev = 0;
            ns->registry->ino = 0;
            return NGX_ERROR;
        }
        ns->registry->dir_mode_changed = 1;
    }

    ns->registry->persistent = NGX_CACHE_PURGE_HAVE_OFD_LOCK;

    return ngx_http_cache_purge_persistence_transition(
               ns->registry, NGX_CACHE_PURGE_REGISTRY_NEW,
               NGX_CACHE_PURGE_REGISTRY_VERIFIED);
#else
    (void) ns;
    return NGX_ERROR;
#endif
}
#endif


#if !(NGX_WIN32)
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

    /* One mutation like any other: begin, change, commit. */
    state->mutation_in_progress = 1;
    ngx_http_cache_purge_generation_reset(state);
    state->baseline = state->serial = 1;
    state->full = 0;
    ngx_memset(state->epoch, '0', 10);

    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    ns->degraded_reason = reason;
    state->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    state->degraded_reason = reason;

    state->committed_serial = state->serial;
    state->mutation_in_progress = 0;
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
#endif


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
 * Free the restore plan's slab-allocated rules.  The plan struct itself
 * lives in the cycle pool and vanishes with it.
 */
static void
ngx_http_cache_purge_boot_plan_free(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_persistence_t *registry = ns->registry;
    ngx_http_cache_purge_boot_plan_t   *plan;
    ngx_http_cache_purge_generation_t  *restore;
    ngx_http_cache_purge_rule_t        *node, *next;
    ngx_slab_pool_t                    *slab;

    if (registry == NULL || registry->plan == NULL) {
        return;
    }

    plan = registry->plan;
    restore = plan->restore;

    if (restore != NULL) {
        slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
        ngx_shmtx_lock(&slab->mutex);
        for (node = restore->allocated; node != NULL; node = next) {
            next = node->allocated;
            ngx_slab_free_locked(slab, node);
        }
        for (node = restore->garbage; node != NULL; node = next) {
            next = node->allocated;
            ngx_slab_free_locked(slab, node);
        }
        ngx_shmtx_unlock(&slab->mutex);
        plan->restore = NULL;
    }

    plan->restore_valid = 0;
    registry->plan = NULL;
}


static ngx_int_t
ngx_http_cache_purge_boot_plan_alloc(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_boot_plan_t  *plan;

    plan = ngx_pcalloc(ns->pool, sizeof(*plan));
    if (plan == NULL) {
        return NGX_ERROR;
    }

    plan->outcome = NGX_CACHE_PURGE_BOOT_PERSISTENT;
    plan->restore = ngx_pcalloc(ns->pool, sizeof(*plan->restore));
    if (plan->restore == NULL) {
        return NGX_ERROR;
    }
    plan->restore->baseline = plan->restore->serial = 1;

    ns->registry->plan = plan;
    return NGX_OK;
}


/*
 * Release descriptors a namespace acquired while its plan still allows it
 * to back out.  Used when a plan degrades or disables after verification
 * or locking: the namespace ends the boot owning nothing.
 */
static void
ngx_http_cache_purge_boot_release(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_persistence_t  *registry = ns->registry;

    ngx_http_cache_purge_state_unlock(ns);

    if (registry->state_dir_fd != NGX_INVALID_FILE) {
        (void) ngx_close_file(registry->state_dir_fd);
        registry->state_dir_fd = NGX_INVALID_FILE;
        registry->dev = 0;
        registry->ino = 0;
    }

    if (registry->phase == NGX_CACHE_PURGE_REGISTRY_VERIFIED
        || registry->phase == NGX_CACHE_PURGE_REGISTRY_LOCKED)
    {
        (void) ngx_http_cache_purge_persistence_transition(
            registry, registry->phase,
            NGX_CACHE_PURGE_REGISTRY_FAILED);
    }

    registry->persistent = 0;
}


/*
 * Phase A: every fallible decision except the durable precommits, before
 * any namespace publishes an outcome.  Only a missing shared state is
 * fatal; environment problems select the degraded or disabled outcome.
 */
static ngx_int_t
ngx_http_cache_purge_boot_preflight(ngx_http_cache_purge_namespace_t *ns,
    ngx_flag_t same_uid)
{
#if !(NGX_WIN32)
    ngx_http_cache_purge_boot_plan_t  *plan = ns->registry->plan;
#endif

    if (ns->shared == NULL) {
        ngx_log_error(NGX_LOG_EMERG, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" has no shared state; "
                      "restart nginx", &ns->name);
        return NGX_ERROR;
    }

#if !(NGX_WIN32)
    /*
     * Draw every epoch candidate before anything touches the state
     * directory: without randomness no safe epoch exists, and the
     * namespace is disabled without leaving a single artifact on disk.
     * The spare covers an O_EXCL collision; no later step needs entropy.
     */
    if (ngx_http_cache_purge_epoch_digits(plan->probe, ns->zone->shm.log)
        != NGX_OK
        || ngx_http_cache_purge_epoch_digits(plan->spare, ns->zone->shm.log)
           != NGX_OK)
    {
        plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_NO_ENTROPY;
        return NGX_OK;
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
        plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_SAME_UID;
        return NGX_OK;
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
        plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_PARENT_DIRECTORY;
        return NGX_OK;
    }

#if !(NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    /*
     * Without the complete descriptor-relative backend there is no safe
     * way to anchor state operations; run the explicit non-persistent
     * degraded path instead of touching the directory by absolute paths.
     */
    plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
    plan->reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
    return NGX_OK;
#else
    if (ngx_http_cache_purge_state_dir_prepare(ns) != NGX_OK) {
        plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY;
        return NGX_OK;
    }
#endif

    if (!ns->registry->persistent) {
        /*
         * The verified descriptor backend exists but no fork-safe OFD lock
         * backend is available on this platform; run the explicit
         * non-persistent degraded path instead of substituting a weaker
         * lock.  Release the just-verified descriptor so the registry
         * ends in a legal reload-attachment phase.
         */
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" has no fork-safe "
                      "open-file-description lock backend on this platform; "
                      "running the namespace non-persistent for this run",
                      &ns->name);
        ngx_http_cache_purge_boot_release(ns);
        plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_LOCK_UNAVAILABLE;
        return NGX_OK;
    }
#endif

    return NGX_OK;
}


/*
 * Phase B: acquire the OFD state lock for every namespace still planning
 * to persist.  Contention selects the disabled outcome; other lock
 * failures the degraded one.
 */
static ngx_int_t
ngx_http_cache_purge_boot_lock(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_boot_plan_t  *plan = ns->registry->plan;
    ngx_uint_t                         reason = 0;

    if (plan->outcome != NGX_CACHE_PURGE_BOOT_PERSISTENT) {
        return NGX_OK;
    }

    if (ngx_http_cache_purge_state_lock(ns, &reason) != NGX_OK) {
        ngx_http_cache_purge_boot_release(ns);
        if (reason == NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION) {
            /*
             * Another live master owns the state: refuse to mutate at all
             * and pass through instead.
             */
            plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
            plan->reason = NGX_CACHE_PURGE_DEGRADED_LOCK_CONTENTION;
        } else {
            plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
            plan->reason = reason;
        }
        return NGX_OK;
    }

#if (NGX_CACHE_PURGE_HAVE_OFD_LOCK)
    if (ngx_http_cache_purge_persistence_transition(
            ns->registry, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
            NGX_CACHE_PURGE_REGISTRY_LOCKED)
        != NGX_OK)
    {
        return NGX_ERROR;
    }
#endif

    return NGX_OK;
}


/*
 * Phase B2: decide restore, rotation, or cold start for every persistent
 * namespace.  The snapshot is loaded exactly once and parsed into the
 * plan; the shared state stays untouched until the global commit point.
 */
static ngx_int_t
ngx_http_cache_purge_boot_plan(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_persistence_t *registry = ns->registry;
    ngx_http_cache_purge_boot_plan_t   *plan = registry->plan;
    ngx_flag_t                          dirty;

    if (plan->outcome != NGX_CACHE_PURGE_BOOT_PERSISTENT) {
        return NGX_OK;
    }

    dirty = ngx_http_cache_purge_running_exists(ns);
    registry->boot_dirty = dirty;
    plan->restore_valid = 0;

#if !(NGX_WIN32)
    if (!dirty) {
        ngx_slab_pool_t  *slab;
        ngx_int_t         rc;
        u_char   lease_epoch[10];
        uint64_t lease_serial, lease_baseline;
        ngx_int_t lineage;
        u_char  *snap = NULL;
        size_t   snap_len = 0;
        ngx_http_cache_purge_generation_t  *state = ns->shared;

        slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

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
            lineage = ngx_http_cache_purge_state_parent_trusted(ns);
            if (lineage == NGX_OK) {
                lineage = ngx_http_cache_purge_snapshot_load(ns, &snap,
                                                             &snap_len);
                if (lineage == NGX_AGAIN) {
                    /*
                     * A clean lease proves a commit existed; a missing
                     * snapshot is a contradiction, never a fresh
                     * directory, and must be refused loudly.
                     */
                    lineage = NGX_DECLINED;
                }
            }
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
            lineage = ngx_http_cache_purge_lineage_check(ns, snap, snap_len);
        }
        rc = NGX_DECLINED;
        if (lineage == NGX_OK) {
            rc = ngx_http_cache_purge_generation_restore(ns, slab, snap,
                                                         snap_len,
                                                         &plan->too_large,
                                                         plan->restore);
        }
        if (snap != NULL) {
            ngx_free(snap);
        }

        if (lineage == NGX_DECLINED) {
            ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\": refusing to "
                          "restore the persisted state; it has no clean "
                          "precommitted restore lease (the control record "
                          "is missing, still running, invalid, mismatched, "
                          "or its control directory or parent is untrusted), "
                          "or the trusted lineage record does not match "
                          "the loaded snapshot; starting cold with a new "
                          "epoch; deleting only the state files or only "
                          "the lease never restores the OLD snapshot -- "
                          "the next clean run rebuilds a fresh lease state "
                          "and warm restarts resume on their own -- while "
                          "deleting the state files AND the lease record "
                          "in \"" NGX_CACHE_PURGE_CONTROL_DIR "\" (the "
                          "lease name is the SHA-1 hex digest of the "
                          "state path), or configuring a genuinely fresh "
                          "state path, resets immediately; no local check "
                          "can prove the control or state path was never "
                          "compromised, so a path that was made untrusted "
                          "must be reset, not merely repaired",
                          &ns->name);
        }
        /* NGX_AGAIN: nothing committed yet; start cold silently. */

        if (rc == NGX_OK) {
            plan->restore_valid = 1;

        } else if (rc != NGX_DECLINED && !plan->too_large) {
            /*
             * The snapshot could not even be parsed into the shared zone
             * for a reason other than capacity; run non-persistent.
             */
            plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
            plan->reason = NGX_CACHE_PURGE_DEGRADED_SNAPSHOT_IO;
            return NGX_OK;
        }

        /* rc == NGX_DECLINED or too_large: rotate in finalize. */
    }
#endif

    return NGX_OK;
}


/*
 * The single revocation path for every ordinary boot failure that leaves
 * the namespace degraded.  A degraded run accepts in-memory
 * invalidations, so automatic restore of the previous snapshot must be
 * revoked BEFORE it serves: the run poisons the trusted lineage record,
 * exactly like the M2 boot-fail path this phased boot replaces.  When
 * the record cannot be written reliably (the parent directory is not
 * provably master-private), the run stays disabled and passes through
 * instead of caching without a revocation.  A log-only degraded claim
 * would resurrect purged objects after the next clean boot.
 */
static void
ngx_http_cache_purge_boot_degrade_revoke(ngx_http_cache_purge_namespace_t *ns,
    ngx_http_cache_purge_boot_plan_t *plan)
{
#if (NGX_WIN32)
    plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
#else
    if (ngx_http_cache_purge_state_parent_trusted(ns) != NGX_OK
        || ngx_http_cache_purge_lineage_poison(ns) != NGX_OK)
    {
        plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
        return;
    }

    (void) ngx_http_cache_purge_persistence_transition(
        ns->registry, ns->registry->phase, NGX_CACHE_PURGE_REGISTRY_POISONED);
#endif
}


/*
 * Phase C: the durable precommits.  After this phase every artifact the
 * run depends on exists on disk; a failure here converts the namespace
 * plan (never the whole boot) to the disabled or degraded outcome.
 */
static ngx_int_t
ngx_http_cache_purge_boot_finalize(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_persistence_t *registry = ns->registry;
    ngx_http_cache_purge_boot_plan_t   *plan = registry->plan;
    ngx_int_t                           rc;

    if (plan->outcome == NGX_CACHE_PURGE_BOOT_DEGRADED) {
        ngx_http_cache_purge_boot_degrade_revoke(ns, plan);
        return NGX_OK;
    }

    if (plan->outcome == NGX_CACHE_PURGE_BOOT_DISABLED) {
        if (plan->reason == NGX_CACHE_PURGE_DEGRADED_PARENT_DIRECTORY) {
            /*
             * Best-effort dirty marker inside the (untrusted) state
             * directory so that even a later repair cannot silently
             * restore the unrevoked snapshot.
             */
#if !(NGX_WIN32)
            if (ngx_http_cache_purge_state_dir_prepare(ns) == NGX_OK) {
                (void) ngx_http_cache_purge_running_create(ns);
                /*
                 * The best-effort marker needed a verified descriptor for
                 * a moment; release it through the unified path so the
                 * registry ends in a legal reload-attachment phase.
                 */
                ngx_http_cache_purge_boot_release(ns);
            }
#endif
        }
        return NGX_OK;
    }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    /*
     * The exclusive state lock is held, so a leftover <token>.*.tmp name
     * can only be garbage from a run this lock proves dead.  Sweeping it
     * loses no evidence and keeps a crash-prone publication loop from
     * accumulating unbounded temporary files.
     */
    ngx_http_cache_purge_state_tmp_clear_all(ns);
#endif

    if (registry->boot_dirty) {
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" was not shut down "
                      "cleanly; rotating its epoch", &ns->name);

        /*
         * Recreate the current marker before sweeping legacy markers.  A
         * crash anywhere below must still leave a dirty namespace so the
         * next start rotates instead of restoring the pre-crash snapshot.
         */
        if (ngx_http_cache_purge_running_create(ns) != NGX_OK) {
            ngx_http_cache_purge_boot_release(ns);
            plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
            plan->reason = NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY;
            return NGX_OK;
        }
        ngx_http_cache_purge_running_clear_all(ns);
    }

    if (!plan->restore_valid) {
        ngx_http_cache_purge_generation_reset(plan->restore);
        plan->restore->baseline = plan->restore->serial = 1;
        plan->restore->full = 0;

        if (plan->too_large) {
            /*
             * The snapshot does not fit the shared zone, so it cannot be
             * restored.  Keep persistence and rotate to a fresh epoch,
             * which invalidates every existing cache entry exactly like a
             * namespace-wide purge, and let the next shutdown persist the
             * reset state.
             */
            ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, 0,
                          "ngx_cache_purge: namespace \"%V\" persisted "
                          "rules do not fit its %uz byte shared zone; all "
                          "cache entries were invalidated and the epoch "
                          "rotated; increase cache_purge_namespace and "
                          "restart nginx", &ns->name, ns->zone->shm.size);
        }

        rc = ngx_http_cache_purge_generation_new_epoch(ns, plan->probe,
                                                       plan->spare,
                                                       plan->restore);
        if (rc == NGX_ABORT) {
            ngx_http_cache_purge_boot_release(ns);
            plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
            plan->reason = NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY;
            return NGX_OK;
        }
        if (rc != NGX_OK) {
            /*
             * An ordinary epoch I/O error may still run degraded, but the
             * degraded run will accept invalidations: revoke automatic
             * restore through the single poison path before serving.  A
             * revocation failure keeps the run disabled instead.
             */
            ngx_http_cache_purge_boot_release(ns);
            plan->outcome = NGX_CACHE_PURGE_BOOT_DEGRADED;
            plan->reason = NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY;
            ngx_http_cache_purge_boot_degrade_revoke(ns, plan);
            return NGX_OK;
        }
    }

    /*
     * A dirty boot recreated the current marker before the sweep of the
     * legacy markers; a clean one creates it here.  Either way it exists
     * exactly once per boot.
     */
    if (!registry->boot_dirty
        && ngx_http_cache_purge_running_create(ns) != NGX_OK)
    {
        ngx_http_cache_purge_boot_release(ns);
        plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_STATE_DIRECTORY;
        return NGX_OK;
    }

#if !(NGX_WIN32)
    /*
     * The run is about to accept mutations, so its running lease must be
     * durable first.  Without the precommit neither a restored nor a
     * freshly rotated epoch could be proven non-restorable after a crash,
     * so the run is disabled instead.
     */
    if (ngx_http_cache_purge_lease_publish(
            ns, NGX_CACHE_PURGE_LEASE_RUNNING, plan->restore->epoch,
            plan->restore->serial, plan->restore->baseline)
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
        ngx_http_cache_purge_boot_release(ns);
        plan->outcome = NGX_CACHE_PURGE_BOOT_DISABLED;
        plan->reason = NGX_CACHE_PURGE_DEGRADED_CONTROL_DIRECTORY;
        return NGX_OK;
    }
#endif

    return NGX_OK;
}


/*
 * Phase D: publish the outcome.  Pure memory work under the shared-zone
 * mutex; no fallible operation follows the global commit point, so a
 * partial success can never be exposed as active.
 */
static void
ngx_http_cache_purge_boot_commit(ngx_http_cache_purge_namespace_t *ns)
{
    ngx_http_cache_purge_persistence_t *registry = ns->registry;
    ngx_http_cache_purge_boot_plan_t   *plan = registry->plan;
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    ngx_slab_pool_t                    *slab;

    if (plan->outcome == NGX_CACHE_PURGE_BOOT_PERSISTENT) {
        slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

        ngx_shmtx_lock(&slab->mutex);
        if (plan->restore_valid) {
            /* Retire the old live lists and install the restored plan. */
            if (state->allocated != NULL) {
                state->tail->allocated = state->garbage;
                state->garbage = state->allocated;
            }
            state->exact = plan->restore->exact;
            state->prefix = plan->restore->prefix;
            state->allocated = plan->restore->allocated;
            state->tail = plan->restore->tail;
            state->baseline = plan->restore->baseline;
            state->serial = plan->restore->serial;
            ngx_memcpy(state->epoch, plan->restore->epoch, 10);
            plan->restore->exact = plan->restore->prefix = NULL;
            plan->restore->allocated = plan->restore->tail = NULL;
        } else {
            ngx_http_cache_purge_generation_reset(state);
            state->baseline = state->serial = 1;
            state->full = 0;
            ngx_memcpy(state->epoch, plan->restore->epoch, 10);
        }
        state->full = 0;
        state->draining = 0;
        state->mutation_in_progress = 0;
        state->poisoned = 0;
        state->committed_serial = state->serial;

        ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_ACTIVE;
        ns->degraded_reason = NGX_CACHE_PURGE_DEGRADED_NONE;
        state->persistence = NGX_CACHE_PURGE_PERSISTENCE_ACTIVE;
        state->degraded_reason = NGX_CACHE_PURGE_DEGRADED_NONE;
        ngx_shmtx_unlock(&slab->mutex);

#if (NGX_CACHE_PURGE_HAVE_OFD_LOCK)
        (void) ngx_http_cache_purge_persistence_transition(
            registry, NGX_CACHE_PURGE_REGISTRY_LOCKED,
            NGX_CACHE_PURGE_REGISTRY_ACTIVE);
#endif
        return;
    }

    if (plan->outcome == NGX_CACHE_PURGE_BOOT_DEGRADED) {
        ngx_http_cache_purge_generation_reset(state);
        state->baseline = state->serial = 1;
        state->full = 0;
        state->mutation_in_progress = 0;
        state->poisoned = 0;
        state->committed_serial = state->serial;
        ngx_memcpy(state->epoch, plan->probe, 10);

        ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
        ns->degraded_reason = plan->reason;
        state->persistence = NGX_CACHE_PURGE_PERSISTENCE_DEGRADED;
        state->degraded_reason = plan->reason;

        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\": running "
                      "non-persistent for this run (%V); snapshot restore "
                      "and write, the state lock and the shutdown watchdog "
                      "are skipped, the trusted lineage record now forbids "
                      "automatic restore until the operator resets the "
                      "state, cache invalidation keeps working in memory",
                      &ns->name,
                      &ngx_http_cache_purge_degraded_reasons[
                          plan->reason
                          < sizeof(ngx_http_cache_purge_degraded_reasons)
                            / sizeof(ngx_http_cache_purge_degraded_reasons[0])
                            - 1
                          ? plan->reason
                          : sizeof(ngx_http_cache_purge_degraded_reasons)
                            / sizeof(ngx_http_cache_purge_degraded_reasons[0])
                              - 1]);
        return;
    }

    /* NGX_CACHE_PURGE_BOOT_DISABLED */
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;
    ngx_shmtx_lock(&slab->mutex);
    ngx_http_cache_purge_generation_reset(state);
    state->baseline = state->serial = 1;
    state->full = 0;
    state->mutation_in_progress = 0;
    state->poisoned = 0;
    state->committed_serial = state->serial;
    ngx_memset(state->epoch, '0', 10);

    ns->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    ns->degraded_reason = plan->reason;
    state->persistence = NGX_CACHE_PURGE_PERSISTENCE_DISABLED;
    state->degraded_reason = plan->reason;
    ngx_shmtx_unlock(&slab->mutex);

    ngx_log_error(NGX_LOG_ALERT, ns->zone->shm.log, 0,
                  "ngx_cache_purge: namespace \"%V\": no safe cache epoch "
                  "can be established (%s); the cache is disabled and "
                  "requests pass through without caching until nginx is "
                  "restarted", &ns->name,
                  plan->reason == NGX_CACHE_PURGE_DEGRADED_NO_ENTROPY
                      ? "no operating system randomness available"
                      : "persistent state is unusable");
}


/*
 * A precommit failure aborts the whole boot: roll every namespace back in
 * reverse order.  Artifacts this boot created are removed, directory modes
 * are restored, descriptors are released, and dirty evidence is preserved
 * (a pre-existing dirty marker stays in place and any running lease this
 * boot published stays running, so the next start still refuses to
 * restore).  No durable state created by an earlier run is touched.
 */
static void
ngx_http_cache_purge_generation_rollback(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t    *cmcf;
    ngx_http_cache_purge_namespace_t   **namespaces;
    ngx_http_cache_purge_persistence_t  *registry;
    ngx_uint_t                           i;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    u_char                               path[NGX_MAX_PATH + 1];
    size_t                               len;
#endif

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf == NULL) {
        ngx_cache_purge_state_booted = 0;
        return;
    }

    namespaces = cmcf->namespaces.elts;

    for (i = cmcf->namespaces.nelts; i > 0; i--) {
        registry = namespaces[i - 1]->registry;
        if (registry == NULL) {
            continue;
        }

        ngx_http_cache_purge_boot_plan_free(namespaces[i - 1]);

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        if (registry->state_dir_fd != NGX_INVALID_FILE) {
            if (registry->running_created && !registry->boot_dirty) {
                (void) ngx_http_cache_purge_running_remove(namespaces[i - 1]);
            }
            if (registry->epoch_created) {
                (void) ngx_http_cache_purge_state_unlink(
                          namespaces[i - 1],
                          (u_char *) registry->epoch_name);
                registry->epoch_created = 0;
            }
        }
#endif

        ngx_http_cache_purge_state_unlock(namespaces[i - 1]);

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        if (registry->state_dir_fd != NGX_INVALID_FILE) {
            if (registry->lock_created) {
                (void) ngx_http_cache_purge_state_unlink(
                          namespaces[i - 1],
                          (u_char *) NGX_CACHE_PURGE_LOCK_NAME);
                registry->lock_created = 0;
            }
            if (registry->dir_mode_changed) {
                if (fchmod(registry->state_dir_fd, registry->dir_mode) == -1) {
                    ngx_log_error(NGX_LOG_EMERG, cycle->log, ngx_errno,
                                  "ngx_cache_purge: cannot restore state "
                                  "directory mode during rollback");
                }
                registry->dir_mode_changed = 0;
            }
        }
#endif

        if (registry->state_dir_fd != NGX_INVALID_FILE) {
            (void) ngx_close_file(registry->state_dir_fd);
            registry->state_dir_fd = NGX_INVALID_FILE;
            registry->dev = 0;
            registry->ino = 0;
        }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        if (registry->dir_created) {
            len = namespaces[i - 1]->state_path->name.len;
            if (len > 0 && len < sizeof(path)) {
                ngx_memcpy(path, namespaces[i - 1]->state_path->name.data,
                           len);
                path[len] = '\0';
                if (ngx_delete_dir(path) == NGX_FILE_ERROR) {
                    ngx_log_error(NGX_LOG_EMERG, cycle->log, ngx_errno,
                                  "ngx_cache_purge: cannot remove new state "
                                  "directory \"%s\" during rollback", path);
                }
            }
            registry->dir_created = 0;
        }
#endif

        registry->persistent = 0;
        registry->running_created = 0;

        if (registry->phase != NGX_CACHE_PURGE_REGISTRY_POISONED
            && registry->phase != NGX_CACHE_PURGE_REGISTRY_RELEASED)
        {
            (void) ngx_http_cache_purge_persistence_transition(
                registry, registry->phase, NGX_CACHE_PURGE_REGISTRY_FAILED);
        }
    }

    ngx_cache_purge_state_booted = 0;
}


ngx_int_t
ngx_http_cache_purge_generation_boot(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t   *cmcf;
    ngx_http_cache_purge_namespace_t  **namespaces;
    ngx_uint_t                          i;
#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
    ngx_uint_t                          j;
#endif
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

    /*
     * Phase A: preflight.  Every namespace plan is decided before any
     * namespace publishes an outcome; two namespaces resolving to the same
     * state directory are a configuration contradiction and abort the boot
     * (a plain duplicate spelling is already refused at configuration
     * time).
     */
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ngx_http_cache_purge_persistence_acquire(namespaces[i],
                                                     cycle->log)
            == NULL)
        {
            goto failed;
        }
        if (ngx_http_cache_purge_boot_plan_alloc(namespaces[i]) != NGX_OK) {
            goto failed;
        }
        if (ngx_http_cache_purge_boot_preflight(namespaces[i], same_uid)
            != NGX_OK)
        {
            goto failed;
        }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        if (namespaces[i]->registry->persistent) {
            for (j = 0; j < i; j++) {
                if (namespaces[j]->registry != NULL
                    && namespaces[j]->registry->persistent
                    && namespaces[j]->registry->dev
                       == namespaces[i]->registry->dev
                    && namespaces[j]->registry->ino
                       == namespaces[i]->registry->ino)
                {
                    ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                                  "ngx_cache_purge: namespaces \"%V\" and "
                                  "\"%V\" resolve to the same state "
                                  "directory (device %uL, inode %uL); use "
                                  "a separate directory per namespace",
                                  &namespaces[j]->name, &namespaces[i]->name,
                                  namespaces[i]->registry->dev,
                                  namespaces[i]->registry->ino);
                    goto failed;
                }
            }
        }
#endif
    }

    /* Phase B: acquire every state lock before any precommit. */
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ngx_http_cache_purge_boot_lock(namespaces[i]) != NGX_OK) {
            goto failed;
        }

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)
        if (namespaces[i]->registry->state_lock_fd != NGX_INVALID_FILE) {
            for (j = 0; j < i; j++) {
                if (namespaces[j]->registry != NULL
                    && namespaces[j]->registry->state_lock_fd
                       != NGX_INVALID_FILE
                    && namespaces[j]->registry->lock_dev
                       == namespaces[i]->registry->lock_dev
                    && namespaces[j]->registry->lock_ino
                       == namespaces[i]->registry->lock_ino)
                {
                    ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                                  "ngx_cache_purge: namespaces \"%V\" and "
                                  "\"%V\" use the same lock inode; use a "
                                  "separate directory per namespace",
                                  &namespaces[j]->name, &namespaces[i]->name);
                    goto failed;
                }
            }
        }
#endif
    }

    /* Phase B2: plan restoration without touching the shared state. */
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ngx_http_cache_purge_boot_plan(namespaces[i]) != NGX_OK) {
            goto failed;
        }
    }

    /* Phase C: every fallible durable precommit. */
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ngx_http_cache_purge_boot_finalize(namespaces[i]) != NGX_OK) {
            goto failed;
        }
    }

    /*
     * Phase D: the global commit point.  Publishing is pure memory work;
     * nothing fallible remains, so no partial success can be exposed as
     * active.
     */
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        ngx_http_cache_purge_boot_commit(namespaces[i]);
        ngx_http_cache_purge_boot_plan_free(namespaces[i]);
        namespaces[i]->registry->dir_created = 0;
        namespaces[i]->registry->dir_mode_changed = 0;
        namespaces[i]->registry->lock_created = 0;
        namespaces[i]->registry->running_created = 0;
        namespaces[i]->registry->epoch_created = 0;
    }

    ngx_cache_purge_state_booted = 1;
    return NGX_OK;

failed:
    ngx_http_cache_purge_generation_rollback(cycle);
    return NGX_ERROR;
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

            if (namespaces[i]->registry != NULL) {
                ngx_http_cache_purge_persistence_t  *registry;

                registry = namespaces[i]->registry;

                if (registry->state_dir_fd != NGX_INVALID_FILE) {
                    (void) ngx_close_file(registry->state_dir_fd);
                    registry->state_dir_fd = NGX_INVALID_FILE;
                    registry->dev = 0;
                    registry->ino = 0;
                }

                /*
                 * The descriptor lifetime ends here.  A namespace that
                 * committed cleanly reaches RELEASED; the marker kept
                 * after a failed commit (or a runtime revocation)
                 * already guarantees the next boot refuses to restore,
                 * and the entry records FAILED for completeness.
                 */
#if (NGX_CACHE_PURGE_HAVE_OFD_LOCK)
                if (registry->phase == NGX_CACHE_PURGE_REGISTRY_ACTIVE) {
                    (void) ngx_http_cache_purge_persistence_transition(
                        registry, NGX_CACHE_PURGE_REGISTRY_ACTIVE,
                        NGX_CACHE_PURGE_REGISTRY_FINALIZING);
                    (void) ngx_http_cache_purge_persistence_transition(
                        registry, NGX_CACHE_PURGE_REGISTRY_FINALIZING,
                        NGX_CACHE_PURGE_REGISTRY_RELEASED);
                }
#endif
            }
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
        /*
         * Attach the master-owned registry entry.  A reload only attaches:
         * the descriptors, identity and evidence belong to the still
         * running master and are neither re-verified nor replaced here.
         */
        {
            ngx_http_cache_purge_persistence_t  *registry;

            registry = ngx_http_cache_purge_persistence_acquire(ns,
                                                          zone->shm.log);
            if (registry == NULL
                || registry->shared != (void *) state
                || (registry->phase != NGX_CACHE_PURGE_REGISTRY_NEW
                    && registry->phase != NGX_CACHE_PURGE_REGISTRY_ACTIVE
                    && registry->phase != NGX_CACHE_PURGE_REGISTRY_POISONED
                    && registry->phase != NGX_CACHE_PURGE_REGISTRY_FAILED))
            {
                ngx_log_error(NGX_LOG_EMERG, zone->shm.log, 0,
                              "ngx_cache_purge: namespace \"%V\" has no "
                              "active master persistence registry; restart "
                              "nginx", &ns->name);
                return NGX_ERROR;
            }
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
    state->committed_serial = 1;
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
    ns->registry = NULL;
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
        size_t   r, w;

        w = 0;
        for (r = 0; r < ns->state_path->name.len; r++) {
            if (data[r] == '/' && w > 0 && data[w - 1] == '/') {
                continue;
            }
            data[w++] = data[r];
        }
        ns->state_path->name.len = w;
        /*
         * ngx_create_paths() reads a registered path as a C string, so the
         * shorter path has to end here as well; otherwise the bytes after
         * the collapsed separators would be appended to the directory name.
         */
        ns->state_path->name.data[w] = '\0';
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


/*
 * Controlled fault-injection seam for the mutation commit protocol, used
 * only by the runtime test suite.  When the process environment names a
 * trigger directory through NGX_CACHE_PURGE_MUTATION_HOOK_DIR, a mutation
 * pauses at each defined intermediate point until "<dir>/<step>.go" appears,
 * so a test can stop or kill a real worker between the durable mutation
 * steps.  Every pause happens with the namespace lock released, the seam
 * never changes mutation semantics, and a bounded wait guarantees that a
 * crashed test cannot wedge a namespace.  nginx scrubs the environment in
 * ngx_worker_process_init, so a deployment that ever sets the variable must
 * also keep it with the standard "env NGX_CACHE_PURGE_MUTATION_HOOK_DIR;"
 * directive; the module never sets it itself.
 */
#if !(NGX_WIN32)
static ngx_uint_t  ngx_http_cache_purge_mutation_hook_state; /* 0 unknown, 1 armed, 2 absent */
static u_char      ngx_http_cache_purge_mutation_hook_dir[NGX_MAX_PATH + 1];
static size_t      ngx_http_cache_purge_mutation_hook_dir_len;


static void
ngx_http_cache_purge_mutation_hook(const char *step)
{
    u_char     path[NGX_MAX_PATH + 40];
    u_char     paused[NGX_MAX_PATH + 40];
    u_char    *p, *value;
    unsigned   spins;

    if (ngx_http_cache_purge_mutation_hook_state == 0) {
        ngx_http_cache_purge_mutation_hook_state = 2;
        value = (u_char *) getenv("NGX_CACHE_PURGE_MUTATION_HOOK_DIR");
        if (value != NULL && value[0] != 0) {
            size_t  len = ngx_strlen(value);

            if (len <= NGX_MAX_PATH) {
                ngx_memcpy(ngx_http_cache_purge_mutation_hook_dir, value,
                           len + 1);
                ngx_http_cache_purge_mutation_hook_dir_len = len;
                ngx_http_cache_purge_mutation_hook_state = 1;
            }
        }
    }

    if (ngx_http_cache_purge_mutation_hook_state != 1) {
        return;
    }

    if (ngx_http_cache_purge_mutation_hook_dir_len + 1 + ngx_strlen(step) + 8
        > sizeof(path))
    {
        return;
    }

    p = ngx_cpymem(path, ngx_http_cache_purge_mutation_hook_dir,
                   ngx_http_cache_purge_mutation_hook_dir_len);
    *p++ = '/';
    p = ngx_cpymem(p, (const u_char *) step, ngx_strlen(step));
    ngx_memcpy(p, ".go", 4);

    /*
     * Advertise the pause: a test waits for this file before killing the
     * worker, which proves the mutation sits exactly at this step with the
     * namespace lock released.  p still names the '.' of ".go".
     */
    ngx_memcpy(paused, path, (size_t) (p - path));
    ngx_memcpy(paused + (p - path), ".paused", 8);
    {
        ngx_fd_t  fd;

        fd = open((const char *) paused,
                  O_WRONLY|O_CREAT|O_EXCL|NGX_CACHE_PURGE_OPEN_CLOEXEC,
                  0600);
        if (fd != NGX_INVALID_FILE) {
            (void) ngx_close_file(fd);
        }
    }

    /* 30s at 2ms; the loop never refreshes the event-loop clock, so count. */
    for (spins = 0; spins < 15000; spins++) {
        if (access((const char *) path, F_OK) == 0) {
            return;
        }
        ngx_msleep(2);
    }

    ngx_log_error(NGX_LOG_ALERT, ngx_cycle->log, 0,
                  "ngx_cache_purge: mutation test hook \"%s\" timed out; "
                  "continuing", path);
}
#endif


/*
 * Record the successful end of a mutation.  This is a two-field write that
 * must land even when a mutation step stalled on a busy lock, so it blocks
 * briefly instead of giving up: the whole point of the evidence is that it
 * can never be left half-written behind a clean snapshot.
 */
static void
ngx_http_cache_purge_mutation_complete(ngx_http_cache_purge_generation_t *state,
    ngx_slab_pool_t *slab)
{
    ngx_shmtx_lock(&slab->mutex);
    state->committed_serial = state->serial;
    state->mutation_in_progress = 0;
    ngx_shmtx_unlock(&slab->mutex);
}


/*
 * One generation mutation is an explicit begin/change/publish/commit
 * sequence, each step under its own acquisition of the namespace lock.  A
 * worker killed between the steps therefore releases the lock instead of
 * wedging the namespace (nginx shared-zone mutexes are not robust), and the
 * shared evidence records exactly how far the mutation got: no snapshot may
 * publish clean while mutation_in_progress is set or committed_serial lags
 * serial, so an interrupted mutation can never end up behind a clean lease.
 * A draining freeze observed after the begin aborts the mutation with the
 * evidence completed and nothing published: the purge is reported rejected
 * and the frozen snapshot truthfully excludes it.
 */
ngx_int_t
ngx_http_cache_purge_generation_invalidate(ngx_http_cache_purge_namespace_t *ns,
    ngx_str_t *key, ngx_flag_t all, ngx_str_t *expected)
{
    ngx_http_cache_purge_generation_t  *state = ns->shared;
    ngx_http_cache_purge_rule_t        *node, **link;
    ngx_slab_pool_t                    *slab;
    ngx_uint_t                          n;
    size_t                              i, len;
    ngx_flag_t                          prefix, reset;
    u_char                              c, *epoch;
    ngx_str_t                           logical;
    uint64_t                            generation;

    if (key->len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX) {
        return NGX_ERROR;
    }
    slab = (ngx_slab_pool_t *) ns->zone->shm.addr;

    if (!ngx_shmtx_trylock(&slab->mutex)) {
        /* Admission holds its own lock. This nested acquisition never
         * waits; no code acquires the admission lock while holding a
         * namespace lock. */
        return NGX_AGAIN;
    }
    if (state->draining) {
        ngx_shmtx_unlock(&slab->mutex);
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" is draining for a "
                      "shutdown snapshot; the invalidation is rejected",
                      &ns->name);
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
    if (!all && key->len == 0) {
        /* Backstop: only "*" and purge_all select the whole namespace. This
         * tests the original length, as "*" is reduced to zero below. */
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_DECLINED;
    }
    if (state->serial == (uint64_t) -1) {
        ngx_shmtx_unlock(&slab->mutex);
        return NGX_ERROR;
    }

    /* Step 1: begin, serial increment, bounded garbage reclaim. */
    for (n = 0; n < 64 && state->garbage != NULL; n++) {
        node = state->garbage;
        state->garbage = node->allocated;
        ngx_slab_free_locked(slab, node);
    }
    state->mutation_in_progress = 1;
    state->serial++;
    generation = state->serial;
    len = key->len;
    prefix = expected == NULL && len != 0 && key->data[len - 1] == '*';
    if (prefix) {
        len--;
    }
    reset = all || len == 0;
    ngx_shmtx_unlock(&slab->mutex);

#if !(NGX_WIN32)
    ngx_http_cache_purge_mutation_hook("serial");
#endif

    /* Step 2: apply the rule change.  An interrupted mutation never
     * publishes: a rule change without its publication stays invisible. */
    if (!ngx_shmtx_trylock(&slab->mutex)) {
        ngx_http_cache_purge_mutation_complete(state, slab);
        return NGX_AGAIN;
    }
    if (state->draining) {
        ngx_shmtx_unlock(&slab->mutex);
        ngx_http_cache_purge_mutation_complete(state, slab);
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" is draining for a "
                      "shutdown snapshot; the invalidation is rejected",
                      &ns->name);
        return NGX_ABORT;
    }
    if (reset) {
        ngx_http_cache_purge_generation_reset(state);
    } else {
        link = prefix ? &state->prefix : &state->exact;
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
                     * namespace so an invalidated key never becomes
                     * reachable.  Report it explicitly instead of claiming
                     * success; the broadened reset is itself a complete,
                     * committable mutation.
                     */
                    ngx_http_cache_purge_generation_reset(state);
                    state->full++;
                    state->committed_serial = state->serial;
                    state->mutation_in_progress = 0;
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
    }
    ngx_shmtx_unlock(&slab->mutex);

#if !(NGX_WIN32)
    ngx_http_cache_purge_mutation_hook("trie");
#endif

    /*
     * Step 3: publish the generation.  The node is located again: a
     * concurrent demote can have reset the trie between the steps, and a
     * detached garbage node must never be written.
     */
    if (!ngx_shmtx_trylock(&slab->mutex)) {
        ngx_http_cache_purge_mutation_complete(state, slab);
        return NGX_AGAIN;
    }
    if (state->draining) {
        ngx_shmtx_unlock(&slab->mutex);
        ngx_http_cache_purge_mutation_complete(state, slab);
        ngx_log_error(NGX_LOG_WARN, ns->zone->shm.log, 0,
                      "ngx_cache_purge: namespace \"%V\" is draining for a "
                      "shutdown snapshot; the invalidation is rejected",
                      &ns->name);
        return NGX_ABORT;
    }
    if (!reset) {
        node = NULL;
        link = prefix ? &state->prefix : &state->exact;
        for (i = 0; i < len; i++) {
            c = prefix ? ngx_tolower(key->data[i]) : key->data[i];
            node = *link;
            while (node != NULL && node->byte != c) {
                node = node->sibling;
            }
            if (node == NULL) {
                break;
            }
            link = &node->child;
        }
        if (node != NULL && i == len) {
            node->generation = generation;
        }
        /* A missing node means the trie was reset concurrently; there is
         * nothing to publish and the mutation still commits as a no-op. */
    }
    ngx_shmtx_unlock(&slab->mutex);

#if !(NGX_WIN32)
    ngx_http_cache_purge_mutation_hook("publish");
#endif

    /* Step 4: commit the evidence; the mutation is fully applied. */
    ngx_http_cache_purge_mutation_complete(state, slab);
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
    view->committed_serial = ns->shared->committed_serial;
    view->mutation_in_progress = ns->shared->mutation_in_progress;
    view->poisoned = ns->shared->poisoned;
    /* The shared mode: runtime demotes must be visible in every worker. */
    view->persistence = ns->shared->persistence;
    view->degraded_reason = ns->shared->degraded_reason;
    ngx_shmtx_unlock(&slab->mutex);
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
