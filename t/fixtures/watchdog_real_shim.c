/* Stubs for the real-thread shutdown watchdog lifecycle checks.  The
 * watchdog globals and functions come verbatim from ngx_cache_purge_module.c
 * (extracted by t/native_helpers.t); only the nginx surface below is
 * stubbed, with real pthreads, a real mutex, and real threads. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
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
#define NGX_ABORT -6
#define NGX_LOG_ALERT 0
#define NGX_LOG_WARN 0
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

/*
 * Restore-failure injection: the block before pthread_create (SIG_BLOCK)
 * always succeeds; the restore (SIG_SETMASK) fails with EINVAL while the
 * flag is set.  This is exactly the window the start path must survive
 * without a mutex-held join.
 */
static int fail_restore_mask;

int __real_pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset);

int
__wrap_pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset)
{
    if (fail_restore_mask && how == SIG_SETMASK) {
        return EINVAL;
    }
    return __real_pthread_sigmask(how, set, oldset);
}
