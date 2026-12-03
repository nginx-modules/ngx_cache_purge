/*
 * Copyright (c) 2009-2014, FRiCKLE <info@frickle.com>
 * Copyright (c) 2009-2014, Piotr Sikora <piotr.sikora@frickle.com>
 * Copyright (C) 2016-2026, Denys Denysov
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <ngx_config.h>
#include <nginx.h>
#include <ngx_core.h>
#include <ngx_http.h>

#if !(NGX_WIN32)
#include <pthread.h>
#include <unistd.h>
#endif



#include "ngx_cache_purge.h"
#include "ngx_cache_purge_upstream.h"

#if (NGX_HTTP_CACHE)

/* Protocols with an upstream (*_pass) in a location. */
#define NGX_CACHE_PURGE_UPSTREAM_FASTCGI  0x01
#define NGX_CACHE_PURGE_UPSTREAM_PROXY    0x02
#define NGX_CACHE_PURGE_UPSTREAM_SCGI     0x04
#define NGX_CACHE_PURGE_UPSTREAM_UWSGI    0x08

/* -- module commands ---------------------------------------------------- */


static ngx_int_t
ngx_http_cache_purge_init_module(ngx_cycle_t *cycle);


static ngx_int_t
ngx_http_cache_purge_key_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data);
static ngx_int_t
ngx_http_cache_purge_bypass_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data);
# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
static ngx_int_t
ngx_http_cache_purge_add_bypass_predicate(ngx_conf_t *cf,
    ngx_array_t **slot);
static ngx_int_t
ngx_http_cache_purge_inject_cache_bypass(ngx_conf_t *cf,
    ngx_http_cache_purge_loc_conf_t *conf);
