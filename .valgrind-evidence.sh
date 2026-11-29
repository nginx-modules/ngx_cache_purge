set -e
# Build two nginx binaries: OLD (3e22419) and NEW (HEAD)
cp -r /tmp/oldmod /tmp/oldmod-work
cd /tmp && cp -r /opt/nginx nb-old && cd nb-old
./configure --prefix=/etc/nginx --sbin-path=/usr/sbin/nginx --with-debug --add-module=/tmp/oldmod-work >/dev/null 2>&1
make -j2 >/dev/null 2>&1
cp objs/nginx /tmp/nginx-old
cd /tmp && cp -r /opt/nginx nb-new && cd nb-new
./configure --prefix=/etc/nginx --sbin-path=/usr/sbin/nginx --with-debug --add-module=/src >/dev/null 2>&1
make -j2 >/dev/null 2>&1
cp objs/nginx /tmp/nginx-new
echo BUILT_BOTH

# interposers
mkdir -p /tmp/fx
cat > /tmp/fx/entropy.c <<'EOC'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
static ssize_t (*real_fn)(void *, size_t, unsigned int);
static int call;
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    if (buflen == 8 && flags == 1 && call < 2) {
        const char *e1 = getenv("FIXED_EPOCH_1");
        const char *e2 = getenv("FIXED_EPOCH_2");
        unsigned long long v = call == 0
            ? (e1 ? strtoull(e1, NULL, 10) : 4242424242ULL)
            : (e2 ? strtoull(e2, NULL, 10)
                  : (e1 ? strtoull(e1, NULL, 10) : 4242424242ULL));
        unsigned char *p = (unsigned char *) buf;
        int i;
        v %= 10000000000ULL;
        for (i = 0; i < 8; i++) p[i] = (unsigned char) (v >> ((7 - i) * 8));
        call++;
        return 8;
    }
    if (real_fn == NULL) { real_fn = dlsym(RTLD_NEXT, "getrandom"); }
    return real_fn(buf, buflen, flags);
}
EOC
cat > /tmp/fx/fsyncfail.c <<'EOC'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_fsync)(int);
static int tracked[64];
static size_t ntracked;
static int match(const char *path)
{
    const char *file = getenv("FSYNC_FAIL_OPEN_SUBSTR");
    if (file && *file && strstr(path, file)) { return 1; }
    return 0;
}
static int track_open(const char *path, int fd)
{
    if (fd >= 0 && match(path) && ntracked < 64) { tracked[ntracked++] = fd; }
    return fd;
}
int open(const char *path, int flags, ...)
{ mode_t m=0; if(flags&O_CREAT){va_list a;va_start(a,flags);m=va_arg(a,mode_t);va_end(a);} if(!real_open)real_open=dlsym(RTLD_NEXT,"open"); return track_open(path,(flags&O_CREAT)?real_open(path,flags,m):real_open(path,flags)); }
int open64(const char *path, int flags, ...)
{ mode_t m=0; if(flags&O_CREAT){va_list a;va_start(a,flags);m=va_arg(a,mode_t);va_end(a);} if(!real_open64)real_open64=dlsym(RTLD_NEXT,"open64"); return track_open(path,(flags&O_CREAT)?real_open64(path,flags,m):real_open64(path,flags)); }
int openat(int dirfd, const char *path, int flags, ...)
{ mode_t m=0; if(flags&O_CREAT){va_list a;va_start(a,flags);m=va_arg(a,mode_t);va_end(a);} if(!real_openat)real_openat=dlsym(RTLD_NEXT,"openat"); return track_open(path,(flags&O_CREAT)?real_openat(dirfd,path,flags,m):real_openat(dirfd,path,flags)); }
int openat64(int dirfd, const char *path, int flags, ...)
{ mode_t m=0; if(flags&O_CREAT){va_list a;va_start(a,flags);m=va_arg(a,mode_t);va_end(a);} if(!real_openat)real_openat=dlsym(RTLD_NEXT,"openat"); return track_open(path,(flags&O_CREAT)?real_openat(dirfd,path,flags,m):real_openat(dirfd,path,flags)); }
int fsync(int fd)
{
    size_t i;
    if (!real_fsync) { real_fsync = dlsym(RTLD_NEXT, "fsync"); }
    for (i = 0; i < ntracked; i++) { if (tracked[i] == fd) { errno = EIO; return -1; } }
    return real_fsync(fd);
}
EOC
gcc -shared -fPIC /tmp/fx/entropy.c -o /tmp/fx/entropy.so -ldl
gcc -shared -fPIC /tmp/fx/fsyncfail.c -o /tmp/fx/fsyncfail.so -ldl

# scenario: planted marker -> collision -> spare create -> fsync(spare) fails
run_case() {
    BIN=$1; LABEL=$2; OUT=$3
    rm -rf /tmp/srv && mkdir -p /tmp/srv/logs /tmp/srv/cache /tmp/srv/html /tmp/srv/state
    echo hello > /tmp/srv/html/warm
    touch /tmp/srv/state/1111111111
    cat > /tmp/srv/nginx.conf <<EOCF
worker_processes 1;
daemon off;
user nobody nogroup;
pid /tmp/srv/nginx.pid;
error_log /tmp/srv/logs/error.log notice;
events { worker_connections 128; }
http {
  proxy_cache_path /tmp/srv/cache keys_zone=a:10m;
  upstream origin { server 127.0.0.1:18080; }
  cache_purge_namespace objects 1m /tmp/srv/state;
  cache_purge_key objects \$uri;
  server { listen 18080; location / { root /tmp/srv/html; } }
  server {
    listen 127.0.0.1:18081;
    proxy_cache_purge PURGE from 127.0.0.1;
    location /cache/ {
      proxy_pass http://127.0.0.1:18080/;
      proxy_cache a; proxy_cache_key \$uri; proxy_cache_valid 200 1h;
    }
  }
}
EOCF
    FIXED_EPOCH_1=1111111111 FIXED_EPOCH_2=2222222222 \
    FSYNC_FAIL_OPEN_SUBSTR=2222222222 \
    LD_PRELOAD=/tmp/fx/entropy.so:/tmp/fx/fsyncfail.so \
    valgrind --track-origins=yes --error-exitcode=99 --errors-for-leak-kinds=none \
        $BIN -p /tmp/srv -c /tmp/srv/nginx.conf > $OUT 2>&1 &
    VGPID=$!
    sleep 25
    [ -f /tmp/srv/nginx.pid ] && kill -QUIT $(cat /tmp/srv/nginx.pid) 2>/dev/null
    wait $VGPID || true
    echo "== $LABEL valgrind summary =="
    grep -E "uninitialised|Uninitialised|new_epoch|ERROR SUMMARY|invalid" $OUT | head -8
}

run_case /tmp/nginx-old OLD /tmp/vg-old.log
run_case /tmp/nginx-new NEW /tmp/vg-new.log
echo DONE
