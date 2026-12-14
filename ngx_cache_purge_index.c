/*
 * Copyright (C) 2026, Alexander Bugge Stage
 * Distributed under the same BSD license as ngx_cache_purge_module.c.
 */
#include <ngx_config.h>
#include "ngx_cache_purge.h"

#if (NGX_HTTP_CACHE)

#define NGX_CACHE_PURGE_INDEX_BATCH  32
#define NGX_CACHE_PURGE_INDEX_SCAN   256

enum {
    NGX_CACHE_PURGE_INDEX_EMPTY = 0,
    NGX_CACHE_PURGE_INDEX_BUILDING,
    NGX_CACHE_PURGE_INDEX_READY,
    NGX_CACHE_PURGE_INDEX_FAILED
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
    ngx_rbtree_t       rbtree;
    ngx_rbtree_node_t  sentinel;
    ngx_uint_t         state;
    ngx_uint_t         generation;
    ngx_uint_t         entries;
    ngx_pid_t         *writers;
    ngx_uint_t         nwriters;
    time_t             writers_checked;
} ngx_http_cache_purge_index_sh_t;

struct ngx_http_cache_purge_index_s {
    ngx_shm_zone_t         *zone;
    ngx_http_file_cache_t  *cache;
};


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
ngx_http_cache_purge_index_find(ngx_http_cache_purge_index_sh_t *sh,
    u_char *key, size_t len, u_char *md5)
{
    ngx_http_cache_purge_index_node_t  *n;

    n = ngx_http_cache_purge_index_bound(sh, key, len, md5, 0);

    if (n == NULL || n->len != len
        || ngx_memcmp(n->md5, md5, NGX_HTTP_CACHE_KEY_LEN) != 0
        || ngx_memcmp(n->key, key, len) != 0)
    {
        return NULL;
    }

    return n;
}