# endif
static ngx_int_t
ngx_http_cache_purge_variables(ngx_conf_t *cf);
static char *
ngx_http_cache_purge_namespace_conf(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *
ngx_http_cache_purge_key_conf(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *
ngx_http_cache_purge_legacy(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);

static char *
ngx_http_cache_purge_flag(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *
ngx_http_cache_purge_throttle(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *
ngx_http_cache_purge_thread_pool(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *
ngx_http_cache_purge_traffic_class_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static void *
ngx_http_cache_purge_create_main_conf(ngx_conf_t *cf);
static char *
ngx_http_cache_purge_init_main_conf(ngx_conf_t *cf, void *conf);
static ngx_int_t
ngx_http_cache_purge_postconfiguration(ngx_conf_t *cf);
static char *
ngx_http_cache_purge_queue_status_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
#if (NGX_HTTP_FASTCGI)
char *
ngx_http_fastcgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
#endif
#if (NGX_HTTP_SCGI)
char *
ngx_http_scgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
#endif
#if (NGX_HTTP_UWSGI)
char *
ngx_http_uwsgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
#endif
char *
ngx_http_cache_purge_response_type_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
char *
ngx_http_cache_purge_conf(ngx_conf_t *cf, ngx_http_cache_purge_conf_t *cpcf);
#if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
static void
ngx_http_cache_purge_merge_conf(ngx_http_cache_purge_conf_t *conf,
    ngx_http_cache_purge_conf_t *prev);
#endif
void *
ngx_http_cache_purge_create_loc_conf(ngx_conf_t *cf);
char *
ngx_http_cache_purge_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child);

static ngx_command_t  ngx_http_cache_purge_module_commands[] = {

    { ngx_string("cache_purge_namespace"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE3,
      ngx_http_cache_purge_namespace_conf,
      NGX_HTTP_MAIN_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_key"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE2,
      ngx_http_cache_purge_key_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

# if (NGX_HTTP_FASTCGI)
    { ngx_string("fastcgi_cache_purge"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_fastcgi_cache_purge_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },
# endif

# if (NGX_HTTP_PROXY)
    { ngx_string("proxy_cache_refresh"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE2,
      ngx_http_cache_refresh_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_refresh_profile"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE2,
      ngx_http_cache_refresh_profile,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_refresh_timeout"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_msec_slot,
      NGX_HTTP_LOC_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_loc_conf_t, refresh_timeout), NULL },

    { ngx_string("cache_purge_refresh_batch"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_num_slot,
      NGX_HTTP_LOC_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_loc_conf_t, refresh_batch), NULL },

    { ngx_string("proxy_cache_purge"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_proxy_cache_purge_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },
# endif

# if (NGX_HTTP_SCGI)
    { ngx_string("scgi_cache_purge"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_scgi_cache_purge_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },
# endif

# if (NGX_HTTP_UWSGI)
    { ngx_string("uwsgi_cache_purge"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_uwsgi_cache_purge_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },
# endif

    { ngx_string("cache_purge_response_type"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_cache_purge_response_type_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_thread_pool"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_cache_purge_thread_pool,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_background_queue"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_FLAG,
      ngx_http_cache_purge_flag,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_main_conf_t, background_purge), NULL },

    { ngx_string("cache_purge_queue_size"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_num_slot,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_main_conf_t, queue_size), NULL },

    { ngx_string("cache_purge_batch_size"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_num_slot,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_main_conf_t, batch_size), NULL },

    /* The initial delay and bare integer settings are milliseconds. */
    { ngx_string("cache_purge_throttle_ms"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE1,
      ngx_http_cache_purge_throttle,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_main_conf_t, throttle_ms), NULL },

    { ngx_string("cache_purge_legacy_status"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_FLAG,
      ngx_http_cache_purge_legacy,
      NGX_HTTP_MAIN_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_vary_aware"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_FLAG,
      ngx_http_cache_purge_flag,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_http_cache_purge_main_conf_t, vary_aware), NULL },

    { ngx_string("cache_purge_traffic_class"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_2MORE,
      ngx_http_cache_purge_traffic_class_conf,
      NGX_HTTP_MAIN_CONF_OFFSET, 0, NULL },

    { ngx_string("cache_purge_queue_status"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_cache_purge_queue_status_conf,
      NGX_HTTP_LOC_CONF_OFFSET, 0, NULL },

    ngx_null_command
};


/* -- module context & descriptor ---------------------------------------- */

static ngx_http_module_t  ngx_http_cache_purge_module_ctx = {
    ngx_http_cache_purge_variables,          /* preconfiguration  */
    ngx_http_cache_purge_postconfiguration, /* postconfiguration */
    ngx_http_cache_purge_create_main_conf,  /* create main conf  */
    ngx_http_cache_purge_init_main_conf,    /* init main conf    */
    NULL,                                   /* create srv conf   */
    NULL,                                   /* merge srv conf    */
    ngx_http_cache_purge_create_loc_conf,   /* create loc conf   */
    ngx_http_cache_purge_merge_loc_conf     /* merge loc conf    */
};

#if !(NGX_WIN32)
static pthread_t        ngx_cache_purge_shutdown_thread;

/*
 * Shutdown watchdog lifecycle, unified under one discipline: every field
 * below is plain memory guarded by ngx_cache_purge_fork_mutex, and the
 * mutex is held across fork() so the atfork child inherits it locked and
 * releases it once.  The only lock-free reads left are the nginx shutdown
 * flags ngx_quit and ngx_terminate themselves, which are nginx's own
 * sig_atomic_t state written by the master's signal handler.
 *
 * Terminal-state rules:
 *   - !started: no thread exists and start may create exactly one.
 *   - started: exactly one thread exists; the unified stop sets stop and
 *     joins it only AFTER releasing the mutex, because the thread takes
 *     the mutex in its loop and cannot observe the stop request, let alone
 *     exit, while the caller holds it.  A join under the mutex is the one
 *     operation that must never happen (it self-deadlocks).
 *   - start resets stop/done under the mutex before creating; a
 *     successful pthread_create is accounted as started immediately.  The
 *     signal mask the block saved is always restored before returning --
 *     once through a bounded retry when the first restore fails -- and a
 *     restore that keeps failing is unrecoverable process-control state:
 *     the process exits explicitly instead of staying alive with
 *     termination signals blocked.
 */
static ngx_cycle_t     *ngx_cache_purge_shutdown_cycle;
static ngx_flag_t       ngx_cache_purge_shutdown_stop;
static ngx_flag_t       ngx_cache_purge_shutdown_done;
static ngx_flag_t       ngx_cache_purge_shutdown_started;
static ngx_flag_t       ngx_cache_purge_atfork_registered;
static ngx_flag_t       ngx_cache_purge_atfork_restart;
static pthread_mutex_t  ngx_cache_purge_fork_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Bounded best-effort budget for the early snapshot: at most 50 attempts
 * at 100ms spacing, so repeated persist failures can stretch the observed
 * shutdown by roughly five seconds and never more -- no unbounded retry.
 * Exhausting the budget leaves the dirty marker in place and lets the
 * final exit_master snapshot act as the single backstop.
 */
#define NGX_CACHE_PURGE_EARLY_SNAPSHOT_ATTEMPTS  50


/*
 * Test-only observability for the watchdog cycle identity.  When the
 * environment names a directory through NGX_CACHE_PURGE_WATCHDOG_PROBE_DIR
 * (read once per process; only masters ever run this code, so the worker
 * environment scrub never hides it), every publication of the newest
 * cycle and every cycle the early snapshot actually uses is appended to
 * <dir>/published.log and <dir>/used.log.  It never changes what the
 * watchdog does -- pure recording -- and it is never set in a supported
 * deployment.
 */
#if !(NGX_WIN32)
static ngx_uint_t  ngx_http_cache_purge_watchdog_probe_state;
static u_char      ngx_http_cache_purge_watchdog_probe_dir[NGX_MAX_PATH + 1];

static void
ngx_http_cache_purge_watchdog_probe(const char *which, const void *ptr)
{
    u_char     path[NGX_MAX_PATH + 32];
    u_char    *p, *value;
    ngx_fd_t   fd;
    size_t     len;

    if (ngx_http_cache_purge_watchdog_probe_state == 0) {
        ngx_http_cache_purge_watchdog_probe_state = 2;
        value = (u_char *) getenv("NGX_CACHE_PURGE_WATCHDOG_PROBE_DIR");
        if (value != NULL && value[0] != 0 && ngx_strlen(value) <= NGX_MAX_PATH) {
            ngx_memcpy(ngx_http_cache_purge_watchdog_probe_dir, value,
                       ngx_strlen(value) + 1);
            ngx_http_cache_purge_watchdog_probe_state = 1;
        }
    }

    if (ngx_http_cache_purge_watchdog_probe_state != 1) {
        return;
    }

    len = ngx_strlen(ngx_http_cache_purge_watchdog_probe_dir);
    if (len + 1 + ngx_strlen(which) + 5 > sizeof(path)) {
        return;
    }

    p = ngx_cpymem(path, ngx_http_cache_purge_watchdog_probe_dir, len);
    *p++ = '/';
    p = ngx_cpymem(p, (const u_char *) which, ngx_strlen(which));
    ngx_memcpy(p, ".log", 5);

    fd = open((const char *) path,
              O_WRONLY|O_APPEND|O_CREAT|NGX_CACHE_PURGE_OPEN_CLOEXEC,
              0600);
    if (fd == NGX_INVALID_FILE) {
        return;
    }

    {
        u_char  line[64];
        p = ngx_snprintf(line, sizeof(line), "%p\n", ptr);
        (void) ngx_write_fd(fd, line, (size_t) (p - line));
    }

    (void) ngx_close_file(fd);
}
#else
#define ngx_http_cache_purge_watchdog_probe(which, ptr) ((void) 0)
#endif


static ngx_int_t ngx_http_cache_purge_shutdown_watchdog_start(
    ngx_cycle_t *cycle);
static ngx_int_t ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(
    ngx_cycle_t *cycle, ngx_flag_t daemon);
static void ngx_http_cache_purge_shutdown_watchdog_stop(ngx_cycle_t *cycle);


/*
 * Early shutdown snapshots are unavailable: every namespace demotes to
 * non-persistent for this run and keeps serving.  Boot already left the
 * on-disk state consistent; the trusted lineage record is poisoned, so the
 * next start rotates instead of restoring snapshots this run could not
 * persist.
 */
static void
ngx_http_cache_purge_demote_all(ngx_cycle_t *cycle, ngx_uint_t reason)
{
    ngx_http_cache_purge_main_conf_t   *cmcf;
    ngx_http_cache_purge_namespace_t  **namespaces;
    ngx_uint_t                          i;

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf == NULL) {
        return;
    }

    namespaces = cmcf->namespaces.elts;
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        ngx_http_cache_purge_namespace_demote(namespaces[i], reason);
    }
}


/*
 * Fork discipline: the watchdog thread must never be copied into a child.
 * The prepare handler flags the thread for a restart, stops and joins it
 * (through the unified stop, so the join happens without the mutex), then
 * takes the fork mutex and keeps it locked across the fork itself, so the
 * child inherits consistent lifecycle state plus a locked mutex that its
 * handler releases exactly once.
 */
static void
ngx_http_cache_purge_atfork_prepare(void)
{
    ngx_cycle_t  *cycle;

    cycle = NULL;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    if (ngx_cache_purge_shutdown_started) {
        ngx_cache_purge_atfork_restart = 1;
        cycle = ngx_cache_purge_shutdown_cycle;
    }
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

    if (ngx_cache_purge_atfork_restart) {
        /* The unified stop joins without the mutex. */
        ngx_http_cache_purge_shutdown_watchdog_stop(cycle);
    }

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
}


static void
ngx_http_cache_purge_atfork_parent(void)
{
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

    if (ngx_cache_purge_atfork_restart) {
        ngx_cache_purge_atfork_restart = 0;

        if (ngx_http_cache_purge_shutdown_watchdog_start(
                ngx_cache_purge_shutdown_cycle)
            != NGX_OK)
        {
            ngx_log_error(NGX_LOG_ALERT, ngx_cache_purge_shutdown_cycle->log,
                          0,
                          "ngx_cache_purge: cannot restart the shutdown "
                          "watchdog after fork; every namespace is degraded "
                          "to non-persistent for this run");
            ngx_http_cache_purge_demote_all(ngx_cache_purge_shutdown_cycle,
                                            NGX_CACHE_PURGE_DEGRADED_WATCHDOG);
        }
    }
}


static void
ngx_http_cache_purge_atfork_child(void)
{
    /* Private copies in the child: the thread does not exist here. */
    ngx_cache_purge_atfork_restart = 0;
    ngx_cache_purge_shutdown_started = 0;
    ngx_cache_purge_shutdown_stop = 0;
    ngx_cache_purge_shutdown_done = 0;

    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
}


static void *
ngx_http_cache_purge_shutdown_watchdog(void *arg)
{
    ngx_cycle_t  *cycle;
    ngx_uint_t    attempts;
    ngx_int_t     rc;

    (void) arg;
    attempts = 0;

    for (;;) {
        cycle = NULL;

        (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);

        if (ngx_cache_purge_shutdown_stop) {
            (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
            break;
        }

        cycle = ngx_cache_purge_shutdown_cycle;

        if (!ngx_cache_purge_shutdown_done && (ngx_quit || ngx_terminate)) {
            if (attempts >= NGX_CACHE_PURGE_EARLY_SNAPSHOT_ATTEMPTS) {
                ngx_cache_purge_shutdown_done = 1;
                (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
                ngx_log_error(NGX_LOG_WARN, cycle->log, 0,
                              "ngx_cache_purge: the early shutdown snapshot "
                              "attempt budget is exhausted; keeping the dirty "
                              "marker, the final shutdown snapshot will "
                              "retry");
                break;
            }

            /*
             * The mutex also excludes a concurrent fork: no child can be
             * copied while a publication is in flight.
             */
#if !(NGX_WIN32)
            ngx_http_cache_purge_watchdog_probe("used", cycle);
#endif
            rc = ngx_http_cache_purge_generation_persist_early(cycle);
            attempts++;

            if (rc == NGX_OK) {
                ngx_cache_purge_shutdown_done = 1;
                (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
                break;
            }
        }

        (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

        /* Interruptible enough for termination: the stop flag is re-read
         * at most 100ms later, and SIGKILL needs no cooperation at all. */
        ngx_msleep(100);
    }

    return NULL;
}


/*
 * Requires fork_mutex held.  Publishes the newest cycle for both a running
 * thread and a new one, then creates the watchdog when none exists.  Pure
 * configuration checks (-t/-T) return before anything observable: no
 * atfork registration, no signal-mask change, no thread.  Signals are
 * blocked around the creation, and the mask rules below are absolute:
 * every exit after a successful block either restores the caller's old
 * mask first or stops the process explicitly, because a single-process
 * nginx whose mask stayed blocked could never receive TERM or HUP again.
 */
static ngx_int_t
ngx_http_cache_purge_shutdown_watchdog_start_locked(ngx_cycle_t *cycle)
{
    int       rc, restore_rc;
    sigset_t  set, oldset;

    /* Configuration checks never touch the watchdog lifecycle. */
    if (ngx_test_config) {
        return NGX_OK;
    }
#if (nginx_version >= 1009002)
    if (ngx_dump_config) {
        return NGX_OK;
    }
#endif

    /* The newest cycle wins, also for an already running thread. */
    ngx_cache_purge_shutdown_cycle = cycle;

#if !(NGX_WIN32)
    ngx_http_cache_purge_watchdog_probe("published", cycle);
#endif

    if (ngx_cache_purge_shutdown_started) {
        return NGX_OK;
    }

    if (!ngx_cache_purge_atfork_registered) {
        rc = pthread_atfork(ngx_http_cache_purge_atfork_prepare,
                            ngx_http_cache_purge_atfork_parent,
                            ngx_http_cache_purge_atfork_child);
        if (rc != 0) {
            ngx_log_error(NGX_LOG_ALERT, cycle->log, rc,
                          "ngx_cache_purge: cannot register fork handlers");
            return NGX_ERROR;
        }
        ngx_cache_purge_atfork_registered = 1;
    }

    ngx_cache_purge_shutdown_stop = 0;
    ngx_cache_purge_shutdown_done = 0;

    /*
     * The master uses sigsuspend() and must receive every process signal
     * on its own thread.  Block signals before creation so the watchdog
     * inherits the mask from its first instruction.
     */
    sigfillset(&set);
    rc = pthread_sigmask(SIG_BLOCK, &set, &oldset);
    if (rc != 0) {
        /* The mask is unchanged; degrade normally. */
        ngx_log_error(NGX_LOG_ALERT, cycle->log, rc,
                      "ngx_cache_purge: cannot block watchdog signals");
        return NGX_ERROR;
    }

    rc = pthread_create(&ngx_cache_purge_shutdown_thread, NULL,
                        ngx_http_cache_purge_shutdown_watchdog, cycle);
    if (rc == 0) {
        /*
         * The thread exists from this point: account it before anything
         * fallible so the unified stop is always able to join it.
         */
        ngx_cache_purge_shutdown_started = 1;
    }

    restore_rc = pthread_sigmask(SIG_SETMASK, &oldset, NULL);
    if (restore_rc != 0) {
        ngx_log_error(NGX_LOG_ALERT, cycle->log, restore_rc,
                      "ngx_cache_purge: cannot restore master signals");
        /*
         * The caller's mask is now permanently altered, which in a
         * single-process nginx disables every termination and reload
         * signal: there is no master sigsuspend to bypass a blocked
         * mask, so the process would stay alive but unresponsive.
         * One bounded retry is allowed; if the mask still cannot be
         * restored this is unrecoverable process-control state, not a
         * persistence problem, and the only safe path is an explicit
         * process exit that does not depend on delivering the signals
         * that are now blocked.
         */
        restore_rc = pthread_sigmask(SIG_SETMASK, &oldset, NULL);
        if (restore_rc != 0) {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, restore_rc,
                          "ngx_cache_purge: cannot restore the master "
                          "signal mask after a bounded retry; the process "
                          "can no longer receive termination or reload "
                          "signals and exits now");
            /*
             * _exit, not exit: on the reload path this runs inside a fork
             * handler. The C library's exit handlers call __cxa_finalize,
             * which takes the fork handler lock that fork() holds until
             * its handlers return; before glibc 2.35 that deadlocks every
             * process that has ever had a thread. The log line above is
             * already written and nothing here needs those handlers.
             */
            _exit(2);
        }
        ngx_log_error(NGX_LOG_WARN, cycle->log, 0,
                      "ngx_cache_purge: restored the master signal mask on "
                      "a bounded retry after the first restore failed");
    }

    if (rc != 0) {
        ngx_log_error(NGX_LOG_ALERT, cycle->log, rc,
                      "ngx_cache_purge: cannot create the shutdown watchdog");
        return NGX_ERROR;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_cache_purge_shutdown_watchdog_start(ngx_cycle_t *cycle)
{
    ngx_int_t  rc;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    rc = ngx_http_cache_purge_shutdown_watchdog_start_locked(cycle);
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

    return rc;
}


/*
 * The single locked decision path used by init_module: a foreground
 * master always owns the watchdog, a daemon master starts one only when a
 * thread from a previous incarnation is still running (the single-process
 * reload hand-off).  The started inspection, the newest-cycle publication
 * and the create-or-reuse decision all happen in one critical section, so
 * the watchdog thread can never observe a cycle write that raced with a
 * lock-free reader.
 */
static ngx_int_t
ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(ngx_cycle_t *cycle,
    ngx_flag_t daemon)
{
    ngx_int_t  rc;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    rc = (!daemon || ngx_cache_purge_shutdown_started)
         ? ngx_http_cache_purge_shutdown_watchdog_start_locked(cycle)
         : NGX_OK;
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

    return rc;
}


/*
 * The unified stop/join, usable by exit paths, atfork prepare and the
 * start failure path alike: set the stop request under the mutex, release
 * the mutex, and only then join.  The thread takes fork_mutex in its loop,
 * so joining while holding it would wait for a thread that is itself
 * waiting for the mutex -- a self-deadlock.  After a successful join the
 * thread is accounted as gone, which keeps repeated stops idempotent and
 * prevents duplicate or leaked threads.
 */
static void
ngx_http_cache_purge_shutdown_watchdog_stop(ngx_cycle_t *cycle)
{
    int  rc;

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    if (!ngx_cache_purge_shutdown_started) {
        (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
        return;
    }
    ngx_cache_purge_shutdown_stop = 1;
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);

    rc = pthread_join(ngx_cache_purge_shutdown_thread, NULL);
    if (rc != 0) {
        ngx_log_error(NGX_LOG_ALERT, cycle->log, rc,
                      "ngx_cache_purge: cannot join the shutdown watchdog");
    }

    (void) pthread_mutex_lock(&ngx_cache_purge_fork_mutex);
    ngx_cache_purge_shutdown_started = 0;
    (void) pthread_mutex_unlock(&ngx_cache_purge_fork_mutex);
}
#endif




/*
 * Single-process mode never runs the master hooks, so it commits the
 * namespace state and releases the state locks here instead.
 */
static void
ngx_http_cache_purge_exit_process(ngx_cycle_t *cycle)
{
    if (cycle != NULL && ngx_process == NGX_PROCESS_SINGLE) {
#if !(NGX_WIN32)
        ngx_http_cache_purge_shutdown_watchdog_stop(cycle);
#endif
        ngx_http_cache_purge_generation_shutdown(cycle);
    }

    ngx_http_cache_purge_exit_worker(cycle);
}


/*
 * The watchdog has stopped before the final idempotent snapshot.  The dirty
 * marker is removed before the state lock is released.  A failed snapshot
 * keeps its marker so the next boot rotates the epoch instead of trusting
 * stale rules.
 */
static void
ngx_http_cache_purge_exit_master(ngx_cycle_t *cycle)
{
#if !(NGX_WIN32)
    ngx_http_cache_purge_shutdown_watchdog_stop(cycle);
#endif
    ngx_http_cache_purge_generation_shutdown(cycle);
}


ngx_module_t  ngx_http_cache_purge_module = {
    NGX_MODULE_V1,
    &ngx_http_cache_purge_module_ctx,
    ngx_http_cache_purge_module_commands,
    NGX_HTTP_MODULE,
    NULL,                                   /* init master  */
    ngx_http_cache_purge_init_module,       /* init module  */
    ngx_http_cache_purge_init_worker,       /* init process */
    NULL,                                   /* init thread  */
    NULL,                                   /* exit thread  */
    ngx_http_cache_purge_exit_process,      /* exit process */
    ngx_http_cache_purge_exit_master,       /* exit master  */
    NGX_MODULE_V1_PADDING
};

static ngx_int_t
ngx_http_cache_purge_init_module(ngx_cycle_t *cycle)
{
    ngx_http_cache_purge_main_conf_t  *cmcf;
#if !(NGX_WIN32)
    ngx_core_conf_t                   *ccf;
#endif

    cmcf = ngx_http_cycle_get_module_main_conf(cycle,
                                               ngx_http_cache_purge_module);
    if (cmcf == NULL) {
        return NGX_OK;
    }

    if (ngx_http_cache_purge_traffic_class_commit(cmcf, cycle->log)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

#if (NGX_WIN32)
    /* Windows workers run this hook after the master has booted the state. */
    if (ngx_process == NGX_PROCESS_WORKER) {
        return NGX_OK;
    }
#endif

    if (ngx_http_cache_purge_generation_boot(cycle) != NGX_OK) {
        return NGX_ERROR;
    }

#if !(NGX_WIN32)
    ccf = (ngx_core_conf_t *) ngx_get_conf(cycle->conf_ctx, ngx_core_module);
    if (cmcf->namespaces.nelts != 0
        && ngx_http_cache_purge_persistence_active(&cmcf->namespaces)
        && ccf != NULL)
    {
        /*
         * One locked path decides whether this run needs the shutdown
         * watchdog (always in a foreground master; on reload when a
         * thread from a previous incarnation is still running) and
         * publishes the newest cycle under the same mutex discipline the
         * watchdog thread reads it with.  A failure here demotes exactly
         * like any other watchdog unavailability: boot already left the
         * on-disk state consistent, the exit snapshot is skipped, and the
         * poisoned trusted lineage record makes the next boot rotate.
         */
        if (ngx_http_cache_purge_shutdown_watchdog_start_for_cycle(cycle,
                                                                   ccf->daemon)
            != NGX_OK)
        {
            ngx_log_error(NGX_LOG_ALERT, cycle->log, 0,
                          "ngx_cache_purge: the shutdown watchdog is "
                          "unavailable; every namespace is degraded to "
                          "non-persistent for this run");
            ngx_http_cache_purge_demote_all(cycle,
                                            NGX_CACHE_PURGE_DEGRADED_WATCHDOG);
        }
    }
#endif

    return NGX_OK;
}



/* Each worker owns one fixed key array and one active walk. */
/* -- main configuration ------------------------------------------------- */

static ngx_int_t
ngx_http_cache_purge_key_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data)
{
    ngx_http_cache_purge_loc_conf_t *conf;
    ngx_str_t                       logical, encoded;

    (void) data;
    conf = ngx_http_get_module_loc_conf(r, ngx_http_cache_purge_module);
    if (conf->namespace == NULL) {
        v->not_found = 1;
        return NGX_OK;
    }
    if (ngx_http_cache_purge_generation_key(r, conf->namespace,
                        &conf->logical_key, &logical, &encoded) != NGX_OK)
    {
        return NGX_ERROR;
    }
    v->data = encoded.data;
    v->len = encoded.len;
    v->valid = 1;
    v->no_cacheable = 1;
    v->not_found = 0;
    return NGX_OK;
}


/*
 * "1" while the request namespace runs with its cache disabled; the value is
 * wired into the cache_bypass/no_cache predicate lists of every namespace
 * location at postconfiguration, so a namespace without a safe epoch passes
 * straight through to the origin without reading or writing cache entries.
 */
static ngx_int_t
ngx_http_cache_purge_bypass_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data)
{
    ngx_http_cache_purge_loc_conf_t *conf;

    (void) data;
    conf = ngx_http_get_module_loc_conf(r, ngx_http_cache_purge_module);
    if (conf->namespace == NULL
        || !ngx_http_cache_purge_namespace_bypassed(conf->namespace))
    {
        v->not_found = 1;
        return NGX_OK;
    }
    v->data = (u_char *) "1";
    v->len = 1;
    v->valid = 1;
    v->no_cacheable = 1;
    v->not_found = 0;
    return NGX_OK;
}


# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
static ngx_int_t
ngx_http_cache_purge_add_bypass_predicate(ngx_conf_t *cf, ngx_array_t **slot)
{
    static ngx_str_t                  expr =
        ngx_string("$cache_purge_namespace_bypass");
    ngx_http_compile_complex_value_t  ccv;
    ngx_http_complex_value_t         *cv;

    if (*slot == NULL || *slot == NGX_CONF_UNSET_PTR) {
        *slot = ngx_array_create(cf->pool, 2, sizeof(ngx_http_complex_value_t));
        if (*slot == NULL) {
            return NGX_ERROR;
        }
    }

    cv = ngx_array_push(*slot);
    if (cv == NULL) {
        return NGX_ERROR;
    }

    ngx_memzero(&ccv, sizeof(ccv));
    ccv.cf = cf;
    ccv.value = &expr;
    ccv.complex_value = cv;

    return ngx_http_compile_complex_value(&ccv);
}


/*
 * Every location that combines a namespace with a gateway cache receives the
 * bypass predicate on its cache_bypass and no_cache lists.  The predicate is
 * inert while persistence is healthy and engages automatically when the
 * namespace cache is disabled, so stale content can never be served through
 * a namespace that could not establish a safe epoch.  This runs from
 * merge_loc_conf: the gateway module merges happen before this module's, so
 * the inherited cache settings are final by then.
 */
static ngx_int_t
ngx_http_cache_purge_inject_cache_bypass(ngx_conf_t *cf,
    ngx_http_cache_purge_loc_conf_t *conf)
{
    if (conf->namespace == NULL) {
        return NGX_OK;
    }

# if (NGX_HTTP_PROXY)
    {
        ngx_http_proxy_loc_conf_t  *plcf;

        plcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_proxy_module);
#  if (nginx_version >= 1007009)
        if (plcf->upstream.cache > 0)
#  else
        if (plcf->upstream.cache != NGX_CONF_UNSET_PTR
            && plcf->upstream.cache != NULL)
#  endif
        {
            if (ngx_http_cache_purge_add_bypass_predicate(
                    cf, &plcf->upstream.cache_bypass) != NGX_OK
                || ngx_http_cache_purge_add_bypass_predicate(
                    cf, &plcf->upstream.no_cache) != NGX_OK)
            {
                return NGX_ERROR;
            }
        }
    }
# endif
# if (NGX_HTTP_FASTCGI)
    {
        ngx_http_fastcgi_loc_conf_t  *flcf;

        flcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_fastcgi_module);
#  if (nginx_version >= 1007009)
        if (flcf->upstream.cache > 0)
#  else
        if (flcf->upstream.cache != NGX_CONF_UNSET_PTR
            && flcf->upstream.cache != NULL)
#  endif
        {
            if (ngx_http_cache_purge_add_bypass_predicate(
                    cf, &flcf->upstream.cache_bypass) != NGX_OK
                || ngx_http_cache_purge_add_bypass_predicate(
                    cf, &flcf->upstream.no_cache) != NGX_OK)
            {
                return NGX_ERROR;
            }
        }
    }
# endif
# if (NGX_HTTP_SCGI)
    {
        ngx_http_scgi_loc_conf_t  *slcf;

        slcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_scgi_module);
#  if (nginx_version >= 1007009)
        if (slcf->upstream.cache > 0)
#  else
        if (slcf->upstream.cache != NGX_CONF_UNSET_PTR
            && slcf->upstream.cache != NULL)
#  endif
        {
            if (ngx_http_cache_purge_add_bypass_predicate(
                    cf, &slcf->upstream.cache_bypass) != NGX_OK
                || ngx_http_cache_purge_add_bypass_predicate(
                    cf, &slcf->upstream.no_cache) != NGX_OK)
            {
                return NGX_ERROR;
            }
        }
    }
# endif
# if (NGX_HTTP_UWSGI)
    {
        ngx_http_uwsgi_loc_conf_t  *ulcf;

        ulcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_uwsgi_module);
#  if (nginx_version >= 1007009)
        if (ulcf->upstream.cache > 0)
#  else
        if (ulcf->upstream.cache != NGX_CONF_UNSET_PTR
            && ulcf->upstream.cache != NULL)
#  endif
        {
            if (ngx_http_cache_purge_add_bypass_predicate(
                    cf, &ulcf->upstream.cache_bypass) != NGX_OK
                || ngx_http_cache_purge_add_bypass_predicate(
                    cf, &ulcf->upstream.no_cache) != NGX_OK)
            {
                return NGX_ERROR;
            }
        }
    }
# endif

    return NGX_OK;
}
# endif /* NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI */


static ngx_int_t
ngx_http_cache_purge_variables(ngx_conf_t *cf)
{
    ngx_str_t             name = ngx_string("cache_purge_key");
    ngx_str_t             bypass = ngx_string("cache_purge_namespace_bypass");
    ngx_http_variable_t  *v;
# if (NGX_HTTP_PROXY)
    ngx_uint_t i;
    ngx_str_t names[] = {
        ngx_string("cache_purge_refresh_uri"),
        ngx_string("cache_purge_refresh_etag"),
        ngx_string("cache_purge_refresh_last_modified")
    };
# endif

    v = ngx_http_add_variable(cf, &name, NGX_HTTP_VAR_NOCACHEABLE);
    if (v == NULL) {
        return NGX_ERROR;
    }
    v->get_handler = ngx_http_cache_purge_key_variable;

    v = ngx_http_add_variable(cf, &bypass, NGX_HTTP_VAR_NOCACHEABLE);
    if (v == NULL) {
        return NGX_ERROR;
    }
    v->get_handler = ngx_http_cache_purge_bypass_variable;

# if (NGX_HTTP_PROXY)
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        v = ngx_http_add_variable(cf, &names[i], NGX_HTTP_VAR_NOCACHEABLE);
        if (v == NULL) {
            return NGX_ERROR;
        }
        v->get_handler = ngx_http_cache_refresh_variable;
        v->data = i;
    }
# endif
    return NGX_OK;
}


static char *
ngx_http_cache_purge_namespace_conf(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_cache_purge_main_conf_t *cmcf = conf;
    ngx_http_cache_purge_namespace_t **ns, *created;
    ngx_str_t                       *value;
    ssize_t                          size;

    (void) cmd;
    value = cf->args->elts;
    size = ngx_parse_size(&value[2]);
    if (size == NGX_ERROR) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: invalid namespace size \"%V\" "
                          "for namespace \"%V\"", &value[2], &value[1]);
        return NGX_CONF_ERROR;
    }
    created = ngx_http_cache_purge_namespace_create(cf, &value[1],
                                                    (size_t) size, &value[3]);
    if (created == NULL) {
        return NGX_CONF_ERROR;
    }
    ns = ngx_array_push(&cmcf->namespaces);
    if (ns == NULL) {
        return NGX_CONF_ERROR;
    }
    *ns = created;
    return NGX_CONF_OK;
}


static char *
ngx_http_cache_purge_key_conf(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_cache_purge_loc_conf_t *cplcf = conf;
    ngx_http_cache_purge_main_conf_t *cmcf;
    ngx_http_cache_purge_namespace_t **ns;
    ngx_http_compile_complex_value_t ccv;
    ngx_str_t                       *value;
    ngx_uint_t                       i;

    (void) cmd;
    if (cplcf->namespace != NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }
    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_cache_purge_module);
    value = cf->args->elts;
    ns = cmcf->namespaces.elts;
    for (i = 0; i < cmcf->namespaces.nelts; i++) {
        if (ns[i]->name.len == value[1].len
            && ngx_memcmp(ns[i]->name.data, value[1].data, value[1].len) == 0)
        {
            cplcf->namespace = ns[i];
            break;
        }
    }
    if (cplcf->namespace == NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: unknown namespace \"%V\" in "
                          "\"%V\"; declare it before use",
                          &value[1], &cmd->name);
        return NGX_CONF_ERROR;
    }
    ngx_memzero(&ccv, sizeof(ccv));
    ccv.cf = cf;
    ccv.value = &value[2];
    ccv.complex_value = &cplcf->logical_key;
    return ngx_http_compile_complex_value(&ccv) == NGX_OK
           ? NGX_CONF_OK : NGX_CONF_ERROR;
}


static char *
ngx_http_cache_purge_legacy(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf = conf;
    ngx_str_t                        *value = cf->args->elts;

    if (ngx_strcasecmp(value[1].data, (u_char *) "on") != 0
        && ngx_strcasecmp(value[1].data, (u_char *) "off") != 0)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
            "ngx_cache_purge: \"%V\" directive has invalid value \"%V\", "
            "expected \"on\" or \"off\"", &cmd->name, &value[1]);
        return NGX_CONF_ERROR;
    }
    if (!cmcf->legacy_status_seen) {
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
            "ngx_cache_purge: cache_purge_legacy_status is obsolete and ignored; "
            "v4 uses HTTP status and Cache-Purge-Code; remove this directive");
        cmcf->legacy_status_seen = 1;
    }
    return NGX_CONF_OK;
}


static char *
ngx_http_cache_purge_flag(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_str_t   *value;
    ngx_flag_t  *flag;

    value = cf->args->elts;
    flag = (ngx_flag_t *) ((u_char *) conf + cmd->offset);

    if (ngx_strcasecmp(value[1].data, (u_char *) "on") == 0) {
        *flag = 1;

    } else if (ngx_strcasecmp(value[1].data, (u_char *) "off") == 0) {
        *flag = 0;

    } else {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "has invalid value \"%V\", expected \"on\" or "
                           "\"off\"", &cmd->name, &value[1]);
        return NGX_CONF_ERROR;
    }

    return NGX_CONF_OK;
}


static char *
ngx_http_cache_purge_traffic_class_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf = conf;
    ngx_str_t                         *value, var;
    ngx_int_t                          index;
    ngx_uint_t                         i, j, n;
    size_t                             k;
    u_char                             c;

    if (cmcf->traffic_class_n != 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;
    n = cf->args->nelts - 2;

    if (n > NGX_CACHE_PURGE_CLASSES) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" takes at most %d "
                           "class names", &cmd->name, NGX_CACHE_PURGE_CLASSES);
        return NGX_CONF_ERROR;
    }

    /* Only a plain $variable or ${variable}; a constant or "$a-$b" is refused. */
    var = value[1];
    if (var.len < 2 || var.data[0] != '$') {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" needs a variable as its "
                           "first parameter, got \"%V\"", &cmd->name, &value[1]);
        return NGX_CONF_ERROR;
    }
    var.len--;
    var.data++;
    if (var.len > 2 && var.data[0] == '{' && var.data[var.len - 1] == '}') {
        var.len -= 2;
        var.data++;
    }

    /*
     * A variable name is letters, digits and "_". Without this check
     * "$http_a-$http_b" would pass: the "http_" prefix handler accepts any
     * header name, so the mixed value would resolve as a header called
     * "a-$http_b" that never exists and silently count nothing.
     */
    for (k = 0; k < var.len; k++) {
        c = var.data[k];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '_'))
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: \"%V\" needs a variable as "
                               "its first parameter, got \"%V\"",
                               &cmd->name, &value[1]);
            return NGX_CONF_ERROR;
        }
    }

    for (i = 0; i < n; i++) {
        if (value[i + 2].len == 0
            || value[i + 2].len > NGX_CACHE_PURGE_CLASS_NAME_MAX)
        {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: invalid traffic class name "
                               "\"%V\" (1..%d characters)", &value[i + 2],
                               NGX_CACHE_PURGE_CLASS_NAME_MAX);
            return NGX_CONF_ERROR;
        }
        for (k = 0; k < value[i + 2].len; k++) {
            c = value[i + 2].data[k];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                  || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "ngx_cache_purge: invalid traffic class "
                                   "name \"%V\" (use letters, digits, "
                                   "\"_\" and \"-\")", &value[i + 2]);
                return NGX_CONF_ERROR;
            }
        }
        for (j = 0; j < i; j++) {
            if (value[j + 2].len == value[i + 2].len
                && ngx_memcmp(value[j + 2].data, value[i + 2].data,
                              value[i + 2].len) == 0)
            {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "ngx_cache_purge: duplicate traffic class "
                                   "name \"%V\"", &value[i + 2]);
                return NGX_CONF_ERROR;
            }
        }
    }

    index = ngx_http_get_variable_index(cf, &var);
    if (index == NGX_ERROR) {
        return NGX_CONF_ERROR;
    }

    cmcf->traffic_class_index = (ngx_uint_t) index;
    for (i = 0; i < n; i++) {
        cmcf->traffic_class_names[i] = value[i + 2];
    }
    cmcf->traffic_class_n = n;

    return NGX_CONF_OK;
}




