#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef unsigned char u_char;
typedef unsigned long ngx_uint_t;
typedef long ngx_int_t;
typedef long ngx_flag_t;
typedef int ngx_err_t;
typedef int ngx_fd_t;
typedef struct stat ngx_file_info_t;
typedef struct { ngx_fd_t root; ngx_fd_t level[256]; } ngx_http_cache_purge_index_cursor_t;

#define ngx_inline inline
#define NGX_OK 0
#define NGX_ERROR -1
#define NGX_AGAIN -2
#define NGX_DECLINED -5
#define NGX_ABORT -6
#define NGX_FILE_ERROR -1
#define NGX_INVALID_FILE -1
#define NGX_HAVE_OPENAT 1
#define NGX_FILE_RDONLY O_RDONLY
#define NGX_FILE_NONBLOCK O_NONBLOCK
#define NGX_FILE_NOFOLLOW O_NOFOLLOW
#define NGX_FILE_OPEN 0
#define NGX_ENOENT ENOENT
#define NGX_ELOOP ELOOP
#define NGX_EMLINK EMLINK
#define NGX_ENOTDIR ENOTDIR
#define NGX_EISDIR EISDIR
#define NGX_EPERM EPERM
#define NGX_EMFILE EMFILE
#define NGX_ENFILE ENFILE
#define ngx_errno errno
#define ngx_set_errno(n) (errno = (n))
#define ngx_strchr(s, c) strchr((const char *) (s), c)
#define ngx_open_file_n "open()"
#define ngx_openat_file_n "openat()"
#define ngx_link_info_n "lstat()"
#define ngx_delete_file_n "unlink()"
#define ngx_file_at_info(fd, name, info, flags) fstatat(fd, (char *) (name), info, flags)
#define ngx_link_info(p, s) lstat((char *) (p), s)
#define ngx_delete_file(p) unlink((char *) (p))
#define ngx_is_dir(s) S_ISDIR((s)->st_mode)
#define ngx_is_file(s) S_ISREG((s)->st_mode)
#define ngx_is_link(s) S_ISLNK((s)->st_mode)
#define ngx_open_file(name, mode, create, access) \
    test_open(AT_FDCWD, name, (mode) | (create))
#define ngx_openat_file(fd, name, mode, create, access) \
    test_open(fd, name, (mode) | (create))
#define ngx_close_file test_close

static unsigned held;

#if (NGX_CACHE_PURGE_HAVE_AT)
static unsigned limit = UINT_MAX;

static ngx_int_t
ngx_hextoi(u_char *line, size_t n)
{
    char digits[3] = { 0 };

    assert(n == 1 || n == 2);
    memcpy(digits, line, n);

    return strtol(digits, NULL, 16);
}

static int
test_open(int dir, u_char *name, int flags)
{
    int fd;

    if (held == limit) {
        errno = EMFILE;
        return -1;
    }

    fd = openat(dir, (char *) name, flags);
    held += fd != -1;

    return fd;
}

static int
test_close(int fd)
{
    assert(held != 0);
    held--;

    return close(fd);
}
#endif