static ngx_int_t
ngx_http_cache_purge_index_add(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, u_char *key, size_t len,
    ngx_flag_t truncated, u_char *md5)
{
    ngx_http_cache_purge_index_node_t  *n;

    if (ngx_http_cache_purge_index_find(sh, key, len, md5) != NULL) {
        return NGX_DECLINED;
    }

    n = ngx_slab_alloc_locked(ngx_http_cache_purge_index_pool(ix),
                              offsetof(ngx_http_cache_purge_index_node_t, key)
                              + len);
    if (n == NULL) {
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


static ngx_flag_t
ngx_http_cache_purge_index_fail(ngx_http_cache_purge_index_sh_t *sh)
{
    if (sh->state == NGX_CACHE_PURGE_INDEX_FAILED) {
        return 0;
    }

    sh->state = NGX_CACHE_PURGE_INDEX_FAILED;

    return 1;
}


static void
ngx_http_cache_purge_index_full(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh, ngx_log_t *log)
{
    if (!ngx_http_cache_purge_index_fail(sh)) {
        return;
    }

    ngx_log_error(NGX_LOG_CRIT, log, 0,
                  "ngx_cache_purge: key index of cache \"%V\" is full at "
                  "%ui entries, wildcard purges walk the cache directory; "
                  "increase cache_purge_index",
                  &ix->cache->shm_zone->shm.name, sh->entries);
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

    rc = ngx_http_cache_purge_index_add(ix, sh, key, len, truncated, md5);
    if (rc == NGX_ERROR) {
        ngx_http_cache_purge_index_full(ix, sh, log);
        rc = NGX_ABORT;

    } else {
        rc = NGX_OK;
    }

    ngx_http_cache_purge_index_unlock(ix);

    return rc;
}


static ngx_http_cache_purge_index_t *
ngx_http_cache_purge_index_of_root(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_str_t *root)
{
    ngx_http_cache_purge_index_t  **ix;
    ngx_str_t                      *name;
    ngx_uint_t                      i;
    size_t                          len;

    if (cmcf == NULL) {
        return NULL;
    }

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


static ngx_http_cache_purge_main_conf_t *
ngx_http_cache_purge_index_conf_of_cycle(void)
{
    return ngx_http_cycle_get_module_main_conf(ngx_cycle,
                                               ngx_http_cache_purge_module);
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
    ngx_http_cache_t *c, ngx_log_t *log)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_flag_t                        truncated;
    size_t                            len;
    u_char                            key[NGX_CACHE_PURGE_INDEX_KEY_MAX];

    len = ngx_http_cache_purge_index_key(c, key, &truncated);

    sh = ngx_http_cache_purge_index_lock(ix);

    if (sh->state != NGX_CACHE_PURGE_INDEX_FAILED) {
        if (ngx_http_cache_purge_index_add(ix, sh, key, len, truncated,
                                           c->key) == NGX_ERROR
#ifdef NGX_HTTP_CACHE_VARY_LEN
            || (ngx_memcmp(c->main, c->key, NGX_HTTP_CACHE_KEY_LEN) != 0
                && ngx_http_cache_purge_index_add(ix, sh, key, len, truncated,
                                                  c->main) == NGX_ERROR)
#endif
           )
        {
            ngx_http_cache_purge_index_full(ix, sh, log);
        }
    }

    ngx_http_cache_purge_index_unlock(ix);
}


static ngx_flag_t
ngx_http_cache_purge_index_will_store(ngx_http_request_t *r)
{
    ngx_http_upstream_t  *u;

    u = r->upstream;
    if (r->cache == NULL || u == NULL || !u->cacheable || r->cached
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


/* no_cache may read headers that later filters add. */
static ngx_int_t
ngx_http_cache_purge_index_header_filter(ngx_http_request_t *r)
{
    ngx_http_cache_purge_index_t  *ix;
    ngx_int_t                      rc;

    rc = ngx_http_cache_purge_next_header_filter(r);
    if (rc == NGX_ERROR || rc > NGX_OK
        || !ngx_http_cache_purge_index_will_store(r))
    {
        return rc;
    }

    ix = ngx_http_cache_purge_index_of_cache(
             ngx_http_get_module_main_conf(r, ngx_http_cache_purge_module),
             r->cache->file_cache);

    if (ix != NULL) {
        ngx_http_cache_purge_index_record(ix, r->cache, r->connection->log);
    }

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


/* Processes older than the zone store files without recording them. */
static ngx_uint_t
ngx_http_cache_purge_index_writers_running(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh)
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
        if (ngx_http_cache_purge_process_running(sh->writers[i])) {
            sh->writers[n++] = sh->writers[i];
        }
    }

    sh->nwriters = n;
    if (n != 0) {
        return 1;
    }

    ngx_slab_free_locked(ngx_http_cache_purge_index_pool(ix), sh->writers);
    sh->writers = NULL;

    return 0;
}


static ngx_uint_t
ngx_http_cache_purge_index_buildable(ngx_http_cache_purge_index_t *ix,
    ngx_http_cache_purge_index_sh_t *sh)
{
    return (sh->state == NGX_CACHE_PURGE_INDEX_EMPTY
            || sh->state == NGX_CACHE_PURGE_INDEX_BUILDING)
           && !ngx_http_cache_purge_index_writers_running(ix, sh);
}


ngx_int_t
ngx_http_cache_purge_index_build_begin(ngx_http_cache_purge_walk_ctx_t *ctx)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t     *ix;
    ngx_int_t                         rc;

    ix = ngx_http_cache_purge_index_of_root(
             ngx_http_cache_purge_index_conf_of_cycle(), &ctx->cache_root);
    if (ix == NULL) {
        return NGX_DECLINED;
    }

    rc = NGX_DECLINED;
    sh = ngx_http_cache_purge_index_lock(ix);

    if (ngx_http_cache_purge_index_buildable(ix, sh)) {
        sh->state = NGX_CACHE_PURGE_INDEX_BUILDING;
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

        } else if (ngx_http_cache_purge_index_fail(sh)) {
            ngx_log_error(NGX_LOG_CRIT, ctx->log, 0,
                          "ngx_cache_purge: key index of cache \"%V\" is "
                          "not built, %ui files or directories could not be "
                          "read; wildcard purges walk the cache directory",
                          &ix->cache->shm_zone->shm.name, ctx->scan_errors);
        }
    }

    ngx_http_cache_purge_index_unlock(ix);
}


void
ngx_http_cache_purge_index_tick(ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_http_cache_purge_index_t    **ix;
    ngx_uint_t                        i, buildable;
    ngx_str_t                         build = ngx_string("I");

    ix = cmcf->indexes.elts;

    for (i = 0; i < cmcf->indexes.nelts; i++) {
        sh = ngx_http_cache_purge_index_lock(ix[i]);
        buildable = ngx_http_cache_purge_index_buildable(ix[i], sh);
        ngx_http_cache_purge_index_unlock(ix[i]);

        if (buildable) {
            (void) ngx_http_cache_purge_queue_task(cmcf,
                                                   &ix[i]->cache->path->name,
                                                   &build, &cmcf->index_pool);
        }
    }
}


/* -- configuration ------------------------------------------------------- */

char *
ngx_http_cache_purge_index_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf = conf;
    ngx_str_t                         *value, size;
    ngx_keyval_t                      *kv;
    ngx_uint_t                         i, j;
    u_char                            *eq;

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

    if (ngx_array_init(&cmcf->index_sizes, cf->pool, cf->args->nelts,
                       sizeof(ngx_keyval_t)) != NGX_OK)
    {
        return NGX_CONF_ERROR;
    }

    for (i = 2; i < cf->args->nelts; i++) {
        eq = ngx_strlchr(value[i].data, value[i].data + value[i].len, '=');
        size.len = 0;

        if (eq != NULL) {
            size.data = eq + 1;
            size.len = value[i].data + value[i].len - size.data;
        }

        if (eq == NULL || eq == value[i].data
            || ngx_parse_size(&size) == NGX_ERROR)
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: invalid \"%V\" parameter "
                               "\"%V\", expected <zone>=<size>",
                               &cmd->name, &value[i]);
            return NGX_CONF_ERROR;
        }

        kv = cmcf->index_sizes.elts;
        for (j = 0; j < cmcf->index_sizes.nelts; j++) {
            if (kv[j].key.len == (size_t) (eq - value[i].data)
                && ngx_strncmp(kv[j].key.data, value[i].data, kv[j].key.len)
                   == 0)
            {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "ngx_cache_purge: duplicate \"%V\" "
                                   "parameter \"%V\"", &cmd->name, &value[i]);
                return NGX_CONF_ERROR;
            }
        }

        kv = ngx_array_push(&cmcf->index_sizes);
        if (kv == NULL) {
            return NGX_CONF_ERROR;
        }

        kv->key.data = value[i].data;
        kv->key.len = eq - value[i].data;
        kv->value = size;
    }

    return NGX_CONF_OK;
}


