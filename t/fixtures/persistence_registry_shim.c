/* Stubs for the master persistence registry native checks. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

typedef int ngx_flag_t;
typedef int ngx_int_t;
typedef unsigned int ngx_uint_t;
typedef unsigned char u_char;
typedef int ngx_fd_t;
typedef int ngx_pid_t;
#define ngx_errno errno
#define NGX_ENOENT ENOENT
typedef struct { int dummy; } ngx_log_t;
typedef struct ngx_pool_s { ngx_log_t *log; } ngx_pool_t;
typedef void ngx_http_request_t;
typedef struct ngx_path_s { struct { size_t len; u_char *data; } name; }
    ngx_path_t;

#define NGX_OK 0
#define NGX_ERROR -1
#define NGX_DECLINED -5
#define NGX_ABORT -6
#define NGX_INVALID_FILE -1
#define NGX_FILE_ERROR -1
#define NGX_FILE_OPEN 0
#define NGX_FILE_WRONLY O_WRONLY
#define NGX_FILE_RDONLY O_RDONLY
#define NGX_FILE_CREATE_OR_OPEN O_CREAT
#define NGX_FILE_OWNER_ACCESS 0600
#define NGX_LOG_ALERT 0
#define NGX_LOG_EMERG 0
#define NGX_LOG_ERR 0
#define NGX_LOG_WARN 0
#define ngx_memzero(p, n) memset((p), 0, (n))
#define ngx_memcmp memcmp
#define ngx_memcpy memcpy
#define ngx_close_file close
#define ngx_delete_dir(p) rmdir((char *) (p))
#define ngx_pid getpid()
#define ngx_log_error(level, log, ...) ngx_log_error_shim((level), (log))
static void
ngx_log_error_shim(int level, void *log)
{
    (void) level;
    (void) log;
}

typedef struct {
    size_t len;
    u_char *data;
} ngx_str_t;

typedef struct {
    ngx_str_t name;
    void *addr;
} ngx_shm_zone_shm_t;

typedef struct {
    ngx_shm_zone_shm_t shm;
} ngx_shm_zone_t;

typedef struct ngx_http_cache_purge_generation_s ngx_http_cache_purge_generation_t;
typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;
typedef struct ngx_http_cache_purge_namespace_s
    ngx_http_cache_purge_namespace_t;

#define NGX_MAX_PATH 4096

typedef struct { ngx_uint_t nelts; void *elts; } ngx_array_t;
typedef struct { ngx_array_t namespaces; } ngx_http_cache_purge_main_conf_t;
typedef struct { void *conf_ctx; void *log; void *cmcf; } ngx_cycle_t;
typedef struct { int mutex; } ngx_slab_pool_t;

static int ngx_http_cache_purge_module;

static ngx_http_cache_purge_main_conf_t *
ngx_http_cycle_get_module_main_conf(ngx_cycle_t *cycle, int module)
{
    (void) module;
    return (ngx_http_cache_purge_main_conf_t *) cycle->cmcf;
}

#define ngx_shmtx_lock(m) ((void) (m))
#define ngx_shmtx_unlock(m) ((void) (m))
#define ngx_slab_free_locked(s, p) (free_preserve((p)))
static void free_preserve(void *p) { (void) p; }

#define ngx_openat_file(fd, name, mode, create, access) \
    openat((fd), (char *) (name), (mode) | (create), (access))

/* The master-process registry list head, private to this fixture. */
static ngx_http_cache_purge_persistence_t *ngx_cache_purge_persistence;

static void
reset_persistence_list(void)
{
    ngx_cache_purge_persistence = NULL;
}

struct ngx_http_cache_purge_namespace_s {
    ngx_str_t                           name;
    ngx_shm_zone_t                     *zone;
    ngx_path_t                         *state_path;
    ngx_pool_t                         *pool;
    ngx_http_cache_purge_generation_t  *shared;
    ngx_http_cache_purge_persistence_t *registry;
    ngx_uint_t                          persistence;
    ngx_uint_t                          degraded_reason;
    ngx_flag_t                          quarantine;
};

static size_t
ngx_http_cache_purge_state_token(ngx_http_cache_purge_namespace_t *ns,
    u_char *token);

static ngx_int_t
ngx_http_cache_purge_state_name(ngx_http_cache_purge_namespace_t *ns,
    const char *suffix, ngx_pid_t pid, u_char *buf, size_t size)
{
    u_char  token[65];
    size_t  len;
    int     n;

    len = ngx_http_cache_purge_state_token(ns, token);
    token[len] = '\0';
    if (pid) {
        n = snprintf((char *) buf, size, "%s.%ld.%s", token,
                     (long) pid, suffix);
    } else {
        n = snprintf((char *) buf, size, "%s.%s", token, suffix);
    }
    return n < 0 || (size_t) n >= size ? NGX_ERROR : NGX_OK;
}

/* A namespace token: hex-encode the name like the module does. */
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

static void *
ngx_alloc(size_t size, ngx_log_t *log)
{
    (void) log;
    return malloc(size);
}

static void
ngx_free(void *p)
{
    free(p);
}
