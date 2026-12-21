# Distribution packages

The packages and ports below are maintained by their respective distribution
or community projects. The matrix is a snapshot checked on **2026-12-21**;
package versions and architecture coverage can change independently of this
repository.

**Package availability is not a v4 compatibility claim.** Check the packaged
source version before relying on generation-key invalidation or REFRESH.
These links document downstream packaging, not a certification or support
commitment from a distribution.

## Debian

| Suite | Debian release channel | Package version | Module source | Package |
| --- | --- | ---: | ---: | --- |
| `bookworm` | 12 · oldstable | `1:2.3-4` | 2.3 · pre-fork | [package](https://packages.debian.org/bookworm/libnginx-mod-http-cache-purge) |
| `trixie` | 13 · stable | `1:2.5.3-3` | 2.5.3 · this fork | [package](https://packages.debian.org/trixie/libnginx-mod-http-cache-purge) |
| `forky` | 14 · testing | `1:4.0.2-1` | 4.0.2 · this fork | [package](https://packages.debian.org/forky/libnginx-mod-http-cache-purge) |
| `sid` | unstable | `1:4.0.2-1` | 4.0.2 · this fork | [package](https://packages.debian.org/sid/libnginx-mod-http-cache-purge) |

Sources: [Debian package tracker](https://tracker.debian.org/pkg/libnginx-mod-http-cache-purge) · [all-suite package search](https://packages.debian.org/search?keywords=libnginx-mod-http-cache-purge&searchon=names&suite=all&section=all).

## Ubuntu

| Series | Ubuntu release | Package version | Module source | Package |
| --- | --- | ---: | ---: | --- |
| `jammy` | 22.04 LTS | `1.18.0-6ubuntu14.22` | legacy · pre-fork | [package](https://packages.ubuntu.com/jammy/libnginx-mod-http-cache-purge) |
| `noble` | 24.04 LTS | `1:2.3-6build2` | 2.3 · pre-fork | [package](https://packages.ubuntu.com/noble/libnginx-mod-http-cache-purge) |
| `resolute` | 26.04 LTS | `1:2.5.5-1build2` | 2.5.5 · this fork | [package](https://packages.ubuntu.com/resolute/libnginx-mod-http-cache-purge) |
| `stonking` | 26.10 | `1:3.0.2-1` | 3.0.2 · this fork | [package](https://packages.ubuntu.com/stonking/libnginx-mod-http-cache-purge) |
| `tenacious` | development | `1:3.0.4-1build1` | 3.0.4 · this fork | [package](https://packages.ubuntu.com/tenacious/libnginx-mod-http-cache-purge) |

The Ubuntu package is published in `universe`. The Jammy and Noble packages
predate the adoption of this fork; do not infer current module features from
the Ubuntu package name.

Source: [Ubuntu package search](https://packages.ubuntu.com/search?keywords=nginx&searchon=names&suite=all).

## Alpine Linux

Alpine maintains versioned stable branches alongside the rolling `edge`
branch. The module source version is taken from the package metadata; it is
not the same as the APK version, which tracks the NGINX build and packaging
revision.

| Branch | Branch status | Module source | Package index |
| --- | --- | ---: | --- |
| `v3.21` | on-request support · main EOL 2026-11-01 | 2.5.3 | [packages](https://pkgs.alpinelinux.org/packages?branch=v3.21&name=nginx-mod-http-cache-purge) |
| `v3.22` | stable · main | 2.5.3 | [packages](https://pkgs.alpinelinux.org/packages?branch=v3.22&name=nginx-mod-http-cache-purge) |
| `v3.23` | stable · main | 2.5.4 | [packages](https://pkgs.alpinelinux.org/packages?branch=v3.23&name=nginx-mod-http-cache-purge) |
| `v3.24` | stable · main and community | 3.0.4 | [packages](https://pkgs.alpinelinux.org/packages?branch=v3.24&name=nginx-mod-http-cache-purge) |
| `v3.25` | stable · released 2026-12-03 · main and community | 3.0.4 | [packages](https://pkgs.alpinelinux.org/packages?branch=v3.25&name=nginx-mod-http-cache-purge) |
| `edge` | rolling development | 3.0.4 | [packages](https://pkgs.alpinelinux.org/packages?branch=edge&name=nginx-mod-http-cache-purge) |

The index is architecture-specific: select the target architecture before
installing. APK revisions may differ between architectures and rebuilds.
See [Alpine release branches](https://www.alpinelinux.org/releases/) and the
[NGINX APKBUILD](https://gitlab.alpinelinux.org/alpine/aports/-/blob/master/main/nginx/APKBUILD).

## Other packages and ports

| System | Package or port | Packaging source and details |
| --- | --- | --- |
| Arch Linux | [`nginx-mod-cache_purge`](https://archlinux.org/packages/extra/x86_64/nginx-mod-cache_purge/) | Extra repository; package `3.0.4-1` for x86_64 (built against NGINX `1.30.5`); [PKGBUILD](https://gitlab.archlinux.org/archlinux/packaging/packages/nginx-mod-cache_purge/-/blob/main/PKGBUILD) |
| Arch Linux AUR | [`nginx-mainline-mod-cache_purge`](https://aur.archlinux.org/packages/nginx-mainline-mod-cache_purge) | Community-maintained recipe for `nginx-mainline`; [PKGBUILD](https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=nginx-mainline-mod-cache_purge) |
| Gentoo | [`www-nginx/ngx-cache-purge`](https://github.com/gentoo/gentoo/tree/master/www-nginx/ngx-cache-purge) | Official Gentoo repository: `4.0.2-r1` (`~amd64 ~arm64`, testing keywords; not yet stabilized); [ebuild](https://github.com/gentoo/gentoo/blob/master/www-nginx/ngx-cache-purge/ngx-cache-purge-4.0.2-r1.ebuild). Separately maintained ebuilds with the latest releases are kept in this repository, outside the official Gentoo repository: [packaging/gentoo](../packaging/gentoo/README.md) |
| FreeBSD / NGINX | [`www/nginx-module-cache-purge`](https://cgit.freebsd.org/ports/tree/www/nginx-module-cache-purge) | Port for module source `3.0.4`; [Port Makefile](https://cgit.freebsd.org/ports/tree/www/nginx-module-cache-purge/Makefile); supplies sources for the NGINX ports |
| FreeBSD / Angie | [`www/angie-module-cache-purge`](https://cgit.freebsd.org/ports/tree/www/angie-module-cache-purge) | Angie dynamic module, source `3.0.2`; current 2026Q4 quarterly port version `3.0.2_5,1`; [Port Makefile](https://cgit.freebsd.org/ports/tree/www/angie-module-cache-purge/Makefile) |

## Version and binary compatibility

The distro package version is not necessarily the upstream module version.
Debian adopted this fork in package version `1:2.5.3-1`; earlier packages
may use a different upstream source. Packages based on 2.x do not include the
3.x background queue, and packages based on 3.x do not include v4
generation keys or REFRESH. Check the exact source version provided by your
distribution before relying on a feature.

An NGINX dynamic module must match the target server's version, build options
and ABI requirements. Do not assume that a package built for one NGINX release
or operating system can be loaded by another. See [dynamic module
compatibility](BINARY_MODULES.md) and [migration requirements](MIGRATION.md).

This repository's CI matrix is separate from downstream package availability:
the Alpine architecture workflow currently builds against Alpine `3.24`;
the standard integration matrix uses Ubuntu `24.04` (with Ubuntu `20.04` in
extended checks), and the compatibility build lane uses Ubuntu `24.04`. Those
jobs do not certify every downstream package listed above. See
[`arch.yml`](../.github/workflows/arch.yml) and
[`build-test-release.yml`](../.github/workflows/build-test-release.yml).

For modules built by this project rather than a downstream maintainer, see the
[GitHub releases](https://github.com/nginx-modules/ngx_cache_purge/releases)
and their recorded build requirements.
