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
typedef struct { int dummy; } ngx_log_t;
typedef void ngx_pool_t;
typedef void ngx_path_t;

#define NGX_OK 0
#define NGX_ERROR -1
#define NGX_DECLINED -5
#define NGX_ABORT -6
#define NGX_INVALID_FILE -1
#define NGX_FILE_ERROR -1
#define NGX_LOG_ALERT 0
#define NGX_LOG_EMERG 0
#define NGX_LOG_ERR 0
#define NGX_LOG_WARN 0
#define ngx_memzero(p, n) memset((p), 0, (n))
#define ngx_memcmp memcmp
#define ngx_memcpy memcpy
#define ngx_close_file close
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
} ngx_shm_zone_shm_t;

typedef struct {
    ngx_shm_zone_shm_t shm;
} ngx_shm_zone_t;

typedef struct ngx_http_cache_purge_generation_s ngx_http_cache_purge_generation_t;
typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;
typedef struct ngx_http_cache_purge_namespace_s
    ngx_http_cache_purge_namespace_t;

/* The master-process registry list head, private to this fixture. */
static ngx_http_cache_purge_persistence_t *ngx_cache_purge_persistence;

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
