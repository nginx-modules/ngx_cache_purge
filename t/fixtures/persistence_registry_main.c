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
    reset_persistence_list();
    assert(unlink(lock) == 0);
    assert(rmdir(dir) == 0);

    /* ---- staged rollback of the real lifecycle function ---------------
     *
     * A runtime-injectable post-lock hard failure does not exist: every
     * per-namespace environment failure degrades or disables (service
     * continuity), and the boot-wide hard failures are detected before
     * the locks.  The rollback arms are therefore staged here with real
     * files and descriptors: one namespace caught post-finalize (markers
     * and epoch published) and one caught post-lock, with a pre-existing
     * dirty marker that must survive as evidence.
     */
    {
        ngx_http_cache_purge_namespace_t   st_ns;
        ngx_http_cache_purge_namespace_t   dirty_ns;
        ngx_shm_zone_t                     st_zone, dirty_zone;
        ngx_path_t                         st_path, dirty_path;
        ngx_pool_t                         st_pool, dirty_pool;
        ngx_http_cache_purge_main_conf_t   st_cmcf;
        ngx_http_cache_purge_namespace_t  *st_names[2];
        ngx_cycle_t                        st_cycle;
        struct flock                       st_fl;
        struct stat                        st_sb;
        char                               base[512];
        char                               st_dir[600], st_lock[700],
                                           st_marker[700], st_epoch[700];
        char                               dirty_dir[600], dirty_lock[700],
                                           dirty_marker[700];
        ngx_fd_t                           dfd, lfd, probe;
        static u_char                      st_name[] = "cache_purge_namespace:staged";
        static u_char                      st_nsname[] = "staged";
        static u_char                      dirty_nsname[] = "dirtykeep";
        int                                i;

        snprintf(base, sizeof(base), "%s/rollback", argv[1]);
        assert(mkdir(base, 0700) == 0);

        /* --- namespace one: caught post-finalize ---------------------- */
        snprintf(st_dir, sizeof(st_dir), "%s/staged-state", base);
        assert(mkdir(st_dir, 0755) == 0);
        memset(&st_ns, 0, sizeof(st_ns));
        memset(&st_zone, 0, sizeof(st_zone));
        memset(&st_path, 0, sizeof(st_path));
        memset(&st_pool, 0, sizeof(st_pool));
        st_zone.shm.name.data = st_name;
        st_zone.shm.name.len = sizeof(st_name) - 1;
        st_path.name.data = (u_char *) st_dir;
        st_path.name.len = strlen(st_dir);
        st_pool.log = &log;
        st_ns.name.data = st_nsname;
        st_ns.name.len = sizeof(st_nsname) - 1;
        st_ns.zone = &st_zone;
        st_ns.state_path = &st_path;
        st_ns.pool = &st_pool;
        assert(ngx_http_cache_purge_persistence_acquire(&st_ns, &log)
               != NULL);

        dfd = open(st_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        assert(dfd != NGX_INVALID_FILE);
        st_ns.registry->state_dir_fd = dfd;
        assert(fstat(dfd, &st_sb) == 0);
        st_ns.registry->dev = (uint64_t) st_sb.st_dev;
        st_ns.registry->ino = (uint64_t) st_sb.st_ino;
        st_ns.registry->dir_mode = 0755;
        st_ns.registry->dir_mode_changed = 1;

        snprintf(st_lock, sizeof(st_lock), "%s/.lock", st_dir);
        lfd = open(st_lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        assert(lfd != NGX_INVALID_FILE);
        memset(&st_fl, 0, sizeof(st_fl));
        st_fl.l_type = F_WRLCK;
        st_fl.l_whence = SEEK_SET;
        assert(fcntl(lfd, F_OFD_SETLK, &st_fl) == 0);
        assert(fstat(lfd, &st_sb) == 0);
        st_ns.registry->lock_created = 1;
        st_ns.registry->lock_dev = (uint64_t) st_sb.st_dev;
        st_ns.registry->lock_ino = (uint64_t) st_sb.st_ino;
        st_ns.registry->state_lock_fd = lfd;
        assert(ngx_http_cache_purge_persistence_transition(
                   st_ns.registry, NGX_CACHE_PURGE_REGISTRY_NEW,
                   NGX_CACHE_PURGE_REGISTRY_VERIFIED) == NGX_OK);
        assert(ngx_http_cache_purge_persistence_transition(
                   st_ns.registry, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
                   NGX_CACHE_PURGE_REGISTRY_LOCKED) == NGX_OK);

        assert(ngx_http_cache_purge_running_create(&st_ns) == NGX_OK);
        snprintf(st_marker, sizeof(st_marker), "%s/%s.running", st_dir,
                 "737461676564");
        assert(access(st_marker, F_OK) == 0);

        snprintf(st_epoch, sizeof(st_epoch), "%s/1234567890", st_dir);
        probe = open(st_epoch, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        assert(probe != NGX_INVALID_FILE);
        assert(close(probe) == 0);
        st_ns.registry->epoch_created = 1;
        memcpy(st_ns.registry->epoch_name, "1234567890", 10);
        st_ns.registry->epoch_name[10] = '\0';

        /* --- namespace two: caught post-lock with dirty evidence ------ */
        snprintf(dirty_dir, sizeof(dirty_dir), "%s/dirty-state", base);
        assert(mkdir(dirty_dir, 0700) == 0);
        memset(&dirty_ns, 0, sizeof(dirty_ns));
        memset(&dirty_zone, 0, sizeof(dirty_zone));
        memset(&dirty_path, 0, sizeof(dirty_path));
        memset(&dirty_pool, 0, sizeof(dirty_pool));
        dirty_zone.shm.name.data = (u_char *) "cache_purge_namespace:dirty";
        dirty_zone.shm.name.len = sizeof("cache_purge_namespace:dirty") - 1;
        dirty_path.name.data = (u_char *) dirty_dir;
        dirty_path.name.len = strlen(dirty_dir);
        dirty_pool.log = &log;
        dirty_ns.name.data = dirty_nsname;
        dirty_ns.name.len = sizeof(dirty_nsname) - 1;
        dirty_ns.zone = &dirty_zone;
        dirty_ns.state_path = &dirty_path;
        dirty_ns.pool = &dirty_pool;
        assert(ngx_http_cache_purge_persistence_acquire(&dirty_ns, &log)
               != NULL);
        dfd = open(dirty_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        assert(dfd != NGX_INVALID_FILE);
        dirty_ns.registry->state_dir_fd = dfd;
        snprintf(dirty_lock, sizeof(dirty_lock), "%s/.lock", dirty_dir);
        lfd = open(dirty_lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        assert(lfd != NGX_INVALID_FILE);
        memset(&st_fl, 0, sizeof(st_fl));
        st_fl.l_type = F_WRLCK;
        st_fl.l_whence = SEEK_SET;
        assert(fcntl(lfd, F_OFD_SETLK, &st_fl) == 0);
        assert(fstat(lfd, &st_sb) == 0);
        dirty_ns.registry->lock_created = 1;
        dirty_ns.registry->lock_dev = (uint64_t) st_sb.st_dev;
        dirty_ns.registry->lock_ino = (uint64_t) st_sb.st_ino;
        dirty_ns.registry->state_lock_fd = lfd;
        assert(ngx_http_cache_purge_persistence_transition(
                   dirty_ns.registry, NGX_CACHE_PURGE_REGISTRY_NEW,
                   NGX_CACHE_PURGE_REGISTRY_VERIFIED) == NGX_OK);
        assert(ngx_http_cache_purge_persistence_transition(
                   dirty_ns.registry, NGX_CACHE_PURGE_REGISTRY_VERIFIED,
                   NGX_CACHE_PURGE_REGISTRY_LOCKED) == NGX_OK);
        /* A previous crash left this namespace dirty; boot recreated the
         * marker before failing. */
        dirty_ns.registry->boot_dirty = 1;
        assert(ngx_http_cache_purge_running_create(&dirty_ns) == NGX_OK);
        snprintf(dirty_marker, sizeof(dirty_marker), "%s/%s.running",
                 dirty_dir, "64697274796b656570");
        assert(access(dirty_marker, F_OK) == 0);

        /* Roll back in reverse order over both staged namespaces. */
        st_names[0] = &st_ns;
        st_names[1] = &dirty_ns;
        memset(&st_cmcf, 0, sizeof(st_cmcf));
        st_cmcf.namespaces.elts = st_names;
        st_cmcf.namespaces.nelts = 2;
        memset(&st_cycle, 0, sizeof(st_cycle));
        st_cycle.cmcf = &st_cmcf;
        ngx_http_cache_purge_generation_rollback(&st_cycle);

        /* Post-finalize namespace: every artifact this boot created is
         * gone, the directory mode is restored, the lock is released and
         * the registry records FAILED. */
        assert(access(st_marker, F_OK) == -1 && errno == ENOENT);
        assert(access(st_epoch, F_OK) == -1 && errno == ENOENT);
        assert(access(st_lock, F_OK) == -1 && errno == ENOENT);
        assert(stat(st_dir, &st_sb) == 0);
        assert((st_sb.st_mode & 0777) == 0755);
        assert(st_ns.registry->state_dir_fd == NGX_INVALID_FILE);
        assert(st_ns.registry->state_lock_fd == NGX_INVALID_FILE);
        assert(st_ns.registry->phase == NGX_CACHE_PURGE_REGISTRY_FAILED);
        probe = open(st_lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        assert(probe != NGX_INVALID_FILE);
        memset(&st_fl, 0, sizeof(st_fl));
        st_fl.l_type = F_WRLCK;
        st_fl.l_whence = SEEK_SET;
        assert(fcntl(probe, F_OFD_SETLK, &st_fl) == 0);
        assert(close(probe) == 0);
        assert(unlink(st_lock) == 0);

        /* Post-lock namespace with dirty evidence: the lock is released
         * and the registry failed, but the dirty marker survives. */
        assert(access(dirty_marker, F_OK) == 0);
        assert(access(dirty_lock, F_OK) == -1 && errno == ENOENT);
        assert(dirty_ns.registry->state_dir_fd == NGX_INVALID_FILE);
        assert(dirty_ns.registry->state_lock_fd == NGX_INVALID_FILE);
        assert(dirty_ns.registry->phase == NGX_CACHE_PURGE_REGISTRY_FAILED);
        probe = open(dirty_lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        assert(probe != NGX_INVALID_FILE);
        memset(&st_fl, 0, sizeof(st_fl));
        st_fl.l_type = F_WRLCK;
        st_fl.l_whence = SEEK_SET;
        assert(fcntl(probe, F_OFD_SETLK, &st_fl) == 0);
        assert(close(probe) == 0);

        for (i = (int) st_cmcf.namespaces.nelts - 1; i >= 0; i--) {
            ngx_http_cache_purge_persistence_t  *reg =
                st_names[i]->registry;
            ngx_free(reg->identity.data);
            ngx_free(reg);
        }
        assert(unlink(dirty_marker) == 0);
        assert(unlink(dirty_lock) == 0);
        assert(rmdir(dirty_dir) == 0);
        assert(rmdir(st_dir) == 0);
        assert(rmdir(base) == 0);
    }

    puts("master persistence registry identity, phases, close-only abandon "
         "and staged rollback checked");
    return 0;
}