static char *
ngx_http_cache_purge_throttle(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_str_t   *value;
    ngx_msec_t  *delay;
    ngx_int_t    n;

    value = cf->args->elts;
    delay = (ngx_msec_t *) ((u_char *) conf + cmd->offset);

    if (*delay != NGX_CONF_UNSET_MSEC) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    n = ngx_atoi(value[1].data, value[1].len);
    if (n == NGX_ERROR) {
        return ngx_conf_set_msec_slot(cf, cmd, conf);
    }

    *delay = (ngx_msec_t) n;
    ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
                       "ngx_cache_purge: cache_purge_throttle_ms value \"%V\" "
                       "has no time "
                       "suffix, interpreting it as milliseconds; "
                       "use an explicit ms suffix", &value[1]);

    return NGX_CONF_OK;
}


static char *
ngx_http_cache_purge_thread_pool(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_cache_purge_loc_conf_t  *cplcf = conf;
    ngx_str_t                       *value;

    (void) cmd;
    if (cplcf->thread_pool_name.data != NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }
    value = cf->args->elts;
    if (value[1].len == 0 || value[1].len > NGX_CACHE_PURGE_KEY_MAX_LEN) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "requires a pool name of 1 to %d bytes; got %uz",
                           &cmd->name, NGX_CACHE_PURGE_KEY_MAX_LEN, value[1].len);
        return NGX_CONF_ERROR;
    }
    cplcf->thread_pool_name = value[1];
