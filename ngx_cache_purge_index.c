/*
 * Copyright (C) 2026, Alexander Bugge Stage
 * Distributed under the same BSD license as ngx_cache_purge_module.c.
 */
#include <ngx_config.h>
#include "ngx_cache_purge.h"

#if (NGX_HTTP_CACHE)

#define NGX_CACHE_PURGE_INDEX_BATCH  32
#define NGX_CACHE_PURGE_INDEX_SCAN   256
#define NGX_CACHE_PURGE_INDEX_RESET  4096

enum {
    NGX_CACHE_PURGE_INDEX_EMPTY = 0,
    NGX_CACHE_PURGE_INDEX_BUILDING,
    NGX_CACHE_PURGE_INDEX_READY,
    NGX_CACHE_PURGE_INDEX_FAILED,
    NGX_CACHE_PURGE_INDEX_RESETTING
};

enum {
    NGX_CACHE_PURGE_INDEX_ALL = 0,
    NGX_CACHE_PURGE_INDEX_PREFIX,
    NGX_CACHE_PURGE_INDEX_EXACT,
    NGX_CACHE_PURGE_INDEX_NAMESPACE
};

typedef struct {
    ngx_rbtree_node_t  node;
    u_char             md5[NGX_HTTP_CACHE_KEY_LEN];
    uint64_t           owner;
    u_short            len;
    u_char             truncated;
    u_char             key[1];
} ngx_http_cache_purge_index_node_t;

typedef struct {
    ngx_rbtree_t                        rbtree;
    ngx_rbtree_node_t                   sentinel;
    ngx_uint_t                          state;
    ngx_uint_t                          generation;
    ngx_uint_t                          entries;
    uint64_t                            tokens;
    time_t                              retry_at;
    time_t                              reconcile_at;
    ngx_uint_t                          dropped;
    ngx_uint_t                          pass_dropped;
    ngx_uint_t                          builds;
    ngx_uint_t                          resets;
    ngx_http_cache_purge_index_entry_t  reconciled;
    unsigned                            reconciling:1;
    ngx_http_cache_purge_protection_t  *protection;
    ngx_http_file_cache_sh_t           *metadata;
    ngx_pid_t                           writers[NGX_MAX_PROCESSES + 1];
    ngx_uint_t                          nwriters;
    time_t                              writers_checked;
    unsigned                            replaced:1;
} ngx_http_cache_purge_index_sh_t;

typedef struct {
    ngx_str_t          zone;
    size_t             size;
    ngx_flag_t         found;
} ngx_http_cache_purge_index_share_t;

struct ngx_http_cache_purge_index_s {
    ngx_shm_zone_t         *zone;
    ngx_http_file_cache_t  *cache;
    time_t                  reconcile;
};

typedef struct {
    ngx_http_cache_purge_index_t  *index;
    ngx_http_cache_t              *cache;
    ngx_log_t                     *log;
    void                         (*finalize)(ngx_http_request_t *r,
                                             ngx_int_t rc);
} ngx_http_cache_purge_index_store_t;

typedef struct {
    ngx_http_cache_purge_index_entry_t  entry;
    ngx_flag_t                          drop;
    uint64_t                            owner;
} ngx_http_cache_purge_index_hit_t;


static ngx_http_output_header_filter_pt  ngx_http_cache_purge_next_header_filter;


static ngx_slab_pool_t *
ngx_http_cache_purge_index_pool(ngx_http_cache_purge_index_t *ix)
{
    return (ngx_slab_pool_t *) ix->zone->shm.addr;
}


static ngx_http_cache_purge_index_sh_t *
ngx_http_cache_purge_index_lock(ngx_http_cache_purge_index_t *ix)
{
    ngx_slab_pool_t  *shpool;

    shpool = ngx_http_cache_purge_index_pool(ix);
    ngx_shmtx_lock(&shpool->mutex);

    return shpool->data;
}


static void
ngx_http_cache_purge_index_unlock(ngx_http_cache_purge_index_t *ix)
{
    ngx_shmtx_unlock(&ngx_http_cache_purge_index_pool(ix)->mutex);
}


static ngx_rbtree_key_t
ngx_http_cache_purge_index_pack(u_char *key, size_t len)
{
    ngx_rbtree_key_t  value;
    size_t            i;

    value = 0;
    for (i = 0; i < sizeof(ngx_rbtree_key_t); i++) {
        value = (value << 8) | (i < len ? ngx_tolower(key[i]) : 0);
    }

    return value;
}


static ngx_int_t
ngx_http_cache_purge_index_cmp(u_char *a, size_t alen, u_char *b, size_t blen)
{
    size_t  i, n;
    u_char  ca, cb;

    n = ngx_min(alen, blen);
    for (i = 0; i < n; i++) {
        ca = ngx_tolower(a[i]);
        cb = ngx_tolower(b[i]);
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }

    return alen == blen ? 0 : (alen < blen ? -1 : 1);
}


static ngx_int_t
ngx_http_cache_purge_index_order(ngx_rbtree_key_t packed, u_char *key,
    size_t len, u_char *md5, ngx_http_cache_purge_index_node_t *n)
{
    ngx_int_t  rc;

    if (packed != n->node.key) {
        return packed < n->node.key ? -1 : 1;
    }

    rc = ngx_http_cache_purge_index_cmp(key, len, n->key, n->len);
    if (rc != 0) {
        return rc;
    }

    rc = ngx_memcmp(md5, n->md5, NGX_HTTP_CACHE_KEY_LEN);

    return rc == 0 ? 0 : (rc < 0 ? -1 : 1);
}


static void
ngx_http_cache_purge_index_insert_value(ngx_rbtree_node_t *temp,
    ngx_rbtree_node_t *node, ngx_rbtree_node_t *sentinel)
{
    ngx_http_cache_purge_index_node_t  *n;
    ngx_rbtree_node_t                 **p;

    n = (ngx_http_cache_purge_index_node_t *) node;

    for ( ;; ) {
        p = ngx_http_cache_purge_index_order(node->key, n->key, n->len, n->md5,
                (ngx_http_cache_purge_index_node_t *) temp) < 0
            ? &temp->left : &temp->right;

        if (*p == sentinel) {
            break;
        }

        temp = *p;
    }

    *p = node;
    node->parent = temp;
    node->left = sentinel;
    node->right = sentinel;
    ngx_rbt_red(node);
}


static ngx_http_cache_purge_index_node_t *
ngx_http_cache_purge_index_find(ngx_http_cache_purge_index_sh_t *sh,
    u_char *key, size_t len, u_char *md5)
{
    ngx_rbtree_node_t  *node;
    ngx_rbtree_key_t    packed;
    ngx_int_t           rc;

    packed = ngx_http_cache_purge_index_pack(key, len);
    node = sh->rbtree.root;

    while (node != sh->rbtree.sentinel) {
        rc = ngx_http_cache_purge_index_order(packed, key, len, md5,
                 (ngx_http_cache_purge_index_node_t *) node);
        if (rc == 0) {
            return (ngx_http_cache_purge_index_node_t *) node;
        }

        node = rc < 0 ? node->left : node->right;
    }

    return NULL;
}


/*
 * An entry is owned from when the cache node of its file is cleared, or is
 * found not to account for the file, until the file is gone. Only the holder
 * of its token removes it. No two tokens are the same, and an entry that is
 * recorded again starts without an owner.
 */
static uint64_t
ngx_http_cache_purge_index_own(ngx_http_cache_purge_index_sh_t *sh,
    ngx_http_cache_purge_index_node_t *n)
{
    n->owner = ++sh->tokens;

    return n->owner;
}


static void
ngx_http_cache_purge_index_remove(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_http_cache_purge_index_node_t *n)
{
    ngx_rbtree_delete(&sh->rbtree, &n->node);
    ngx_slab_free_locked(ngx_http_cache_purge_index_pool(ix), n);
    sh->entries--;
}


static ngx_http_cache_purge_index_node_t *
ngx_http_cache_purge_index_bound(ngx_http_cache_purge_index_sh_t *sh,
    u_char *key, size_t len, u_char *md5, ngx_flag_t strict)
{
    ngx_rbtree_node_t  *node, *best;
    ngx_rbtree_key_t    packed;
    ngx_int_t           rc;

    packed = ngx_http_cache_purge_index_pack(key, len);
    node = sh->rbtree.root;
    best = NULL;

    while (node != sh->rbtree.sentinel) {
        rc = ngx_http_cache_purge_index_order(packed, key, len, md5,
                 (ngx_http_cache_purge_index_node_t *) node);

        if (rc < 0 || (rc == 0 && !strict)) {
            best = node;
            node = node->left;

        } else {
            node = node->right;
        }
    }

    return (ngx_http_cache_purge_index_node_t *) best;
}


