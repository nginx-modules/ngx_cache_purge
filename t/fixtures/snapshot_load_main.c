/*
 * Fault injection for the boot-time snapshot load, built by
 * native_helpers.t: the shim, the namespace and registry structs and the
 * extracted production bodies precede this file.  Every wrapper counts
 * its calls and only the armed mode fails, so each scenario asserts both
 * the honest hit and the bounded-buffer/descriptor cleanup.
 */

static int count_read, count_fstat, count_fstat64, count_close;
static int count_snap_open;
static int inject_mode;   /* 0 none, 1 fstat, 2 read, 3 short read */
static int short_read_done;
static int tracked_fd = -1;

ssize_t __real_read(int, void *, size_t);
int __real_fstat(int, struct stat *);
int __real_fstat64(int, struct stat64 *);
int __real_close(int);
int __real_openat(int, const char *, int, ...);
#if defined(__GLIBC__) && __GLIBC__ == 2 && __GLIBC_MINOR__ < 33
int __real___fxstat(int, int, struct stat *);
int __real___fxstat64(int, int, struct stat64 *);
#endif

ssize_t
__wrap_read(int fd, void *buf, size_t count)
{
    count_read++;
    if (fd == tracked_fd && inject_mode == 2) {
        errno = EIO;
        return -1;
    }
    if (fd == tracked_fd && inject_mode == 3) {
        /* One byte of progress, then a premature end of file. */
        if (!short_read_done) {
            short_read_done = 1;
            ((char *) buf)[0] = 0x5A;
            return 1;
        }
        return 0;
    }
    return __real_read(fd, buf, count);
}

/* One decision for every fstat entry point: fail the tracked descriptor
 * in the armed mode, pass everything else through. */
static int
fstat_armed(int fd)
{
    if (fd == tracked_fd && inject_mode == 1) {
        errno = EIO;
        return 1;
    }
    return 0;
}

int
__wrap_fstat(int fd, struct stat *sb)
{
    count_fstat++;
    return fstat_armed(fd) ? -1 : __real_fstat(fd, sb);
}

int
__wrap_fstat64(int fd, struct stat64 *sb)
{
    count_fstat64++;
    return fstat_armed(fd) ? -1 : __real_fstat64(fd, sb);
}

#if defined(__GLIBC__) && __GLIBC__ == 2 && __GLIBC_MINOR__ < 33
/*
 * glibc before 2.33 defines fstat and fstat64 as inline wrappers around the
 * versioned __fxstat entry points and exports no fstat of its own, so a build
 * there never references fstat and --wrap=fstat sees nothing. These wrappers
 * are its way in. They must not go back through __real_fstat: on such a glibc
 * that is the compiler's copy of the inline wrapper, which calls __fxstat
 * again and would re-enter this wrapper without end.
 */
int
__wrap___fxstat(int ver, int fd, struct stat *sb)
{
    count_fstat++;
    return fstat_armed(fd) ? -1 : __real___fxstat(ver, fd, sb);
}

int
__wrap___fxstat64(int ver, int fd, struct stat64 *sb)
{
    count_fstat64++;
    return fstat_armed(fd) ? -1 : __real___fxstat64(ver, fd, sb);
}
#endif

int
__wrap_close(int fd)
{
    count_close++;
    if (fd == tracked_fd) {
        tracked_fd = -1;
    }
    return __real_close(fd);
}

int
__wrap_openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int    fd;

    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    fd = __real_openat(dirfd, path, flags, mode);
    if (fd >= 0 && strstr(path, ".state") != NULL && !(flags & O_EXCL)) {
        tracked_fd = fd;
        count_snap_open++;
    }
    return fd;
}

static ngx_http_cache_purge_namespace_t   fixture_ns;
static ngx_shm_zone_t                     fixture_zone;
static ngx_http_cache_purge_persistence_t fixture_registry;
static ngx_pool_t                         fixture_pool;
static ngx_log_t                          fixture_log;
static ngx_path_t                         fixture_path;

/* A committed-size image; the loader does not validate the body, it only
 * bounds, reads and returns the exact bytes. */
static const u_char fixture_image[] = {
    'N', 'C', 'P', 'G', 0, 0, 0, 2,          /* magic, version */
    0, 0, 0, 7,                               /* namespace length */
    0, 0, 0, 1,                               /* rule count */
    0, 0, 0, 0, 0, 0, 0, 0,                   /* reserved */
    '0', '0', '0', '0', '0', '0', '0', '0', '1', '0',  /* epoch */
    0, 0, 0, 0, 0, 0,                         /* reserved */
    0, 0, 0, 0, 0, 0, 0, 1,                   /* baseline */
    0, 0, 0, 0, 0, 0, 0, 2,                   /* serial */
    0x14, 0x47, 0x9d, 0xe4,                   /* CRC32 */
    0, 0, 0, 0,                               /* reserved */
    'o', 'b', 'j', 'e', 'c', 't', 's',
    0,                                        /* exact */
    0, 11,                                    /* key length */
    0, 0, 0, 0, 0, 0, 0, 2,                   /* generation */
    '/', 'c', 'a', 'c', 'h', 'e', '/', 'w', 'a', 'r', 'm'
};

