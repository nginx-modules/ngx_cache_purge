/*
 * Syscall fault injection for the snapshot publication windows, built by
 * native_helpers.t: the shim, the namespace and registry structs and the
 * extracted production bodies precede this file.  Every wrapper below is
 * honest about its counts: an injection fires exactly when its armed
 * condition matches, and the scenario asserts both the counts and the
 * on-disk outcome of its window.
 */
#include <dirent.h>

static int count_openat, count_write, count_fsync, count_close;
static int count_renameat, count_unlinkat;
static int inject_openat_errno;    /* every openat fails with this */
static int inject_openat_eexist_n; /* the first N openat calls get EEXIST */
static int inject_write_fd;        /* write fails on this fd while armed */
static int inject_zero_fd;         /* write makes zero progress, errno untouched */
static int inject_short_zero_fd;   /* one byte of progress, then zero */
static int short_zero_done;
static int inject_close_fd;        /* close fails on this fd while armed */
static int inject_fsync_fd;        /* fsync fails on this fd while armed */
static int inject_renameat;        /* every renameat fails with EIO */
static int captured_create_flags;
static mode_t captured_create_mode;
static int publish_fd = -1;

int __real_openat(int, const char *, int, ...);
int __real_write(int, const void *, size_t);
ssize_t __real_read(int, void *, size_t);
int __real_fsync(int);
int __real_close(int);
int __real_renameat(int, const char *, int, const char *);
int __real_unlinkat(int, const char *, int);

ssize_t
__wrap_read(int fd, void *buf, size_t count)
{
    return __real_read(fd, buf, count);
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

    count_openat++;
    if (inject_openat_errno) {
        errno = inject_openat_errno;
        return -1;
    }
    if (inject_openat_eexist_n > 0 && count_openat <= inject_openat_eexist_n) {
        errno = EEXIST;
        return -1;
    }

    fd = __real_openat(dirfd, path, flags, mode);
    if (fd >= 0 && (flags & O_EXCL)) {
        captured_create_flags = flags;
        captured_create_mode = mode;
        publish_fd = fd;
    }
    return fd;
}

ssize_t
__wrap_write(int fd, const void *buf, size_t count)
{
    count_write++;
    if (inject_zero_fd >= 0 && fd == inject_zero_fd) {
        errno = 0;
        return 0;
    }
    if (inject_short_zero_fd >= 0 && fd == inject_short_zero_fd) {
        if (!short_zero_done) {
            short_zero_done = 1;
            return 1;
        }
        errno = 0;
        return 0;
    }
    if (inject_write_fd >= 0 && fd == inject_write_fd) {
        errno = EIO;
        return -1;
    }
    return __real_write(fd, buf, count);
}

int
__wrap_fsync(int fd)
{
    count_fsync++;
    if (inject_fsync_fd >= 0 && fd == inject_fsync_fd) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

int
__wrap_close(int fd)
{
    count_close++;
    if (inject_close_fd >= 0 && fd == inject_close_fd) {
        errno = EIO;
        return -1;
    }
    return __real_close(fd);
}

int
__wrap_renameat(int oldfd, const char *oldp, int newfd, const char *newp)
{
    count_renameat++;
    if (inject_renameat) {
        errno = EIO;
        return -1;
    }
    return __real_renameat(oldfd, oldp, newfd, newp);
}

int
__wrap_unlinkat(int dirfd, const char *path, int flags)
{
    count_unlinkat++;
    return __real_unlinkat(dirfd, path, flags);
}

/* --- scenario harness -------------------------------------------------- */

static ngx_http_cache_purge_namespace_t  fixture_ns;
static ngx_shm_zone_t                    fixture_zone;
static ngx_http_cache_purge_persistence_t fixture_registry;
static ngx_pool_t                        fixture_pool;
static ngx_log_t                         fixture_log;
static ngx_path_t                        fixture_path;

static char  work_root[1024];
static int   scenario_index;

static void
scenario_dir(char *out, size_t size)
{
    int n;

    n = snprintf(out, size, "%s/pub-%d", work_root, scenario_index++);
    assert(n > 0 && (size_t) n < size);
    if (mkdir(out, 0700) == -1) {
        assert(errno == EEXIST);
    }
}

static void
reset_counters(void)
{
    count_openat = count_write = count_fsync = count_close = 0;
    count_renameat = count_unlinkat = 0;
    inject_openat_errno = 0;
    inject_openat_eexist_n = 0;
    inject_write_fd = -1;
    inject_zero_fd = -1;
    inject_short_zero_fd = -1;
    short_zero_done = 0;
    inject_close_fd = -1;
    inject_fsync_fd = -1;
    inject_renameat = 0;
    captured_create_flags = 0;
    captured_create_mode = 0;
    publish_fd = -1;
    fixture_log_count = 0;
}

static int
dir_has_tmp(const char *dir)
{
    DIR           *d;
    struct dirent *e;
    int            found;

    d = opendir(dir);
    assert(d != NULL);
    found = 0;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n > 4 && memcmp(e->d_name + n - 4, ".tmp", 4) == 0) {
            found = 1;
        }
    }
    closedir(d);
    return found;
}

