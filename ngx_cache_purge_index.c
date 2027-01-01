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
    NGX_CACHE_PURGE_INDEX_PREFIX
};

typedef struct {
    ngx_rbtree_node_t  node;
    u_char             md5[NGX_HTTP_CACHE_KEY_LEN];
    u_short            len;
    u_char             truncated;
    u_char             key[1];
} ngx_http_cache_purge_index_node_t;

typedef struct {
    size_t  len;
    u_char  md5[NGX_HTTP_CACHE_KEY_LEN];
    u_char  key[NGX_CACHE_PURGE_INDEX_KEY_MAX];
} ngx_http_cache_purge_index_entry_t;

typedef struct {
    ngx_rbtree_t                        rbtree;
    ngx_rbtree_node_t                   sentinel;
    ngx_uint_t                          state;
    ngx_uint_t                          generation;
    ngx_uint_t                          entries;
    time_t                              retry_at;
    time_t                              reconcile_at;
    ngx_uint_t                          dropped;
    ngx_http_cache_purge_index_entry_t  reconciled;
    unsigned                            reconciling:1;
    ngx_http_cache_purge_protection_t  *protection;
    ngx_http_file_cache_sh_t           *metadata;
    ngx_pid_t                           writers[NGX_MAX_PROCESSES + 1];
    ngx_uint_t                          nwriters;
    time_t                              writers_checked;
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


static ngx_int_t
ngx_http_cache_purge_index_add(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, u_char *key, size_t len,
    ngx_flag_t truncated, u_char *md5, ngx_log_t *log)
{
    ngx_http_cache_purge_index_node_t  *n;

    if (ngx_http_cache_purge_index_find(sh, key, len, md5) != NULL) {
        return NGX_OK;
    }

    n = ngx_slab_alloc_locked(ngx_http_cache_purge_index_pool(ix),
                              offsetof(ngx_http_cache_purge_index_node_t, key)
                              + len);
    if (n == NULL) {
        ngx_http_cache_purge_index_full(ix, sh, log);
        return NGX_ERROR;
    }

    n->node.key = ngx_http_cache_purge_index_pack(key, len);
    ngx_memcpy(n->md5, md5, NGX_HTTP_CACHE_KEY_LEN);
    n->len = (u_short) len;
    n->truncated = (u_char) truncated;
    ngx_memcpy(n->key, key, len);

    sh->rbtree.insert = ngx_http_cache_purge_index_insert_value;
    ngx_rbtree_insert(&sh->rbtree, &n->node);
    sh->entries++;

    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_index_insert(ngx_http_cache_purge_index_t *ix,
    u_char *key, size_t len, ngx_flag_t truncated, u_char *md5,
    ngx_uint_t generation, ngx_log_t *log)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_int_t                         rc;

    sh = ngx_http_cache_purge_index_lock(ix);

    if (sh->state != NGX_CACHE_PURGE_INDEX_BUILDING
        || sh->generation != generation)
    {
        ngx_http_cache_purge_index_unlock(ix);
        return NGX_ABORT;
    }

    rc = ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, md5, log);

    ngx_http_cache_purge_index_unlock(ix);

    return rc == NGX_OK ? NGX_OK : NGX_ABORT;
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
ngx_http_cache_purge_index_of_cache(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_http_file_cache_t *cache)
{
    ngx_http_cache_purge_index_t  **ix;
    ngx_uint_t                      i;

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


static void
ngx_http_cache_purge_index_record(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_http_cache_t *c, ngx_log_t *log)
{
    ngx_flag_t  truncated;
    size_t      len;
    u_char      key[NGX_CACHE_PURGE_INDEX_KEY_MAX];

    len = ngx_http_cache_purge_index_key(c, key, &truncated);

    if (sh->state != NGX_CACHE_PURGE_INDEX_FAILED
        && sh->state != NGX_CACHE_PURGE_INDEX_RESETTING
        && ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, c->key,
                                          log) == NGX_OK)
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

    if (n != NULL) {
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

    ix = ngx_http_cache_purge_index_of_cache(
             ngx_http_get_module_main_conf(r, ngx_http_cache_purge_module),
             r->cache->file_cache);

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
    return sh->protection == protection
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


static void
ngx_http_cache_purge_index_reconcile(ngx_http_cache_purge_index_t *ix,
    ngx_log_t *log)
{
    ngx_http_cache_purge_index_sh_t    *sh;
    ngx_http_cache_purge_index_node_t  *n, *next;
    ngx_http_file_cache_t              *cache;
    ngx_uint_t                          scanned, dropped;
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
        sh->dropped = 0;
        n = ngx_http_cache_purge_index_first(sh);

    } else {
        ngx_http_cache_purge_index_unlock(ix);
        return;
    }

    ngx_shmtx_lock(&cache->shpool->mutex);

    for (scanned = 0; n != NULL && scanned < NGX_CACHE_PURGE_INDEX_SCAN;
         scanned++)
    {
        next = ngx_http_cache_purge_index_next(sh, n);
        ngx_http_cache_purge_index_entry(&sh->reconciled, n);

        if (ngx_http_cache_purge_index_evicted(cache, n->md5)) {
            ngx_http_cache_purge_index_remove(ix, sh, n);
            sh->dropped++;
        }

        n = next;
    }

    ngx_shmtx_unlock(&cache->shpool->mutex);

    dropped = 0;
    if (n == NULL) {
        sh->reconciling = 0;
        sh->reconcile_at = now + ix->reconcile;
        dropped = sh->dropped;
    }

    ngx_http_cache_purge_index_unlock(ix);

    if (dropped != 0) {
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


void
ngx_http_cache_purge_index_tick(ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t    **ix;
    ngx_uint_t                        i, buildable;

    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        sh = ngx_http_cache_purge_index_lock(ix[i]);
        ngx_http_cache_purge_index_reset(ix[i], sh);
        buildable = ngx_http_cache_purge_index_buildable(sh, cmcf->protection);
        ngx_http_cache_purge_index_unlock(ix[i]);

        ngx_http_cache_purge_index_reconcile(ix[i], ngx_cycle->log);

        if (buildable) {
            (void) ngx_http_cache_purge_queue_build(cmcf,
                                                    &ix[i]->cache->path->name,
                                                    &cmcf->index_pool);
        }
    }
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
