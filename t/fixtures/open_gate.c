#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char gate_name[NAME_MAX + 1], gate_fifo[PATH_MAX], gate_reached[PATH_MAX];
static int gate_used;

__attribute__((constructor)) static void
gate_load(void)
{
    const char *name = getenv("OPEN_GATE_NAME"), *fifo = getenv("OPEN_GATE_FIFO");

    if (name == NULL || fifo == NULL
        || snprintf(gate_name, sizeof(gate_name), "%s", name) >= (int) sizeof(gate_name)
        || snprintf(gate_fifo, sizeof(gate_fifo), "%s", fifo) >= (int) sizeof(gate_fifo)
        || snprintf(gate_reached, sizeof(gate_reached), "%s.reached", fifo)
           >= (int) sizeof(gate_reached))
    {
        fprintf(stderr, "open_gate: OPEN_GATE_NAME and OPEN_GATE_FIFO are required\n");
        abort();
    }
}

static void
gate_wait(const char *path)
{
    const char *base = strrchr(path, '/');
    char        c;
    int         fd;

    base = base != NULL ? base + 1 : path;
    if (strcmp(base, gate_name) != 0 || __atomic_exchange_n(&gate_used, 1, __ATOMIC_SEQ_CST)) {
        return;
    }
    fd = open(gate_reached, O_WRONLY | O_CREAT, 0644);
    if (fd == -1 || close(fd) == -1) {
        abort();
    }
    fd = open(gate_fifo, O_RDONLY);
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
        gate_wait(path);                                                      \
        return real(dirfd, path, flags, mode);                                \
    }

GATE_OPENAT(openat)
GATE_OPENAT(openat64)
