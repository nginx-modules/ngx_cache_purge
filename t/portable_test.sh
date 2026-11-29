#!/bin/sh
# Native module build and tests for the report-only platform workflows
# (.github/workflows/vm.yml and arch.yml). Run it only in a disposable
# environment.
#
# usage, in a VM, as root, from the module directory (creates a user account):
#     DISPOSABLE_VM=1 sh t/portable_test.sh NGINX_VERSION CC
# usage, as the current user, with the module copied to BASE/module:
#     sh BASE/module/t/portable_test.sh --build BASE NGINX_VERSION CC
#
# The nginx release archive nginx-NGINX_VERSION.tar.gz must already be in the
# module directory.
set -eu

fail() {
    echo "portable_test.sh: $*" >&2
    exit 1
}

# Build and test every traversal mode, each on a fresh nginx tree.
if [ "${1:-}" = --build ]; then
    [ "$#" -eq 4 ] || fail 'usage: sh t/portable_test.sh --build BASE VERSION CC'
    base=$2 version=$3 cc=$4
    cd "$base/module"
    echo '=== system ==='
    uname -a
    "$cc" --version || fail "compiler not usable: $cc"
    result=0
    for mode in incremental pooled; do
        echo "=== nginx $version, $mode traversal ==="
        mkdir "$base/$mode"
        gzip -dc "nginx-$version.tar.gz" | (cd "$base/$mode" && tar -xf -)
        threads=
        if [ "$mode" = pooled ]; then threads=--threads; fi
        # $threads is empty or a single option.
        perl t/build_verify.pl --cc "$cc" $threads \
            --nginx-source "$base/$mode/nginx-$version" || {
            echo "=== FAILED: $mode traversal ===" >&2
            result=1
        }
    done
    exit "$result"
fi

[ "$#" -eq 2 ] || fail 'usage: sh t/portable_test.sh NGINX_VERSION CC'
version=$1 cc=$2
[ "${DISPOSABLE_VM:-}" = 1 ] || fail 'DISPOSABLE_VM=1 is not set'
[ "$(id -u)" -eq 0 ] || fail 'must start as root'
[ -f "nginx-$version.tar.gz" ] || fail "missing nginx-$version.tar.gz"

# nginx and the test servers run unprivileged: as root the runtime suite sets
# "user root;", which needs a "root" group that the BSDs do not have.
user=ngxci
base=/tmp/ngx-cache-purge-vm
[ ! -e "$base" ] || fail "$base already exists"
mkdir "$base"
chmod 755 "$base"

os=$(uname -s)
if ! id "$user" >/dev/null 2>&1; then
    case $os in
    FreeBSD|DragonFly)
        pw useradd -n "$user" -d "$base/home" -m -s /bin/sh ;;
    Linux|NetBSD|OpenBSD|SunOS)
        useradd -d "$base/home" -m -s /bin/sh "$user" ;;
    *)
        fail "unsupported system: $os" ;;
    esac
fi

path=$PATH:/usr/local/bin:/usr/pkg/bin
if [ "$os" = SunOS ]; then
    # build_verify.pl calls "make"; the nginx build is tested with GNU make.
    mkdir "$base/bin"
    gmake=$(command -v gmake) || fail 'gmake is not installed'
    ln -s "$gmake" "$base/bin/make"
    path=$base/bin:/opt/gcc-14/bin:/usr/perl5/bin:$path
fi

# The synced tree stays untouched; the tests work on a private copy.
mkdir "$base/module"
cp -R . "$base/module"
chown -R "$user" "$base/module"
chown "$user" "$base"

su "$user" -c "env PATH='$path' HOME='$base/home' TMPDIR=/tmp \
    sh '$base/module/t/portable_test.sh' --build '$base' '$version' '$cc'"
