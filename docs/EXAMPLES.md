[ngx_cache_purge](../README.md)

<a id="sample-configurations"></a>

# Configuration examples

The standalone examples are complete configurations where stated; snippets must be merged into the indicated `http`, `server` or `location` context. Most proxy examples use local port 8080 and `catalog_backend` at `127.0.0.1:8081`. The FastCGI example uses a local PHP-FPM socket and a loopback-only purge endpoint. Replace addresses, hostnames, sockets, cookie names and writable cache directories for your deployment.

For cache storage, key identity, freshness and stale-response policy, see the [NGINX cache configuration guide](CACHE_CONFIGURATION.md).

## In this guide

- [Choosing a cache operation](#choosing-a-mode)
- [Basic: inline PURGE method](#basic--inline-purge-method)
- [Basic: separate PURGE location](#basic--separate-purge-location)
- [PURGE across cache protocols](#purge-across-cache-protocols)
- [Partial-key PURGE](#partial-key-purge)
- [Background cleanup queue](#background-queue-enabled)
- [Purge all entries](#purge-all-entries)
- [Response format overrides](#json-responses-with-per-location-override)
- [Vary-aware purge](#vary-aware-purge)
- [Traffic classes in the status endpoint](#traffic-classes-in-the-status-endpoint)
- [Generation-key PURGE and REFRESH: product catalog](#generation-and-refresh-example)

<a id="choosing-a-mode"></a>

## Choosing a cache operation

| Your goal | Configuration | What the response means |
|---|---|---|
| Delete known stale entries and wait for the deletion attempt | PURGE with the background queue off | `200 purged` or `200 no_match`; errors use 4xx/5xx |
| Schedule a large prefix or full-cache cleanup | PURGE with `cache_purge_background_queue on` | `202 accepted`; files may still exist and be served while cleanup is pending |
| Stop new requests from hitting old content, including late writes | `cache_purge_namespace` + `cache_purge_key` + PURGE | `200 invalidated`; new requests use a new key generation; disk cleanup follows |
| Check whether cached proxy content changed at the origin | Generation keys + `proxy_cache_refresh` + an internal profile | `200` with per-entry results and continuation; it does not prewarm the cache |

These settings combine: generation invalidation also schedules cleanup. The background-queue switch alone does not protect against late writes. Read [generation-key example](#generation-and-refresh-example) for the v4 setup, [sample configurations](#sample-configurations) for ordinary PURGE, and [HTTP results](HTTP_RESPONSES.md) before writing a client.

## Basic — inline purge method

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }
    }
}
```

```bash
curl -i -X PURGE -H 'Host: shop.example.com' \
  'http://127.0.0.1:8080/images/logo.png'
# 200 — entry purged
# 200 + Cache-Purge-Code: no_match — no matching cache entry
# 403 — client IP not in the allowed list
```

## Basic — separate purge location

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass      http://catalog_backend;
            proxy_cache     main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key "$host$uri$is_args$args";
        }

        # Capture the cache key from the URI and pass it to the zone/key form.
        # No proxy_pass or proxy_cache required in this location.
        location ~ ^/purge(/.*) {
            allow             127.0.0.1;
            deny              all;
            proxy_cache_purge main "$host$1$is_args$args";
        }
    }
}
```

<a id="purge-across-cache-protocols"></a>

## PURGE across cache protocols

Use the PURGE directive that matches the native NGINX cache backend:

| Upstream protocol | Cache zone | Module directive |
|---|---|---|
| HTTP proxy | proxy_cache_path / proxy_cache | proxy_cache_purge |
| FastCGI | fastcgi_cache_path / fastcgi_cache | fastcgi_cache_purge |
| SCGI | scgi_cache_path / scgi_cache | scgi_cache_purge |
| uWSGI | uwsgi_cache_path / uwsgi_cache | uwsgi_cache_purge |

The following is a complete FastCGI example using a separate PURGE location.
It caches GET responses only from the application's perspective: HEAD and
other methods bypass cache reads and are never stored. The method map makes a
PURGE request resolve to the same method component as the cached GET key.
The serving key uses normalized $uri; the purge location captures the same
normalized path in $1.

Merge the block into an existing http context or use it as a complete HTTP
configuration. Replace the PHP root, FPM socket, host and cache path.
The fastcgi_params include must not already define SCRIPT_FILENAME; use the
distribution's matching include file if its layout differs.

```nginx
http {
    # Disk root and shared-memory zone for this FastCGI backend.
    fastcgi_cache_path /var/cache/nginx/fastcgi
        levels=1:2
        keys_zone=php_pages:50m
        inactive=30m
        max_size=5g;

    # A PURGE request must map to the GET cache-key method.
    map $request_method $cache_key_method {
        default $request_method;
        PURGE   GET;
    }
    # Only GET may read an entry or store a response; HEAD and other methods bypass.
    map $request_method $skip_php_method {
        default 1;
        GET     0;
    }
    # Do not share authenticated responses.
    map $http_authorization $skip_php_auth {
        default 1;
        ""      0;
    }
    # Replace these sample cookie names with the application's real session cookies.
    map $http_cookie $skip_php_session {
        default 0;
        "~*(^|;[[:space:]]*)(PHPSESSID|sessionid)=" 1;
    }

    server {
        listen 127.0.0.1:8082;
        server_name php.example.test;
        root /srv/www/app/public;

        # Put this regex before the PHP regex location so /purge/*.php is caught here.
        location ~ ^/purge(/.*)$ {
            # Restrict this privileged endpoint to the administration host/network.
            allow 127.0.0.1;
            deny all;
            # Same key as the serving location: scheme + GET + host + normalized URI + args.
            fastcgi_cache_purge php_pages
                "$scheme$cache_key_method$host$1$is_args$args";
        }

        location ~ \.php$ {
            # Direct-script example; framework front controllers need their own routing.
            try_files $uri =404;
            # This include must not define SCRIPT_FILENAME a second time.
            include fastcgi_params;
            fastcgi_param SCRIPT_FILENAME $document_root$fastcgi_script_name;
            fastcgi_pass unix:/run/php/php-fpm.sock;

            fastcgi_cache php_pages;
            # Keep GET/HEAD explicit; the maps below prevent HEAD reads and writes.
            fastcgi_cache_methods GET HEAD;
            # $uri here matches the normalized $1 captured by the purge location.
            fastcgi_cache_key "$scheme$cache_key_method$host$uri$is_args$args";
            fastcgi_cache_valid 200 10m;
            fastcgi_cache_lock on;
            # bypass controls lookup; no_cache separately controls storage.
            fastcgi_cache_bypass $skip_php_method $skip_php_auth $skip_php_session;
            fastcgi_no_cache     $skip_php_method $skip_php_auth $skip_php_session;
            add_header X-Cache-Status $upstream_cache_status always;
        }
    }
}
```

The separate zone/key form is a dedicated PURGE endpoint. The module rejects
other methods with 405 Method Not Allowed and an Allow: PURGE header; no
manual if or duplicate add_header is needed. NGINX allow / deny still
restricts which clients can reach the endpoint.

```bash
# Prime the public GET representation.
curl -i 'http://127.0.0.1:8082/products/42.php?lang=en'

# Purge the same normalized path and query string through the separate endpoint.
curl -i -X PURGE \
  'http://127.0.0.1:8082/purge/products/42.php?lang=en'

# A non-PURGE method is rejected by the module's separate-location method gate.
curl -i 'http://127.0.0.1:8082/purge/products/42.php?lang=en'
# Expected: 405 Method Not Allowed; Allow: PURGE
```

If the application caches HEAD as a separate representation, add the method
to its key and provide a separate protected purge route that explicitly
selects the HEAD key. Do not assume purging GET also removes a method-specific
HEAD entry.

The exact serving and purge expressions must remain equivalent after rewrite
or internal-redirect processing. If the application canonicalizes paths,
reproduce that canonicalization in the purge route. The example uses $uri
and $1 because both represent the normalized path in these locations; do not
replace one side with $request_uri without changing the other side to match.

The same zone/key pattern applies to SCGI and uWSGI with their corresponding
scgi_cache_purge and uwsgi_cache_purge directives. Their method lists and
cache-key expressions must follow the same GET/HEAD policy. The project's
runtime suite covers native cache fills, exact/prefix PURGE and generation
keys for all three gateway protocols; it does not duplicate the full
proxy Vary/reload/failure matrix for them.

<a id="partial-key-purge"></a>

## Partial-key PURGE

Append `*` to the **expanded cache key** for a case-insensitive prefix match. Exact-key and Vary matching remain case-sensitive. A physical prefix may contain up to 511 bytes, excluding the trailing `*`. A longer prefix is logged once and returns `400 invalid_selector` without walking files.

With `cache_purge_key`, matching uses the logical expression and accepts at most 8096 bytes including a trailing `*`.

For a key expression ending in `$uri`, this request selects a URI prefix:

```http
PURGE /images/header*
```

The asterisk must be the last byte of the evaluated key, not merely the last byte of the URI path. Account for any query-string or variable suffix in `proxy_cache_key`. A key consisting only of `*` walks every eligible entry.

## Background queue enabled

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    cache_purge_background_queue on;
    cache_purge_queue_size        2048;
    cache_purge_batch_size        20;
    cache_purge_throttle_ms       10ms;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }
    }
}
```

## Purge all entries

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location /content {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE purge_all from 127.0.0.1;
        }
    }
}
```

```bash
curl -i -X PURGE -H 'Host: shop.example.com' \
  'http://127.0.0.1:8080/content/anything'
# 200 — walk completed; inspect error_log for file errors
```

## JSON responses with per-location override

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    cache_purge_background_queue on;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        # Default for all locations in this server.
        cache_purge_response_type json;
        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }

        location /admin/purge {
            allow 127.0.0.1;
            deny  all;
            # Override to plain text for scripting
            cache_purge_response_type text;
            proxy_cache_purge         main "$arg_key";
        }
    }
}
```

## Vary-aware purge

```nginx
http {
    cache_purge_vary_aware on;
    gzip_vary              on;
}
```

After purging a key, all gzip and Vary variants stored at different filesystem paths are also removed automatically.

## Traffic classes in the status endpoint

`cache_purge_traffic_class` can be written only once in the `http` section; a second one is refused with `directive is duplicate`. The three examples below are complete `nginx.conf` files and alternatives: pick the one that matches your question, and do not combine them.

### Bots versus people

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    map $http_user_agent $traffic {
        default  human;

        # AI crawlers, AI search and user-triggered AI fetchers
        ~*(ClaudeBot|Claude-User|Claude-SearchBot|anthropic-ai|Claude-Web)      ai_bot;
        ~*(GPTBot|OAI-SearchBot|ChatGPT-User|OAI-AdsBot)                        ai_bot;
        ~*(PerplexityBot|Perplexity-User)                                       ai_bot;
        ~*(GoogleOther|Google-CloudVertexBot)                                   ai_bot;
        ~*(meta-externalagent|meta-webindexer|meta-externalfetcher)             ai_bot;
        ~*(Amazonbot|Amzn-SearchBot|Amzn-User)                                  ai_bot;
        ~*(Bytespider|CCBot|DuckAssistBot|Diffbot|MistralAI-|Ai2Bot|cohere-ai)  ai_bot;

        # every other crawler
        ~*(bot|spider|crawl|slurp)  bot;
    }

    cache_purge_traffic_class $traffic human ai_bot bot;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
        }

        location = /cache_purge_queue_status {
            allow 127.0.0.1;
            deny  all;
            cache_purge_queue_status /var/cache/nginx;
        }
    }
}
```

`cache.responses.by_class` then reports HIT and MISS counts for `human`, `ai_bot` and `bot` next to the totals. NGINX tries the `map` expressions in the order written and the first match wins, so list the specific `ai_bot` expressions before the generic `bot` one. The zone keeps three class slots until a full restart, so choose the names before deploying; see [`cache_purge_traffic_class`](DIRECTIVES.md#cache_purge_traffic_class).

### Probes and warm-up scripts versus real users

Uptime checks, health probes and warm-up scripts request the same few URLs all day and report almost only HITs, which lifts the total hit ratio. Give them their own classes. `geo` marks the monitoring network (`10.0.0.0/8` here), and one `map` combines that mark with the User-Agent, so external monitoring services are caught as well.

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    geo $remote_addr $monitor_net {
        default     0;
        10.0.0.0/8  1;
    }
    # The first matching pattern wins. The key is "<0|1>:<User-Agent>".
    map "$monitor_net:$http_user_agent" $traffic {
        default                                          real;
        "~*cache-warmer"                                 warmup;
        "~^1:"                                           monitor;
        "~*(UptimeRobot|Pingdom|StatusCake|kube-probe)"  monitor;
    }
    cache_purge_traffic_class $traffic monitor warmup real;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
        }

        location = /cache_purge_queue_status {
            allow 127.0.0.1;
            deny  all;
            cache_purge_queue_status /var/cache/nginx;
        }
    }
}
```

`cache.responses.by_class.real.hit_ratio` is what visitors experience; the total also contains the probes. Put your own monitoring addresses in the `geo` block and your own tool names in the `map`.

### Measuring a cache change on a canary cohort

To judge a cache change on live traffic, give it to a small cohort and compare its hit ratio with the rest. Here the canary cohort's cache key leaves out the query string, so tracking parameters stop creating separate entries. The same `$cohort` variable feeds the cache key and the counters, and the cohort name is part of the canary key, so the two cohorts never share an entry.

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    map $cookie_canary $cohort {
        default stable;
        "1"     canary;
    }
    map $cohort $cache_key {
        default "$host$uri$is_args$args";
        canary  "canary:$host$uri";
    }
    cache_purge_traffic_class $cohort stable canary;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   $cache_key;
        }

        location = /cache_purge_queue_status {
            allow 127.0.0.1;
            deny  all;
            cache_purge_queue_status /var/cache/nginx;
        }
    }
}
```

Use `$http_x_canary` instead of `$cookie_canary` to select the cohort with a header. This is only valid when the application returns the same content whatever the query string. A new cohort starts with a cold cache, so compare the ratios after a warm-up period, not from the first request.

<a id="generation-and-refresh-example"></a>

## Example: a product catalog

This complete example listens locally on port 8080 and forwards product requests to an application on port 8081. The application must serve `/products/42` for the Host `shop.example.com`. Replace the application address, domain and writable cache/state directories for your deployment.

`shop.example.com` is the domain sent in the HTTP Host header. It is not a directory. `/products/42` is the product URI. `catalog:` is an arbitrary, fixed cache-key prefix, not a hostname. The logical key is the prefix plus the full request URI, including its query string: `catalog:/products/42`. The REFRESH profile removes exactly `catalog:` and checks `/products/42` at the same application.

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx/catalog levels=1:2
                     keys_zone=catalog:10m;
    cache_purge_namespace catalog 1m /var/lib/nginx/cache-purge;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location /products/ {
            cache_purge_key catalog "catalog:$request_uri";
            proxy_cache catalog;
            proxy_cache_key $cache_purge_key;
            proxy_cache_lock on;
            proxy_cache_valid 200 10m;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_set_header Host shop.example.com;
            proxy_pass http://catalog_backend;
            proxy_cache_purge PURGE from 127.0.0.1;
        }

        location = /admin/refresh {
            allow 127.0.0.1;
            deny all;
            cache_purge_key catalog $http_x_cache_key;
            proxy_cache_refresh catalog $cache_purge_key;
            cache_purge_refresh_profile /internal/cache-probe catalog:;
            cache_purge_refresh_timeout 10s;
        }

        location = /internal/cache-probe {
            internal;
            proxy_cache off;
            proxy_intercept_errors off;
            proxy_pass_request_headers off;
            proxy_pass_request_body off;
            proxy_connect_timeout 1s;
            proxy_send_timeout 2s;
            proxy_read_timeout 2s;
            proxy_method HEAD;
            proxy_set_header Host shop.example.com;
            proxy_set_header Authorization "";
            proxy_set_header Cookie "";
            proxy_set_header If-None-Match $cache_purge_refresh_etag;
            proxy_set_header If-Modified-Since
                             $cache_purge_refresh_last_modified;
            proxy_pass http://catalog_backend$cache_purge_refresh_uri;
        }
    }
}
```

The state directory in this example is `/var/lib/nginx/cache-purge`. The master creates it with mode `0700` when it is missing, but its parent (`/var/lib/nginx`) must be owned by the user running the nginx master and must not be writable by group or others, and persistence is active only when the master and its workers run as different users on Linux. Otherwise the namespace still serves and invalidates, but every restart is a cold start and the status reply shows a `degraded_reason`. See [enabling namespace persistence](MIGRATION.md#enabling-namespace-persistence).

Request an existing, cacheable product. Repeat GET until `X-Cache-Status: HIT`, then check that product with REFRESH:

```sh
curl -i 'http://127.0.0.1:8080/products/42'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/42' \
  'http://127.0.0.1:8080/admin/refresh'
```

When the product has been changed and must be discarded immediately, send PURGE. With this configuration, `200 invalidated` makes the old generation unreachable to new requests; the next GET goes to the application.

```sh
curl -i -X PURGE 'http://127.0.0.1:8080/products/42'
```

To check all cached product pages, select `catalog:/products/*`. For continuation, replace `<next_cursor>` with the returned value and keep the selector unchanged. Resolve HTTP errors before continuing.

```sh
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  'http://127.0.0.1:8080/admin/refresh'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  -H 'X-Cache-Purge-Cursor: <next_cursor>' \
  'http://127.0.0.1:8080/admin/refresh'
```
