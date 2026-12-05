# NGINX cache configuration

This guide explains the native HTTP cache configuration choices that matter
when using `ngx_cache_purge`: storage, key identity, freshness, request admission,
cache locking and stale responses. It complements rather than repeats the
[module directive reference](DIRECTIVES.md).

The examples target **open-source NGINX with `ngx_cache_purge`**. NGINX Plus has
native cache-purge features and cache-purger parameters with overlapping names;
their syntax and behavior are not interchangeable with this module. Do not
combine the two implementations in one configuration.

For complete, copyable PURGE configurations, see [configuration
examples](EXAMPLES.md). For module response semantics, see
[HTTP responses](HTTP_RESPONSES.md). For generation invalidation and REFRESH
limits, see [operations](OPERATIONS.md), [REFRESH](REFRESH.md), and
[architecture](ARCHITECTURE.md).

## In this guide

- [Cache storage and lifecycle](#cache-storage-and-lifecycle)
- [Cache-key identity](#cache-key-identity)
- [Freshness and request admission](#freshness-and-request-admission)
- [Cache locking and stale responses](#cache-locking-and-stale-responses)
- [PURGE and Vary](#purge-and-vary)
- [Version and test coverage](#version-and-test-coverage)

<a id="cache-storage-and-lifecycle"></a>

## Cache storage and lifecycle

A cache path controls where files live and how the cache manager and loader
work. It does not define the response TTL or the cache key. Those are separate
parts of the cache policy.

The four native cache-path directives use the same family of parameters. This
is an http-context fragment to merge into the existing HTTP context, not a
second top-level http block:

```nginx
http {
    # Keep the cache on the intended filesystem and make it writable by NGINX.
    proxy_cache_path /var/cache/nginx/proxy
        # Two-level hexadecimal directory fan-out; this does not change the key.
        levels=1:2
        # Keep temporary files on the cache filesystem to avoid a cross-FS copy.
        use_temp_path=off
        # Shared-memory metadata zone; this is not the on-disk size limit.
        keys_zone=proxy_cache:100m
        # Remove entries not accessed for 60 minutes, even if their TTL is longer.
        inactive=60m
        # Disk-usage target; eviction is asynchronous, not an instantaneous quota.
        max_size=20g
        # Start reclaiming space when free space falls below this target.
        # The manager works asynchronously; this is not a reserved-space guarantee.
        min_free=2g
        # Bound each manager pass by file count, pause and elapsed time.
        manager_files=200
        manager_sleep=50ms
        manager_threshold=200ms
        # Bound startup loading of existing cache files into shared memory.
        loader_files=200
        loader_sleep=50ms
        loader_threshold=200ms;
}
```

| Parameter | Meaning |
|---|---|
| `levels` | One to three directory levels; each level uses one or two hexadecimal characters. It changes disk layout, not the cache key. |
| `use_temp_path` | Selects where temporary cache files are written. off keeps them under the cache root and can avoid a cross-filesystem copy on rename. |
| `keys_zone` | Shared memory for active cache keys and metadata. It is independent of disk capacity; size it for the expected number of entries. |
| `inactive` | Evicts entries not accessed during this interval, whether or not the response is still fresh. It is not a response TTL. |
| `max_size` | Cache-manager target for disk usage. Cleanup is asynchronous, so this is not an instantaneous hard quota. Monitor filesystem capacity separately. |
| `min_free` | Starts cache-manager eviction when free space on the cache filesystem drops below the configured target. It is not a hard reservation or filesystem quota. Added in NGINX 1.19.1. |
| `manager_files, manager_sleep, manager_threshold` | Bound the amount and pacing of cache-manager eviction work per iteration. Added in NGINX 1.11.5. |
| `loader_files, loader_sleep, loader_threshold` | Bound the amount and pacing of startup cache-index loading. They trade startup I/O against cache warm-up time. |

The same parameters are available on `fastcgi_cache_path`, `scgi_cache_path` and
`uwsgi_cache_path`. The complete block above therefore requires NGINX 1.19.1 or
later because it uses `min_free`; omit that parameter on older builds. The
`manager_*` parameters require NGINX 1.11.5 or later. Check every directive
against the oldest NGINX release you support.

Lower manager limits smooth eviction I/O but slow cleanup. Lower loader limits
smooth startup I/O but extend cache warm-up. Give each protocol cache its own
directory and named zone; do not make different cache backends share files
merely because their path directives look alike. Keep the `cache_purge_namespace`
state directory separate from cache and temporary-file roots; see the
[cache_purge_namespace reference](DIRECTIVES.md#cache_purge_namespace).

Choose only the cache declarations used by the application. This is an
alternative list of http-context directives, not a block to paste in addition
to the proxy path above without changing its values:

```nginx
http {
    # Keep each upstream protocol in its own directory and shared-memory zone.
    proxy_cache_path   /var/cache/nginx/proxy    keys_zone=proxy:50m;
    fastcgi_cache_path /var/cache/nginx/fastcgi  keys_zone=fastcgi:50m;
    scgi_cache_path    /var/cache/nginx/scgi     keys_zone=scgi:50m;
    uwsgi_cache_path   /var/cache/nginx/uwsgi    keys_zone=uwsgi:50m;
}
```

Do not copy NGINX Plus purger, purger_files, purger_sleep or purger_threshold
parameters into an open-source NGINX configuration. This module implements its
own PURGE and background-cleanup behavior; see
[choosing a cache operation](EXAMPLES.md#choosing-a-mode).

<a id="cache-key-identity"></a>

## Cache-key identity

A cache key identifies the representation stored for a request. Every request
that should reuse an object must resolve to the same key, and every PURGE must
select that exact key. Include each dimension that changes the origin response,
such as public host/tenant and query arguments. Do not remove query parameters
until you know they cannot affect the representation.

For proxy caching, NGINX's default key is
`$scheme$proxy_host$uri$is_args$args`. This example deliberately uses the public
host instead of the upstream host; choose the value that separates
representations in the application:

```nginx
# Inside a proxy-cache location; use $host when public host/tenant is the identity.
proxy_cache_key "$scheme$host$uri$is_args$args";
```

$uri is the current normalized URI; $request_uri is the original request URI,
including the original query string. Use the one that matches the URI seen by
the cache-serving location. If rewrites or internal redirects change the URI,
the purge route must reproduce the same final key expression.

Proxy caching converts HEAD to GET by default (`proxy_cache_convert_head` on),
so those requests normally share one entry. If conversion is disabled, or
separate GET and HEAD representations are required, include $request_method in
the proxy cache key.

FastCGI, SCGI and uWSGI do not have the proxy module's
`*_cache_convert_head` directive. Their cache-method directives include GET and
HEAD by default. If the application can return different GET and HEAD
representations, include $request_method in the corresponding key. If HEAD
should not use a shared cache, let it bypass reads and prevent its response
from being stored with both `*_cache_bypass` and `*_no_cache`.

The following are alternatives; use only the directive for the configured
upstream protocol:

```nginx
# Include the method when GET and HEAD are distinct cache representations.
fastcgi_cache_key "$scheme$request_method$host$uri$is_args$args";
scgi_cache_key    "$scheme$request_method$host$uri$is_args$args";
uwsgi_cache_key   "$scheme$request_method$host$uri$is_args$args";
```

An inline PURGE with a method-specific key must resolve to the method of the
stored object, not to the literal PURGE method. Declare this map in http and
use $cache_key_method in the serving and purge key expressions:

```nginx
http {
    # Match PURGE to the GET entry; ordinary requests retain their own method.
    map $request_method $cache_key_method {
        default $request_method;
        PURGE   GET;
    }
}
```

This map does not remove a separate HEAD entry. Either bypass HEAD for both
reads and writes or provide a separately protected purge route that explicitly
selects the HEAD key. The same identity rule applies to `cache_purge_key`: the
serving location and the PURGE location must produce the same logical key.

For generation-key invalidation, set the entire native cache-key directive to
$`cache_purge_key` in both the serving location and the matching PURGE location.
Do not append a suffix or wrap the variable. See the
[generation-key product-catalog example](EXAMPLES.md#generation-and-refresh-example)
and [cache_purge_key](DIRECTIVES.md#cache_purge_key). proxy_cache_refresh and
its REFRESH profile are proxy-cache-only; PURGE and generation-key binding are
available for all four native cache protocols.

<a id="freshness-and-request-admission"></a>

## Freshness and request admission

`*_cache_valid` supplies fallback freshness times by response status. For the
proxy cache, origin response headers govern freshness unless their processing
is explicitly changed: `X-Accel-Expires`, Expires and Cache-Control are
considered. A response with `Set-Cookie` is not cached by default. Vary creates
distinct variants for the named request headers; `Vary: *` prevents caching.

Do not disable processing of Cache-Control, Expires, `Set-Cookie` or Vary with
`*_ignore_headers` unless the application contract and security impact are
understood. Ignoring these headers can turn private or personalized responses
into shared cache entries.

The cache-bypass and no-cache directives have different jobs:

- `*_cache_bypass` prevents the current request from reading an existing cache entry.
- `*_no_cache` prevents the current response from being stored.

This complete http-context fragment shows the right context for map and
location. Merge it into the existing http block:

```nginx
http {
    # Example upstream and cache zone; replace the address and path.
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx/proxy
        keys_zone=main:20m inactive=1h max_size=10g;

    # Only GET and HEAD may read or populate this shared cache.
    map $request_method $skip_non_read_method {
        default 1;
        GET     0;
        HEAD    0;
    }
    # Treat every non-empty Authorization header as private traffic.
    map $http_authorization $skip_authorization {
        default 1;
        ""      0;
    }
    # Replace these sample names with the application's real session cookies.
    map $http_cookie $skip_session_cookie {
        default 0;
        "~*(^|;[[:space:]]*)(PHPSESSID|sessionid)=" 1;
    }

    server {
        listen 127.0.0.1:8080;
        server_name cache.example.test;

        location / {
            proxy_pass http://catalog_backend;
            proxy_cache main;
            proxy_cache_key "$scheme$host$uri$is_args$args";

            # Bypass controls reads; no_cache controls writes to the cache.
            proxy_cache_bypass $skip_non_read_method $skip_authorization
                               $skip_session_cookie;
            proxy_no_cache     $skip_non_read_method $skip_authorization
                               $skip_session_cookie;
        }
    }
}
```

Replace the cookie names with the application's actual session cookies. Do
not bypass every cookie by default: analytics and consent cookies often do
not change the representation, while a session cookie usually does.
Conversely, do not cache authenticated or user-specific responses merely
because the URL is the same. Review both cache reads and cache writes.

<a id="cache-locking-and-stale-responses"></a>

## Cache locking and stale responses

Cache locking reduces duplicate origin requests while a cache key is being
populated. This location belongs inside the server that defines the upstream
and cache zone:

```nginx
location / {
    proxy_pass http://catalog_backend;
    proxy_cache main;
    proxy_cache_key "$scheme$host$uri$is_args$args";

    # Let one request populate a missing key while peers wait briefly.
    proxy_cache_lock on;
    # A waiter that times out goes to the origin; its response is not cached.
    proxy_cache_lock_timeout 5s;
    # Permit another fill if the first fill exceeds this age.
    proxy_cache_lock_age 10s;

    # Revalidate expired entries with origin validators when available.
    proxy_cache_revalidate on;
    # Refresh an expired entry in the background.
    proxy_cache_background_update on;
    # Permit stale delivery for the selected failures and while updating.
    proxy_cache_use_stale error timeout invalid_header
                           http_500 http_502 http_503 http_504
                           updating;
}
```

When `proxy_cache_lock_timeout` expires, the waiting request goes to the origin,
but its response is not cached. `proxy_cache_lock_age` allows another request to
start a fill if the original fill is still in progress after the configured
age; locking is not an absolute single-flight guarantee.
`proxy_cache_background_update` on does not by itself authorize stale
responses: updating must be allowed by `proxy_cache_use_stale`. Origin
Cache-Control extensions such as `stale-while-revalidate` and `stale-if-error` can
also affect stale delivery; review the effective policy.

The example uses proxy_cache_revalidate (available since NGINX 1.5.7),
`proxy_cache_lock_age` (since 1.7.8) and `proxy_cache_background_update` (since
1.11.10). Check the corresponding protocol directives and their version
availability before copying this configuration to older builds. Do not serve
stale data where the application's consistency requirements prohibit it.

<a id="purge-and-vary"></a>

## PURGE and Vary

`cache_purge_vary_aware` is an http-context directive. With it enabled, a
successful exact-key PURGE removes the primary cache entry and walks the
cache directory to remove remaining files with the same KEY: line. This
covers stored Vary and `gzip_vary` representations at different filesystem
paths. It is disabled by default because each exact-key purge adds a directory
walk.

```nginx
http {
    # Main-context module setting; applies to exact-key PURGE operations.
    cache_purge_vary_aware on;
    # NGINX stores gzip variants when the response varies on Accept-Encoding.
    gzip_vary on;
}
```

Wildcard and `purge_all` walks already cover eligible variants. Generation
invalidation through `cache_purge_key` makes old representations unreachable
without requiring `cache_purge_vary_aware`; physical cleanup still follows.

## Version and test coverage

The manager and loader options affect I/O pacing, not cache-key identity or
response freshness. Validate the configuration with the exact NGINX build
used in production. `min_free` requires NGINX 1.19.1 or later; `manager_*` requires
1.11.5 or later.

The project coverage map distinguishes live HTTP runtime tests from helper
tests and remaining gaps. FastCGI, SCGI and uWSGI have runtime coverage for
native cache fills, exact/prefix PURGE and generation keys. Proxy has the
broadest Vary/reload coverage; the full Vary, reload and failure matrix is not
duplicated for the gateway protocols. In particular, the separate-location
FastCGI example below is a documented configuration pattern, not a claim
that this exact topology has its own dedicated runtime test. See the
[test coverage map](../t/COVERAGE.md) before relying on an untested deployment
path.

## Related documentation

- [Configuration examples](EXAMPLES.md)
- [Module directive reference](DIRECTIVES.md)
- [HTTP response contract](HTTP_RESPONSES.md)
- [Operations and troubleshooting](OPERATIONS.md)
- [REFRESH semantics and limits](REFRESH.md)
- [Implementation architecture](ARCHITECTURE.md)