static ngx_http_cache_purge_index_node_t *
ngx_http_cache_purge_index_next(ngx_http_cache_purge_index_sh_t *sh,
    ngx_http_cache_purge_index_node_t *n)
{
#if (nginx_version >= 1011011)
    return (ngx_http_cache_purge_index_node_t *)
               ngx_rbtree_next(&sh->rbtree, &n->node);
#else
    ngx_rbtree_node_t  *node;

    node = &n->node;

    if (node->right != sh->rbtree.sentinel) {
        return (ngx_http_cache_purge_index_node_t *)
                   ngx_rbtree_min(node->right, sh->rbtree.sentinel);
    }

    while (node != sh->rbtree.root && node == node->parent->right) {
        node = node->parent;
    }

    return node == sh->rbtree.root
           ? NULL : (ngx_http_cache_purge_index_node_t *) node->parent;
#endif
}


static void
ngx_http_cache_purge_index_entry(ngx_http_cache_purge_index_entry_t *e,
    ngx_http_cache_purge_index_node_t *n)
{
    e->len = n->len;
    e->truncated = n->truncated;
    ngx_memcpy(e->md5, n->md5, NGX_HTTP_CACHE_KEY_LEN);
    ngx_memcpy(e->key, n->key, n->len);
}


static ngx_http_cache_purge_index_node_t *
ngx_http_cache_purge_index_first(ngx_http_cache_purge_index_sh_t *sh)
{
    if (sh->rbtree.root == sh->rbtree.sentinel) {
        return NULL;
    }

    return (ngx_http_cache_purge_index_node_t *)
               ngx_rbtree_min(sh->rbtree.root, sh->rbtree.sentinel);
}


static ngx_flag_t
ngx_http_cache_purge_index_fail(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh)
{
    if (sh->state == NGX_CACHE_PURGE_INDEX_FAILED) {
        return 0;
    }

    sh->state = NGX_CACHE_PURGE_INDEX_FAILED;
    sh->retry_at = ngx_time() + ix->reconcile;

    return 1;
}


static void
ngx_http_cache_purge_index_full(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_log_t *log)
{
    if (!ngx_http_cache_purge_index_fail(ix, sh)) {
        return;
    }

    ngx_log_error(NGX_LOG_CRIT, log, 0,
                  "ngx_cache_purge: key index of cache \"%V\" is full at "
                  "%ui entries, wildcard purges walk the cache directory "
                  "until it is rebuilt in %T s; increase cache_purge_index",
                  &ix->cache->shm_zone->shm.name, sh->entries, ix->reconcile);
}


static ngx_http_cache_purge_index_node_t *
ngx_http_cache_purge_index_add(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, u_char *key, size_t len,
    ngx_flag_t truncated, u_char *md5, ngx_log_t *log)
{
    ngx_http_cache_purge_index_node_t  *n;

    n = ngx_http_cache_purge_index_find(sh, key, len, md5);
    if (n != NULL) {
        return n;
    }

    n = ngx_slab_alloc_locked(ngx_http_cache_purge_index_pool(ix),
                              offsetof(ngx_http_cache_purge_index_node_t, key)
                              + len);
    if (n == NULL) {
        ngx_http_cache_purge_index_full(ix, sh, log);
        return NULL;
    }

    n->node.key = ngx_http_cache_purge_index_pack(key, len);
    ngx_memcpy(n->md5, md5, NGX_HTTP_CACHE_KEY_LEN);
    n->len = (u_short) len;
    n->truncated = (u_char) truncated;
    n->owner = 0;
    ngx_memcpy(n->key, key, len);

    sh->rbtree.insert = ngx_http_cache_purge_index_insert_value;
    ngx_rbtree_insert(&sh->rbtree, &n->node);
    sh->entries++;

    return n;
}


static ngx_flag_t
ngx_http_cache_purge_index_accounted(ngx_http_file_cache_t *cache, u_char *md5)
{
    ngx_http_file_cache_node_t  *fcn;

    fcn = ngx_http_cache_purge_cache_node(cache, md5);

    return fcn != NULL && fcn->exists && !fcn->deleting;
}


static ngx_int_t
ngx_http_cache_purge_index_insert(ngx_http_cache_purge_index_t *ix,
    u_char *key, size_t len, ngx_flag_t truncated, u_char *md5,
    ngx_uint_t generation, ngx_log_t *log)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;

    sh = ngx_http_cache_purge_index_lock(ix);

    if (sh->state != NGX_CACHE_PURGE_INDEX_BUILDING
        || sh->generation != generation)
    {
        ngx_http_cache_purge_index_unlock(ix);
        return NGX_ABORT;
    }

    n = ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, md5, log);

    /* A purge that could not record its entry may have left the file. */
    if (n != NULL && n->owner == 0) {
        ngx_shmtx_lock(&ix->cache->shpool->mutex);

        if (!ngx_http_cache_purge_index_accounted(ix->cache, md5)) {
            (void) ngx_http_cache_purge_index_own(sh, n);
        }

        ngx_shmtx_unlock(&ix->cache->shpool->mutex);
    }

    ngx_http_cache_purge_index_unlock(ix);

    return n != NULL ? NGX_OK : NGX_ABORT;
}


static ngx_http_cache_purge_index_t *
ngx_http_cache_purge_index_of_root(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_str_t *root)
{
    ngx_http_cache_purge_index_t  **ix;
    ngx_str_t                      *name;
    ngx_uint_t                      i;
    size_t                          len;

    len = ngx_http_cache_purge_path_length(root);
    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        name = &ix[i]->cache->path->name;
        if (ngx_http_cache_purge_path_length(name) == len
            && ngx_http_cache_purge_path_equal(name->data, root->data, len))
        {
            return ix[i];
        }
    }

    return NULL;
}


static ngx_http_cache_purge_index_t *
ngx_http_cache_purge_index_of_cache(ngx_http_file_cache_t *cache)
{
    ngx_http_cache_purge_main_conf_t  *cmcf;
    ngx_http_cache_purge_index_t     **ix;
    ngx_uint_t                         i;

    cmcf = ngx_http_cycle_get_module_main_conf(ngx_cycle,
                                               ngx_http_cache_purge_module);
    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        if (ix[i]->cache == cache) {
            return ix[i];
        }
    }

    return NULL;
}


/* -- recording ----------------------------------------------------------- */

static size_t
ngx_http_cache_purge_index_key(ngx_http_cache_t *c, u_char *buf,
    ngx_flag_t *truncated)
{
    ngx_str_t   *key;
    ngx_uint_t   i;
    size_t       len, n;

    key = c->keys.elts;
    len = 0;
    *truncated = 0;

    for (i = 0; i < c->keys.nelts; i++) {
        n = ngx_min(key[i].len, NGX_CACHE_PURGE_INDEX_KEY_MAX - len);
        buf = ngx_cpymem(buf, key[i].data, n);
        len += n;

        if (n != key[i].len) {
            *truncated = 1;
            break;
        }
    }

    return len;
}


static ngx_flag_t
ngx_http_cache_purge_index_records(ngx_http_cache_purge_index_sh_t *sh)
{
    return sh->state != NGX_CACHE_PURGE_INDEX_FAILED
           && sh->state != NGX_CACHE_PURGE_INDEX_RESETTING;
}


static void
ngx_http_cache_purge_index_record(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_http_cache_t *c, ngx_log_t *log)
{
    ngx_flag_t  truncated;
    size_t      len;
    u_char      key[NGX_CACHE_PURGE_INDEX_KEY_MAX];

    len = ngx_http_cache_purge_index_key(c, key, &truncated);

    if (ngx_http_cache_purge_index_records(sh)
        && ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, c->key,
                                          log) != NULL)
    {
#ifdef NGX_HTTP_CACHE_VARY_LEN
        (void) ngx_http_cache_purge_index_add(ix, sh, key, len, truncated,
                                              c->main, log);
#endif
    }
}


static void
ngx_http_cache_purge_index_forget(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_http_cache_t *c)
{
    ngx_http_cache_purge_index_node_t  *n;
    ngx_flag_t                          truncated;
    size_t                              len;
    u_char                              key[NGX_CACHE_PURGE_INDEX_KEY_MAX];

    len = ngx_http_cache_purge_index_key(c, key, &truncated);
    n = ngx_http_cache_purge_index_find(sh, key, len, c->key);

    if (n != NULL && n->owner == 0) {
        ngx_http_cache_purge_index_remove(ix, sh, n);
    }
}


