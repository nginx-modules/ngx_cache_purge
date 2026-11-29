/* Stubs for the snapshot temporary-model validation native checks. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef int ngx_flag_t;
typedef int ngx_int_t;
typedef unsigned int ngx_uint_t;
typedef unsigned char u_char;
typedef int ngx_fd_t;
typedef int ngx_pid_t;
typedef int ngx_err_t;
#define ngx_errno errno
#define NGX_ENOENT ENOENT
#define NGX_EEXIST EEXIST
#define NGX_ENAMETOOLONG ENAMETOOLONG
#define NGX_EINTR EINTR
#define NGX_EAGAIN EAGAIN
typedef struct ngx_pool_s { void *dummy; } ngx_pool_t;
typedef struct ngx_path_s { void *dummy; } ngx_path_t;

#define NGX_OK 0
#define NGX_ERROR -1
#define NGX_DECLINED -5
#define NGX_ABORT -6
#define NGX_AGAIN -7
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
#define NGX_LOG_NOTICE 0

#define ngx_memzero(p, n) memset((p), 0, (n))
#define ngx_memset memset
#define ngx_memcmp memcmp
#define ngx_memcpy memcpy
#define ngx_strlen strlen
#define ngx_cpymem(d, s, n) ((u_char *) memcpy(d, s, n) + (n))
#define ngx_tolower(c) (u_char) (((c) >= 'A' && (c) <= 'Z') ? ((c) | 0x20) : (c))
#define ngx_qsort qsort

typedef struct ngx_http_cache_purge_generation_s
    ngx_http_cache_purge_generation_t;
typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;
typedef struct ngx_http_cache_purge_namespace_s
    ngx_http_cache_purge_namespace_t;

#define NGX_MAX_PATH 4096

/*
 * Real CRC-32 (PNG polynomial) computed bitwise: the same algorithm nginx's
 * table-driven ngx_crc32 implements, without external dependencies, so the
 * reference snapshots are honest on every platform.
 */
static uint32_t
fixture_crc_step(uint32_t crc, const u_char *p, size_t len)
{
    while (len--) {
        unsigned k;

        crc ^= *p++;
        for (k = 0; k < 8; k++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
    }
    return crc;
}

#define ngx_crc32_init(crc)  crc = 0xffffffffu

static void
fixture_crc32_update(uint32_t *crc, const u_char *p, size_t len)
{
    *crc = fixture_crc_step(*crc, p, len);
}

#define ngx_crc32_update(crc, p, len)                                       \
    fixture_crc32_update((crc), (p), (len))
#define ngx_crc32_final(crc)  crc ^= 0xffffffffu

static unsigned fail_alloc, allocations, live, busy, locked;

static void *
fixture_alloc(size_t size)
{
    if (++allocations == fail_alloc) {
        return NULL;
    }
    return malloc(size);
}

#define ngx_alloc(size, log)  fixture_alloc(size)
#define ngx_free(p)           free(p)

static ngx_uint_t fixture_trylock(void *mutex)
{
    (void) mutex;
    assert(!locked);
    if (busy) {
        return 0;
    }
    locked = 1;
    return 1;
}
static void fixture_lock(void *mutex) { assert(fixture_trylock(mutex)); }
static void fixture_unlock(void *mutex)
{
    (void) mutex;
    assert(locked);
    locked = 0;
}
static void *fixture_slab_alloc(void *slab, size_t size)
{
    void *p;

    (void) slab;
    assert(locked);
    if (++allocations == fail_alloc) {
        return NULL;
    }
    p = calloc(1, size);
    assert(p != NULL);
    live++;
    return p;
}
static void fixture_slab_free(void *slab, void *p)
{
    (void) slab;
    assert(locked && live);
    live--;
    free(p);
}
#define ngx_shmtx_trylock(m)      fixture_trylock(m)
#define ngx_shmtx_lock(m)         fixture_lock(m)
#define ngx_shmtx_unlock(m)       fixture_unlock(m)
#define ngx_slab_calloc_locked(s, n)  fixture_slab_alloc((void *) (s), n)
#define ngx_slab_free_locked(s, p)    fixture_slab_free((void *) (s), p)

typedef struct {
    size_t  len;
    u_char *data;
} ngx_str_t;

typedef struct ngx_log_s ngx_log_t;
struct ngx_log_s { int dummy; };

typedef struct {
    ngx_str_t   name;
    ngx_log_t  *log;
} ngx_shm_zone_shm_t;

typedef struct {
    ngx_shm_zone_shm_t  shm;
    void               *data;
} ngx_shm_zone_t;

typedef struct { int mutex; } ngx_slab_pool_t;

static unsigned fixture_log_count;

/* Arguments are passed through a real call so parameters used only in a
 * log statement still count as used; the sink itself ignores them. */
static void
fixture_note(int level, ...)
{
    (void) level;
    fixture_log_count++;
}

#define ngx_log_error(level, log, err, ...)                                 \
    fixture_note((level), (log), (err), ##__VA_ARGS__)