# if (NGX_THREADS && !NGX_WIN32)
    if (ngx_thread_pool_add(cf, &cplcf->thread_pool_name) == NULL) {
        return NGX_CONF_ERROR;
    }
# endif
    return NGX_CONF_OK;
}


static void *
ngx_http_cache_purge_create_main_conf(ngx_conf_t *cf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf;

    cmcf = ngx_pcalloc(cf->pool, sizeof(ngx_http_cache_purge_main_conf_t));
    if (cmcf == NULL) {
        return NULL;
    }

    if (ngx_array_init(&cmcf->queue_status_locations, cf->pool, 1,
                       sizeof(ngx_http_cache_purge_loc_conf_t *)) != NGX_OK)
    {
        return NULL;
    }
    if (ngx_array_init(&cmcf->namespaces, cf->pool, 1,
                       sizeof(ngx_http_cache_purge_namespace_t *)) != NGX_OK)
    {
        return NULL;
    }

    cmcf->paths = &cf->cycle->paths;
    cmcf->background_purge    = NGX_CONF_UNSET;
    cmcf->queue_size          = NGX_CONF_UNSET_UINT;
    cmcf->batch_size          = NGX_CONF_UNSET_UINT;
    cmcf->throttle_ms         = NGX_CONF_UNSET_MSEC;
    cmcf->vary_aware          = NGX_CONF_UNSET;

    return cmcf;
}