static ngx_flag_t
ngx_http_cache_purge_index_will_store(ngx_http_request_t *r)
{
    ngx_http_upstream_t  *u;

    u = r->upstream;
    if (r->cache == NULL || u == NULL || !u->cacheable || r->cached
        || r->cache->error || u->upgrade || !u->buffering
        || r->cache->file_cache == NULL || r->cache->keys.nelts == 0)
    {
        return 0;
    }

    if (ngx_http_test_predicates(r, u->conf->no_cache) != NGX_OK) {
        return 0;
    }

    return r->cache->valid_sec != 0
           || ngx_http_file_cache_valid(u->conf->cache_valid,
                                        u->headers_in.status_n) != 0;
}


/*
 * A cache node tells whether its file exists only once the cache loader has
 * added every file, and only in the metadata the index is bound to. An index
 * gets ready after the processes that use older metadata have exited.
 */
static ngx_flag_t
ngx_http_cache_purge_index_verifiable(ngx_http_cache_purge_index_sh_t *sh,
    ngx_http_file_cache_t *cache)
{
    return sh->state == NGX_CACHE_PURGE_INDEX_READY && !cache->sh->cold;
}


static ngx_flag_t
ngx_http_cache_purge_index_evicted(ngx_http_file_cache_t *cache, u_char *md5)
{
    ngx_http_file_cache_node_t  *fcn;

    fcn = ngx_http_cache_purge_cache_node(cache, md5);

    return fcn == NULL
           || (!fcn->exists && fcn->count == 0 && !fcn->updating);
}


/*
 * NGINX writes the cache file, or gives up on it, before it frees the request
 * pool. The key was recorded with the headers, so that a worker that dies in
 * between leaves an entry without a file rather than a file without an entry.
 */
static void
ngx_http_cache_purge_index_settle(void *data)
{
    ngx_http_cache_purge_index_store_t  *store = data;
    ngx_http_cache_purge_index_sh_t     *sh;
    ngx_http_file_cache_t               *cache;
    ngx_flag_t                           evicted;

    cache = store->cache->file_cache;
    sh = ngx_http_cache_purge_index_lock(store->index);

    ngx_shmtx_lock(&cache->shpool->mutex);
    evicted = ngx_http_cache_purge_index_verifiable(sh, cache)
              && ngx_http_cache_purge_index_evicted(cache, store->cache->key);
    ngx_shmtx_unlock(&cache->shpool->mutex);

    if (evicted) {
        ngx_http_cache_purge_index_forget(store->index, sh, store->cache);

    } else {
        ngx_http_cache_purge_index_record(store->index, sh, store->cache,
                                          store->log);
    }

    ngx_http_cache_purge_index_unlock(store->index);
}


/*
 * NGINX finalizes the upstream right after it writes the cache file. A slow
 * client keeps the request for longer, and an index emptied since the headers
 * would lack the file until then.
 */
static void
ngx_http_cache_purge_index_finalize(ngx_http_request_t *r, ngx_int_t rc)
{
    ngx_http_cache_purge_index_store_t  *store;
    ngx_pool_cleanup_t                  *cln;

    for (cln = r->pool->cleanup; cln != NULL; cln = cln->next) {
        store = cln->data;

        if (cln->handler == ngx_http_cache_purge_index_settle
            && store->cache == r->cache)
        {
            store->finalize(r, rc);
            ngx_http_cache_purge_index_settle(store);
            return;
        }
    }
}


/* no_cache may read headers that later filters add. */
static ngx_int_t
ngx_http_cache_purge_index_header_filter(ngx_http_request_t *r)
{
    ngx_http_cache_purge_index_t        *ix;
    ngx_http_cache_purge_index_sh_t     *sh;
    ngx_http_cache_purge_index_store_t  *store;
    ngx_pool_cleanup_t                  *cln;
    ngx_int_t                            rc;

    rc = ngx_http_cache_purge_next_header_filter(r);
    if (rc == NGX_ERROR || rc > NGX_OK
        || !ngx_http_cache_purge_index_will_store(r))
    {
        return rc;
    }

    ix = ngx_http_cache_purge_index_of_cache(r->cache->file_cache);

    if (ix == NULL) {
        return rc;
    }

    cln = ngx_pool_cleanup_add(r->pool, sizeof(*store));
    if (cln == NULL) {
        return NGX_ERROR;
    }

    store = cln->data;
    store->index = ix;
    store->cache = r->cache;
    store->log = r->connection->log;
    store->finalize = r->upstream->finalize_request;
    cln->handler = ngx_http_cache_purge_index_settle;
    r->upstream->finalize_request = ngx_http_cache_purge_index_finalize;

    sh = ngx_http_cache_purge_index_lock(ix);
    ngx_http_cache_purge_index_record(ix, sh, r->cache, store->log);
    ngx_http_cache_purge_index_unlock(ix);

    return rc;
}


/* -- deletion ------------------------------------------------------------ */

#if (NGX_HAVE_OPENAT && NGX_CACHE_PURGE_HAVE_AT)

void
ngx_http_cache_purge_index_sweep_close(ngx_http_cache_purge_index_cursor_t *ic)
{
    ngx_uint_t  i;

    for (i = 0; i < 256; i++) {
        if (ic->level[i] != NGX_INVALID_FILE) {
            (void) ngx_close_file(ic->level[i]);
            ic->level[i] = NGX_INVALID_FILE;
        }
    }

    if (ic->root != NGX_INVALID_FILE) {
        (void) ngx_close_file(ic->root);
        ic->root = NGX_INVALID_FILE;
    }
}


static void
ngx_http_cache_purge_index_sweep_open(ngx_http_cache_purge_index_cursor_t *ic)
{
    ngx_uint_t  i;

    ic->root = NGX_INVALID_FILE;
    for (i = 0; i < 256; i++) {
        ic->level[i] = NGX_INVALID_FILE;
    }
}


static ngx_flag_t
ngx_http_cache_purge_index_directory(ngx_fd_t dir, u_char *name,
    ngx_err_t err)
{
    ngx_file_info_t  info;

    if (err != NGX_EISDIR && err != NGX_EPERM) {
        return 0;
    }

    return ngx_file_at_info(dir, name, &info, AT_SYMLINK_NOFOLLOW)
               != NGX_FILE_ERROR
           && ngx_is_dir(&info);
}


static ngx_int_t
ngx_http_cache_purge_index_open_failed(ngx_err_t err, ngx_flag_t reused)
{
    if (reused
        && (err == NGX_ENOENT || err == NGX_EMFILE || err == NGX_ENFILE))
    {
        return NGX_AGAIN;
    }

    if (err == NGX_ENOENT) {
        return NGX_DECLINED;
    }

    return ngx_http_cache_purge_foreign(err) ? NGX_ABORT : NGX_ERROR;
}


/*
 * NGX_DECLINED: there is no file.  NGX_ABORT: the path is not a cache file.
 * NGX_AGAIN: a held descriptor may be stale, or too many are open.
 */
static ngx_int_t
ngx_http_cache_purge_index_unlink_at(ngx_http_cache_purge_index_cursor_t *ic,
    u_char *path, size_t root, const char **failed)
{
    ngx_fd_t          dir, next;
    ngx_err_t         err;
    ngx_int_t         rc, slot;
    ngx_flag_t        reused, cached;
    u_char           *name, *end;

    reused = ic->root != NGX_INVALID_FILE;

    if (!reused) {
        path[root] = '\0';
        *failed = ngx_open_file_n;
        ic->root = ngx_open_file(path,
                                 NGX_FILE_RDONLY|NGX_FILE_NONBLOCK|O_DIRECTORY,
                                 NGX_FILE_OPEN, 0);
        path[root] = '/';

        if (ic->root == NGX_INVALID_FILE) {
            return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
        }
    }

    dir = ic->root;
    cached = 1;
    name = path + root + 1;
    end = (u_char *) ngx_strchr(name, '/');

    if (end != NULL) {
        slot = ngx_hextoi(name, end - name);

        if (ic->level[slot] == NGX_INVALID_FILE) {
            *end = '\0';
            *failed = ngx_openat_file_n;
            ic->level[slot] = ngx_openat_file(ic->root, name,
                                              NGX_FILE_RDONLY
                                              |NGX_FILE_NONBLOCK
                                              |NGX_FILE_NOFOLLOW|O_DIRECTORY,
                                              NGX_FILE_OPEN, 0);
            err = ngx_errno;
            *end = '/';

            if (ic->level[slot] == NGX_INVALID_FILE) {
                ngx_set_errno(err);
                return ngx_http_cache_purge_index_open_failed(err, reused);
            }

        } else {
            reused = 1;
        }

        dir = ic->level[slot];
        name = end + 1;

        for (end = (u_char *) ngx_strchr(name, '/');
             end != NULL;
             end = (u_char *) ngx_strchr(name, '/'))
        {
            *end = '\0';
            *failed = ngx_openat_file_n;
            next = ngx_openat_file(dir, name,
                                   NGX_FILE_RDONLY|NGX_FILE_NONBLOCK
                                   |NGX_FILE_NOFOLLOW|O_DIRECTORY,
                                   NGX_FILE_OPEN, 0);
            err = ngx_errno;
            *end = '/';

            if (!cached) {
                (void) ngx_close_file(dir);
            }

            if (next == NGX_INVALID_FILE) {
                ngx_set_errno(err);
                return ngx_http_cache_purge_index_open_failed(err, reused);
            }

            dir = next;
            cached = 0;
            name = end + 1;
        }
    }

    *failed = "unlinkat()";
    rc = NGX_OK;

    if (unlinkat(dir, (char *) name, 0) == -1) {
        err = ngx_errno;

        if (err == NGX_ENOENT) {
            rc = (cached && reused) ? NGX_AGAIN : NGX_DECLINED;

        } else {
            rc = ngx_http_cache_purge_index_directory(dir, name, err)
                 ? NGX_ABORT : NGX_ERROR;
        }

        ngx_set_errno(err);
    }

    if (!cached) {
        err = ngx_errno;
        (void) ngx_close_file(dir);
        ngx_set_errno(err);
    }

    return rc;
}


