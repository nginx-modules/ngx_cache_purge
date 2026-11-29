/* Stubs for the snapshot publication fault-injection native checks. */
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
#include <sys/random.h>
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
#define ngx_set_errno(e) errno = (e)
#define NGX_ENOENT ENOENT
#define NGX_EEXIST EEXIST
#define NGX_ENAMETOOLONG ENAMETOOLONG
#define NGX_EINTR EINTR
#define NGX_EAGAIN EAGAIN
#define NGX_ELOOP ELOOP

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

#define ngx_memzero(p, n) memset((p), 0, (n))
#define ngx_memset memset
#define ngx_memcmp memcmp
#define ngx_memcpy memcpy
#define ngx_strlen strlen
#define ngx_cpymem(d, s, n) ((u_char *) memcpy(d, s, n) + (n))
#define ngx_msleep(ms) usleep((useconds_t) (ms) * 1000)

/*
 * Formatting subset used by the extracted name builders: %s, %*s, %P and
 * %%.  Returns the end of the written data, or buf + size on truncation,
 * exactly like the nginx helper the production code formats with.
 */
static u_char *
ngx_snprintf(u_char *buf, size_t size, const char *fmt, ...)
{
    u_char  *p, *last;
    va_list  ap;

    p = buf;
    last = buf + size;
    va_start(ap, fmt);

    while (*fmt != '\0' && p < last) {
        if (*fmt != '%') {
            *p++ = (u_char) *fmt++;
            continue;
        }
        fmt++;
        if (*fmt == '%') {
            *p++ = '%';
            fmt++;
        } else if (*fmt == '*') {
            int         width = va_arg(ap, int);
            const char *s = va_arg(ap, const char *);
            int         n = 0;
            fmt++;
            if (*fmt == 's') {
                fmt++;
            }
            while (n < width && s[n] != '\0' && p < last) {
                *p++ = (u_char) s[n++];
            }
        } else if (*fmt == 's') {
            const char *s = va_arg(ap, const char *);
            fmt++;
            while (*s != '\0' && p < last) {
                *p++ = (u_char) *s++;
            }
        } else if (*fmt == 'P') {
            long  v = va_arg(ap, long);
            char  tmp[24];
            int   n;
            fmt++;
            n = snprintf(tmp, sizeof(tmp), "%ld", v);
            if (n > 0) {
                int i;
                for (i = 0; i < n && p < last; i++) {
                    *p++ = (u_char) tmp[i];
                }
            }
        } else if (*fmt == 'V') {
            /* ngx_str_t layout { size_t len; u_char *data; }, spelled out
             * to stay independent of where the typedef lands. */
            void    *vp = va_arg(ap, void *);
            size_t   vlen = ((size_t *) vp)[0];
            u_char  *vdata = ((u_char **) vp)[1];
            size_t   i;
            fmt++;
            for (i = 0; i < vlen && p < last; i++) {
                *p++ = vdata[i];
            }
        } else {
            *p++ = (u_char) *fmt++;
        }
    }

    va_end(ap);
    return p > last ? last : p;
}

#define NGX_MAX_PATH 4096

typedef struct ngx_log_s ngx_log_t;
struct ngx_log_s { int dummy; };
typedef struct ngx_pool_s { ngx_log_t *log; } ngx_pool_t;
typedef struct ngx_path_s { struct { size_t len; u_char *data; } name; }
    ngx_path_t;

typedef struct ngx_http_cache_purge_generation_s
    ngx_http_cache_purge_generation_t;
typedef struct ngx_http_cache_purge_persistence_s
    ngx_http_cache_purge_persistence_t;
typedef struct ngx_http_cache_purge_namespace_s
    ngx_http_cache_purge_namespace_t;

typedef struct {
    size_t  len;
    u_char *data;
} ngx_str_t;

typedef struct {
    ngx_str_t   name;
    ngx_log_t  *log;
} ngx_shm_zone_shm_t;

typedef struct {
    ngx_shm_zone_shm_t  shm;
    void               *data;
} ngx_shm_zone_t;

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

/*
 * The same libc bindings nginx uses, kept as macros so the linker's
 * --wrap interposition reaches every call in the extracted bodies.
 */
#define ngx_openat_file(dirfd, name, mode, create, access)                  \
    openat((dirfd), (const char *) (name), (mode) | (create), (access))
#define ngx_open_file(name, mode, create, access)                           \
    open((const char *) (name), (mode) | (create), (access))
#define ngx_close_file close
#define ngx_write_fd     write
#define ngx_read_fd      read
#define ngx_delete_file(p)  unlink((const char *) (p))
#define ngx_rename_file(o, n)  rename((const char *) (o), (const char *) (n))

/* Needed by bodies that also serve non-AT fallback builds. */
#define ngx_is_file(sb) S_ISREG((sb)->st_mode)
#define ngx_is_dir(sb)  S_ISDIR((sb)->st_mode)
#define ngx_file_size(sb)  (sb)->st_size
#define ngx_fd_info(fd, sb)  fstat((fd), (sb))
typedef struct stat  ngx_file_info_t;

/* snapshot_load owns its single bounded buffer through these. */
#define ngx_alloc(size, log)  malloc(size)
#define ngx_free(p)           free(p)