static char *
ngx_http_cache_purge_init_main_conf(ngx_conf_t *cf, void *conf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf = conf;
    ngx_str_t                          name = ngx_string("cache_purge_queue");
    ngx_list_part_t                   *part;
    ngx_shm_zone_t                    *zones, *old_zone;
    ngx_uint_t                         i;
    size_t                             shm_size;
    size_t                             stride, metadata, bytes;
    ngx_path_t                       **paths;

    ngx_conf_init_value(cmcf->background_purge,    0);
    ngx_conf_init_uint_value(cmcf->queue_size,
                             NGX_CACHE_PURGE_QUEUE_SIZE_DEFAULT);
    ngx_conf_init_uint_value(cmcf->batch_size,
                             NGX_CACHE_PURGE_BATCH_SIZE_DEFAULT);
    ngx_conf_init_msec_value(cmcf->throttle_ms,
                             NGX_CACHE_PURGE_THROTTLE_MS_DEFAULT);
    /* Default off: vary-aware walk adds cost; opt in explicitly */
    ngx_conf_init_value(cmcf->vary_aware,          0);

    /* The capacity and batch size are positive task limits. */
    if (cmcf->queue_size == 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: cache_purge_queue_size must be "
                           "greater than 0");
        return NGX_CONF_ERROR;
    }

    if (cmcf->batch_size == 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: cache_purge_batch_size must be "
                           "greater than 0");
        return NGX_CONF_ERROR;
    }

    if (cmcf->batch_size > NGX_CACHE_PURGE_BATCH_SIZE_MAX) {
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
                           "ngx_cache_purge: cache_purge_batch_size %ui "
                           "exceeds %d, using %d",
                           cmcf->batch_size, NGX_CACHE_PURGE_BATCH_SIZE_MAX,
                           NGX_CACHE_PURGE_BATCH_SIZE_MAX);
        cmcf->batch_size = NGX_CACHE_PURGE_BATCH_SIZE_MAX;
    }

    if (cmcf->throttle_ms == 0
        || cmcf->throttle_ms > (ngx_msec_t) -1 / 20)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: cache_purge_throttle_ms %M is "
                           "out of range, "
                           "expected 1 to %M ms", cmcf->throttle_ms,
                           (ngx_msec_t) -1 / 20);
        return NGX_CONF_ERROR;
    }

    old_zone = NULL;
    if (cf->cycle->old_cycle != NULL) {
        part = &cf->cycle->old_cycle->shared_memory.part;
        while (part != NULL && old_zone == NULL) {
            zones = part->elts;
            for (i = 0; i < part->nelts; i++) {
                if (zones[i].tag == &ngx_http_cache_purge_module
                    && zones[i].shm.name.len == name.len
                    && ngx_memcmp(zones[i].shm.name.data, name.data,
                                  name.len) == 0)
                {
                    old_zone = &zones[i];
                    break;
                }
            }
            part = part->next;
        }
    }

    /* Existing tasks still drain after new tasks are disabled. */
    if (!cmcf->background_purge && cmcf->namespaces.nelts == 0 && old_zone == NULL
        && cmcf->queue_status_locations.nelts == 0)
    {
        return NGX_CONF_OK;
    }

    /*
     * Queue capacity counts pending and assigned allocations together.
     * Reserve two item/key allowances per credit for slab rounding and
     * variable inline keys/pool names.  Each cache path also reserves its
     * record/name plus a cache-line-aligned stats slot per process, doubled
     * for reload metadata.  Round the total to native pages below and keep
     * at least NGX_CACHE_PURGE_SHM_MIN_PAGES for slab metadata.
     *
     * This is a conservative native-layout estimate, not a portable bytes-
     * per-task ABI.  Long keys, pool names and reload protection records can
     * exhaust the slab before the configured task count.  Namespace zones,
     * request pools, traversal buffers and thread stacks are separate.
     */
    stride = 2 * (sizeof(ngx_http_cache_purge_queue_item_t)
                  + 2 * (NGX_CACHE_PURGE_KEY_MAX_LEN + 1));

    if (cmcf->queue_size > ((size_t) -1
                            - (ngx_pagesize - 1)
                            - sizeof(ngx_http_cache_purge_queue_t)) / stride)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: cache_purge_queue_size %ui "
                           "overflows shared "
                           "memory size calculation", cmcf->queue_size);
        return NGX_CONF_ERROR;
    }

    shm_size = sizeof(ngx_http_cache_purge_queue_t)
             + cmcf->queue_size * stride;
    metadata = 0;
    paths = cmcf->paths->elts;
    for (i = 0; i < cmcf->paths->nelts; i++) {
        if (paths[i]->manager == NULL || paths[i]->loader == NULL) {
            continue;
        }
        bytes = ngx_align(sizeof(ngx_http_cache_purge_stats_t),
                          ngx_max(ngx_cacheline_size, 64)) * NGX_MAX_PROCESSES
                + ngx_max(ngx_cacheline_size, 64)
                + sizeof(ngx_http_cache_purge_path_t) + paths[i]->name.len + 1;
        if (bytes > ((size_t) -1 - metadata) / 2) {
            return NGX_CONF_ERROR;
        }
        metadata += 2 * bytes;
    }
    if (metadata > (size_t) -1 - (ngx_pagesize - 1)
        || shm_size > (size_t) -1 - metadata - (ngx_pagesize - 1))
    {
        return NGX_CONF_ERROR;
    }
    shm_size += metadata;

    /*
     * Allow for slab metadata and page alignment, even at a capacity of
     * one task.  The page size is native to the host.
     */
    shm_size = ngx_align(shm_size, ngx_pagesize);

    if (shm_size < NGX_CACHE_PURGE_SHM_MIN_PAGES * ngx_pagesize) {
        shm_size = NGX_CACHE_PURGE_SHM_MIN_PAGES * ngx_pagesize;
    }

    /* nginx replaces differently sized zones, abandoning their backlog. */
    if (old_zone != NULL && shm_size != old_zone->shm.size) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: cache_purge_queue_size changes "
                           "the shared zone "
                           "size from %uz to %uz bytes, which would abandon "
                           "queued purges; drain the queue and restart nginx",
                           old_zone->shm.size, shm_size);
        return NGX_CONF_ERROR;
    }

    cmcf->shm_zone = ngx_shared_memory_add(cf, &name, shm_size,
                                           &ngx_http_cache_purge_module);
    if (cmcf->shm_zone == NULL) {
        return NGX_CONF_ERROR;
    }

    cmcf->shm_zone->init = ngx_http_cache_purge_init_shm_zone;
    cmcf->shm_zone->data = cmcf;

    return NGX_CONF_OK;
}

/* Reject paths that do not name a registered cache. */
static ngx_int_t
ngx_http_cache_purge_postconfiguration(ngx_conf_t *cf)
{
    ngx_http_cache_purge_main_conf_t  *cmcf;
    ngx_http_cache_purge_loc_conf_t  **locations;
    ngx_path_t                       **paths;
    ngx_str_t                         *name;
    ngx_uint_t                         i, j;
    size_t                             len;
    ngx_http_core_main_conf_t          *core;
    ngx_http_handler_pt                *handler;
    ngx_list_part_t                    *part;
    ngx_shm_zone_t                     *zones;
    ngx_http_cache_purge_namespace_t  **namespaces;
    size_t                             prefix;

    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_cache_purge_module);
    locations = cmcf->queue_status_locations.elts;
    paths = cmcf->paths->elts;
    namespaces = cmcf->namespaces.elts;
    prefix = sizeof("cache_purge_namespace:") - 1;
    if (cf->cycle->old_cycle != NULL) {
        part = &cf->cycle->old_cycle->shared_memory.part;
        for ( ;; part = part->next) {
            zones = part->elts;
            for (i = 0; i < part->nelts; i++) {
                if (zones[i].tag != &ngx_http_cache_purge_module
                    || zones[i].shm.name.len <= prefix
                    || ngx_memcmp(zones[i].shm.name.data,
                                  "cache_purge_namespace:", prefix))
                {
                    continue;
                }
                for (j = 0; j < cmcf->namespaces.nelts; j++) {
                    if (namespaces[j]->zone == &zones[i]
                        || (namespaces[j]->zone->shm.name.len == zones[i].shm.name.len
                            && ngx_memcmp(namespaces[j]->zone->shm.name.data,
                                          zones[i].shm.name.data, zones[i].shm.name.len) == 0))
                    {
                        break;
                    }
                }
                if (j == cmcf->namespaces.nelts) {
                    ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                        "ngx_cache_purge: removing namespace shared zone "
                        "\"%V\" requires a full restart", &zones[i].shm.name);
                    return NGX_ERROR;
                }
            }
            if (part->next == NULL) {
                break;
            }
        }
    }

    for (i = 0; i < cmcf->queue_status_locations.nelts; i++) {
        name = &locations[i]->queue_status_cache_path;

        for (j = 0; j < cmcf->paths->nelts; j++) {
            if (paths[j]->manager == NULL || paths[j]->loader == NULL) {
                continue;
            }

            len = ngx_http_cache_purge_path_length(&paths[j]->name);
            if (name->len == len
                && ngx_http_cache_purge_path_equal(name->data,
                                                  paths[j]->name.data, len))
            {
                break;
            }
        }

        if (j == cmcf->paths->nelts) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: cache_purge_queue_status: "
                               "unknown cache "
                               "path \"%V\"", name);
            return NGX_ERROR;
        }
    }

    if (cmcf->traffic_class_n != 0 && cmcf->queue_status_locations.nelts == 0) {
        ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
                           "ngx_cache_purge: \"cache_purge_traffic_class\" "
                           "has nothing to report without a "
                           "\"cache_purge_queue_status\" location");
    }

    if (cmcf->shm_zone != NULL) {
        core = ngx_http_conf_get_module_main_conf(cf, ngx_http_core_module);
        handler = ngx_array_push(&core->phases[NGX_HTTP_LOG_PHASE].handlers);
        if (handler == NULL) {
            return NGX_ERROR;
        }
        *handler = ngx_http_cache_purge_log;
# if (NGX_HTTP_PROXY)
        handler = ngx_array_push(&core->phases[NGX_HTTP_PREACCESS_PHASE].handlers);
        if (handler == NULL) {
            return NGX_ERROR;
        }
        *handler = ngx_http_cache_refresh_guard;
# endif
    }
    return NGX_OK;
}


/*
 * Reattach the existing zone on reload or in a Windows worker.
 * All shared edits hold the zone lock; slab calls expect it to be held.
 * Dead-worker lock release does not repair an incomplete list edit.
 */

/*
 * A missing file is an expected race with another worker or the cache
 * manager.  Report other deletion errors.
 */
/*
 * Workers cache their clocks independently.  Signed elapsed time handles
 * rollover and clamps a slightly newer timestamp to zero.
 */
/* Install the same path protection for every directory walk. */

/* Bounded recovery; persistent nodes are inspected only under the zone lock. */

/* Shared lexical path comparisons. */


/* -- path metadata ------------------------------------------------------ */

/* The zone lock is held.  Names and records persist to restart. */
/* -- JSON endpoint ------------------------------------------------------ */

static char *
ngx_http_cache_purge_queue_status_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_cache_purge_loc_conf_t   *cplcf = conf;
    ngx_http_cache_purge_loc_conf_t  **location;
    ngx_http_cache_purge_main_conf_t  *cmcf;
    ngx_http_core_loc_conf_t          *clcf;
    ngx_str_t                         *value;

    (void) cmd;

    if (cplcf->queue_status_cache_path.data != NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;
    if (value[1].len == 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "requires a non-empty cache path", &cmd->name);
        return NGX_CONF_ERROR;
    }

    cplcf->queue_status_cache_path = value[1];
    if (ngx_conf_full_name(cf->cycle, &cplcf->queue_status_cache_path, 0)
        != NGX_OK)
    {
        return NGX_CONF_ERROR;
    }
    cplcf->queue_status_cache_path.len =
        ngx_http_cache_purge_path_length(&cplcf->queue_status_cache_path);

    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_cache_purge_module);
    location = ngx_array_push(&cmcf->queue_status_locations);
    if (location == NULL) {
        return NGX_CONF_ERROR;
    }
    *location = cplcf;

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    clcf->handler = ngx_http_cache_purge_queue_status_handler;

    return NGX_CONF_OK;
}

/* Approximate snapshot: no mutex and no atomic read-modify-write operations. */


/* -- file-walk helpers -------------------------------------------------- */