int main(int argc, char **argv)
{
    char       dir[1100], rel[96], path[1300];
    u_char    *out;
    size_t      out_len;
    ngx_int_t   rc;
    int         opens_before;

    assert(argc == 2);
    snprintf(dir, sizeof(dir), "%s/load", argv[1]);
    if (mkdir(dir, 0700) == -1) {
        assert(errno == EEXIST);
    }

    memset(&fixture_ns, 0, sizeof(fixture_ns));
    fixture_ns.name.len = 7;
    fixture_ns.name.data = (u_char *) "objects";
    memset(&fixture_zone, 0, sizeof(fixture_zone));
    fixture_ns.zone = &fixture_zone;
    fixture_ns.pool = &fixture_pool;
    fixture_pool.log = &fixture_log;
    memset(&fixture_path, 0, sizeof(fixture_path));
    fixture_path.name.data = (u_char *) dir;
    fixture_path.name.len = strlen(dir);
    fixture_ns.state_path = &fixture_path;
    memset(&fixture_registry, 0, sizeof(fixture_registry));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    fixture_ns.registry = &fixture_registry;

    assert(ngx_http_cache_purge_state_name(&fixture_ns, "state", 0,
                                           (u_char *) rel, sizeof(rel))
           == NGX_OK);
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    {
        int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        assert(wfd >= 0);
        assert(write(wfd, fixture_image, sizeof(fixture_image))
               == (ssize_t) sizeof(fixture_image));
        assert(close(wfd) == 0);
    }

    /* A healthy load: exact bytes, bounded buffer, descriptor closed. */
    out = NULL;
    out_len = 0;
    opens_before = count_snap_open;
    rc = ngx_http_cache_purge_snapshot_load(&fixture_ns, &out, &out_len);
    assert(rc == NGX_OK);
    assert(out != NULL && out_len == sizeof(fixture_image));
    assert(memcmp(out, fixture_image, sizeof(fixture_image)) == 0);
    assert(count_snap_open == opens_before + 1);
    assert(count_fstat >= 1 && count_read >= 1);
    assert(count_close >= 1);
    assert(tracked_fd == -1);   /* closed by the loader */
    free(out);
    puts("healthy load: exact bytes, bounded buffer, descriptor closed");

    /* fstat/fstat64 failure: refused, nothing escapes, descriptor closed. */
    inject_mode = 1;
    count_fstat = count_fstat64 = 0;
    out = (u_char *) 1;
    out_len = 99;
    opens_before = count_snap_open;
    rc = ngx_http_cache_purge_snapshot_load(&fixture_ns, &out, &out_len);
    assert(rc == NGX_DECLINED);
    assert(out == NULL && out_len == 0);
    assert(count_fstat + count_fstat64 >= 1);
    assert(count_snap_open == opens_before + 1);
    assert(tracked_fd == -1);
    inject_mode = 0;
    puts("fstat fault: refused with a hit, no buffer, descriptor closed");

    /* read failure: refused, no partial buffer, descriptor closed. */
    inject_mode = 2;
    count_read = 0;
    out = (u_char *) 1;
    out_len = 99;
    rc = ngx_http_cache_purge_snapshot_load(&fixture_ns, &out, &out_len);
    assert(rc == NGX_DECLINED);
    assert(out == NULL && out_len == 0);
    assert(count_read >= 1);
    assert(tracked_fd == -1);
    inject_mode = 0;
    puts("read fault: refused with a hit, no partial buffer, descriptor closed");

    /* short read: one byte then EOF never satisfies the exact length. */
    inject_mode = 3;
    short_read_done = 0;
    out = (u_char *) 1;
    out_len = 99;
    rc = ngx_http_cache_purge_snapshot_load(&fixture_ns, &out, &out_len);
    assert(rc == NGX_DECLINED);
    assert(out == NULL && out_len == 0);
    assert(tracked_fd == -1);
    inject_mode = 0;
    puts("short read: refused, no partial buffer, descriptor closed");

    assert(close(fixture_registry.state_dir_fd) == 0);
    puts("snapshot load fault-injection windows checked");
    return 0;
}
