#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Test accessor: the watchdog must currently publish exactly this cycle. */
static int
ngx_http_cache_purge_watchdog_cycle_is(ngx_cycle_t *cycle)
{
    int same;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    same = ngx_cache_purge_shutdown_cycle == cycle;
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
    return same;
}

static double
elapsed_seconds(const struct timespec *a, const struct timespec *b)
{
    return (double) (b->tv_sec - a->tv_sec)
           + (double) (b->tv_nsec - a->tv_nsec) / 1000000000.0;
}

int
main(void)
{
    ngx_cycle_t      cycle;
    struct timespec  t0, t1;
    double           elapsed;

    memset(&cycle, 0, sizeof(cycle));

    /* Control: a plain start/stop round trip joins outside the mutex and
     * leaves no thread behind. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(demote_calls == 0);

    /*
     * Initial start with a successful pthread_create and a failed mask
     * restore (the review P1): the start must return NGX_ERROR promptly,
     * join the real thread through the unified stop (never under the
     * mutex), and leave the lifecycle reusable.
     */
    fail_restore_mask = 1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_ERROR);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed = elapsed_seconds(&t0, &t1);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(demote_calls == 0);
    if (!(elapsed >= 0.0) || elapsed > 3.0) {
        fprintf(stderr, "restore-failure start took %.3fs (hang?)\n", elapsed);
        return 1;
    }
    fprintf(stderr, "init restore-failure start returned in %.3fs\n", elapsed);

    fail_restore_mask = 0;
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);

    /*
     * atfork restart with a live thread and a failed restore: prepare
     * stops and joins the real thread, the parent's restart recreates it,
     * the restore fails, and the established demotion fires -- promptly,
     * with no thread left behind.
     */
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    fail_restore_mask = 1;
    demote_calls = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ngx_http_cache_purge_atfork_prepare();
    ngx_http_cache_purge_atfork_parent();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed = elapsed_seconds(&t0, &t1);
    fail_restore_mask = 0;
    if (!(elapsed >= 0.0) || elapsed > 3.0) {
        fprintf(stderr, "atfork restart with failed restore took %.3fs (hang?)\n",
                elapsed);
        return 1;
    }
    fprintf(stderr, "atfork restart with failed restore took %.3fs\n", elapsed);
    assert(demote_calls == 1);
    assert(demote_reason == NGX_CACHE_PURGE_DEGRADED_WATCHDOG);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(ngx_cache_purge_atfork_restart == 0);

    /* The lifecycle stays usable afterwards: no wedged mutex, no leaked
     * thread, and a stop without a started thread is a safe no-op. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);

    /* Decision path: a daemon master with no running thread starts none. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 1)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 0);
    /* A foreground master always starts, and the same call with a live
     * thread merely republishes the newest cycle. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 0)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(ngx_http_cache_purge_watchdog_cycle_is(&cycle));
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 1)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);

    fprintf(stderr, "watchdog real-thread lifecycle ok\n");
    return 0;
}