static ngx_int_t
ngx_http_cache_purge_index_unlink(ngx_http_cache_purge_index_cursor_t *ic,
    u_char *path, size_t root, const char **failed)
{
    ngx_int_t  rc;

    rc = ngx_http_cache_purge_index_unlink_at(ic, path, root, failed);
    if (rc != NGX_AGAIN) {
        return rc;
    }

    ngx_http_cache_purge_index_sweep_close(ic);
    rc = ngx_http_cache_purge_index_unlink_at(ic, path, root, failed);

    return rc == NGX_AGAIN ? NGX_DECLINED : rc;
}

#else

void
ngx_http_cache_purge_index_sweep_close(ngx_http_cache_purge_index_cursor_t *ic)
{
    (void) ic;
}


static void
ngx_http_cache_purge_index_sweep_open(ngx_http_cache_purge_index_cursor_t *ic)
{
    (void) ic;
}


static ngx_int_t
ngx_http_cache_purge_index_unlink(ngx_http_cache_purge_index_cursor_t *ic,
    u_char *path, size_t root, const char **failed)
{
    ngx_file_info_t   info;
    u_char           *end;

    (void) ic;
    *failed = ngx_link_info_n;

    for (end = (u_char *) ngx_strchr(path + root + 1, '/');
         end != NULL;
         end = (u_char *) ngx_strchr(end + 1, '/'))
    {
        *end = '\0';
        if (ngx_link_info(path, &info) == NGX_FILE_ERROR) {
            *end = '/';
            return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
        }
        *end = '/';

        if (!ngx_is_dir(&info) || !ngx_http_cache_purge_plain(&info)) {
            return NGX_ABORT;
        }
    }

    if (ngx_link_info(path, &info) == NGX_FILE_ERROR) {
        return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
    }

    if (ngx_is_dir(&info)) {
        return NGX_ABORT;
    }

    *failed = ngx_delete_file_n;

    if (ngx_delete_file(path) == NGX_FILE_ERROR) {
        return ngx_errno == NGX_ENOENT ? NGX_DECLINED : NGX_ERROR;
    }

    return NGX_OK;
}

#endif


static ngx_int_t
ngx_http_cache_purge_index_path(ngx_path_t *path, u_char *md5, u_char *buf,
    ngx_str_t *name)
{
    u_char  *p;

    name->len = path->name.len + 1 + path->len + 2 * NGX_HTTP_CACHE_KEY_LEN;
    if (name->len >= NGX_MAX_PATH) {
        return NGX_ERROR;
    }

    p = ngx_cpymem(buf, path->name.data, path->name.len) + 1 + path->len;
    p = ngx_hex_dump(p, md5, NGX_HTTP_CACHE_KEY_LEN);
    *p = '\0';
    ngx_create_hashed_filename(path, buf, name->len);
    name->data = buf;

    return NGX_OK;
}


static ngx_flag_t
ngx_http_cache_purge_index_gone(ngx_http_file_cache_t *cache, u_char *md5)
{
    ngx_file_info_t  info;
    ngx_str_t        path;
    u_char           buf[NGX_MAX_PATH];

    return ngx_http_cache_purge_index_path(cache->path, md5, buf, &path)
               == NGX_OK
           && ngx_link_info(path.data, &info) == NGX_FILE_ERROR
           && ngx_errno == NGX_ENOENT;
}


/* A build may not have reached the file yet, so the entry is recorded too. */
ngx_http_cache_purge_index_t *
ngx_http_cache_purge_index_take(ngx_http_file_cache_t *cache, u_char *key,
    size_t len, u_char *md5)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;
    ngx_http_cache_purge_index_t       *ix;
    ngx_flag_t                          truncated;

    ix = ngx_http_cache_purge_index_of_cache(cache);
    if (ix == NULL) {
        return NULL;
    }

    truncated = len > NGX_CACHE_PURGE_INDEX_KEY_MAX;
    len = ngx_min(len, NGX_CACHE_PURGE_INDEX_KEY_MAX);
    sh = ngx_http_cache_purge_index_lock(ix);

    if (ngx_http_cache_purge_index_records(sh)) {
        n = ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, md5,
                                           ngx_cycle->log);
        if (n != NULL) {
            (void) ngx_http_cache_purge_index_own(sh, n);
        }
    }

    return ix;
}


void
ngx_http_cache_purge_index_taken(ngx_http_cache_purge_index_t *ix)
{
    if (ix != NULL) {
        ngx_http_cache_purge_index_unlock(ix);
    }
}


ngx_flag_t
ngx_http_cache_purge_index_take_left(ngx_http_file_cache_t *cache, u_char *key,
    size_t len, u_char *md5)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;
    ngx_http_cache_purge_index_t       *ix;
    ngx_flag_t                          left;
    off_t                               size;

    ix = ngx_http_cache_purge_index_of_cache(cache);
    if (ix == NULL) {
        return 0;
    }

    left = 0;
    sh = ngx_http_cache_purge_index_lock(ix);

    n = ngx_http_cache_purge_index_find(sh, key,
                                        ngx_min(len,
                                                NGX_CACHE_PURGE_INDEX_KEY_MAX),
                                        md5);
    if (n != NULL && n->owner != 0) {
        (void) ngx_http_cache_purge_index_own(sh, n);
        left = ngx_http_cache_purge_invalidate_node(cache, md5, &size)
               == NGX_OK;
    }

    ngx_http_cache_purge_index_unlock(ix);

    return left;
}


static ngx_flag_t
ngx_http_cache_purge_index_selected(ngx_http_cache_purge_index_cursor_t *ic,
    ngx_http_cache_purge_walk_ctx_t *ctx,
    ngx_http_cache_purge_index_entry_t *e, ngx_str_t *path)
{
    ngx_str_t  key;
    ssize_t    n;

    switch (ic->mode) {

    case NGX_CACHE_PURGE_INDEX_EXACT:
        return !e->truncated
               && ngx_memcmp(e->key, ic->selector.data, e->len) == 0;

    case NGX_CACHE_PURGE_INDEX_NAMESPACE:
        key.data = e->key;
        key.len = e->len;

        if (e->truncated) {
            n = ngx_http_cache_purge_read_key(ctx, path,
                                              NGX_CACHE_PURGE_ENTRY_KEY_MAX + 1);
            if (n < 0) {
                if (n == NGX_ERROR) {
                    ctx->scan_errors++;
                }
                return 0;
            }

            key.data = ctx->key_buffer;
            key.len = ctx->entry_key_len;
        }

        return ngx_http_cache_purge_generation_stale(ctx->namespace, &key)
               == NGX_OK;

    default:
        return 1;
    }
}


