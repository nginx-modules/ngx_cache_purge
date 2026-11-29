ngx_pid_t ngx_pid = 123;
uint32_t ngx_crc32_table256[256];
uint32_t *ngx_crc32_table_short;

typedef ngx_int_t (*ngx_http_cache_purge_rule_visit_pt)(void *ctx,
    const u_char *key, size_t len, uint64_t generation);

typedef struct {
    u_char      *p;
    uint64_t     size;
    ngx_uint_t   count;
    u_char       kind;
} ngx_http_cache_purge_rule_write_t;

typedef struct {
    ngx_http_cache_purge_rule_t  *node;
    size_t                        depth;
} ngx_http_cache_purge_rule_frame_t;

#define ngx_alloc(size, log) malloc(size)

void
ngx_log_error_core(ngx_uint_t level, ngx_log_t *log, ngx_err_t err,
    const char *fmt, ...)
{
    (void) level;
    (void) log;
    (void) err;
    (void) fmt;
}


static ngx_int_t
ngx_http_cache_purge_state_path(ngx_http_cache_purge_namespace_t *ns,
    const char *suffix, ngx_pid_t pid, u_char *buf, size_t size)
{
    int  n;

    if (pid) {
        n = snprintf((char *) buf, size, "%s/%*s.%ld.%s",
                     ns->state_path->name.data, (int) ns->name.len,
                     ns->name.data, (long) pid, suffix);
    } else {
        n = snprintf((char *) buf, size, "%s/%*s.%s",
                     ns->state_path->name.data, (int) ns->name.len,
                     ns->name.data, suffix);
    }

    return n < 0 || (size_t) n >= size ? NGX_ERROR : NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_sync_state_dir(ngx_http_cache_purge_namespace_t *ns)
{
    (void) ns;
    return NGX_OK;
}

/* The generation fixture builds without a verified descriptor backend, so
 * the descriptor-relative helpers resolve plain names below the configured
 * state path exactly like the pre-dirfd code did.  The real anchored
 * implementations are covered by the runtime suite and the persistence
 * registry fixture. */

static ngx_int_t
ngx_http_cache_purge_state_name(ngx_http_cache_purge_namespace_t *ns,
    const char *suffix, ngx_pid_t pid, u_char *buf, size_t size)
{
    int  n;

    if (pid) {
        n = snprintf((char *) buf, size, "%*s.%ld.%s", (int) ns->name.len,
                     ns->name.data, (long) pid, suffix);
    } else {
        n = snprintf((char *) buf, size, "%*s.%s", (int) ns->name.len,
                     ns->name.data, suffix);
    }

    return n < 0 || (size_t) n >= size ? NGX_ERROR : NGX_OK;
}


static ngx_fd_t
ngx_http_cache_purge_state_open_at(ngx_http_cache_purge_namespace_t *ns,
    u_char *name, ngx_uint_t mode, ngx_uint_t create, ngx_uint_t access)
{
    char  path[1024];

    snprintf(path, sizeof(path), "%s/%s", (char *) ns->state_path->name.data,
             (char *) name);
    return open(path, mode|create, access);
}


/* The publication temporary names carry the hex-encoded namespace token. */
static size_t
ngx_http_cache_purge_state_token(ngx_http_cache_purge_namespace_t *ns,
    u_char *token)
{
    static const u_char  hex[] = "0123456789abcdef";
    size_t               i;

    for (i = 0; i < ns->name.len; i++) {
        token[i * 2] = hex[ns->name.data[i] >> 4];
        token[i * 2 + 1] = hex[ns->name.data[i] & 0x0f];
    }

    return ns->name.len * 2;
}


/*
 * Deterministic stand-in for the OS CSPRNG: the generation fixture checks
 * the publication flow, not randomness.  Distinct names per call keep the
 * O_EXCL retry path reachable, and a fixed sequence keeps the test hermetic.
 */
static unsigned  fixture_tmp_counter;

static ngx_int_t
ngx_http_cache_purge_tmp_random(u_char hex[16], ngx_log_t *log)
{
    static const u_char  digits[] = "0123456789abcdef";
    unsigned             v;
    ngx_uint_t           i;

    (void) log;
    v = ++fixture_tmp_counter;
    for (i = 0; i < 16; i++) {
        hex[i] = digits[v & 0xf];
        v >>= 4;
    }
    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_state_unlink(ngx_http_cache_purge_namespace_t *ns,
    u_char *name)
{
    char  path[1024];

    snprintf(path, sizeof(path), "%s/%s", (char *) ns->state_path->name.data,
             (char *) name);
    return unlink(path) == 0 ? NGX_OK : NGX_ERROR;
}


static ngx_int_t
ngx_http_cache_purge_state_rename(ngx_http_cache_purge_namespace_t *ns,
    u_char *old, u_char *new)
{
    char  old_path[1024], new_path[1024];

    snprintf(old_path, sizeof(old_path), "%s/%s",
             (char *) ns->state_path->name.data, (char *) old);
    snprintf(new_path, sizeof(new_path), "%s/%s",
             (char *) ns->state_path->name.data, (char *) new);
    return rename(old_path, new_path) == 0 ? NGX_OK : NGX_ERROR;
}