/* Compare complete path components; no trailing zero is needed. */


/* -- FastCGI ------------------------------------------------------------ */

# if (NGX_HTTP_FASTCGI)
char *
ngx_http_fastcgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_compile_complex_value_t  ccv;
    ngx_http_cache_purge_loc_conf_t  *cplcf;
    ngx_http_core_loc_conf_t         *clcf;
    ngx_http_fastcgi_loc_conf_t      *flcf;
    ngx_str_t                        *value;
#  if (nginx_version >= 1007009)
    ngx_http_complex_value_t  cv;
#  endif

    (void) cmd;
    (void) conf;

    cplcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_cache_purge_module);

    if (cplcf->fastcgi.enable != NGX_CONF_UNSET) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts != 3) {
        return ngx_http_cache_purge_conf(cf, &cplcf->fastcgi);
    }

    if (cf->cmd_type & (NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF)) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "(separate location syntax) is not allowed here",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    flcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_fastcgi_module);

#  if (nginx_version >= 1007009)
    if (flcf->upstream.cache > 0)
#  else
    if (flcf->upstream.cache != NGX_CONF_UNSET_PTR
        && flcf->upstream.cache != NULL)
#  endif
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"fastcgi_cache\"",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (flcf->upstream.upstream || flcf->fastcgi_lengths) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"fastcgi_pass\"",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (flcf->upstream.store > 0
#  if (nginx_version < 1007009)
        || flcf->upstream.store_lengths
#  endif
       )
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"fastcgi_store\"",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;

#  if (nginx_version >= 1007009)
    flcf->upstream.cache = 1;

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[1];
    ccv.complex_value = &cv;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    if (cv.lengths != NULL) {
        flcf->upstream.cache_value = ngx_palloc(cf->pool,
                                        sizeof(ngx_http_complex_value_t));
        if (flcf->upstream.cache_value == NULL) {
            return NGX_CONF_ERROR;
        }
        *flcf->upstream.cache_value = cv;
    } else {
        flcf->upstream.cache_zone = ngx_shared_memory_add(cf, &value[1], 0,
                                        &ngx_http_fastcgi_module);
        if (flcf->upstream.cache_zone == NULL) {
            return NGX_CONF_ERROR;
        }
    }
#  else
    flcf->upstream.cache = ngx_shared_memory_add(cf, &value[1], 0,
                               &ngx_http_fastcgi_module);
    if (flcf->upstream.cache == NULL) {
        return NGX_CONF_ERROR;
    }
#  endif

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[2];
    ccv.complex_value = &flcf->cache_key;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    cplcf->fastcgi.enable = 0;
    cplcf->conf           = &cplcf->fastcgi;
    clcf->handler         = ngx_http_fastcgi_cache_purge_handler;

    return NGX_CONF_OK;
}


# endif /* NGX_HTTP_FASTCGI */


/* -- Proxy -------------------------------------------------------------- */

# if (NGX_HTTP_PROXY)
char *
ngx_http_proxy_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_compile_complex_value_t  ccv;
    ngx_http_cache_purge_loc_conf_t  *cplcf;
    ngx_http_core_loc_conf_t         *clcf;
    ngx_http_proxy_loc_conf_t        *plcf;
    ngx_str_t                        *value;
#  if (nginx_version >= 1007009)
    ngx_http_complex_value_t  cv;
#  endif

    (void) cmd;
    (void) conf;

    cplcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_cache_purge_module);

    if (cplcf->proxy.enable != NGX_CONF_UNSET) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts != 3) {
        return ngx_http_cache_purge_conf(cf, &cplcf->proxy);
    }

    if (cf->cmd_type & (NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF)) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "(separate location syntax) is not allowed here",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    plcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_proxy_module);

#  if (nginx_version >= 1007009)
    if (plcf->upstream.cache > 0)
#  else
    if (plcf->upstream.cache != NGX_CONF_UNSET_PTR
        && plcf->upstream.cache != NULL)
#  endif
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"proxy_cache\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (plcf->upstream.upstream || plcf->proxy_lengths) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"proxy_pass\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (plcf->upstream.store > 0
#  if (nginx_version < 1007009)
        || plcf->upstream.store_lengths
#  endif
       )
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"proxy_store\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;

    /*
     * Store the zone and key in this location's own settings.  Altering
     * core proxy cache state here also changes core location merging.
     */
#  if (nginx_version >= 1007009)
    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[1];
    ccv.complex_value = &cv;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    if (cv.lengths != NULL) {
        /* dynamic zone expression -- allocate a persistent copy */
        cplcf->proxy_separate_value = ngx_palloc(cf->pool,
                                          sizeof(ngx_http_complex_value_t));
        if (cplcf->proxy_separate_value == NULL) {
            return NGX_CONF_ERROR;
        }
        *cplcf->proxy_separate_value = cv;
    } else {
        /* static zone name -- look it up in shared memory table */
        cplcf->proxy_separate_zone = ngx_shared_memory_add(cf, &value[1], 0,
                                         &ngx_http_proxy_module);
        if (cplcf->proxy_separate_zone == NULL) {
            return NGX_CONF_ERROR;
        }
    }
#  else
    /* nginx < 1.7.9: cache is just a shm_zone pointer */
    cplcf->proxy_separate_zone = ngx_shared_memory_add(cf, &value[1], 0,
                                      &ngx_http_proxy_module);
    if (cplcf->proxy_separate_zone == NULL) {
        return NGX_CONF_ERROR;
    }
#  endif

    /* compile the purge-key template into our own field */
    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[2];
    ccv.complex_value = &cplcf->proxy_separate_key;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    cplcf->proxy.enable = 0;
    cplcf->conf         = &cplcf->proxy;
    clcf->handler       = ngx_http_proxy_cache_purge_handler;

    return NGX_CONF_OK;
}


# endif /* NGX_HTTP_PROXY */


/* -- SCGI --------------------------------------------------------------- */

# if (NGX_HTTP_SCGI)
char *
ngx_http_scgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_compile_complex_value_t  ccv;
    ngx_http_cache_purge_loc_conf_t  *cplcf;
    ngx_http_core_loc_conf_t         *clcf;
    ngx_http_scgi_loc_conf_t         *slcf;
    ngx_str_t                        *value;
#  if (nginx_version >= 1007009)
    ngx_http_complex_value_t  cv;
#  endif

    (void) cmd;
    (void) conf;

    cplcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_cache_purge_module);

    if (cplcf->scgi.enable != NGX_CONF_UNSET) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts != 3) {
        return ngx_http_cache_purge_conf(cf, &cplcf->scgi);
    }

    if (cf->cmd_type & (NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF)) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "(separate location syntax) is not allowed here",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    slcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_scgi_module);

#  if (nginx_version >= 1007009)
    if (slcf->upstream.cache > 0)
#  else
    if (slcf->upstream.cache != NGX_CONF_UNSET_PTR
        && slcf->upstream.cache != NULL)
#  endif
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"scgi_cache\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (slcf->upstream.upstream || slcf->scgi_lengths) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"scgi_pass\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;

#  if (nginx_version >= 1007009)
    slcf->upstream.cache = 1;

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[1];
    ccv.complex_value = &cv;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    if (cv.lengths != NULL) {
        slcf->upstream.cache_value = ngx_palloc(cf->pool,
                                        sizeof(ngx_http_complex_value_t));
        if (slcf->upstream.cache_value == NULL) {
            return NGX_CONF_ERROR;
        }
        *slcf->upstream.cache_value = cv;
    } else {
        slcf->upstream.cache_zone = ngx_shared_memory_add(cf, &value[1], 0,
                                        &ngx_http_scgi_module);
        if (slcf->upstream.cache_zone == NULL) {
            return NGX_CONF_ERROR;
        }
    }
#  else
    slcf->upstream.cache = ngx_shared_memory_add(cf, &value[1], 0,
                               &ngx_http_scgi_module);
    if (slcf->upstream.cache == NULL) {
        return NGX_CONF_ERROR;
    }
#  endif

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[2];
    ccv.complex_value = &slcf->cache_key;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    cplcf->scgi.enable = 0;
    cplcf->conf        = &cplcf->scgi;
    clcf->handler      = ngx_http_scgi_cache_purge_handler;

    return NGX_CONF_OK;
}


# endif /* NGX_HTTP_SCGI */


/* -- uWSGI -------------------------------------------------------------- */

# if (NGX_HTTP_UWSGI)
char *
ngx_http_uwsgi_cache_purge_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_compile_complex_value_t  ccv;
    ngx_http_cache_purge_loc_conf_t  *cplcf;
    ngx_http_core_loc_conf_t         *clcf;
    ngx_http_uwsgi_loc_conf_t        *ulcf;
    ngx_str_t                        *value;
#  if (nginx_version >= 1007009)
    ngx_http_complex_value_t  cv;
#  endif

    (void) cmd;
    (void) conf;

    cplcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_cache_purge_module);

    if (cplcf->uwsgi.enable != NGX_CONF_UNSET) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts != 3) {
        return ngx_http_cache_purge_conf(cf, &cplcf->uwsgi);
    }

    if (cf->cmd_type & (NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF)) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "(separate location syntax) is not allowed here",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    ulcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_uwsgi_module);

#  if (nginx_version >= 1007009)
    if (ulcf->upstream.cache > 0)
#  else
    if (ulcf->upstream.cache != NGX_CONF_UNSET_PTR
        && ulcf->upstream.cache != NULL)
#  endif
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"uwsgi_cache\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (ulcf->upstream.upstream || ulcf->uwsgi_lengths) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is incompatible with \"uwsgi_pass\"", &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;

#  if (nginx_version >= 1007009)
    ulcf->upstream.cache = 1;

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[1];
    ccv.complex_value = &cv;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    if (cv.lengths != NULL) {
        ulcf->upstream.cache_value = ngx_palloc(cf->pool,
                                        sizeof(ngx_http_complex_value_t));
        if (ulcf->upstream.cache_value == NULL) {
            return NGX_CONF_ERROR;
        }
        *ulcf->upstream.cache_value = cv;
    } else {
        ulcf->upstream.cache_zone = ngx_shared_memory_add(cf, &value[1], 0,
                                        &ngx_http_uwsgi_module);
        if (ulcf->upstream.cache_zone == NULL) {
            return NGX_CONF_ERROR;
        }
    }
#  else
    ulcf->upstream.cache = ngx_shared_memory_add(cf, &value[1], 0,
                               &ngx_http_uwsgi_module);
    if (ulcf->upstream.cache == NULL) {
        return NGX_CONF_ERROR;
    }
#  endif

    ngx_memzero(&ccv, sizeof(ngx_http_compile_complex_value_t));
    ccv.cf            = cf;
    ccv.value         = &value[2];
    ccv.complex_value = &ulcf->cache_key;

    if (ngx_http_compile_complex_value(&ccv) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    cplcf->uwsgi.enable = 0;
    cplcf->conf         = &cplcf->uwsgi;
    clcf->handler       = ngx_http_uwsgi_cache_purge_handler;

    return NGX_CONF_OK;
}


# endif /* NGX_HTTP_UWSGI */


/* -- response type directive -------------------------------------------- */

