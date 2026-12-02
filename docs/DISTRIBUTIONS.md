# Distribution packages

The downstream packages and ports below reference this fork of
[`ngx_cache_purge`](https://github.com/nginx-modules/ngx_cache_purge). They are
maintained by their respective distribution or community projects. Their
versions, source revisions and supported features vary by release and branch.

**A listed package does not necessarily contain v4.** Check its package version,
source recipe and changelog before relying on generation-key invalidation or
REFRESH. These links document downstream packaging, not a certification or
support commitment from a distribution.

## Packages and ports

| System | Package or port | Packaging source and details |
| --- | --- | --- |
| Debian | [`libnginx-mod-http-cache-purge`](https://packages.debian.org/trixie/libnginx-mod-http-cache-purge) | [Package tracker](https://tracker.debian.org/pkg/libnginx-mod-http-cache-purge); [unstable package](https://packages.debian.org/sid/libnginx-mod-http-cache-purge) |
| Ubuntu 26.04 LTS | [`libnginx-mod-http-cache-purge`](https://packages.ubuntu.com/resolute/libnginx-mod-http-cache-purge) | Universe; check the package for your Ubuntu release |
| Arch Linux | [`nginx-mod-cache_purge`](https://archlinux.org/packages/extra/x86_64/nginx-mod-cache_purge/) | Extra repository; [PKGBUILD](https://gitlab.archlinux.org/archlinux/packaging/packages/nginx-mod-cache_purge/-/blob/main/PKGBUILD) |
| Arch Linux AUR | [`nginx-mainline-mod-cache_purge`](https://aur.archlinux.org/packages/nginx-mainline-mod-cache_purge) | Community-maintained recipe for `nginx-mainline`; [PKGBUILD](https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=nginx-mainline-mod-cache_purge) |
| Alpine Linux | [`nginx-mod-http-cache-purge`](https://pkgs.alpinelinux.org/package/edge/main/x86/nginx-mod-http-cache-purge) | [APKBUILD](https://gitlab.alpinelinux.org/alpine/aports/-/blob/master/main/nginx/APKBUILD); select the branch and architecture you use |
| Gentoo | [Local overlay ebuild](#gentoo-ebuild) | Version 4.0.2, `~amd64`; not part of the Gentoo repository |
| FreeBSD / NGINX | [`www/nginx-module-cache-purge`](https://cgit.freebsd.org/ports/tree/www/nginx-module-cache-purge) | [Port Makefile](https://cgit.freebsd.org/ports/tree/www/nginx-module-cache-purge/Makefile); supplies sources for the NGINX ports |
| FreeBSD / Angie | [`www/angie-module-cache-purge`](https://cgit.freebsd.org/ports/tree/www/angie-module-cache-purge) | [Port Makefile](https://cgit.freebsd.org/ports/tree/www/angie-module-cache-purge/Makefile); dynamic Angie module |

## Gentoo ebuild

This ebuild builds version 4.0.2 of this fork. It is not part of the Gentoo
repository, whose `www-nginx/ngx-cache-purge` 2.3 package uses the original
FRiCKLE module. Install it from a local overlay (requires
`app-eselect/eselect-repository`):

```sh
eselect repository create local
mkdir -p /var/db/repos/local/www-nginx/ngx-cache-purge
# Save the ebuild below in that directory as ngx-cache-purge-4.0.2.ebuild.
ebuild /var/db/repos/local/www-nginx/ngx-cache-purge/ngx-cache-purge-4.0.2.ebuild manifest
echo 'www-nginx/ngx-cache-purge::local ~amd64' >> /etc/portage/package.accept_keywords/ngx-cache-purge
emerge --ask www-nginx/ngx-cache-purge::local
```

The `fastcgi`, `proxy`, `scgi` and `uwsgi` USE flags select the purge backends;
at least one must be enabled. Read the [migration requirements](MIGRATION.md)
before upgrading from 2.x.

```bash
# Copyright 1999-2026 Gentoo Authors
# Distributed under the terms of the GNU General Public License v2

EAPI=9

NGINX_MOD_OPENRESTY_TESTS=1
inherit nginx-module

MY_PN="ngx_cache_purge"

DESCRIPTION="NGINX module to purge FastCGI, proxy, SCGI and uWSGI cache entries"
HOMEPAGE="https://github.com/nginx-modules/ngx_cache_purge"
SRC_URI="https://github.com/nginx-modules/${MY_PN}/archive/refs/tags/${PV}.tar.gz -> ${P}.tar.gz"
S="${WORKDIR}/${MY_PN}-${PV}"

LICENSE="BSD-2"
SLOT="0"
KEYWORDS="~amd64"
IUSE+=" +fastcgi +proxy +scgi +uwsgi"
REQUIRED_USE="|| ( fastcgi proxy scgi uwsgi )"

# The Test::Nginx suites only exercise proxy_cache_purge.
RESTRICT+=" test? ( !proxy? ( test ) )"

# The module links against NGINX's per-protocol modules by symbol, so each
# flag is pinned to its NGINX module (not a single "|| ( any )" group).
_ngx_cache_purge_dep="
	fastcgi? ( $(ngx_gen_dep http_fastcgi) )
	proxy? ( $(ngx_gen_dep http_proxy) )
	scgi? ( $(ngx_gen_dep http_scgi) )
	uwsgi? ( $(ngx_gen_dep http_uwsgi) )
"
DEPEND+=" ${_ngx_cache_purge_dep}"
RDEPEND+=" ${_ngx_cache_purge_dep}"
BDEPEND+=" test? ( proxy? ( $(ngx_gen_dep http_proxy http_rewrite http_access) ) )"

DOCS=(
	README.md SECURITY.md LICENSE
	docs/{DIRECTIVES,EXAMPLES,HTTP_RESPONSES,MIGRATION,OPERATIONS,REFRESH}.md
)

src_prepare() {
	# These two suites need an NGINX source tree (NGINX_SOURCE).
	rm -- t/native_helpers.t t/purge_runtime.t || die

	nginx-module_src_prepare
}

src_configure() {
	local backend
	for backend in fastcgi proxy scgi uwsgi; do
		ngx_usex_module "${backend}" "http_${backend}"
	done

	nginx-module_src_configure
}

src_install() {
	nginx-module_src_install
	einstalldocs
}

pkg_postinst() {
	nginx-module_pkg_postinst

	if [[ -z ${REPLACING_VERSIONS} ]]; then
		elog ""
		elog "The PURGE endpoints exposed by this module remove cache entries"
		elog "and must never be reachable by untrusted clients.  Restrict them"
		elog "with allow/deny (or an authentication layer)."
		elog "See SECURITY.md in ${EPREFIX}/usr/share/doc/${PF}."
	fi

	local v
	for v in ${REPLACING_VERSIONS}; do
		if ver_test "${v}" -lt 4.0.2; then
			ewarn ""
			ewarn "Upgrading from ${PN}-${v}: v4 changes the shared-memory layout,"
			ewarn "so NGINX must be restarted completely (a reload is not enough)."
			ewarn "HTTP responses change as well: JSON is the default format and"
			ewarn "a missing cache entry now returns '200 no_match'.  Update your"
			ewarn "clients accordingly; see MIGRATION.md and HTTP_RESPONSES.md in"
			ewarn "${EPREFIX}/usr/share/doc/${PF}."
			break
		fi
	done
}
```

## Version and binary compatibility

Package names alone do not identify the upstream version. Earlier packages may
use a different upstream; Debian switched to this fork in package version
`1:2.5.3-1`. Packages based on 2.x do not include the 3.x background queue,
and packages based on 3.x do not include v4 generation keys or REFRESH. Review
the exact source and version provided by your distribution.

An NGINX dynamic module must match the target server's version, build options
and ABI requirements. Do not assume that a package built for one NGINX release
or operating system can be loaded by another. See [dynamic module
compatibility](BINARY_MODULES.md) and [migration requirements](MIGRATION.md).

For modules built by this project rather than a downstream maintainer, see the
[GitHub releases](https://github.com/nginx-modules/ngx_cache_purge/releases)
and their recorded build requirements.