static void
ngx_http_cache_purge_index_delete(ngx_http_cache_purge_index_cursor_t *ic,
    ngx_http_cache_purge_walk_ctx_t *ctx, ngx_http_cache_purge_index_hit_t *hit)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;
    ngx_http_file_cache_t              *cache;
    ngx_str_t                           path;
    ngx_int_t                           rc;
    off_t                               size;
    const char                         *failed;
    u_char                              buf[NGX_MAX_PATH];

    cache = ic->ix->cache;
    hit->drop = 0;
    hit->owner = 0;

    if (ngx_http_cache_purge_index_path(cache->path, hit->entry.md5, buf, &path)
        != NGX_OK)
    {
        ctx->scan_errors++;
        return;
    }

    if (ngx_http_cache_purge_is_protected_path(ctx, &path)
        || !ngx_http_cache_purge_index_selected(ic, ctx, &hit->entry, &path))
    {
        return;
    }

    sh = ngx_http_cache_purge_index_lock(ic->ix);

    n = ngx_http_cache_purge_index_find(sh, hit->entry.key, hit->entry.len,
                                        hit->entry.md5);
    if (n != NULL) {
        hit->owner = ngx_http_cache_purge_index_own(sh, n);
        rc = ngx_http_cache_purge_invalidate_node(cache, hit->entry.md5, &size);

    } else {
        /*
         * The file of a dropped entry is gone. An emptied index tells
         * nothing, and the file is deleted as a walk would.
         */
        rc = sh->generation != ic->generation ? NGX_OK : NGX_DECLINED;
        size = 0;
    }

    ngx_http_cache_purge_index_unlock(ic->ix);

    if (rc != NGX_OK) {
        return;
    }

    rc = ngx_http_cache_purge_index_unlink(ic, path.data,
                                           cache->path->name.len, &failed);

    if (rc == NGX_ERROR) {
        ngx_log_error(NGX_LOG_CRIT, ctx->log, ngx_errno,
                      "ngx_cache_purge: %s \"%V\" failed", failed, &path);
        if (ctx->delete_errors != (ngx_uint_t) -1) {
            ctx->delete_errors++;
        }
    }

    if (rc == NGX_ERROR || rc == NGX_ABORT) {
        return;
    }

    hit->drop = 1;

    if (rc != NGX_OK) {
        return;
    }

    if (ctx->files_deleted != (ngx_uint_t) -1) {
        ctx->files_deleted++;
    }

    if (size > 0) {
        ctx->bytes_deleted += ngx_min((uint64_t) size,
                                      (uint64_t) -1 - ctx->bytes_deleted);
    }
}


/*
 * During a binary upgrade both masters store files in the cache, and neither
 * index records those of the other one.
 */
static ngx_flag_t
ngx_http_cache_purge_index_upgrading(void)
{
    static ngx_flag_t  logged;
    ngx_int_t          rc;

    rc = ngx_http_cache_purge_upgrading((ngx_cycle_t *) ngx_cycle);

    if (rc == NGX_ERROR && !logged) {
        logged = 1;
        ngx_log_error(NGX_LOG_ERR, ngx_cycle->log, ngx_errno,
                      "ngx_cache_purge: cannot read the \".oldbin\" pid file "
                      "to detect a binary upgrade; purges walk the cache "
                      "directory");
    }

    return rc != NGX_DECLINED;
}


/* -- sweeps -------------------------------------------------------------- */

void
ngx_http_cache_purge_index_sweep_begin(ngx_http_cache_purge_cursor_t *cursor)
{
    ngx_http_cache_purge_index_cursor_t  *ic;
    ngx_http_cache_purge_walk_ctx_t      *ctx;
    ngx_http_cache_purge_index_sh_t      *sh;
    ngx_http_cache_purge_index_t         *ix;

    ic = &cursor->index;
    ctx = cursor->ctx;
    ic->ix = NULL;

    if (ctx->visit != NULL) {
        return;
    }

    ix = ngx_http_cache_purge_index_of_root(
             ngx_http_cycle_get_module_main_conf(ngx_cycle,
                                                 ngx_http_cache_purge_module),
             &ctx->cache_root);
    if (ix == NULL || ngx_http_cache_purge_index_upgrading()) {
        return;
    }

    sh = ngx_http_cache_purge_index_lock(ix);
    if (sh->state == NGX_CACHE_PURGE_INDEX_READY) {
        ic->ix = ix;
        ic->generation = sh->generation;
    }
    ngx_http_cache_purge_index_unlock(ix);

    ic->selector.data = ctx->key_partial;
    ic->selector.len = ctx->key_len;
    ic->positioned = 0;
    ngx_http_cache_purge_index_sweep_open(ic);

    if (ctx->namespace != NULL) {
        ic->mode = NGX_CACHE_PURGE_INDEX_NAMESPACE;
        ic->selector = ctx->namespace->prefix;

    } else if (ctx->cache != NULL) {
        ic->mode = NGX_CACHE_PURGE_INDEX_EXACT;

    } else {
        ic->mode = ctx->key_len == 0 ? NGX_CACHE_PURGE_INDEX_ALL
                                     : NGX_CACHE_PURGE_INDEX_PREFIX;
    }
}


static ngx_flag_t
ngx_http_cache_purge_index_in_range(ngx_http_cache_purge_index_cursor_t *ic,
    ngx_http_cache_purge_index_node_t *n)
{
    if (ic->mode == NGX_CACHE_PURGE_INDEX_ALL) {
        return 1;
    }

    if (ic->mode == NGX_CACHE_PURGE_INDEX_EXACT) {
        return n->len == ic->selector.len
               && ngx_strncasecmp(n->key, ic->selector.data, n->len) == 0;
    }

    return n->len >= ic->selector.len
           && ngx_strncasecmp(n->key, ic->selector.data, ic->selector.len)
              == 0;
}


static ngx_int_t
ngx_http_cache_purge_index_collect(ngx_http_cache_purge_index_cursor_t *ic,
    ngx_http_cache_purge_index_hit_t *hits, ngx_uint_t max, ngx_uint_t *count)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;
    u_char                              zero[NGX_HTTP_CACHE_KEY_LEN];

    *count = 0;
    sh = ngx_http_cache_purge_index_lock(ic->ix);

    if (sh->state != NGX_CACHE_PURGE_INDEX_READY
        || sh->generation != ic->generation)
    {
        ngx_http_cache_purge_index_unlock(ic->ix);
        return NGX_DECLINED;
    }

    if (ic->positioned) {
        n = ngx_http_cache_purge_index_bound(sh, ic->last.key, ic->last.len,
                                             ic->last.md5, 1);

    } else if (ic->mode == NGX_CACHE_PURGE_INDEX_ALL) {
        n = ngx_http_cache_purge_index_first(sh);

    } else {
        ngx_memzero(zero, sizeof(zero));
        n = ngx_http_cache_purge_index_bound(sh, ic->selector.data,
                                             ic->selector.len, zero, 0);
    }

    while (n != NULL) {
        if (!ngx_http_cache_purge_index_in_range(ic, n)) {
            n = NULL;
            break;
        }

        if (*count == max) {
            break;
        }

        ngx_http_cache_purge_index_entry(&hits[(*count)++].entry, n);

        n = ngx_http_cache_purge_index_next(sh, n);
    }

    ngx_http_cache_purge_index_unlock(ic->ix);

    if (*count != 0) {
        ic->positioned = 1;
        ic->last = hits[*count - 1].entry;
    }

    return n == NULL ? NGX_OK : NGX_AGAIN;
}


static ngx_uint_t
ngx_http_cache_purge_index_drop(ngx_http_cache_purge_index_t *ix,
    ngx_uint_t generation, ngx_http_cache_purge_index_hit_t *hits,
    ngx_uint_t count)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n;
    ngx_http_file_cache_t              *cache;
    ngx_uint_t                          i, dropped;

    cache = ix->cache;
    dropped = 0;
    sh = ngx_http_cache_purge_index_lock(ix);

    if (sh->generation != generation) {
        ngx_http_cache_purge_index_unlock(ix);
        return 0;
    }

    ngx_shmtx_lock(&cache->shpool->mutex);

    for (i = 0; i < count; i++) {
        if (!hits[i].drop
            || !ngx_http_cache_purge_index_evicted(cache, hits[i].entry.md5))
        {
            continue;
        }

        n = ngx_http_cache_purge_index_find(sh, hits[i].entry.key,
                                            hits[i].entry.len,
                                            hits[i].entry.md5);
        if (n != NULL && n->owner == hits[i].owner) {
            ngx_http_cache_purge_index_remove(ix, sh, n);
            dropped++;
        }
    }

    ngx_shmtx_unlock(&cache->shpool->mutex);
    ngx_http_cache_purge_index_unlock(ix);

    return dropped;
}


ngx_int_t
ngx_http_cache_purge_index_step(ngx_http_cache_purge_cursor_t *cursor,
    ngx_uint_t limit)
{
    ngx_http_cache_purge_index_cursor_t  *ic;
    ngx_http_cache_purge_index_hit_t      hits[NGX_CACHE_PURGE_INDEX_BATCH];
    ngx_http_cache_purge_walk_ctx_t      *ctx;
    ngx_uint_t                            i, count, done;
    ngx_msec_t                            start;
    ngx_int_t                             rc;

    ic = &cursor->index;
    ctx = cursor->ctx;
    start = ngx_current_msec;
    done = 0;

    for ( ;; ) {
        if (limit && done != 0) {
            ngx_time_update();
            if (done >= limit
                || (ngx_msec_int_t) (ngx_current_msec - start)
                   >= NGX_CACHE_PURGE_WALK_MSEC)
            {
                return NGX_AGAIN;
            }
        }

        rc = ngx_http_cache_purge_index_collect(ic, hits,
                 limit ? ngx_min(limit, NGX_CACHE_PURGE_INDEX_BATCH)
                       : NGX_CACHE_PURGE_INDEX_BATCH,
                 &count);

        if (rc == NGX_DECLINED) {
            ngx_http_cache_purge_index_sweep_close(ic);
            ic->ix = NULL;
            cursor->started = 0;
            return ngx_http_cache_purge_walk_step(cursor, limit);
        }

        for (i = 0; i < count; i++) {
            ngx_http_cache_purge_index_delete(ic, ctx, &hits[i]);
        }

        (void) ngx_http_cache_purge_index_drop(ic->ix, ic->generation, hits,
                                               count);
        done += count + 1;

        if (rc == NGX_OK) {
            ngx_http_cache_purge_index_sweep_close(ic);
            return (ctx->scan_errors || ctx->delete_errors) ? NGX_ERROR
                                                            : NGX_OK;
        }
    }
}


