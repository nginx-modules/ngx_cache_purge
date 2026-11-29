#include <stdio.h>
#include <string.h>

int
main(void)
{
    ngx_cycle_t                       cycle, reload;
    ngx_core_conf_t                   ccf;
    ngx_http_cache_purge_main_conf_t  cmcf;

    cycle.conf_ctx = &ccf;
    cycle.log = NULL;
    cycle.cmcf = &cmcf;
    cmcf.namespaces.nelts = 1;

    ccf.daemon = 1;
    watchdog_calls = 0;
    shutdown_calls = 0;
    assert(ngx_http_cache_purge_init_module(&cycle) == NGX_OK);
    assert(watchdog_calls == 0);
    assert(shutdown_calls == 0);

    ccf.daemon = 0;
    assert(ngx_http_cache_purge_init_module(&cycle) == NGX_OK);
    assert(watchdog_calls == 1);
    assert(ngx_cache_purge_shutdown_cycle == &cycle);
    assert(shutdown_calls == 0);

    reload.conf_ctx = &ccf;
    reload.log = NULL;
    reload.cmcf = &cmcf;
    ccf.daemon = 1;
    assert(ngx_http_cache_purge_init_module(&reload) == NGX_OK);
    assert(watchdog_calls == 1);
    assert(ngx_cache_purge_shutdown_cycle == &reload);
    assert(shutdown_calls == 0);

    cmcf.namespaces.nelts = 0;
    assert(ngx_http_cache_purge_init_module(&cycle) == NGX_OK);
    assert(watchdog_calls == 1);
    assert(shutdown_calls == 0);

    lock_events[0] = '\0';
    ngx_cache_purge_shutdown_started = 1;
    ngx_cache_purge_shutdown_cycle = &cycle;
    ngx_cache_purge_atfork_restart = 0;
    ngx_http_cache_purge_atfork_prepare();
    fprintf(stderr, "prepare events=[%s]\n", lock_events);
    assert(strcmp(lock_events, "LUSL") == 0);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(ngx_cache_purge_atfork_restart == 1);

    lock_events[0] = '\0';
    ngx_http_cache_purge_atfork_parent();
    assert(strcmp(lock_events, "UR") == 0);
    assert(ngx_cache_purge_shutdown_started == 1);
    assert(ngx_cache_purge_atfork_restart == 0);

    /* A restart that cannot bring the watchdog back demotes every
     * namespace explicitly instead of only logging. */
    demote_calls = 0;
    demote_reason = 0;
    fail_watchdog_start = 1;
    ngx_cache_purge_atfork_restart = 1;
    ngx_http_cache_purge_atfork_parent();
    assert(demote_calls == 1);
    assert(demote_reason == NGX_CACHE_PURGE_DEGRADED_WATCHDOG);
    assert(ngx_cache_purge_atfork_restart == 0);
    assert(watchdog_calls == 2);

    lock_events[0] = '\0';
    ngx_cache_purge_shutdown_started = 1;
    ngx_cache_purge_shutdown_stop = 1;
    ngx_cache_purge_shutdown_done = 1;
    ngx_cache_purge_atfork_restart = 1;
    ngx_http_cache_purge_atfork_child();
    assert(strcmp(lock_events, "U") == 0);
    assert(ngx_cache_purge_atfork_restart == 0);
    assert(ngx_cache_purge_shutdown_started == 0);
    assert(ngx_cache_purge_shutdown_stop == 0);
    assert(ngx_cache_purge_shutdown_done == 0);

    return 0;
}
