/*
 * Copyright (C) 2026, Denys Denysov
 * Distributed under the same BSD license as ngx_cache_purge_module.c.
 */
#include <ngx_config.h>
#include "ngx_cache_purge.h"
#include "ngx_cache_purge_invalidation.h"
#include "ngx_cache_purge_persistence.h"

#if (NGX_HTTP_CACHE)

/*
 * Master-process lifetime registry head.  The list itself is process
 * private: forked workers and helpers inherit a copy-on-write snapshot only
 * so that their close-only abandonment can close the descriptors they
 * inherited; they never publish anything through it.
 */
static ngx_http_cache_purge_persistence_t *ngx_cache_purge_persistence;


ngx_http_cache_purge_persistence_t *
ngx_http_cache_purge_persistence_acquire(
    ngx_http_cache_purge_namespace_t *ns, ngx_log_t *log)
{
    ngx_http_cache_purge_persistence_t  *persistence;
    ngx_str_t                           *identity;

    if (ns == NULL || ns->zone == NULL) {
        return NULL;
    }

    identity = &ns->zone->shm.name;

    for (persistence = ngx_cache_purge_persistence;
         persistence != NULL;
         persistence = persistence->next)
    {
        if (persistence->identity.len == identity->len
            && ngx_memcmp(persistence->identity.data, identity->data,
                          identity->len)
               == 0)
        {
            /*
             * A reload only attaches.  In particular the shared pointer,
             * cookie, descriptors, identity and dirty/poisoned evidence are
             * not replaced: they belong to the still-running master.
             */
            ns->registry = persistence;
            return persistence;
        }
    }

    persistence = ngx_alloc(sizeof(*persistence), log);
    if (persistence == NULL) {
        return NULL;
    }

    ngx_memzero(persistence, sizeof(*persistence));
    persistence->identity.data = ngx_alloc(identity->len, log);
    if (persistence->identity.data == NULL) {
        ngx_free(persistence);
        return NULL;
    }

    persistence->identity.len = identity->len;
    ngx_memcpy(persistence->identity.data, identity->data, identity->len);
    persistence->shared = ns->shared;
    persistence->state_dir_fd = NGX_INVALID_FILE;
    persistence->state_lock_fd = NGX_INVALID_FILE;
    persistence->dir_mode = 0700;
    persistence->persistent = 0;
    persistence->phase = NGX_CACHE_PURGE_REGISTRY_NEW;

    /*
     * The cookie identifies this registry ownership instance.  It is stable
     * across reloads and differs when a new entry is allocated, so a reload
     * attachment can tell inherited ownership from a recycled address.
     */
    persistence->cookie = (uint64_t) (uintptr_t) persistence;
    if (persistence->cookie == 0) {
        persistence->cookie = 1;
    }

    persistence->next = ngx_cache_purge_persistence;
    ngx_cache_purge_persistence = persistence;
    ns->registry = persistence;

    return persistence;
}


ngx_int_t
ngx_http_cache_purge_persistence_abandon(ngx_log_t *log)
{
    ngx_http_cache_purge_persistence_t  *persistence;
    ngx_fd_t                             fd;
    ngx_int_t                            result;

    result = NGX_OK;

    for (persistence = ngx_cache_purge_persistence;
         persistence != NULL;
         persistence = persistence->next)
    {
        /*
         * Close-only: no unlock, no unlink, no state rewrite and no
         * publication.  An inherited OFD lock reference simply vanishes
         * with the descriptor; the master keeps its own reference.
         */
        if (persistence->state_lock_fd != NGX_INVALID_FILE) {
            fd = persistence->state_lock_fd;
            persistence->state_lock_fd = NGX_INVALID_FILE;
            persistence->lock_dev = 0;
            persistence->lock_ino = 0;
            if (ngx_close_file(fd) == NGX_FILE_ERROR) {
                ngx_log_error(NGX_LOG_ALERT, log, ngx_errno,
                              "ngx_cache_purge: cannot abandon an inherited "
                              "state lock for namespace \"%V\"",
                              &persistence->identity);
                result = NGX_ERROR;
            }
        }

        if (persistence->state_dir_fd != NGX_INVALID_FILE) {
            fd = persistence->state_dir_fd;
            persistence->state_dir_fd = NGX_INVALID_FILE;
            persistence->dev = 0;
            persistence->ino = 0;
            if (ngx_close_file(fd) == NGX_FILE_ERROR) {
                ngx_log_error(NGX_LOG_ALERT, log, ngx_errno,
                              "ngx_cache_purge: cannot abandon an inherited "
                              "state directory for namespace \"%V\"",
                              &persistence->identity);
                result = NGX_ERROR;
            }
        }
    }

    return result;
}


ngx_int_t
ngx_http_cache_purge_persistence_transition(
    ngx_http_cache_purge_persistence_t *persistence,
    ngx_http_cache_purge_persistence_phase_t expected,
    ngx_http_cache_purge_persistence_phase_t next)
{
    ngx_flag_t  valid;

    if (persistence == NULL || persistence->phase != expected) {
        return NGX_ERROR;
    }

    valid = 0;

    if ((next == NGX_CACHE_PURGE_REGISTRY_FAILED
         || next == NGX_CACHE_PURGE_REGISTRY_POISONED)
        && expected != NGX_CACHE_PURGE_REGISTRY_RELEASED
        && expected != NGX_CACHE_PURGE_REGISTRY_FAILED
        && expected != NGX_CACHE_PURGE_REGISTRY_POISONED)
    {
        /*
         * FAILED and POISONED are terminal sinks for any non-terminal
         * phase: a boot that backs out (degraded/disabled plan) or a run
         * that revokes itself never continues the happy path.
         */
        valid = 1;

    } else {
        switch (expected) {
        case NGX_CACHE_PURGE_REGISTRY_NEW:
            valid = next == NGX_CACHE_PURGE_REGISTRY_VERIFIED;
            break;

        case NGX_CACHE_PURGE_REGISTRY_VERIFIED:
            valid = next == NGX_CACHE_PURGE_REGISTRY_LOCKED
                    || next == NGX_CACHE_PURGE_REGISTRY_POISONED;
            break;

        case NGX_CACHE_PURGE_REGISTRY_LOCKED:
            valid = next == NGX_CACHE_PURGE_REGISTRY_ACTIVE
                    || next == NGX_CACHE_PURGE_REGISTRY_FAILED;
            break;

        case NGX_CACHE_PURGE_REGISTRY_ACTIVE:
            valid = next == NGX_CACHE_PURGE_REGISTRY_FINALIZING
                    || next == NGX_CACHE_PURGE_REGISTRY_POISONED;
            break;

        case NGX_CACHE_PURGE_REGISTRY_FINALIZING:
            valid = next == NGX_CACHE_PURGE_REGISTRY_RELEASED;
            break;

        case NGX_CACHE_PURGE_REGISTRY_RELEASED:
        case NGX_CACHE_PURGE_REGISTRY_FAILED:
        case NGX_CACHE_PURGE_REGISTRY_POISONED:
            break;
        }
    }

    if (!valid) {
        return NGX_ERROR;
    }

    persistence->phase = next;
    return NGX_OK;
}

#endif
