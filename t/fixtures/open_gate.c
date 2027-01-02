#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char gate_name[NAME_MAX + 1], gate_held[NAME_MAX + 1];
static char gate_fifo[PATH_MAX], gate_reached[PATH_MAX];
static char gate_fail[PATH_MAX];
static char gate_call[sizeof("unlinkat")];
static int gate_used;

__attribute__((constructor)) static void
gate_load(void)
{
    const char *name = getenv("OPEN_GATE_NAME"), *fifo = getenv("OPEN_GATE_FIFO");
    const char *call = getenv("OPEN_GATE_CALL"), *held = getenv("OPEN_GATE_HELD");

    if (name == NULL || fifo == NULL
        || snprintf(gate_call, sizeof(gate_call), "%s", call != NULL ? call : "openat")
           >= (int) sizeof(gate_call)
        || snprintf(gate_name, sizeof(gate_name), "%s", name) >= (int) sizeof(gate_name)
        || snprintf(gate_held, sizeof(gate_held), "%s", held != NULL ? held : name)
           >= (int) sizeof(gate_held)
        || snprintf(gate_fifo, sizeof(gate_fifo), "%s", fifo) >= (int) sizeof(gate_fifo)
        || snprintf(gate_reached, sizeof(gate_reached), "%s.reached", fifo)
           >= (int) sizeof(gate_reached)
        || snprintf(gate_fail, sizeof(gate_fail), "%s.fail", fifo)
           >= (int) sizeof(gate_fail))
    {
        fprintf(stderr, "open_gate: OPEN_GATE_NAME and OPEN_GATE_FIFO are required\n");
        abort();
    }
}

static const char *
gate_base(const char *path)
{
    const char *base = strrchr(path, '/');

    return base != NULL ? base + 1 : path;
}

static void
gate_wait(const char *call, const char *path)
{
    char  c;
    int   fd;

    if (strcmp(call, gate_call) != 0 || strcmp(gate_base(path), gate_held) != 0
        || __atomic_exchange_n(&gate_used, 1, __ATOMIC_SEQ_CST)) {
        return;
    }
    /* A respawned worker passes the gate that its predecessor reached. */
    fd = open(gate_reached, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd == -1 && errno == EEXIST) {
        return;
    }
    if (fd == -1 || dprintf(fd, "%ld", (long) getpid()) < 0 || close(fd) == -1) {
        abort();
    }
    do {
        fd = open(gate_fifo, O_RDONLY);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1 || read(fd, &c, 1) == -1 || close(fd) == -1) {
        abort();
    }
}

#define GATE_OPENAT(name)                                                     \
    int name(int dirfd, const char *path, int flags, ...)                     \
    {                                                                         \
        static int (*real)(int, const char *, int, ...);                      \
        va_list     ap;                                                       \
        int         mode;                                                     \
                                                                              \
        va_start(ap, flags);                                                  \
        mode = (flags & (O_CREAT | O_TMPFILE)) ? va_arg(ap, int) : 0;         \
        va_end(ap);                                                           \
        if (real == NULL) {                                                   \
            real = (int (*)(int, const char *, int, ...)) dlsym(RTLD_NEXT, #name); \
        }                                                                     \
        gate_wait("openat", path);                                            \
        return real(dirfd, path, flags, mode);                                \
    }

GATE_OPENAT(openat)
GATE_OPENAT(openat64)

/* Whether the deletion fails is settled before it is held. */
static int
gate_delete(const char *call, const char *path)
{
    int  fails = strcmp(gate_base(path), gate_name) == 0
                 && access(gate_fail, F_OK) == 0;

    gate_wait(call, path);
    if (fails) {
        errno = EIO;
    }
    return fails ? -1 : 0;
}

/* Holds a lookup that has found the file gone. */
static int
gate_gone(int rc, const char *path)
{
    int  err = errno;

    if (rc == -1 && err == ENOENT) {
        gate_wait("lstat", path);
    }
    errno = err;
    return rc;
}

#define GATE_COMMA ,
/* glibc before 2.33 passes the version of the structure first. */
#define GATE_LSTAT(name, version, ...)                                        \
    int name(__VA_ARGS__ const char *path, void *info);                       \
    int name(__VA_ARGS__ const char *path, void *info)                        \
    {                                                                         \
        static int (*real)(__VA_ARGS__ const char *, void *);                 \
                                                                              \
        if (real == NULL) {                                                   \
            real = (int (*)(__VA_ARGS__ const char *, void *))                \
                   dlsym(RTLD_NEXT, #name);                                   \
        }                                                                     \
        return gate_gone(real(version path, info), path);                     \
    }

GATE_LSTAT(lstat, , )
GATE_LSTAT(lstat64, , )
/* What lstat() is on 32-bit platforms with a 64-bit time_t: musl, glibc. */
GATE_LSTAT(__lstat_time64, , )
GATE_LSTAT(__lstat64_time64, , )
GATE_LSTAT(__lxstat, version GATE_COMMA, int version,)
GATE_LSTAT(__lxstat64, version GATE_COMMA, int version,)

int
unlink(const char *path)
{
    static int (*real)(const char *);

    if (real == NULL) {
        real = (int (*)(const char *)) dlsym(RTLD_NEXT, "unlink");
    }
    return gate_delete("unlink", path) == -1 ? -1 : real(path);
}

int
unlinkat(int dirfd, const char *path, int flags)
{
    static int (*real)(int, const char *, int);

    if (real == NULL) {
        real = (int (*)(int, const char *, int)) dlsym(RTLD_NEXT, "unlinkat");
    }
    return gate_delete("unlinkat", path) == -1 ? -1 : real(dirfd, path, flags);
}