/* -- building ------------------------------------------------------------ */

static ngx_int_t
ngx_http_cache_purge_index_build_visit(void *data, ngx_str_t *path)
{
    ngx_http_cache_purge_walk_ctx_t  *ctx = data;
    ssize_t                           n;
    size_t                            len;
    u_char                            md5[NGX_HTTP_CACHE_KEY_LEN];

    if (ngx_http_cache_purge_is_protected_path(ctx, path)
        || !ngx_http_cache_purge_is_cache_file(path)
        || !ngx_http_cache_purge_is_hashed_path(ctx->index->cache->path, path)
        || ngx_http_cache_purge_md5_decode(path, md5) != NGX_OK)
    {
        return NGX_OK;
    }

    n = ngx_http_cache_purge_read_key(ctx, path,
                                      NGX_CACHE_PURGE_ENTRY_KEY_MAX + 1);
    if (n < 0) {
        if (n == NGX_ERROR) {
            ctx->scan_errors++;
        }
        return NGX_OK;
    }

    len = ngx_min(ctx->entry_key_len, NGX_CACHE_PURGE_INDEX_KEY_MAX);

    return ngx_http_cache_purge_index_insert(ctx->index, ctx->key_buffer, len,
                                             len != ctx->entry_key_len, md5,
                                             ctx->index_generation, ctx->log);
}


/*
 * Processes older than the zone store files without recording them. A PID
 * reused before a check keeps the build waiting until that process exits.
 */
static ngx_uint_t
ngx_http_cache_purge_index_writers_running(ngx_http_cache_purge_index_sh_t *sh)
{
    ngx_uint_t  i, n;

    if (sh->nwriters == 0) {
        return 0;
    }

    if (sh->writers_checked == ngx_time()) {
        return 1;
    }

    sh->writers_checked = ngx_time();

    for (i = 0, n = 0; i < sh->nwriters; i++) {
        if (ngx_http_cache_purge_process_alive(sh->writers[i])) {
            sh->writers[n++] = sh->writers[i];
        }
    }

    sh->nwriters = n;

    return n != 0;
}


static ngx_uint_t
ngx_http_cache_purge_index_buildable(ngx_http_cache_purge_index_sh_t *sh,
    ngx_http_cache_purge_protection_t *protection)
{
    return !sh->replaced
           && sh->protection == protection
           && (sh->state == NGX_CACHE_PURGE_INDEX_EMPTY
               || sh->state == NGX_CACHE_PURGE_INDEX_BUILDING)
           && !ngx_http_cache_purge_index_writers_running(sh);
}


ngx_int_t
ngx_http_cache_purge_index_build_begin(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_http_cache_purge_walk_ctx_t *ctx)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t     *ix;
    ngx_int_t                         rc;

    ix = ngx_http_cache_purge_index_of_root(cmcf, &ctx->cache_root);
    if (ix == NULL) {
        return NGX_DECLINED;
    }

    rc = NGX_DECLINED;
    sh = ngx_http_cache_purge_index_lock(ix);

    if (ngx_http_cache_purge_index_buildable(sh, cmcf->protection)) {
        sh->state = NGX_CACHE_PURGE_INDEX_BUILDING;
        ctx->protection = cmcf->protection;
        ctx->index = ix;
        ctx->index_generation = sh->generation;
        ctx->visit = ngx_http_cache_purge_index_build_visit;
        rc = NGX_OK;
    }

    ngx_http_cache_purge_index_unlock(ix);

    return rc;
}


void
ngx_http_cache_purge_index_build_end(ngx_http_cache_purge_walk_ctx_t *ctx,
    ngx_flag_t complete)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t     *ix;

    ix = ctx->index;
    if (ix == NULL) {
        return;
    }

    sh = ngx_http_cache_purge_index_lock(ix);

    if (sh->state == NGX_CACHE_PURGE_INDEX_BUILDING
        && sh->generation == ctx->index_generation)
    {
        if (complete) {
            sh->state = NGX_CACHE_PURGE_INDEX_READY;
            sh->builds++;
            ngx_log_error(NGX_LOG_NOTICE, ctx->log, 0,
                          "ngx_cache_purge: key index of cache \"%V\" "
                          "built with %ui entries",
                          &ix->cache->shm_zone->shm.name, sh->entries);

        } else if (ngx_http_cache_purge_index_fail(ix, sh)) {
            ngx_log_error(NGX_LOG_CRIT, ctx->log, 0,
                          "ngx_cache_purge: key index of cache \"%V\" is "
                          "not built, %ui files or directories could not be "
                          "read; wildcard purges walk the cache directory "
                          "until it is rebuilt in %T s",
                          &ix->cache->shm_zone->shm.name, ctx->scan_errors,
                          ix->reconcile);
        }
    }

    ngx_http_cache_purge_index_unlock(ix);
}


/*
 * A purge clears the node before it deletes the file, and may be killed or
 * fail in between. Only the disk tells whether such a file is gone.
 */
static void
ngx_http_cache_purge_index_reconcile(ngx_http_cache_purge_index_t *ix,
    ngx_log_t *log)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n, *next;
    ngx_http_cache_purge_index_hit_t    hits[NGX_CACHE_PURGE_INDEX_BATCH];
    ngx_http_file_cache_t              *cache;
    ngx_uint_t                          i, count, scanned, dropped, generation;
    ngx_flag_t                          finished;
    time_t                              now;

    cache = ix->cache;
    now = ngx_time();
    sh = ngx_http_cache_purge_index_lock(ix);

    if (!ngx_http_cache_purge_index_verifiable(sh, cache)) {
        ngx_http_cache_purge_index_unlock(ix);
        return;
    }

    if (sh->reconciling) {
        n = ngx_http_cache_purge_index_bound(sh, sh->reconciled.key,
                                             sh->reconciled.len,
                                             sh->reconciled.md5, 1);

    } else if (now >= sh->reconcile_at) {
        sh->reconciling = 1;
        sh->pass_dropped = 0;
        n = ngx_http_cache_purge_index_first(sh);

    } else {
        ngx_http_cache_purge_index_unlock(ix);
        return;
    }

    ngx_shmtx_lock(&cache->shpool->mutex);

    count = 0;

    for (scanned = 0;
         n != NULL && scanned < NGX_CACHE_PURGE_INDEX_SCAN
         && count < NGX_CACHE_PURGE_INDEX_BATCH;
         scanned++)
    {
        next = ngx_http_cache_purge_index_next(sh, n);
        ngx_http_cache_purge_index_entry(&sh->reconciled, n);

        if (ngx_http_cache_purge_index_evicted(cache, n->md5)) {
            if (n->owner) {
                hits[count].owner = n->owner;
                hits[count++].entry = sh->reconciled;

            } else {
                ngx_http_cache_purge_index_remove(ix, sh, n);
                sh->dropped++;
                sh->pass_dropped++;
            }

        } else if (n->owner
                   && ngx_http_cache_purge_index_accounted(cache, n->md5))
        {
            n->owner = 0;
        }

        n = next;
    }

    ngx_shmtx_unlock(&cache->shpool->mutex);

    finished = (n == NULL);
    if (finished) {
        sh->reconciling = 0;
        sh->reconcile_at = now + ix->reconcile;
    }

    dropped = sh->pass_dropped;
    generation = sh->generation;
    ngx_http_cache_purge_index_unlock(ix);

    if (count != 0) {
        for (i = 0; i < count; i++) {
            hits[i].drop = ngx_http_cache_purge_index_gone(cache,
                                                           hits[i].entry.md5);
        }

        dropped = ngx_http_cache_purge_index_drop(ix, generation, hits, count);

        sh = ngx_http_cache_purge_index_lock(ix);
        sh->dropped += dropped;
        sh->pass_dropped += dropped;
        dropped = sh->pass_dropped;
        ngx_http_cache_purge_index_unlock(ix);
    }

    if (finished && dropped != 0) {
        ngx_log_error(NGX_LOG_NOTICE, log, 0,
                      "ngx_cache_purge: key index of cache \"%V\" dropped "
                      "%ui entries of evicted files",
                      &cache->shm_zone->shm.name, dropped);
    }
}


