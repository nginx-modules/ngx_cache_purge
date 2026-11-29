int
main(int argc, char **argv)
{
    ngx_shm_zone_t                     zone, reload_zone, other_zone;
    ngx_http_cache_purge_namespace_t   ns, reload_ns, other_ns;
    ngx_http_cache_purge_persistence_t *entry, *inherited, *other;
    ngx_log_t                          log;
    struct flock                       fl;
    struct stat                        st;
    char                               dir[512], lock[1024];
    ngx_fd_t                           dir_fd, lock_fd, probe;
    pid_t                              pid;
    int                                status;
    uint64_t                           cookie, lock_dev, lock_ino;
    static u_char                      name[] = "cache_purge_namespace:objects";
    static u_char                      reload_name[] = "cache_purge_namespace:objects";
    static u_char                      other_name[] = "cache_purge_namespace:other";

    assert(argc == 2);
    memset(&zone, 0, sizeof(zone));
    memset(&reload_zone, 0, sizeof(reload_zone));
    memset(&other_zone, 0, sizeof(other_zone));
    memset(&ns, 0, sizeof(ns));
    memset(&reload_ns, 0, sizeof(reload_ns));
    memset(&other_ns, 0, sizeof(other_ns));
    memset(&log, 0, sizeof(log));

    zone.shm.name.data = name;
    zone.shm.name.len = sizeof(name) - 1;
    reload_zone.shm.name.data = reload_name;
    reload_zone.shm.name.len = sizeof(reload_name) - 1;
    other_zone.shm.name.data = other_name;
    other_zone.shm.name.len = sizeof(other_name) - 1;
    ns.zone = &zone;
    reload_ns.zone = &reload_zone;
    other_ns.zone = &other_zone;

    /* Fresh ownership starts unverified with no descriptors. */
    entry = ngx_http_cache_purge_persistence_acquire(&ns, &log);
    assert(entry != NULL);
    assert(ns.registry == entry);
    assert(entry->phase == NGX_CACHE_PURGE_REGISTRY_NEW);
    assert(entry->state_dir_fd == NGX_INVALID_FILE);
    assert(entry->state_lock_fd == NGX_INVALID_FILE);
    assert(entry->persistent == 0 && entry->boot_dirty == 0);
    assert(entry->cookie != 0);

    /* The happy path is explicit; no phase may be skipped. */
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_NEW,
               NGX_CACHE_PURGE_REGISTRY_LOCKED) == NGX_ERROR);
    assert(entry->phase == NGX_CACHE_PURGE_REGISTRY_NEW);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_NEW,
               NGX_CACHE_PURGE_REGISTRY_ACTIVE) == NGX_ERROR);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_NEW,
               NGX_CACHE_PURGE_REGISTRY_VERIFIED) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
               NGX_CACHE_PURGE_REGISTRY_ACTIVE) == NGX_ERROR);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
               NGX_CACHE_PURGE_REGISTRY_LOCKED) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_LOCKED,
               NGX_CACHE_PURGE_REGISTRY_RELEASED) == NGX_ERROR);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_LOCKED,
               NGX_CACHE_PURGE_REGISTRY_ACTIVE) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_ACTIVE,
               NGX_CACHE_PURGE_REGISTRY_RELEASED) == NGX_ERROR);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_ACTIVE,
               NGX_CACHE_PURGE_REGISTRY_FINALIZING) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_FINALIZING,
               NGX_CACHE_PURGE_REGISTRY_RELEASED) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_RELEASED,
               NGX_CACHE_PURGE_REGISTRY_NEW) == NGX_ERROR);

    /* FAILED and POISONED are terminal sinks for any non-terminal phase. */
    assert(ngx_http_cache_purge_persistence_transition(
               entry, NGX_CACHE_PURGE_REGISTRY_RELEASED,
               NGX_CACHE_PURGE_REGISTRY_FAILED) == NGX_ERROR);
    other = ngx_http_cache_purge_persistence_acquire(&other_ns, &log);
    assert(other != NULL && other != entry);
    assert(ngx_http_cache_purge_persistence_transition(
               other, NGX_CACHE_PURGE_REGISTRY_NEW,
               NGX_CACHE_PURGE_REGISTRY_VERIFIED) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               other, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
               NGX_CACHE_PURGE_REGISTRY_LOCKED) == NGX_OK);
    assert(ngx_http_cache_purge_persistence_transition(
               other, NGX_CACHE_PURGE_REGISTRY_LOCKED,
               NGX_CACHE_PURGE_REGISTRY_FAILED) == NGX_OK);
    assert(other->phase == NGX_CACHE_PURGE_REGISTRY_FAILED);
    assert(ngx_http_cache_purge_persistence_transition(
               other, NGX_CACHE_PURGE_REGISTRY_FAILED,
               NGX_CACHE_PURGE_REGISTRY_NEW) == NGX_ERROR);

    /* A reload attaches: identity, descriptors, phase and cookie survive. */
    inherited = ngx_http_cache_purge_persistence_acquire(&reload_ns, &log);
    assert(inherited == entry);
    assert(reload_ns.registry == entry);
    assert(inherited->phase == NGX_CACHE_PURGE_REGISTRY_RELEASED);
    assert(inherited->cookie == entry->cookie);
    assert(ngx_http_cache_purge_persistence_acquire(&ns, &log) == entry);
    assert(other_ns.registry == other);

    /* Close-only abandonment with real descriptors and a live OFD lock. */
    snprintf(dir, sizeof(dir), "%s/state", argv[1]);
    snprintf(lock, sizeof(lock), "%s/state/.lock", argv[1]);
    assert(mkdir(dir, 0700) == 0);
    dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir_fd != NGX_INVALID_FILE);
    lock_fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(lock_fd != NGX_INVALID_FILE);
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    assert(fcntl(lock_fd, F_OFD_SETLK, &fl) == 0);
    assert(fstat(lock_fd, &st) == 0);
    lock_dev = (uint64_t) st.st_dev;
    lock_ino = (uint64_t) st.st_ino;

    entry->phase = NGX_CACHE_PURGE_REGISTRY_ACTIVE;
    entry->state_dir_fd = dir_fd;
    entry->state_lock_fd = lock_fd;
    entry->lock_dev = lock_dev;
    entry->lock_ino = lock_ino;
    cookie = entry->cookie;

    pid = fork();
    assert(pid != -1);
    if (pid == 0) {
        /* The forked worker/helper copy closes only its inherited fds. */
        if (ngx_http_cache_purge_persistence_abandon(&log) != NGX_OK) {
            _exit(2);
        }
        if (entry->state_dir_fd != NGX_INVALID_FILE
            || entry->state_lock_fd != NGX_INVALID_FILE)
        {
            _exit(3);
        }
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* The master keeps its own descriptors and the lock. */
    assert(entry->state_dir_fd == dir_fd);
    assert(entry->state_lock_fd == lock_fd);
    assert(fcntl(entry->state_lock_fd, F_GETFD) != -1);
    assert(fcntl(entry->state_dir_fd, F_GETFD) != -1);
    probe = open(lock, O_RDWR | O_CLOEXEC);
    assert(probe != NGX_INVALID_FILE);
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    assert(fcntl(probe, F_OFD_SETLK, &fl) == -1
           && (errno == EACCES || errno == EAGAIN));
    assert(close(probe) == 0);
    assert(entry->lock_dev == lock_dev && entry->lock_ino == lock_ino);
    assert(entry->cookie == cookie);

    /* Abandonment touched no evidence on disk. */
    assert(access(lock, F_OK) == 0);

    /* The final close releases the OFD lock: a successor may lock. */
    assert(close(entry->state_lock_fd) == 0);
    entry->state_lock_fd = NGX_INVALID_FILE;
    assert(close(entry->state_dir_fd) == 0);
    entry->state_dir_fd = NGX_INVALID_FILE;
    probe = open(lock, O_RDWR | O_CLOEXEC);
    assert(probe != NGX_INVALID_FILE);
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    assert(fcntl(probe, F_OFD_SETLK, &fl) == 0);
    assert(close(probe) == 0);

    ngx_free(entry->identity.data);
    ngx_free(entry);
    ngx_free(other->identity.data);
    ngx_free(other);
    assert(unlink(lock) == 0);
    assert(rmdir(dir) == 0);

    puts("master persistence registry identity, phases and close-only abandon checked");
    return 0;
}
