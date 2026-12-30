/* Quarantine key units: fixed length, uniqueness, allocation fallback. */
static unsigned fail_pnalloc;
/* Exact-size blocks keep ASan bounds checks; all are freed for LeakSanitizer. */
static void     *allocated[64];
static unsigned  nallocated;
void *
ngx_pnalloc(ngx_pool_t *pool, size_t size)
{
    void  *p;

    (void) pool;
    if (fail_pnalloc) {
        return NULL;
    }
    assert(nallocated < sizeof(allocated) / sizeof(allocated[0]));
    p = malloc(size);
    assert(p != NULL);
    allocated[nallocated++] = p;
    return p;
}
static void
release_pool(void)
{
    while (nallocated) {
        free(allocated[--nallocated]);
    }
}
void *
ngx_alloc(size_t size, ngx_log_t *log)
{
    (void) log;
    return malloc(size);
}
volatile ngx_cycle_t  *ngx_cycle;
ngx_pid_t              ngx_pid = 4242;
volatile ngx_msec_t    ngx_current_msec;

static ngx_str_t
quarantine(ngx_http_request_t *r)
{
    ngx_str_t  key;

    ngx_str_null(&key);
    ngx_http_cache_purge_generation_quarantine(r, &key);
    assert(key.len > NGX_HTTP_CACHE_PURGE_QUARANTINE_LEN);
    assert(memcmp(key.data, "p4::\0", 5) == 0);
    return key;
}

static ngx_flag_t
contains(ngx_http_request_t *r, ngx_http_cache_t *c, ngx_str_t *keys,
    ngx_uint_t n)
{
    c->keys.elts = keys;
    c->keys.nelts = n;
    r->cache = c;
    return ngx_http_cache_purge_generation_quarantined(r);
}

int main(void)
{
    static const ngx_uint_t  edges[] = { 0, 8, 9, 98, 99, 9998, 9999,
                                         4294967294UL, 4294967295UL,
                                         (ngx_uint_t) -3, (ngx_uint_t) -2 };
    ngx_http_request_t       r;
    ngx_http_cache_t         c;
    ngx_str_t                key, prev, keys[2];
    size_t                   len;
    ngx_uint_t               i;
    u_char                   scratch[64];

    memset(&r, 0, sizeof(r));
    memset(&c, 0, sizeof(c));
    ngx_http_cache_purge_generation_quarantine_seed();

    /* The length never changes: nginx sizes a copy before it fills it. */
    len = 0;
    for (i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        ngx_http_cache_purge_quarantine_seq = edges[i];
        key = quarantine(&r);
        if (len == 0) {
            len = key.len;
        }
        assert(key.len == len);
        prev = quarantine(&r);
        assert(prev.len == len);
        assert(memcmp(prev.data, key.data, len) != 0);
    }

    /* Without memory the key is still unique and has the same length. */
    fail_pnalloc = 1;
    ngx_http_cache_purge_quarantine_seq = 9;
    key = quarantine(&r);
    assert(key.len == len);
    memcpy(scratch, key.data, len);
    prev = quarantine(&r);
    assert(prev.len == len);
    assert(memcmp(scratch, prev.data, len) != 0);
    fail_pnalloc = 0;

    /* A new nonce changes the key; the prefix does not. */
    memcpy(scratch, key.data, len);
    ngx_http_cache_purge_generation_quarantine_seed();
    ngx_http_cache_purge_quarantine_seq = 9;
    fail_pnalloc = 1;
    key = quarantine(&r);
    fail_pnalloc = 0;
    assert(memcmp(scratch + NGX_HTTP_CACHE_PURGE_QUARANTINE_LEN,
                  key.data + NGX_HTTP_CACHE_PURGE_QUARANTINE_LEN,
                  NGX_HTTP_CACHE_PURGE_QUARANTINE_NONCE) != 0);

    /* The store-side verdict finds the prefix anywhere in any key. */
    key = quarantine(&r);
    keys[0] = key;
    assert(contains(&r, &c, keys, 1));
    ngx_str_set(&keys[0], "http");
    keys[1] = key;
    assert(contains(&r, &c, keys, 2));
    keys[0].data = (u_char *) "httpp4::\0x";
    keys[0].len = 10;
    assert(contains(&r, &c, keys, 1));
    keys[0].data = (u_char *) "p4::!1.1";
    keys[0].len = 8;
    assert(!contains(&r, &c, keys, 1));
    keys[0].data = (u_char *) "p4::";
    keys[0].len = 4;
    assert(!contains(&r, &c, keys, 1));
    keys[0].data = (u_char *) "p4::\0";
    keys[0].len = 5;
    assert(contains(&r, &c, keys, 1));
    keys[0].data = (u_char *) "httpp4::\0";
    keys[0].len = 9;
    assert(contains(&r, &c, keys, 1));
    r.cache = NULL;
    assert(!ngx_http_cache_purge_generation_quarantined(&r));
    release_pool();
    puts("quarantine ok");
    return 0;
}