static void
ngx_http_cache_purge_index_discard(ngx_http_cache_purge_index_sh_t *sh)
{
    sh->state = NGX_CACHE_PURGE_INDEX_RESETTING;
    sh->generation++;
    sh->resets++;
    sh->reconciling = 0;
}


static void
ngx_http_cache_purge_index_reset(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh)
{
    ngx_http_cache_purge_index_node_t  *n;
    ngx_uint_t                          i;

    if (sh->state == NGX_CACHE_PURGE_INDEX_FAILED
        && ngx_time() >= sh->retry_at)
    {
        ngx_http_cache_purge_index_discard(sh);
    }

    if (sh->state != NGX_CACHE_PURGE_INDEX_RESETTING) {
        return;
    }

    for (i = 0; i < NGX_CACHE_PURGE_INDEX_RESET; i++) {
        n = ngx_http_cache_purge_index_first(sh);
        if (n == NULL) {
            sh->state = NGX_CACHE_PURGE_INDEX_EMPTY;
            return;
        }

        ngx_http_cache_purge_index_remove(ix, sh, n);
    }
}


ngx_flag_t
ngx_http_cache_purge_index_check_upgrade(
    ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t    **ix;
    ngx_uint_t                        i;

    if (cmcf->indexes.nelts == 0 || !ngx_http_cache_purge_index_upgrading()) {
        return 0;
    }

    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        sh = ngx_http_cache_purge_index_lock(ix[i]);

        if (sh->state == NGX_CACHE_PURGE_INDEX_READY
            || sh->state == NGX_CACHE_PURGE_INDEX_BUILDING)
        {
            ngx_http_cache_purge_index_discard(sh);
            ngx_log_error(NGX_LOG_NOTICE, ngx_cycle->log, 0,
                          "ngx_cache_purge: key index of cache \"%V\" is "
                          "emptied and built again after the binary upgrade",
                          &ix[i]->cache->shm_zone->shm.name);
        }

        ngx_http_cache_purge_index_unlock(ix[i]);
    }

    return 1;
}


void
ngx_http_cache_purge_index_tick(ngx_http_cache_purge_main_conf_t *cmcf)
{
    static ngx_flag_t                 upgrading;
    static time_t                     checked;
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t    **ix;
    ngx_uint_t                        i, buildable;

    if (checked != ngx_time()) {
        checked = ngx_time();
        upgrading = ngx_http_cache_purge_index_check_upgrade(cmcf);
    }

    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        sh = ngx_http_cache_purge_index_lock(ix[i]);
        ngx_http_cache_purge_index_reset(ix[i], sh);
        buildable = !upgrading
                    && ngx_http_cache_purge_index_buildable(sh,
                                                            cmcf->protection);
        ngx_http_cache_purge_index_unlock(ix[i]);

        ngx_http_cache_purge_index_reconcile(ix[i], ngx_cycle->log);

        if (buildable) {
            (void) ngx_http_cache_purge_queue_build(cmcf,
                                                    &ix[i]->cache->path->name,
                                                    &cmcf->index_pool);
        }
    }
}


static ngx_uint_t
ngx_http_cache_purge_index_free_pages(ngx_slab_pool_t *shpool)
{
#if (nginx_version >= 1011007)
    return shpool->pfree;
#else
    ngx_slab_page_t  *page;
    ngx_uint_t        pages;

    pages = 0;

    for (page = shpool->free.next; page != &shpool->free; page = page->next) {
        pages += page->slab;
    }

    return pages;
#endif
}


ngx_int_t
ngx_http_cache_purge_index_view(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_str_t *root, ngx_http_cache_purge_index_view_t *view)
{
    static ngx_str_t  states[] = {
        ngx_string("empty"),
        ngx_string("building"),
        ngx_string("ready"),
        ngx_string("failed"),
        ngx_string("resetting")
    };

    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t     *ix;
    ngx_slab_pool_t                  *shpool;

    ix = ngx_http_cache_purge_index_of_root(cmcf, root);
    if (ix == NULL) {
        return NGX_DECLINED;
    }

    shpool = ngx_http_cache_purge_index_pool(ix);
    sh = ngx_http_cache_purge_index_lock(ix);

    view->state = states[sh->state];
    view->entries = sh->entries;
    view->generation = sh->generation;
    view->builds = sh->builds;
    view->resets = sh->resets;
    view->dropped = sh->dropped;
    view->size = ix->zone->shm.size;
    view->free = ngx_http_cache_purge_index_free_pages(shpool)
                 << ngx_pagesize_shift;

    ngx_http_cache_purge_index_unlock(ix);

    return NGX_OK;
}


/* -- configuration ------------------------------------------------------- */

static ngx_http_cache_purge_index_share_t *
ngx_http_cache_purge_index_share(ngx_array_t *shares, ngx_str_t *zone)
{
    ngx_http_cache_purge_index_share_t  *share;
    ngx_uint_t                           i;

    share = shares->elts;

    for (i = 0; i < shares->nelts; i++) {
        if (share[i].zone.len == zone->len
            && ngx_strncmp(share[i].zone.data, zone->data, zone->len) == 0)
        {
            return &share[i];
        }
    }

    return NULL;
}


char *
ngx_http_cache_purge_index_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_cache_purge_main_conf_t    *cmcf = conf;
    ngx_http_cache_purge_index_share_t  *share;
    ngx_str_t                           *value, zone, size;
    ngx_uint_t                           i;
    size_t                               rest;
    ssize_t                              n;
    u_char                              *eq;

    if (cmcf->index_size != NGX_CONF_UNSET_SIZE) {
        return "is duplicate";
    }

    value = cf->args->elts;
    cmcf->index_size = ngx_parse_size(&value[1]);
    if (cmcf->index_size == (size_t) NGX_ERROR || cmcf->index_size == 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" has an invalid size "
                           "\"%V\"", &cmd->name, &value[1]);
        return NGX_CONF_ERROR;
    }

    if (ngx_array_init(&cmcf->index_shares, cf->pool, cf->args->nelts,
                       sizeof(ngx_http_cache_purge_index_share_t)) != NGX_OK)
    {
        return NGX_CONF_ERROR;
    }

    rest = cmcf->index_size;

    for (i = 2; i < cf->args->nelts; i++) {
        eq = ngx_strlchr(value[i].data, value[i].data + value[i].len, '=');
        n = NGX_ERROR;

        if (eq != NULL && eq != value[i].data) {
            zone.data = value[i].data;
            zone.len = eq - value[i].data;
            size.data = eq + 1;
            size.len = value[i].data + value[i].len - size.data;
            n = ngx_parse_size(&size);
        }

        if (n == NGX_ERROR) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: invalid \"%V\" parameter "
                               "\"%V\", expected <zone>=<size>",
                               &cmd->name, &value[i]);
            return NGX_CONF_ERROR;
        }

        if (ngx_http_cache_purge_index_share(&cmcf->index_shares, &zone)
            != NULL)
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: duplicate \"%V\" "
                               "parameter \"%V\"", &cmd->name, &value[i]);
            return NGX_CONF_ERROR;
        }

        if ((size_t) n > rest) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: \"%V\" share exceeds the "
                               "total for \"%V\"", &cmd->name, &zone);
            return NGX_CONF_ERROR;
        }

        rest -= n;

        share = ngx_array_push(&cmcf->index_shares);
        if (share == NULL) {
            return NGX_CONF_ERROR;
        }

        share->zone = zone;
        share->size = n;
        share->found = 0;
    }

    return NGX_CONF_OK;
}


/* Runs in the master before it starts the new workers. */
static void
ngx_http_cache_purge_index_writers(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh)
{
    ngx_pid_t  pid;
    ngx_int_t  i;

    sh->nwriters = 0;

    pid = ngx_http_cache_purge_upgrade_master();
    if (pid != 0) {
        sh->writers[sh->nwriters++] = pid;
    }

    for (i = 0; i < ngx_last_process; i++) {
        pid = ngx_http_cache_purge_process_pid(&ngx_processes[i]);
        if (pid != 0) {
            sh->writers[sh->nwriters++] = pid;
        }
    }

    if (sh->nwriters == 0) {
        return;
    }

    ngx_log_error(NGX_LOG_NOTICE, ix->zone->shm.log, 0,
                  "ngx_cache_purge: key index of cache \"%V\" is built "
                  "once the %ui processes started before it have exited",
                  &ix->cache->shm_zone->shm.name, sh->nwriters);
}