/* Runs in the master before it starts the new workers. */
static ngx_int_t
ngx_http_cache_purge_index_writers(ngx_shm_zone_t *zone,
    ngx_slab_pool_t *shpool, ngx_http_cache_purge_index_sh_t *sh)
{
    ngx_http_cache_purge_index_t  *ix = zone->data;
    ngx_pid_t                      pid, upgrade;
    ngx_int_t                      i;
    ngx_uint_t                     n;

    upgrade = ngx_http_cache_purge_upgrade_master();
    n = upgrade != 0;

    for (i = 0; i < ngx_last_process; i++) {
        n += ngx_http_cache_purge_process_pid(&ngx_processes[i]) != 0;
    }

    if (n == 0) {
        return NGX_OK;
    }

    sh->writers = ngx_slab_alloc(shpool, n * sizeof(ngx_pid_t));
    if (sh->writers == NULL) {
        return NGX_ERROR;
    }

    if (upgrade != 0) {
        sh->writers[sh->nwriters++] = upgrade;
    }

    for (i = 0; i < ngx_last_process; i++) {
        pid = ngx_http_cache_purge_process_pid(&ngx_processes[i]);
        if (pid != 0) {
            sh->writers[sh->nwriters++] = pid;
        }
    }

    ngx_log_error(NGX_LOG_NOTICE, zone->shm.log, 0,
                  "ngx_cache_purge: key index of cache \"%V\" is built "
                  "once the %ui processes started before it have exited",
                  &ix->cache->shm_zone->shm.name, sh->nwriters);

    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_index_init_zone(ngx_shm_zone_t *zone, void *data)
{
    ngx_http_cache_purge_index_t     *old = data;
    ngx_http_cache_purge_index_sh_t  *sh;
    ngx_slab_pool_t                  *shpool;

    if (old != NULL || zone->shm.exists) {
        return NGX_OK;
    }

    shpool = (ngx_slab_pool_t *) zone->shm.addr;
    sh = ngx_slab_calloc(shpool, sizeof(ngx_http_cache_purge_index_sh_t));
    if (sh == NULL) {
        return NGX_ERROR;
    }

    ngx_rbtree_init(&sh->rbtree, &sh->sentinel,
                    ngx_http_cache_purge_index_insert_value);
    shpool->log_nomem = 0;
    shpool->data = sh;

    return ngx_http_cache_purge_index_writers(zone, shpool, sh);
}


static ngx_http_file_cache_t *
ngx_http_cache_purge_index_cache(ngx_path_t *path)
{
    return (path->manager != NULL && path->loader != NULL) ? path->data
                                                            : NULL;
}


static ngx_int_t
ngx_http_cache_purge_index_share(ngx_http_cache_purge_main_conf_t *cmcf,
    ngx_http_file_cache_t *cache, size_t *size)
{
    ngx_keyval_t  *kv;
    ngx_str_t     *name;
    ngx_uint_t     i;

    name = &cache->shm_zone->shm.name;
    kv = cmcf->index_sizes.elts;

    for (i = 0; i < cmcf->index_sizes.nelts; i++) {
        if (kv[i].key.len == name->len
            && ngx_strncmp(kv[i].key.data, name->data, name->len) == 0)
        {
            *size = ngx_parse_size(&kv[i].value);
            return NGX_OK;
        }
    }

    return NGX_DECLINED;
}


ngx_int_t
ngx_http_cache_purge_index_init(ngx_conf_t *cf,
    ngx_http_cache_purge_main_conf_t *cmcf)
{
    ngx_http_cache_purge_loc_conf_t   *cplcf;
    ngx_http_cache_purge_index_t     **slot, *ix;
    ngx_http_file_cache_t             *cache;
    ngx_path_t                       **paths;
    ngx_keyval_t                      *kv;
    ngx_uint_t                         i, j, found;
    ngx_str_t                          name;
    size_t                             size, rest, weight, minimum;

    if (cmcf->index_size == NGX_CONF_UNSET_SIZE) {
        return NGX_OK;
    }

    paths = cf->cycle->paths.elts;
    kv = cmcf->index_sizes.elts;
    rest = cmcf->index_size;

    for (i = 0; i < cmcf->index_sizes.nelts; i++) {
        found = 0;
        for (j = 0; j < cf->cycle->paths.nelts && !found; j++) {
            cache = ngx_http_cache_purge_index_cache(paths[j]);
            found = cache != NULL
                    && cache->shm_zone->shm.name.len == kv[i].key.len
                    && ngx_strncmp(cache->shm_zone->shm.name.data,
                                   kv[i].key.data, kv[i].key.len) == 0;
        }

        size = ngx_parse_size(&kv[i].value);
        if (!found || size > rest) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: \"cache_purge_index\" %s "
                               "\"%V\"",
                               found ? "share exceeds the total for"
                                     : "names no cache zone",
                               &kv[i].key);
            return NGX_ERROR;
        }
        rest -= size;
    }

    weight = 0;
    for (j = 0; j < cf->cycle->paths.nelts; j++) {
        cache = ngx_http_cache_purge_index_cache(paths[j]);
        if (cache != NULL
            && ngx_http_cache_purge_index_share(cmcf, cache, &size)
               != NGX_OK)
        {
            weight += cache->shm_zone->shm.size / ngx_pagesize;
        }
    }

    minimum = NGX_CACHE_PURGE_SHM_MIN_PAGES * ngx_pagesize;

    for (j = 0; j < cf->cycle->paths.nelts; j++) {
        cache = ngx_http_cache_purge_index_cache(paths[j]);
        if (cache == NULL) {
            continue;
        }

        if (ngx_http_cache_purge_index_share(cmcf, cache, &size)
            != NGX_OK)
        {
            size = weight == 0 ? 0
                   : (size_t) ((uint64_t) (rest / ngx_pagesize)
                               * (cache->shm_zone->shm.size / ngx_pagesize)
                               / weight) * ngx_pagesize;
        }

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
                   + 3 * (NGX_INT_T_LEN + 1);
        name.data = ngx_pnalloc(cf->pool, name.len);
        if (name.data == NULL) {
            return NGX_ERROR;
        }
        name.len = ngx_sprintf(name.data, "cache_purge_index:%V:%V:%uz:%uz:%uz",
                               &cache->shm_zone->shm.name, &cache->path->name,
                               cache->path->level[0], cache->path->level[1],
                               cache->path->level[2])
                   - name.data;

        ix = ngx_pcalloc(cf->pool, sizeof(ngx_http_cache_purge_index_t));
        slot = ngx_array_push(&cmcf->indexes);
        if (ix == NULL || slot == NULL) {
            return NGX_ERROR;
        }

        ix->cache = cache;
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
        ngx_str_set(&cmcf->index_pool, "default");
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
