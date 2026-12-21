# Gentoo packaging

Gentoo ebuilds for `www-nginx/ngx-cache-purge`, the NGINX dynamic module built
from this repository: one for the latest tagged release (`~amd64 ~arm64`) and a
live `9999` ebuild built from the git HEAD.

## Installation

Use one of the two methods.

### Method 1: copy into a local repository

```sh
eselect repository create local   # once; needs app-eselect/eselect-repository
git clone https://github.com/nginx-modules/ngx_cache_purge.git
cp -r ngx_cache_purge/packaging/gentoo/www-nginx /var/db/repos/local/
chown -R portage:portage /var/db/repos/local
emerge -av www-nginx/ngx-cache-purge
```

To create the repository by hand, see
[Creating an ebuild repository](https://wiki.gentoo.org/wiki/Creating_an_ebuild_repository).
If Portage reports the package as masked, see [Keywords](#keywords). To update,
pull the repository and copy `www-nginx` again.

### Method 2: use `packaging/gentoo` as a repository

```sh
git clone https://github.com/nginx-modules/ngx_cache_purge.git /opt/ngx_cache_purge

cat > /etc/portage/repos.conf/ngx-cache-purge.conf <<'EOF'
[ngx-cache-purge]
location = /opt/ngx_cache_purge/packaging/gentoo
auto-sync = no
EOF

emerge -av www-nginx/ngx-cache-purge::ngx-cache-purge
```

Update with `git -C /opt/ngx_cache_purge pull`. Clone into a directory the
`portage` user can read (such as `/opt`), not `/root`: Portage reads ebuilds as
that user.

## USE flags

Each flag enables one cache type and needs the matching module in
`www-servers/nginx`.

| Flag      | Provides              | Requires on `www-servers/nginx` |
|-----------|-----------------------|---------------------------------|
| `fastcgi` | `fastcgi_cache_purge` | `nginx_modules_http_fastcgi`    |
| `proxy`   | `proxy_cache_purge`   | `nginx_modules_http_proxy`      |
| `scgi`    | `scgi_cache_purge`    | `nginx_modules_http_scgi`       |
| `uwsgi`   | `uwsgi_cache_purge`   | `nginx_modules_http_uwsgi`      |

Example `/etc/portage/package.use/ngx-cache-purge`:

```
www-servers/nginx NGINX_MODULES_HTTP: proxy fastcgi
www-nginx/ngx-cache-purge proxy fastcgi
```

## Keywords

The release ebuild is keyworded `~amd64 ~arm64` (testing), so Portage reports it as masked
until you accept it. Example `/etc/portage/package.accept_keywords/ngx-cache-purge`
(add the line to that file if it is not a directory; use `~arm64` on arm64):

```
www-nginx/ngx-cache-purge ~amd64
```

The live ebuild has no keywords. Accept it with a versioned atom:

```
=www-nginx/ngx-cache-purge-9999 **
```

Once accepted, `9999` is the highest version and a plain
`emerge www-nginx/ngx-cache-purge` picks it. To go back to the tagged release,
remove the `9999` line and emerge `www-nginx/ngx-cache-purge` again. Portage
does not update live packages by itself; emerge
`=www-nginx/ngx-cache-purge-9999` again to update.

## Enabling the module

The package installs `/usr/lib64/nginx/modules/ngx_http_cache_purge_module.so`
and a `load_module` stub in `/etc/nginx/modules-available/`. Enable the stub:

```sh
ln -s ../modules-available/ngx_http_cache_purge_module.conf /etc/nginx/modules-enabled/
```

Gentoo's default `nginx.conf` includes `modules-enabled/*.conf`. If your own
`nginx.conf` does not, add
`load_module modules/ngx_http_cache_purge_module.so;` at the top level instead
(never both: NGINX rejects a module that is loaded twice). Check with
`nginx -t`, then restart NGINX.

Minimal proxy cache configuration:

```nginx
http {
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        location / {
            proxy_pass         http://127.0.0.1:8000;
            proxy_cache        main;
            proxy_cache_key    "$host$uri$is_args$args";
            proxy_cache_purge  PURGE from 127.0.0.1;
        }
    }
}
```

```sh
curl -X PURGE http://localhost/page
curl -X PURGE 'http://localhost/images/header*'   # wildcard (trailing *)
```

See the [main README](../../README.md) and the [docs](../../docs/) for all
directives.

## Upgrading from 2.x

Restart NGINX completely (the shared-memory layout changed) and update clients
for the new HTTP responses. See [MIGRATION.md](../../docs/MIGRATION.md) and
[HTTP_RESPONSES.md](../../docs/HTTP_RESPONSES.md).

## Security

PURGE endpoints remove cache entries and must never be reachable by untrusted
clients. Restrict them with `allow`/`deny` or an authentication layer. See
[SECURITY.md](../../SECURITY.md).