/* Mirrors the anchored publication flow of generation_persist_locked. */
static ngx_int_t
publish(const char *dir, u_char *name, size_t name_size, u_char *tmpname,
    size_t tmp_size, u_char *buf, size_t len)
{
    ngx_fd_t  fd;
    ngx_int_t rc;

    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    fixture_ns.registry = &fixture_registry;

    assert(ngx_http_cache_purge_state_name(&fixture_ns, "state", 0, name,
                                           name_size)
           == NGX_OK);

    fd = ngx_http_cache_purge_state_tmp_create(&fixture_ns, tmpname, tmp_size);
    if (fd == NGX_INVALID_FILE) {
        return NGX_ERROR;
    }

    rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, fd, buf, len);
    if (rc != NGX_OK) {
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
        return NGX_ERROR;
    }

    rc = ngx_http_cache_purge_state_tmp_install(&fixture_ns, tmpname, name);
    if (rc != NGX_OK) {
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
    }

    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    return rc;
}

static void
read_exact(const char *path, u_char *buf, size_t len)
{
    int     fd;
    ssize_t n;

    fd = __real_openat(AT_FDCWD, path, O_RDONLY);
    assert(fd >= 0);
    n = __real_read(fd, buf, len);
    assert(n == (ssize_t) len);
    assert(__real_read(fd, buf, 1) == 0);
    assert(__real_close(fd) == 0);
}

