#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>

/* The watchdog must currently publish exactly this cycle. */
static int
ngx_http_cache_purge_watchdog_cycle_is(ngx_cycle_t *cycle)
{
    int same;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    same = ngx_cache_purge_shutdown_cycle == cycle;
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
    return same;
}

/* The calling thread's signal mask must be entirely clear; a blocked mask
 * after any start outcome is the P1 failure mode. */
static int
sigblk_is_clear(void)
{
    FILE  *f;
    char   line[256];
    int    clear = -1;

    f = fopen("/proc/self/status", "r");
    if (f == NULL) {
        return -1;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "SigBlk:", 7) == 0) {
            const char  *p = line + 7;

            while (*p == ' ' || *p == '\t') {
                p++;
            }
            clear = strncmp(p, "0000000000000000", 16) == 0;
        }
    }
    fclose(f);
    return clear;
}

static double
elapsed_seconds(const struct timespec *a, const struct timespec *b)
{
    return (double) (b->tv_sec - a->tv_sec)
           + (double) (b->tv_nsec - a->tv_nsec) / 1000000000.0;
}

/* Run a persistent-restore scenario in a child: the start must exit the
 * process explicitly with status 2, never return, never keep serving. */
static void
expect_fatal_start(const char *label)
{
    pid_t  pid;
    int    status;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        ngx_cycle_t  c;

        memset(&c, 0, sizeof(c));
        (void) ngx_http_cache_purge_shutdown_watchdog_start(&c);
        fprintf(stderr, "%s: persistent restore failure returned\n", label);
        _exit(99);
    }
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 2) {
        fprintf(stderr, "%s: expected explicit exit(2), got status %d\n",
                label, status);
        exit(1);
    }
    fprintf(stderr, "%s: explicit exit(2) observed\n", label);
}

int
main(void)
{
    ngx_cycle_t      cycle;
    struct timespec  t0, t1;
    double           elapsed;

    memset(&cycle, 0, sizeof(cycle));

    /* Control: a plain start/stop round trip joins outside the mutex,
     * leaves no thread behind, and keeps the mask clear. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(create_calls == 1 && atfork_calls == 1);
    assert(sigblk_is_clear() == 1);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(demote_calls == 0);
    restore_calls = 0;

    /*
     * Pure configuration checks (-t/-T): no atfork registration, no mask
     * change, no thread -- the lifecycle stays completely untouched.
     */
    ngx_test_config = 1;
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 0)
           == NGX_OK);
    ngx_test_config = 0;
    assert(create_calls == 1 && atfork_calls == 1);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(sigblk_is_clear() == 1);

    /*
     * Create succeeds and the first mask restore fails transiently: the
     * bounded retry restores the mask, the thread is kept, no demotion
     * happens, and the mask is observably clear.
     */
    restore_fail_mode = 1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed = elapsed_seconds(&t0, &t1);
    restore_fail_mode = 0;
    restore_calls = 0;
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(demote_calls == 0);
    assert(sigblk_is_clear() == 1);
    assert(elapsed < 3.0);
    fprintf(stderr, "transient restore failure recovered in %.3fs\n", elapsed);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);

    /*
     * Create succeeds and the restore keeps failing: the process must
     * exit explicitly (status 2), not stay alive with a blocked mask.
     */
    restore_fail_mode = 2;
    expect_fatal_start("create-ok + persistent restore failure");
    restore_fail_mode = 0;
    restore_calls = 0;
    assert(ngx_cache_purge_shutdown_started == 0);

    /*
     * Create fails while the mask restore succeeds: NGX_ERROR, no thread,
     * mask clear.
     */
    create_fail_mode = 1;
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_ERROR);
    create_fail_mode = 0;
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(sigblk_is_clear() == 1);
    restore_calls = 0;

    /* Create fails and the first restore fails transiently: the retry
     * restores the mask before the error is reported. */
    create_fail_mode = 1;
    restore_fail_mode = 1;
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_ERROR);
    create_fail_mode = 0;
    restore_fail_mode = 0;
    restore_calls = 0;
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(sigblk_is_clear() == 1);

    /* Create fails and the restore keeps failing: explicit exit(2). */
    create_fail_mode = 1;
    restore_fail_mode = 2;
    expect_fatal_start("create-fail + persistent restore failure");
    create_fail_mode = 0;
    restore_fail_mode = 0;
    restore_calls = 0;

    /*
     * atfork restart with a transient restore failure: the restart keeps
     * the thread, restores the mask, and does not demote.
     */
    assert(ngx_http_cache_purge_shutdown_watchdog_start(&cycle) == NGX_OK);
    restore_calls = 0;
    restore_fail_mode = 1;
    demote_calls = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ngx_http_cache_purge_atfork_prepare();
    ngx_http_cache_purge_atfork_parent();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed = elapsed_seconds(&t0, &t1);
    restore_fail_mode = 0;
    restore_calls = 0;
    assert(elapsed < 3.0);
    fprintf(stderr, "atfork restart with transient restore failure took %.3fs\n",
            elapsed);
    assert(demote_calls == 0);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(ngx_cache_purge_atfork_restart == 0);
    assert(sigblk_is_clear() == 1);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);

    /* The decision path: a daemon master with no running thread starts
     * none; a foreground master always starts; the live-thread branch
     * republishes the newest cycle without a second create. */
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 1)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 0)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(ngx_http_cache_purge_watchdog_cycle_is(&cycle));
    assert(create_calls == 7);
    assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 1)
           == NGX_OK);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(create_calls == 7);

    /* Two distinct cycle identities: the newest publication wins, which
     * is exactly the hand-off a reload must perform. */
    {
        ngx_cycle_t  older;

        memset(&older, 0, sizeof(older));
        assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&older, 0)
               == NGX_OK);
        assert(ngx_http_cache_purge_watchdog_cycle_is(&older));
        assert(!ngx_http_cache_purge_watchdog_cycle_is(&cycle));
        assert(ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(&cycle, 1)
               == NGX_OK);
        assert(ngx_http_cache_purge_watchdog_cycle_is(&cycle));
        assert(!ngx_http_cache_purge_watchdog_cycle_is(&older));
    }
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    ngx_http_cache_purge_shutdown_watchdog_stop(&cycle);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(sigblk_is_clear() == 1);

    fprintf(stderr, "watchdog real-thread lifecycle ok\n");
    return 0;
}