char *
ngx_http_cache_purge_response_type_conf(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_http_cache_purge_loc_conf_t  *cplcf = conf;
    ngx_str_t                        *value;

    (void) cmd;

    if (cplcf->response_type != NGX_CONF_UNSET_UINT) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "is duplicate", &cmd->name);
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts != 2) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: \"%V\" directive "
                           "requires exactly one argument: html|json|xml|text|none",
                           &cmd->name);
        return NGX_CONF_ERROR;
    }

    value = cf->args->elts;

    if (ngx_strcmp(value[1].data, "html") == 0) {
        cplcf->response_type = NGX_CACHE_PURGE_RESPONSE_TYPE_HTML;
    } else if (ngx_strcmp(value[1].data, "json") == 0) {
        cplcf->response_type = NGX_CACHE_PURGE_RESPONSE_TYPE_JSON;
    } else if (ngx_strcmp(value[1].data, "xml") == 0) {
        cplcf->response_type = NGX_CACHE_PURGE_RESPONSE_TYPE_XML;
    } else if (ngx_strcmp(value[1].data, "text") == 0) {
        cplcf->response_type = NGX_CACHE_PURGE_RESPONSE_TYPE_TEXT;
    } else if (ngx_strcmp(value[1].data, "none") == 0) {
        cplcf->response_type = NGX_CACHE_PURGE_RESPONSE_TYPE_NONE;
    } else {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
            "ngx_cache_purge: invalid parameter \"%V\", expected "
            "html|json|xml|text|none",
            &value[1]);
        return NGX_CONF_ERROR;
    }

    return NGX_CONF_OK;
}


/* -- access control ----------------------------------------------------- */


/* -- response builder --------------------------------------------------- */

/* Count extra bytes or write the key in its response representation. */


/* -- cache get helper (nginx >= 1.7.9) --------------------------------- */

/* -- configuration parser ----------------------------------------------- */

char *
ngx_http_cache_purge_conf(ngx_conf_t *cf, ngx_http_cache_purge_conf_t *cpcf)
{
    ngx_cidr_t      cidr;
    ngx_in_cidr_t  *access;
# if (NGX_HAVE_INET6)
    ngx_in6_cidr_t  *access6;
# endif
    ngx_str_t  *value;
    ngx_int_t   rc;
    ngx_uint_t  i, from_position;

    from_position = 2;
    value         = cf->args->elts;

    if (ngx_strcmp(value[1].data, "off") == 0) {
        cpcf->enable = 0;
        return NGX_CONF_OK;

    } else if (ngx_strcmp(value[1].data, "on") == 0) {
        ngx_str_set(&cpcf->method, "PURGE");
    } else {
        cpcf->method = value[1];
    }

    if (cf->args->nelts < 4) {
        cpcf->enable = 1;
        return NGX_CONF_OK;
    }

    if (ngx_strcmp(value[from_position].data, "purge_all") == 0) {
        cpcf->purge_all = 1;
        from_position++;
    }

    if (ngx_strcmp(value[from_position].data, "from") != 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
            "ngx_cache_purge: invalid parameter \"%V\", expected \"from\" "
            "keyword",
            &value[from_position]);
        return NGX_CONF_ERROR;
    }

    if (from_position + 1 == cf->args->nelts) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "ngx_cache_purge: missing address after \"from\"");
        return NGX_CONF_ERROR;
    }

    if (ngx_strcmp(value[from_position + 1].data, "all") == 0) {
        if (from_position + 2 != cf->args->nelts) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: invalid parameter \"%V\" "
                               "after \"all\"",
                               &value[from_position + 2]);
            return NGX_CONF_ERROR;
        }
        cpcf->enable = 1;
        return NGX_CONF_OK;
    }

    for (i = from_position + 1; i < cf->args->nelts; i++) {
        rc = ngx_ptocidr(&value[i], &cidr);

        if (rc == NGX_ERROR) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                "ngx_cache_purge: invalid parameter \"%V\"", &value[i]);
            return NGX_CONF_ERROR;
        }

        if (rc == NGX_DONE) {
            ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
                "ngx_cache_purge: low address bits of %V are meaningless",
                &value[i]);
        }

        switch (cidr.family) {
        case AF_INET:
            if (cpcf->access == NULL) {
                cpcf->access = ngx_array_create(cf->pool,
                    cf->args->nelts - (from_position + 1),
                    sizeof(ngx_in_cidr_t));
                if (cpcf->access == NULL) {
                    return NGX_CONF_ERROR;
                }
            }

            access = ngx_array_push(cpcf->access);
            if (access == NULL) {
                return NGX_CONF_ERROR;
            }

            access->mask = cidr.u.in.mask;
            access->addr = cidr.u.in.addr;
            break;

# if (NGX_HAVE_INET6)
        case AF_INET6:
            if (cpcf->access6 == NULL) {
                cpcf->access6 = ngx_array_create(cf->pool,
                    cf->args->nelts - (from_position + 1),
                    sizeof(ngx_in6_cidr_t));
                if (cpcf->access6 == NULL) {
                    return NGX_CONF_ERROR;
                }
            }

            access6 = ngx_array_push(cpcf->access6);
            if (access6 == NULL) {
                return NGX_CONF_ERROR;
            }

            access6->mask = cidr.u.in6.mask;
            access6->addr = cidr.u.in6.addr;
            break;
# endif
        }
    }

    cpcf->enable = 1;

    return NGX_CONF_OK;
}


/* -- location configuration --------------------------------------------- */

# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
static void
ngx_http_cache_purge_merge_conf(ngx_http_cache_purge_conf_t *conf,
    ngx_http_cache_purge_conf_t *prev)
{
    if (conf->enable == NGX_CONF_UNSET) {
        if (prev->enable == 1) {
            conf->enable    = prev->enable;
            conf->method    = prev->method;
            conf->purge_all = prev->purge_all;
            conf->access    = prev->access;
            conf->access6   = prev->access6;
        } else {
            conf->enable = 0;
        }
    }
}
# endif

void *
ngx_http_cache_purge_create_loc_conf(ngx_conf_t *cf)
{
    ngx_http_cache_purge_loc_conf_t  *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_http_cache_purge_loc_conf_t));
    if (conf == NULL) {
        return NULL;
    }

# if (NGX_HTTP_PROXY)
    conf->refresh_timeout = NGX_CONF_UNSET_MSEC;
    conf->refresh_batch = NGX_CONF_UNSET_UINT;
# endif

    /*
     * set by ngx_pcalloc():
     *   conf->*.method         = { 0, NULL }
     *   conf->*.access         = NULL
     *   conf->*.access6        = NULL
     *   conf->handler          = NULL
     *   conf->original_handler = NULL
     */

# if (NGX_HTTP_FASTCGI)
    conf->fastcgi.enable = NGX_CONF_UNSET;
# endif
# if (NGX_HTTP_PROXY)
    conf->proxy.enable   = NGX_CONF_UNSET;
# endif
# if (NGX_HTTP_SCGI)
    conf->scgi.enable    = NGX_CONF_UNSET;
# endif
# if (NGX_HTTP_UWSGI)
    conf->uwsgi.enable   = NGX_CONF_UNSET;
# endif

    conf->response_type = NGX_CONF_UNSET_UINT;
    conf->conf     = NGX_CONF_UNSET_PTR;

    return conf;
}


char *
ngx_http_cache_purge_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_http_cache_purge_loc_conf_t   *prev = parent;
    ngx_http_cache_purge_loc_conf_t   *conf = child;
    ngx_http_core_loc_conf_t          *clcf;
    ngx_http_cache_purge_main_conf_t  *cmcf;
    ngx_http_cache_purge_loc_conf_t  **location;
    ngx_flag_t                         has_local_purge_handler;
# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
    ngx_flag_t                         has_matching_upstream_purge;
# endif
# if (NGX_HTTP_FASTCGI)
    ngx_http_fastcgi_loc_conf_t       *flcf;
# endif
# if (NGX_HTTP_PROXY)
    ngx_http_proxy_loc_conf_t         *plcf;
# endif
# if (NGX_HTTP_SCGI)
    ngx_http_scgi_loc_conf_t          *slcf;
# endif
# if (NGX_HTTP_UWSGI)
    ngx_http_uwsgi_loc_conf_t         *ulcf;
# endif
    /*
     * Save the local handler for explicit directives and named locations.
     * An if-block has no local handler: inherit the saved parent handler
     * instead, so ordinary HTTP traffic still reaches its content handler.
     * Preserve the method gate in anonymous locations.
     */
# if (NGX_HTTP_FASTCGI)
    ngx_flag_t  fastcgi_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_PROXY)
    ngx_flag_t  proxy_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_SCGI)
    ngx_flag_t  scgi_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_UWSGI)
    ngx_flag_t  uwsgi_purge_explicitly_enabled;
# endif

    if (conf->namespace == NULL) {
        conf->namespace = prev->namespace;
        conf->logical_key = prev->logical_key;
    }

# if (NGX_HTTP_PROXY)
    if (conf->proxy.enable == NGX_CONF_UNSET
        && conf->proxy_separate_zone == NULL
        && conf->proxy_separate_value == NULL)
    {
        conf->proxy_separate_zone  = prev->proxy_separate_zone;
        conf->proxy_separate_value = prev->proxy_separate_value;
        conf->proxy_separate_key   = prev->proxy_separate_key;
        conf->refresh             = prev->refresh;
    }
    ngx_conf_merge_msec_value(conf->refresh_timeout, prev->refresh_timeout, 10000);
    ngx_conf_merge_uint_value(conf->refresh_batch, prev->refresh_batch,
                              NGX_CACHE_PURGE_REFRESH_BATCH);
    if (conf->refresh_location.data == NULL) {
        conf->refresh_location = prev->refresh_location;
        conf->refresh_prefix = prev->refresh_prefix;
    }
    if (conf->refresh && conf->namespace == NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: \"proxy_cache_refresh\" requires "
                          "\"cache_purge_key\"");
        return NGX_CONF_ERROR;
    }
    if (conf->refresh && conf->refresh_location.data == NULL) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: \"proxy_cache_refresh\" requires "
                          "\"cache_purge_refresh_profile\"");
        return NGX_CONF_ERROR;
    }
    if (conf->refresh && (conf->refresh_timeout == 0
                         || conf->refresh_timeout > 3600000))
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: \"cache_purge_refresh_timeout\" "
                          "%M ms is out of range, expected 1 to 3600000 ms",
                          conf->refresh_timeout);
        return NGX_CONF_ERROR;
    }
    if (conf->refresh_batch == 0
        || conf->refresh_batch > NGX_CACHE_PURGE_REFRESH_BATCH_MAX)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                          "ngx_cache_purge: \"cache_purge_refresh_batch\" "
                          "%ui is out of range, expected 1 to %d",
                          conf->refresh_batch,
                          NGX_CACHE_PURGE_REFRESH_BATCH_MAX);
        return NGX_CONF_ERROR;
    }
# endif

    ngx_conf_merge_str_value(conf->thread_pool_name,
                             prev->thread_pool_name, "default");
    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_cache_purge_module);

# if (NGX_HTTP_FASTCGI)
    fastcgi_purge_explicitly_enabled = (conf->fastcgi.enable == 1);
# endif
# if (NGX_HTTP_PROXY)
    proxy_purge_explicitly_enabled   = (conf->proxy.enable   == 1);
# endif
# if (NGX_HTTP_SCGI)
    scgi_purge_explicitly_enabled    = (conf->scgi.enable    == 1);