static void
assert_tmp_name_format(const u_char *tmpname)
{
    static const char  token[] = "696d61676573";  /* hex of "images" */
    size_t             len, i;

    len = strlen((const char *) tmpname);
    assert(len == sizeof(token) - 1 + 1 + 16 + 1 + 3);
    assert(memcmp(tmpname, token, sizeof(token) - 1) == 0);
    assert(tmpname[sizeof(token) - 1] == '.');
    for (i = 0; i < 16; i++) {
        char c = (char) tmpname[sizeof(token) + i];
        assert((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
    assert(tmpname[sizeof(token) + 16] == '.');
    assert(memcmp(tmpname + sizeof(token) + 17, "tmp", 3) == 0);
}

int main(int argc, char **argv)
{
    u_char   name[96], tmpname[128], buf[4096], readback[4096];
    char     dir[1100], path[1300];
    struct stat sb;
    ngx_int_t rc;

    assert(argc == 2);
    snprintf(work_root, sizeof(work_root), "%s", argv[1]);

    memset(&fixture_ns, 0, sizeof(fixture_ns));
    fixture_ns.name.len = 6;
    fixture_ns.name.data = (u_char *) "images";
    memset(&fixture_zone, 0, sizeof(fixture_zone));
    fixture_ns.zone = &fixture_zone;
    fixture_ns.pool = &fixture_pool;
    fixture_pool.log = &fixture_log;
    memset(&fixture_path, 0, sizeof(fixture_path));
    fixture_path.name.data = (u_char *) "/unused";
    fixture_path.name.len = 7;
    fixture_ns.state_path = &fixture_path;
    memset(&fixture_registry, 0, sizeof(fixture_registry));
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    fixture_ns.registry = &fixture_registry;

    memset(buf, 0x5A, sizeof(buf));

    /* 1. Happy path: exclusive unpredictable creation, ordered write,
     * file fsync, checked close, rename and directory fsync leave the
     * exact bytes at owner-only mode and nothing behind. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    rc = publish(dir, name, sizeof(name), tmpname, sizeof(tmpname),
                 buf, sizeof(buf));
    assert(rc == NGX_OK);
    assert_tmp_name_format(tmpname);
    assert(captured_create_flags & O_EXCL);
    assert(captured_create_flags & O_NOFOLLOW);
    assert(captured_create_flags & O_WRONLY);
    assert(captured_create_mode == 0600);
    assert(count_openat >= 1 && count_write >= 1 && count_fsync == 2);
    assert(count_renameat == 1 && count_unlinkat == 0);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(stat(path, &sb) == 0);
    assert((sb.st_mode & 0777) == 0600);
    read_exact(path, readback, sizeof(readback));
    assert(memcmp(readback, buf, sizeof(buf)) == 0);
    assert(!dir_has_tmp(dir));
    puts("1 happy publication: exact bytes, owner-only mode, no leftovers");

    /* 2. An exclusive-create failure (here EMFILE) fails the publication
     * without pre-unlinking anything and without touching the target. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    inject_openat_errno = EMFILE;
    rc = publish(dir, name, sizeof(name), tmpname, sizeof(tmpname),
                 buf, sizeof(buf));
    assert(rc == NGX_ERROR && errno == EMFILE);
    assert(count_unlinkat == 0);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(stat(path, &sb) == -1 && errno == ENOENT);
    puts("2 exclusive-create failure never pre-unlinks and touches nothing");

    /* 3. EEXIST collisions only draw fresh names; the publish proceeds
     * once a fresh name is accepted. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    inject_openat_eexist_n = 3;
    rc = publish(dir, name, sizeof(name), tmpname, sizeof(tmpname),
                 buf, sizeof(buf));
    assert(rc == NGX_OK);
    assert(count_openat == 4 && count_renameat == 1 && count_unlinkat == 0);
    puts("3 EEXIST collisions retry with fresh names");

    /* 4. A failed write: the temporary file is removed, the target never
     * exists, and the failure is reported.  The wrapper records the
     * publish fd at creation, so arm the write failure once the
     * descriptor exists and drive the commit directly. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        inject_write_fd = publish_fd;
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_ERROR);
        assert(count_write == 1);
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
        assert(count_unlinkat == 1);
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        assert(stat(path, &sb) == -1 && errno == ENOENT);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    inject_write_fd = -1;
    assert(!dir_has_tmp(dir));
    puts("4 failed write removes the temporary and never creates the target");

    /* 5. A failed file fsync reports the error and leaves no target. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        inject_fsync_fd = publish_fd;
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_ERROR);
        assert(count_fsync == 1);
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        assert(stat(path, &sb) == -1 && errno == ENOENT);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    assert(!dir_has_tmp(dir));
    puts("5 failed file fsync reports the error and leaves no target");

    /* 6. A failed close reports the error, the descriptor really stays
     * open, and the caller's cleanup still removes the temporary. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        inject_close_fd = publish_fd;
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_ERROR);
        assert(count_write == 1 && count_fsync == 1);
        assert(fcntl(probe, F_GETFD) != -1);  /* still open: honest close */
        assert(__real_close(probe) == 0);
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    assert(!dir_has_tmp(dir));
    puts("6 failed close keeps the descriptor open and still cleans up");

    /* 7. A failed rename: the target never appears and the temporary is
     * removed by the caller, so nothing half-published survives. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    inject_renameat = 1;
    rc = publish(dir, name, sizeof(name), tmpname, sizeof(tmpname),
                 buf, sizeof(buf));
    assert(rc == NGX_ERROR);
    assert(count_renameat == 1 && count_unlinkat == 1);
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(stat(path, &sb) == -1 && errno == ENOENT);
    assert(!dir_has_tmp(dir));
    puts("7 failed rename leaves neither target nor temporary behind");

    /* 8. A failed directory fsync after a successful rename: the error is
     * reported, but the authentic committed bytes stay in place and are
     * never deleted as a shortcut. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    assert(ngx_http_cache_purge_state_name(&fixture_ns, "state", 0, name,
                                           sizeof(name))
           == NGX_OK);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_OK);
        inject_fsync_fd = fixture_registry.state_dir_fd;
        rc = ngx_http_cache_purge_state_tmp_install(&fixture_ns, tmpname,
                                                    name);
        assert(rc == NGX_ERROR);
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        assert(stat(path, &sb) == 0);
        read_exact(path, readback, sizeof(readback));
        assert(memcmp(readback, buf, sizeof(buf)) == 0);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    assert(!dir_has_tmp(dir));
    puts("8 failed directory fsync keeps the authentic committed bytes");

    /* 9. A zero-progress first write: the commit must hard-fail with a
     * deterministic EIO even though the write set no errno; the temporary
     * is removed and the target never appears. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        errno = 0;
        inject_zero_fd = publish_fd;
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_ERROR && errno == EIO);
        assert(count_write == 1);
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        assert(stat(path, &sb) == -1 && errno == ENOENT);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    inject_zero_fd = -1;
    assert(!dir_has_tmp(dir));
    puts("9 zero-progress write hard-fails with EIO and publishes nothing");

    /* 10. One byte of progress followed by a stuck zero-progress write:
     * still a hard failure, never a truncated publication. */
    reset_counters();
    scenario_dir(dir, sizeof(dir));
    fixture_registry.state_dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fixture_registry.state_dir_fd >= 0);
    {
        ngx_fd_t probe = ngx_http_cache_purge_state_tmp_create(
                             &fixture_ns, tmpname, sizeof(tmpname));
        assert(probe != NGX_INVALID_FILE);
        errno = 0;
        inject_short_zero_fd = publish_fd;
        rc = ngx_http_cache_purge_state_tmp_commit(&fixture_ns, probe,
                                                   buf, sizeof(buf));
        assert(rc == NGX_ERROR && errno == EIO);
        assert(count_write == 2);
        (void) ngx_http_cache_purge_state_unlink(&fixture_ns, tmpname);
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        assert(stat(path, &sb) == -1 && errno == ENOENT);
    }
    (void) __real_close(fixture_registry.state_dir_fd);
    fixture_registry.state_dir_fd = NGX_INVALID_FILE;
    inject_short_zero_fd = -1;
    assert(!dir_has_tmp(dir));
    puts("10 short write followed by zero progress hard-fails with EIO");

    puts("snapshot publication fault-injection windows checked");
    return 0;
}
