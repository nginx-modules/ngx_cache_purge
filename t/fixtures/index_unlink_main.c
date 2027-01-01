static ngx_http_cache_purge_index_cursor_t sweep;
static char root[] = "index-unlink-XXXXXX";

static void
write_path(char path[PATH_MAX], const char *name)
{
    assert(snprintf(path, PATH_MAX, "%s/%s", root, name) < PATH_MAX);
}

static const char *
below(const char *name)
{
    static char path[PATH_MAX];

    write_path(path, name);

    return path;
}

static void
store(const char *name)
{
    char path[PATH_MAX], *p;
    int fd;

    write_path(path, name);
    for (p = strchr(path, '/') + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = '\0';
        assert(mkdir(path, 0700) == 0 || errno == EEXIST);
        *p = '/';
    }
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd != -1 && close(fd) == 0);
}

static ngx_int_t
delete(const char *name)
{
    char path[PATH_MAX];
    const char *failed;
    ngx_int_t rc;

    write_path(path, name);
    rc = ngx_http_cache_purge_index_unlink(&sweep, (u_char *) path, strlen(root),
                                          &failed);
    assert(strcmp(path, below(name)) == 0);

    return rc;
}

static int
exists(const char *name)
{
    struct stat info;

    return lstat(below(name), &info) == 0;
}

int
main(void)
{
    static const char *layouts[][3] = {
        { "1", "2", "3" },
        { "a/1", "a/2", "a/3" },
        { "bc/1", "bc/2", "bc/3" },
        { "d/ef/1", "d/ef/2", "d/ef/3" },
        { "0/12/3/1", "0/12/3/2", "0/12/3/3" },
    };
    char command[PATH_MAX];
    unsigned i;

    assert(mkdtemp(root) != NULL);
    ngx_http_cache_purge_index_sweep_open(&sweep);

    for (i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        store(layouts[i][0]);
        store(layouts[i][1]);
        assert(delete(layouts[i][0]) == NGX_OK && !exists(layouts[i][0]));
        assert(delete(layouts[i][0]) == NGX_DECLINED);
        assert(delete(layouts[i][1]) == NGX_OK && !exists(layouts[i][1]));

        /* The directories are replaced while the sweep holds them. */
        store(layouts[i][1]);
        assert(delete(layouts[i][1]) == NGX_OK);
        assert(snprintf(command, sizeof(command), "rm -r '%s'", root) > 0);
        assert(system(command) == 0 && mkdir(root, 0700) == 0);
        store(layouts[i][2]);
        assert(delete(layouts[i][2]) == NGX_OK && !exists(layouts[i][2]));
    }

    assert(delete("7/8/none") == NGX_DECLINED);

    assert(mkdir(below("a"), 0700) == 0 && mkdir(below("a/dir"), 0700) == 0);
    assert(delete("a/dir") == NGX_ABORT && exists("a/dir"));
    store("outside/1");
    store("outside/2");
    assert(symlink("../outside/2", below("a/link")) == 0);
    assert(delete("a/link") == NGX_OK && !exists("a/link"));
    assert(exists("outside/2"));
    assert(symlink("outside", below("e")) == 0);
    assert(delete("e/1") == NGX_ABORT && exists("outside/1"));

#if (NGX_CACHE_PURGE_HAVE_AT)
    /* Held descriptors are given up before a file is left behind. */
    for (i = 0; i < 16; i++) {
        snprintf(command, sizeof(command), "%x/12/1", i == 14 ? 15 : i);
        if (!exists(command)) {
            store(command);
        }
    }
    limit = held + 4;
    for (i = 0; i < 16; i++) {
        if (i != 14) {
            snprintf(command, sizeof(command), "%x/12/1", i);
            assert(delete(command) == NGX_OK && !exists(command));
        }
    }
    store("1/12/2");
    ngx_http_cache_purge_index_sweep_close(&sweep);
    limit = 1;
    assert(delete("1/12/2") == NGX_ERROR && errno == EMFILE && exists("1/12/2"));
    limit = UINT_MAX;
    assert(delete("1/12/2") == NGX_OK);
#endif

    ngx_http_cache_purge_index_sweep_close(&sweep);
    ngx_http_cache_purge_index_sweep_close(&sweep);
    assert(held == 0);
    assert(snprintf(command, sizeof(command), "rm -r '%s'", root) > 0);
    assert(system(command) == 0);
    puts("indexed deletion passed");

    return 0;
}