# endif
# if (NGX_HTTP_UWSGI)
    uwsgi_purge_explicitly_enabled   = (conf->uwsgi.enable   == 1);
# endif

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);

    ngx_conf_merge_uint_value(conf->response_type, prev->response_type,
                              NGX_CACHE_PURGE_RESPONSE_TYPE_JSON);

    has_local_purge_handler = (conf->conf != NGX_CONF_UNSET_PTR);
# if (NGX_HTTP_FASTCGI)
    has_local_purge_handler |= fastcgi_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_PROXY)
    has_local_purge_handler |= proxy_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_SCGI)
    has_local_purge_handler |= scgi_purge_explicitly_enabled;
# endif
# if (NGX_HTTP_UWSGI)
    has_local_purge_handler |= uwsgi_purge_explicitly_enabled;
# endif

    if (conf->queue_status_cache_path.data != NULL) {
        if (conf->conf != NGX_CONF_UNSET_PTR) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: "
                               "cache_purge_queue_status conflicts with a "
                               "purge handler");
            return NGX_CONF_ERROR;
        }
# if (NGX_HTTP_FASTCGI)
        if (fastcgi_purge_explicitly_enabled) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: "
                               "cache_purge_queue_status conflicts with "
                               "fastcgi_cache_purge");
            return NGX_CONF_ERROR;
        }
# endif
# if (NGX_HTTP_PROXY)
        if (proxy_purge_explicitly_enabled) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: "
                               "cache_purge_queue_status conflicts with "
                               "proxy_cache_purge");
            return NGX_CONF_ERROR;
        }
# endif
# if (NGX_HTTP_SCGI)
        if (scgi_purge_explicitly_enabled) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: "
                               "cache_purge_queue_status conflicts with "
                               "scgi_cache_purge");
            return NGX_CONF_ERROR;
        }
# endif
# if (NGX_HTTP_UWSGI)
        if (uwsgi_purge_explicitly_enabled) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "ngx_cache_purge: "
                               "cache_purge_queue_status conflicts with "
                               "uwsgi_cache_purge");
            return NGX_CONF_ERROR;
        }
# endif
    }

    if (clcf->handler == ngx_http_cache_purge_queue_status_handler
        || (clcf->handler == NULL && prev->queue_status_cache_path.data != NULL
            && !has_local_purge_handler))
    {
        if (conf->queue_status_cache_path.data == NULL) {
            conf->queue_status_cache_path = prev->queue_status_cache_path;
            cmcf = ngx_http_conf_get_module_main_conf(cf,
                                                  ngx_http_cache_purge_module);
            location = ngx_array_push(&cmcf->queue_status_locations);
            if (location == NULL) {
                return NGX_CONF_ERROR;
            }
            *location = conf;
        }
        clcf->handler = ngx_http_cache_purge_queue_status_handler;
        return NGX_CONF_OK;
    }

# if (NGX_HTTP_PROXY)
    if (conf->refresh
        && (clcf->handler == NULL
            || clcf->handler == ngx_http_cache_refresh_handler))
    {
        /* Preserve the explicit method gate through anonymous if locations;
         * inherited inline PURGE settings must not replace this capability. */
        conf->proxy.enable = 0;
        conf->conf = &conf->proxy;
        clcf->handler = ngx_http_cache_refresh_handler;
        goto register_pool;
    }
# endif

    /* Only an explicit purge location enforces the method gate. */
    conf->enforce_method_gate = clcf->noname ? prev->enforce_method_gate
                        : (has_local_purge_handler && clcf->name.len != 0);

    /* Detect upstreams independently of whether their purge is enabled. */
    conf->upstream_mask = 0;

# if (NGX_HTTP_FASTCGI)
    ngx_http_cache_purge_merge_conf(&conf->fastcgi, &prev->fastcgi);
    flcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_fastcgi_module);
    if (flcf->upstream.upstream || flcf->fastcgi_lengths) {
        conf->upstream_mask |= NGX_CACHE_PURGE_UPSTREAM_FASTCGI;
    }
# endif

# if (NGX_HTTP_PROXY)
    ngx_http_cache_purge_merge_conf(&conf->proxy, &prev->proxy);
    plcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_proxy_module);
    if (plcf->upstream.upstream || plcf->proxy_lengths) {
        conf->upstream_mask |= NGX_CACHE_PURGE_UPSTREAM_PROXY;
    }
# endif

# if (NGX_HTTP_SCGI)
    ngx_http_cache_purge_merge_conf(&conf->scgi, &prev->scgi);
    slcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_scgi_module);
    if (slcf->upstream.upstream || slcf->scgi_lengths) {
        conf->upstream_mask |= NGX_CACHE_PURGE_UPSTREAM_SCGI;
    }
# endif

# if (NGX_HTTP_UWSGI)
    ngx_http_cache_purge_merge_conf(&conf->uwsgi, &prev->uwsgi);
    ulcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_uwsgi_module);
    if (ulcf->upstream.upstream || ulcf->uwsgi_lengths) {
        conf->upstream_mask |= NGX_CACHE_PURGE_UPSTREAM_UWSGI;
    }
# endif

    /* An "if" copies the parent's upstreams; prefer its own *_pass. */
    if (clcf->noname
        && (conf->upstream_mask & ~prev->upstream_mask))
    {
        conf->upstream_mask &= ~prev->upstream_mask;
    }

    /*
     * A matching upstream wins, then a local directive.  A location without
     * an upstream or a local directive keeps the inherited purge.
     */
# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
    has_matching_upstream_purge = 0;
# endif
# if (NGX_HTTP_FASTCGI)
    has_matching_upstream_purge |= (conf->fastcgi.enable
                                    && (conf->upstream_mask
                                        & NGX_CACHE_PURGE_UPSTREAM_FASTCGI));
# endif
# if (NGX_HTTP_PROXY)
    has_matching_upstream_purge |= (conf->proxy.enable
                                    && (conf->upstream_mask
                                        & NGX_CACHE_PURGE_UPSTREAM_PROXY));
# endif
# if (NGX_HTTP_SCGI)
    has_matching_upstream_purge |= (conf->scgi.enable
                                    && (conf->upstream_mask
                                        & NGX_CACHE_PURGE_UPSTREAM_SCGI));
# endif
# if (NGX_HTTP_UWSGI)
    has_matching_upstream_purge |= (conf->uwsgi.enable
                                    && (conf->upstream_mask
                                        & NGX_CACHE_PURGE_UPSTREAM_UWSGI));
# endif

# if (NGX_HTTP_FASTCGI)
    if (conf->fastcgi.enable
        && ((conf->upstream_mask & NGX_CACHE_PURGE_UPSTREAM_FASTCGI)
            || (!has_matching_upstream_purge
                && fastcgi_purge_explicitly_enabled)
            || (conf->upstream_mask == 0 && !has_local_purge_handler
                && (!clcf->noname || prev->conf == &prev->fastcgi))))
    {
        conf->conf             = &conf->fastcgi;
        conf->handler          = ngx_http_fastcgi_cache_purge_handler;
        conf->original_handler =
            (fastcgi_purge_explicitly_enabled || !clcf->noname
             || clcf->handler != NULL)
            ? clcf->handler
            : prev->original_handler;
        clcf->handler          = ngx_http_cache_purge_access_handler;
        goto register_pool;
    }
# endif

# if (NGX_HTTP_PROXY)
    if (conf->proxy.enable
        && ((conf->upstream_mask & NGX_CACHE_PURGE_UPSTREAM_PROXY)
            || (!has_matching_upstream_purge
                && proxy_purge_explicitly_enabled)
            || (conf->upstream_mask == 0 && !has_local_purge_handler
                && (!clcf->noname || prev->conf == &prev->proxy))))
    {
        conf->conf             = &conf->proxy;
        conf->handler          = ngx_http_proxy_cache_purge_handler;
        conf->original_handler =
            (proxy_purge_explicitly_enabled || !clcf->noname
             || clcf->handler != NULL)
            ? clcf->handler
            : prev->original_handler;
        clcf->handler          = ngx_http_cache_purge_access_handler;
        goto register_pool;
    }
# endif

# if (NGX_HTTP_SCGI)
    if (conf->scgi.enable
        && ((conf->upstream_mask & NGX_CACHE_PURGE_UPSTREAM_SCGI)
            || (!has_matching_upstream_purge
                && scgi_purge_explicitly_enabled)
            || (conf->upstream_mask == 0 && !has_local_purge_handler
                && (!clcf->noname || prev->conf == &prev->scgi))))
    {
        conf->conf             = &conf->scgi;
        conf->handler          = ngx_http_scgi_cache_purge_handler;
        conf->original_handler =
            (scgi_purge_explicitly_enabled || !clcf->noname
             || clcf->handler != NULL)
            ? clcf->handler
            : prev->original_handler;
        clcf->handler          = ngx_http_cache_purge_access_handler;
        goto register_pool;
    }
# endif

# if (NGX_HTTP_UWSGI)
    if (conf->uwsgi.enable
        && ((conf->upstream_mask & NGX_CACHE_PURGE_UPSTREAM_UWSGI)
            || (!has_matching_upstream_purge
                && uwsgi_purge_explicitly_enabled)
            || (conf->upstream_mask == 0 && !has_local_purge_handler
                && (!clcf->noname || prev->conf == &prev->uwsgi))))
    {
        conf->conf             = &conf->uwsgi;
        conf->handler          = ngx_http_uwsgi_cache_purge_handler;
        conf->original_handler =
            (uwsgi_purge_explicitly_enabled || !clcf->noname
             || clcf->handler != NULL)
            ? clcf->handler
            : prev->original_handler;
        clcf->handler          = ngx_http_cache_purge_access_handler;
        goto register_pool;
    }
# endif

    ngx_conf_merge_ptr_value(conf->conf, prev->conf, NULL);

    if (conf->handler == NULL) {
        conf->handler = prev->handler;
    }

    if (conf->original_handler == NULL) {
        conf->original_handler = prev->original_handler;
    }

# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
register_pool:
# endif
# if (NGX_THREADS && !NGX_WIN32)
    if ((cmcf->background_purge || conf->namespace != NULL)
        && conf->conf != NULL
        && ngx_thread_pool_add(cf, &conf->thread_pool_name) == NULL)
    {
        return NGX_CONF_ERROR;
    }
# endif
# if (NGX_HTTP_FASTCGI || NGX_HTTP_PROXY || NGX_HTTP_SCGI || NGX_HTTP_UWSGI)
    if (ngx_http_cache_purge_inject_cache_bypass(cf, conf) != NGX_OK) {
        return NGX_CONF_ERROR;
    }
# endif
    return NGX_CONF_OK;
}


#else /* !NGX_HTTP_CACHE */

static ngx_http_module_t  ngx_http_cache_purge_module_ctx = {
    NULL, NULL,   /* pre/postconfiguration  */
    NULL, NULL,   /* create/init main conf  */
    NULL, NULL,   /* create/merge srv conf  */
    NULL, NULL    /* create/merge loc conf  */
};

ngx_module_t  ngx_http_cache_purge_module = {
    NGX_MODULE_V1,
    &ngx_http_cache_purge_module_ctx,
    NULL,
    NGX_HTTP_MODULE,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    NGX_MODULE_V1_PADDING
};

#endif /* NGX_HTTP_CACHE */