static ngx_int_t
ngx_http_cache_purge_index_init_zone(ngx_shm_zone_t *zone, void *data)
{
    ngx_http_cache_purge_index_t     *old = data;
    ngx_http_cache_purge_index_t     *ix = zone->data;
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_slab_pool_t                  *shpool;

    if (old != NULL) {
        return NGX_OK;
    }

    shpool = ngx_http_cache_purge_index_pool(ix);

    if (!zone->shm.exists) {
        sh = ngx_slab_calloc(shpool, sizeof(ngx_http_cache_purge_index_sh_t));
        if (sh == NULL) {
            return NGX_ERROR;
        }

        ngx_rbtree_init(&sh->rbtree, &sh->sentinel,
                        ngx_http_cache_purge_index_insert_value);
        shpool->log_nomem = 0;
        shpool->data = sh;

    } else if (ngx_process == NGX_PROCESS_WORKER) {
        return NGX_OK;
    }

    /*
     * On Windows a master reopens a named mapping that processes of an older
     * configuration still hold. It lacks what processes without the index
     * stored and keeps entries of files removed meanwhile, so it is bound,
     * and thereby built, again.
     */
    sh = ngx_http_cache_purge_index_lock(ix);
    sh->metadata = NULL;
    ngx_http_cache_purge_index_unlock(ix);

    return NGX_OK;
}


/*
 * The new workers do not record their files in an index that they do not
 * use, so the remaining old workers must not rely on it.
 */
static void
ngx_http_cache_purge_index_retire(ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_main_conf_t  *old;
    ngx_http_cache_purge_index_sh_t   *sh;
    ngx_http_cache_purge_index_t     **ix, **next;
    ngx_uint_t                         i, j;

    if (ngx_is_init_cycle(ngx_cycle)) {
        return;
    }

#if (nginx_version >= 1009011)
    /* A module that this reload loads has no configuration in the old cycle. */
    for (i = 0; ngx_cycle->modules[i] != &ngx_http_cache_purge_module; i++) {
        if (ngx_cycle->modules[i] == NULL) {
            return;
        }
    }
#endif

    old = ngx_http_cycle_get_module_main_conf(ngx_cycle,
                                              ngx_http_cache_purge_module);
    if (old == NULL) {
        return;
    }

    ix = old->indexes.elts;
    next = cmcf->indexes.elts;

    for (i = 0; i < old->indexes.nelts; i++) {
        for (j = 0; j < cmcf->indexes.nelts; j++) {
            if (next[j]->zone->shm.addr == ix[i]->zone->shm.addr) {
                break;
            }
        }

        if (j < cmcf->indexes.nelts) {
            continue;
        }

        sh = ngx_http_cache_purge_index_lock(ix[i]);
        sh->replaced = 1;
        ngx_http_cache_purge_index_discard(sh);
        ngx_http_cache_purge_index_unlock(ix[i]);
    }
}


/*
 * The queue zone keeps its size across reloads and stores each distinct set
 * of protected paths once, so the pointer names the set. An index built with
 * another set lacks the files it excluded. A resized keys_zone gets new cache
 * metadata, and processes that use the old one take files stored through the
 * new one for evicted. Either way the index is built again once those
 * processes have exited.
 */
void
ngx_http_cache_purge_index_bind(ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t    **ix;
    ngx_uint_t                        i;

    if (ngx_process == NGX_PROCESS_WORKER) {
        return;
    }

    ngx_http_cache_purge_index_retire(cmcf);

    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        sh = ngx_http_cache_purge_index_lock(ix[i]);

        if (sh->protection != cmcf->protection
            || sh->metadata != ix[i]->cache->sh)
        {
            if (sh->state != NGX_CACHE_PURGE_INDEX_EMPTY) {
                ngx_http_cache_purge_index_discard(sh);
            }

            ngx_http_cache_purge_index_writers(ix[i], sh);
        }

        sh->replaced = 0;
        sh->protection = cmcf->protection;
        sh->metadata = ix[i]->cache->sh;
        ngx_http_cache_purge_index_unlock(ix[i]);
    }
}


static ngx_http_file_cache_t *
ngx_http_cache_purge_index_cache(ngx_path_t *path)
{
    return (path->manager != NULL && path->loader != NULL) ? path->data
                                                            : NULL;
}


ngx_int_t
ngx_http_cache_purge_index_init(ngx_conf_t *cf,
    ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_loc_conf_t     *cplcf;
    ngx_http_cache_purge_index_share_t  *share;
    ngx_http_cache_purge_index_t       **slot, *ix;
    ngx_http_file_cache_t               *cache;
    ngx_path_t                         **paths;
    ngx_uint_t                           i, j;
    ngx_str_t                            name;
    size_t                               size, rest, weight, minimum;

    if (cmcf->index_size == NGX_CONF_UNSET_SIZE) {
        return NGX_OK;
    }

    paths = cf->cycle->paths.elts;
    rest = cmcf->index_size;
    weight = 0;

    for (j = 0; j < cf->cycle->paths.nelts; j++) {
        cache = ngx_http_cache_purge_index_cache(paths[j]);
        if (cache == NULL) {
            continue;
        }

        share = ngx_http_cache_purge_index_share(&cmcf->index_shares,
                                                 &cache->shm_zone->shm.name);
        if (share != NULL) {
            share->found = 1;
            rest -= share->size;

        } else {
            weight += cache->shm_zone->shm.size / ngx_pagesize;
        }
    }

    share = cmcf->index_shares.elts;
    for (i = 0; i < cmcf->index_shares.nelts; i++) {
        if (!share[i].found) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: \"cache_purge_index\" names "
                               "no cache zone \"%V\"", &share[i].zone);
            return NGX_ERROR;
        }
    }

    minimum = NGX_CACHE_PURGE_SHM_MIN_PAGES * ngx_pagesize;

    for (j = 0; j < cf->cycle->paths.nelts; j++) {
        cache = ngx_http_cache_purge_index_cache(paths[j]);
        if (cache == NULL) {
            continue;
        }

        share = ngx_http_cache_purge_index_share(&cmcf->index_shares,
                                                 &cache->shm_zone->shm.name);
        size = share != NULL ? share->size
               : (size_t) ((uint64_t) (rest / ngx_pagesize)
                           * (cache->shm_zone->shm.size / ngx_pagesize)
                           / weight) * ngx_pagesize;

        if (size < minimum) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: \"cache_purge_index\" "
                               "gives cache zone \"%V\" %uz bytes, "
                               "less than the minimum of %uz",
                               &cache->shm_zone->shm.name, size, minimum);
            return NGX_ERROR;
        }

        name.len = sizeof("cache_purge_index:") - 1
                   + cache->shm_zone->shm.name.len + 1 + cache->path->name.len
                   + 4 * (NGX_INT_T_LEN + 1);
        name.data = ngx_pnalloc(cf->pool, name.len);
        if (name.data == NULL) {
            return NGX_ERROR;
        }
        name.len = ngx_sprintf(name.data,
                               "cache_purge_index:%V:%V:%uz:%uz:%uz:%uz",
                               &cache->shm_zone->shm.name, &cache->path->name,
                               cache->path->level[0], cache->path->level[1],
                               cache->path->level[2], size)
                   - name.data;

        ix = ngx_pcalloc(cf->pool, sizeof(ngx_http_cache_purge_index_t));
        slot = ngx_array_push(&cmcf->indexes);
        if (ix == NULL || slot == NULL) {
            return NGX_ERROR;
        }

        ix->cache = cache;
        ix->reconcile = cmcf->index_reconcile;
        ix->zone = ngx_shared_memory_add(cf, &name, size,
                                         &ngx_http_cache_purge_module);
        if (ix->zone == NULL) {
            return NGX_ERROR;
        }
        ix->zone->init = ngx_http_cache_purge_index_init_zone;
        ix->zone->data = ix;
        *slot = ix;
    }

    if (cmcf->indexes.nelts == 0) {
        return NGX_OK;
    }

    cplcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_cache_purge_module);
    if (cplcf->thread_pool_name.data != NULL) {
        cmcf->index_pool = cplcf->thread_pool_name;
    } else {
        ngx_str_set(&cmcf->index_pool, NGX_CACHE_PURGE_THREAD_POOL);
    }
    cmcf->index_parallel =
        cmcf->index_pool.len != sizeof(NGX_CACHE_PURGE_THREAD_POOL) - 1
        || ngx_strncmp(cmcf->index_pool.data, NGX_CACHE_PURGE_THREAD_POOL,
                       cmcf->index_pool.len) != 0;
#if (NGX_THREADS && !NGX_WIN32)
    if (ngx_thread_pool_add(cf, &cmcf->index_pool) == NULL) {
        return NGX_ERROR;
    }
#endif

    ngx_http_cache_purge_next_header_filter = ngx_http_top_header_filter;
    ngx_http_top_header_filter = ngx_http_cache_purge_index_header_filter;

    return NGX_OK;
}

#endif
