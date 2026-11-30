/* Stubs and injection for the real-thread shutdown watchdog lifecycle
 * checks.  The watchdog globals and functions come verbatim from
 * ngx_cache_purge_module.c (extracted by t/native_helpers.t); only the
 * nginx surface below is stubbed, with real pthreads, a real mutex and
 * real threads.  pthread_create / pthread_atfork are wrapped for counting
 * and failure injection, and pthread_sigmask is wrapped so only the
 * post-create SIG_SETMASK fails, in a "once" (transient) or "always"
 * (persistent) mode. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int ngx_flag_t;
typedef int ngx_int_t;
typedef unsigned int ngx_uint_t;

typedef struct ngx_cycle_s {
    void  *conf_ctx;
    void  *log;
    void  *cmcf;
} ngx_cycle_t;

#define NGX_OK 0
#define NGX_ERROR -1
#define NGX_MAX_PATH 4096
#define NGX_LOG_ALERT 0
#define NGX_LOG_WARN 0
#define NGX_LOG_EMERG 0
#define NGX_CACHE_PURGE_DEGRADED_WATCHDOG 7
#define nginx_version 1009010

#define ngx_log_error(...) ((void) 0)
#define ngx_msleep(ms) usleep((useconds_t) (ms) * 1000)

int  ngx_test_config = 0;
int  ngx_dump_config = 0;
volatile sig_atomic_t ngx_quit = 0;
volatile sig_atomic_t ngx_terminate = 0;

static ngx_uint_t demote_calls;
static ngx_uint_t demote_reason;

static ngx_int_t
ngx_http_cache_purge_generation_persist_early(ngx_cycle_t *cycle)
{
    (void) cycle;
    return NGX_ERROR;
}

static void
ngx_http_cache_purge_demote_all(ngx_cycle_t *cycle, ngx_uint_t reason)
{
    (void) cycle;
    demote_calls++;
    demote_reason = reason;
}

/* Injection state: create fails when create_fail_mode is set; the first
 * (mode 1) or every (mode 2) SIG_SETMASK fails. */
static int create_fail_mode;
static int restore_fail_mode;
static int restore_calls;
static int create_calls;
static int atfork_calls;

int __real_pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset);
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
    void *(*start_routine) (void *), void *arg);
int __real_pthread_atfork(void (*prepare)(void), void (*parent)(void),
    void (*child)(void));

/* The extracted start_locked records cycle identity through this test
 * seam; the lifecycle fixture has no probe directory, so it stays a
 * no-op here (the real recording is exercised by the runtime suite). */
static void
ngx_http_cache_purge_watchdog_probe(const char *which, const void *ptr)
{
    (void) which;
    (void) ptr;
}

int
__wrap_pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset)
{
    if (how == SIG_SETMASK) {
        restore_calls++;
        if (restore_fail_mode == 2
            || (restore_fail_mode == 1 && restore_calls == 1))
        {
            return EINVAL;
        }
    }
    return __real_pthread_sigmask(how, set, oldset);
}

int
__wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
    void *(*start_routine) (void *), void *arg)
{
    create_calls++;
    if (create_fail_mode) {
        return EAGAIN;
    }
    return __real_pthread_create(thread, attr, start_routine, arg);
}

int
__wrap_pthread_atfork(void (*prepare)(void), void (*parent)(void),
    void (*child)(void))
{
    atfork_calls++;
    return __real_pthread_atfork(prepare, parent, child);
}
