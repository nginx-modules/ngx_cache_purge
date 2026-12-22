use strict;
use warnings;
use Test::More;
use Digest::MD5 qw(md5_hex);
use Digest::SHA qw(sha1 sha1_hex);
use Compress::Raw::Zlib qw(crc32);
use Cwd qw(abs_path);
use File::Basename qw(dirname);
use File::Find qw(find);
use File::Path qw(make_path);
use File::Temp qw(tempdir);
use HTTP::Tiny;
use IO::Socket::INET;
use IO::Select;
use JSON::PP qw(decode_json);
use POSIX qw(setsid WNOHANG);
use Time::HiRes qw(time sleep clock_gettime CLOCK_MONOTONIC);
use Text::ParseWords qw(shellwords);

my $nginx = $ENV{TEST_NGINX_BINARY} || 'nginx';
my $workers = $ENV{TEST_NGINX_WORKERS} || 8;
my $files = $ENV{TEST_NGINX_FILES} || 4096;
my $base = tempdir('purge-runtime-XXXXXX', TMPDIR => 1, CLEANUP => 1);
# Workers run as an unprivileged user (see config()); the suite root must
# let them traverse into the per-server directories.
chmod 0755, $base or die "cannot open the suite root: $!";
my $http = HTTP::Tiny->new(timeout => 3, keep_alive => 0, no_proxy => '127.0.0.1');
my @servers;
my $layout;
require(dirname(abs_path(__FILE__)) . '/fixtures/gateway_origin.pl');

sub cache_header_layout {
    return $layout if $layout;
    my $source = $ENV{NGINX_SOURCE} or die 'NGINX_SOURCE is required';
    my $build = $ENV{NGINX_BUILD_DIR} || "$source/objs";
    my @inc = ("-I$build", map { "-I$source/$_" }
               qw(src/core src/event src/event/modules src/os/unix
                  src/http src/http/modules src/http/v2 src/http/v3));
    my $fixture = dirname(abs_path(__FILE__)) . '/fixtures/cache_header_layout.c';
    system(shellwords($ENV{CC} || 'cc'), @inc, $fixture, '-o', "$base/header-layout") == 0
        or die 'cannot compile native cache header layout';
    open my $pipe, '-|', "$base/header-layout" or die $!;
    local $/;
    $layout = decode_json(<$pipe>);
    close $pipe or die 'cannot read native cache header layout';
    return $layout;
}

sub read_file {
    my ($path) = @_;
    open my $fh, '<', $path or die "$path: $!";
    binmode $fh;
    local $/;
    return <$fh>;
}

sub write_file {
    my ($path, $data) = @_;
    open my $fh, '>', $path or die "$path: $!";
    binmode $fh;
    print {$fh} $data or die "$path: $!";
    close $fh or die "$path: $!";
}

sub await {
    my ($test, $why, $seconds) = @_;
    my $deadline = time + ($seconds || 10);
    while (time < $deadline) {
        return if $test->();
        sleep 0.01;
    }
    die "$why\n";
}

# A namespace is trusted only when the master runs as root, the workers as
# another user and the platform has the Linux open-file-description lock.
# Everywhere else it comes up degraded, and an assertion about the trusted
# path would measure the wrong deployment, so such subtests are skipped by
# name. The root-only subtests say so themselves; this covers the rest.
sub trusted_deployment {
    # config() can only give the workers another user when the account exists;
    # without it a root master runs same-UID and nothing is trusted.
    return 0 unless $> == 0 && $^O eq 'linux';
    return defined(getpwnam('nobody')) ? 1 : 0;
}

sub skip_unless_trusted {
    plan skip_all => 'requires the trusted deployment: a root master on Linux'
        . ' with the nobody account for its workers'
        unless trusted_deployment();
}

# Waits for a bounded time for a process the test started to end. Returns
# true once it is gone, false when the time passed and it is still there.
sub await_exit {
    my ($pid, $seconds) = @_;
    my $deadline = time + $seconds;
    while (time < $deadline) {
        return 1 if waitpid($pid, WNOHANG) == $pid || !pid_running($pid);
        sleep 0.05;
    }
    return 0;
}

sub config {
    my ($s) = @_;
    # Master/worker must run as different users for the state directory to be
    # trusted; same-UID operation demotes the namespace to non-persistent.
    # The unprivileged account is resolved with its real primary group
    # ("nobody" alone would demand a group literally named "nobody").
    my $user = '';
    if ($s->{worker_user}) {
        $user = "user $s->{worker_user};";
    } elsif ($> == 0) {
        my @pw = getpwnam('nobody');
        $user = @pw
            ? 'user nobody ' . ((getgrgid($pw[3]))[0] || 'nogroup') . ';'
            : 'user root;';
    }
    my $background = $s->{background} ? 'on' : 'off';
    my $daemon = $s->{daemon} ? 'on' : 'off';
    my $legacy = exists $s->{legacy} ? "cache_purge_legacy_status $s->{legacy};" : '';
    my $response = $s->{default_response} ? '' : 'cache_purge_response_type json;';
    my $extra_locations = $s->{extra_locations} || '';
    my $server_purge = exists $s->{server_purge} ? $s->{server_purge}
        : 'proxy_cache_purge PURGE from 127.0.0.1;';
    my $static_location = $s->{static_location} || '';
    my $log_level = $s->{log_level} || 'notice';
    my $cache_settings = $s->{cache_settings} || '';
    my $count = $s->{workers} || $workers;
    my $pool = $s->{threads} ? 'thread_pool cleanup threads=2 max_queue=1;' : '';
    my $selection = $s->{threads} ? 'cache_purge_thread_pool cleanup;' : '';
    # cache_purge_traffic_class: classes => [names]; the class comes from the
    # X-Class header, class_map from the User-Agent, or an upstream response
    # header in the class_upstream regression case.
    my $hook_env = $s->{mutation_hook_env}
        ? "env NGX_CACHE_PURGE_MUTATION_HOOK_DIR;" : '';
    my $class_conf = '';
    my $class_pre_read = $s->{class_upstream}
        ? 'proxy_set_header X-Traffic-Class-Probe $upstream_http_x_traffic_class;' : '';
    my $origin_class_header = $s->{class_upstream}
        ? 'add_header X-Traffic-Class bot always;' : '';
    if ($s->{classes}) {
        my $var = $s->{class_var} || '$http_x_class';
        if ($s->{class_map}) {
            $class_conf = "map \$http_user_agent \$npp_class { default human; \"Googlebot/2.1\" bot; }\n    ";
            $var = '$npp_class';
        } elsif ($s->{class_upstream}) {
            $var = '$upstream_http_x_traffic_class';
        }
        $class_conf .= "cache_purge_traffic_class $var @{ $s->{classes} };";
    }
    my $key = $s->{strict} ? '$cache_purge_key' : '$uri';
    my $logical = $s->{logical_key} || '$uri';
    my $origin_port = $s->{origin_port} || $s->{port};
    $extra_locations =~ s/\@ORIGIN\@/$origin_port/g;
    my $profile_host = $s->{profile_host} || 'origin.test';
    my $refresh_timeout = $s->{refresh_timeout} || '10s';
    my $namespace_name = $s->{namespace_name} || 'objects';
    my $namespace_size = $s->{namespace_size} || '1m';
    my $refresh_batch = $s->{refresh_batch}
        ? "cache_purge_refresh_batch $s->{refresh_batch};" : '';
    my $state_slash = $s->{state_trailing_slash} ? '/' : '';
    my $state_dot = $s->{state_dot_path} ? '/.' : '';
    my $state_dir = $s->{state_path} || "$s->{root}/purge-state";
    my $namespace = $s->{strict}
        ? "cache_purge_namespace $namespace_name $namespace_size $state_dir$state_dot$state_slash;\n"
          . "cache_purge_key $namespace_name $logical;" : '';
    # Unused extra namespaces with the longest allowed name (32 bytes). They only
    # exist to make the status "namespaces" list outgrow its reply buffer.
    $namespace .= join '', map {
        sprintf "\ncache_purge_namespace %s%02d 128k %s/purge-state-%02d;", 'n' x 30, $_, $s->{root}, $_
    } 1 .. $s->{extra_namespaces} if $s->{strict} && $s->{extra_namespaces};
    # A second namespace whose state path aliases the first through a
    # doubled separator; namespace creation must reject it.
    $namespace .= "\ncache_purge_namespace objects2 128k $s->{root}//purge-state;"
        if $s->{strict} && $s->{extra_raw_namespace};
    my $vary = $s->{strict} ? '' : 'add_header Vary Accept-Encoding always;';
    my $refresh = $s->{strict} ? <<"REFRESH" : '';
        location = /refresh {
            cache_purge_response_type none;
            cache_purge_key $namespace_name \$http_x_refresh_key;
            proxy_cache_refresh a \$cache_purge_key;
            cache_purge_refresh_profile /probe /cache;
            cache_purge_refresh_timeout $refresh_timeout;
            $refresh_batch
            allow 127.0.0.1; deny all;
        }
        location = /by-header {
            cache_purge_key $namespace_name \$http_x_purge_key;
            proxy_cache a;
            proxy_cache_key \$cache_purge_key;
            proxy_cache_purge PURGE from 127.0.0.1;
        }
        location = /bad-key {
            proxy_cache a;
            proxy_cache_key wrong-key;
            proxy_cache_purge PURGE from 127.0.0.1;
        }
        location = /probe {
            internal;
            proxy_cache_purge off;
            proxy_cache off;
            proxy_pass_request_headers off;
            proxy_pass_request_body off;
            proxy_connect_timeout 500ms;
            proxy_send_timeout 1s;
            proxy_read_timeout 1s;
            proxy_method HEAD;
            proxy_set_header Host $profile_host;
            proxy_set_header Authorization "";
            proxy_set_header Cookie "";
            proxy_set_header If-None-Match \$cache_purge_refresh_etag;
            proxy_set_header If-Modified-Since \$cache_purge_refresh_last_modified;
            proxy_pass http://127.0.0.1:$origin_port/origin\$cache_purge_refresh_uri;
        }
REFRESH
    my ($gateway_http, $gateway_location) = ('', '');
    if (my $g = $s->{gateway}) {
        my $gateway_settings = $cache_settings;
        $gateway_settings =~ s/proxy_/${g}_/g;
        my $length_param = $g eq 'scgi' ? 'scgi_param SCGI "1";'
            : "${g}_param CONTENT_LENGTH \"0\";";
        $gateway_http = "${g}_cache_path $s->{root}/gateway-cache levels=1:2 keys_zone=gw:2m inactive=1h;\n"
            . "${g}_temp_path $s->{root}/gateway-temp;";
        # gateway_inherit keeps the server-level proxy_cache_purge (#83)
        my $proxy_purge = $s->{gateway_inherit} ? '' : 'proxy_cache_purge off;';
        # gateway_purge_off: purge enabled at http level, "off" in the location
        my $gateway_purge = $s->{gateway_purge_off} ? "${g}_cache_purge off;"
            : $s->{gateway_no_purge} ? ''
            : "${g}_cache_purge PURGE from 127.0.0.1;";
        if ($s->{gateway_purge_off}) {
            $gateway_http .= "\n${g}_cache_purge PURGE from 127.0.0.1;";
        }
        my $gateway_if = $s->{gateway_if} ? 'if ($arg_t) { set $gateway_if 1; }' : '';
        $gateway_location = <<"GATEWAY";
        location /gateway/ {
            $proxy_purge
            $gateway_if
            ${g}_cache gw;
            ${g}_cache_key $key;
            ${g}_cache_valid 200 1h;
            $gateway_settings
            ${g}_param REQUEST_METHOD \$request_method;
            ${g}_param REQUEST_URI \$request_uri;
            $length_param
            ${g}_pass 127.0.0.1:$origin_port;
            $gateway_purge
            add_header X-Cache \$upstream_cache_status always;
        }
GATEWAY
    }
    if (my $replace = $s->{probe_replace}) {
        my ($from, $to) = @$replace;
        my $changed = $refresh =~ s/\Q$from\E/$to/g;
        die "profile fixture must replace exactly one directive: $from"
            unless $changed == 1;
    }
    my $responses = join "\n", map {
        "location /response/$_ { proxy_cache a; "
        . 'proxy_cache_key $http_x_purge_key; '
        . 'proxy_cache_purge PURGE purge_all from 127.0.0.1; '
        . "cache_purge_response_type $_; }"
    } qw(html json xml text none);
    return <<EOF;
$user
$hook_env
daemon $daemon;
worker_processes $count;
$pool
pid $s->{root}/nginx.pid;
error_log $s->{root}/error.log $log_level;
events { worker_connections 1024; accept_mutex off; }
http {
    access_log off;
    $selection
    $class_conf
    $namespace
    $gateway_http
    client_body_temp_path $s->{root}/client-temp;
    proxy_temp_path $s->{temp};
    proxy_cache_path $s->{cache} levels=1:2 keys_zone=a:2m inactive=1h;
    proxy_cache_path $s->{cache_b} levels=1:2 keys_zone=b:2m inactive=1h;
    cache_purge_background_queue $background;
    cache_purge_queue_size $s->{capacity};
    cache_purge_batch_size $s->{batch};
    cache_purge_throttle_ms $s->{throttle};
    cache_purge_vary_aware on;
    $response
    $legacy
    server {
        listen 127.0.0.1:$s->{port};
        root $s->{root};
        $responses
        $refresh
        $gateway_location
        $static_location
        $extra_locations
        $server_purge
        location /health { }
        location /origin/ {
            proxy_cache_purge off;
            $vary
            $origin_class_header
        }
        location /cache/ {
            proxy_pass http://127.0.0.1:$origin_port/origin/;
            proxy_set_header Host origin.test;
            $class_pre_read
            proxy_cache a;
            proxy_cache_key $key;
            proxy_cache_valid 200 1h;
            $cache_settings
            add_header X-Cache \$upstream_cache_status always;
        }
        location /missing-cache {
            proxy_cache_purge PURGE from 127.0.0.1;
        }
        location /all {
            proxy_cache a;
            proxy_cache_key $key;
            proxy_cache_purge PURGE purge_all from 127.0.0.1;
        }
        location /denied {
            proxy_cache a;
            proxy_cache_key $key;
            proxy_cache_purge PURGE from 10.255.255.1;
        }
        location /status-a {
            cache_purge_response_type none;
            cache_purge_queue_status $s->{cache}///;
            add_header X-Generation $s->{generation} always;
            add_header X-Queue-Config $background always;
            location /status-a/child { }
            location /status-a/purge {
                proxy_cache a;
                proxy_cache_key $key;
                proxy_cache_purge PURGE from 127.0.0.1;
            }
        }
        location /status-b { cache_purge_queue_status $s->{cache_b}; }
    }
}
EOF
}

sub request {
    my ($s, $uri, $method, $headers) = @_;
    return $http->request($method || 'GET',
                         "http://127.0.0.1:$s->{port}$uri",
                         { headers => { 'Accept-Encoding' => 'identity',
                                        %{ $headers || {} } } });
}

sub status_fields {
    my ($value, $shape, $path) = @_;
    if (ref $shape eq 'HASH') {
        die "invalid $path" unless ref $value eq 'HASH'
            && !grep { !exists $value->{$_} } keys %$shape;
        status_fields($value->{$_}, $shape->{$_}, "$path.$_") for keys %$shape;
    } elsif (JSON::PP::is_bool($shape)) {
        die "invalid $path" unless JSON::PP::is_bool($value);
    } elsif ($shape eq 'ratio') {
        die "invalid $path" if !defined $value || ref $value
            || $value !~ /^\d+(?:\.\d+)?$/ || $value > 1;
    } else {
        die "invalid $path" if !defined $value || ref $value || $value !~ /^\d+$/;
    }
}

sub status {
    my ($s, $uri) = @_;
    my $r = request($s, $uri || '/status-a');
    die "status response: $r->{status} $r->{content}" if $r->{status} != 200;
    die 'cacheable status' if $r->{headers}{'cache-control'} ne 'no-store';
    die 'status media type' if $r->{headers}{'content-type'} ne 'application/json';
    die 'status length' if $r->{headers}{'content-length'} != length $r->{content};
    my $v = decode_json($r->{content});
    status_fields($v, {
        queue => { size => 0, running => 0, max_size => 0, wait_time => 0,
                   full => JSON::PP::false },
        cache => { pending => { total => 0, full => 0 }, active => 0,
                   requests => { overflow => 0, deduplicated => 0, waiting => 0 },
                   files => { deleted => 0, errors => 0, bytes => 0 },
                   cleanup => { scan_errors => 0, retries => 0, exhausted => 0 },
                   logical => { invalidations => 0 },
                   responses => { hit => 0, miss => 0, hit_ratio => 'ratio' } }
    }, 'status');
    # Fields are approximate aligned loads, not a cross-worker transaction.
    # Admission uses locked control state, never these monitoring snapshots.
    return $v;
}

# cache_purge_traffic_class helpers. Class names come from the X-Class request
# header (or, with class_map, from the User-Agent through a map).
sub class_status {
    my ($s, $uri) = @_;
    my $r = request($s, $uri || '/status-a');
    die "status response: $r->{status} $r->{content}" if $r->{status} != 200;
    my $v = decode_json($r->{content});
    return ($v, $v->{cache}{responses}{by_class}, $r->{content});
}

sub send_class {
    my ($s, $uri, $class, $method) = @_;
    return request($s, $uri, $method || 'GET',
                   defined $class ? { 'X-Class' => $class } : {});
}

# Reload that nginx must refuse. Returns true when the old generation is still
# the one serving, after the refusal appeared in the error log.
sub reload_refused {
    my ($s, $pattern) = @_;
    my $mark = length read_file("$s->{root}/error.log");
    my $old = $s->{generation};
    $s->{generation}++;
    write_file("$s->{root}/nginx.conf", config($s));
    kill 'HUP', $s->{pid};
    my $ok = eval {
        await(sub { substr(read_file("$s->{root}/error.log"), $mark) =~ $pattern },
              'the refused reload was not logged', 20);
        1;
    };
    unless ($ok) {
        my $error = $@;
        diag("reload log after the refusal attempt:\n"
             . substr(read_file("$s->{root}/error.log"), $mark));
        die $error;
    }
    $s->{generation} = $old;
    return (request($s, '/status-a')->{headers}{'x-generation'} // '-1') eq $old;
}

# One namespace from the status "namespaces" list.
sub namespace_view {
    my ($s, $name) = @_;
    my $v = status($s);
    ok($v->{namespaces_complete}, 'status lists every namespace');
    my ($ns) = grep { $_->{name} eq $name } @{ $v->{namespaces} };
    die "namespace $name missing from status" unless $ns;
    return $ns;
}

sub namespace_token {
    my ($name) = @_;
    return unpack 'H*', $name || 'objects';
}

sub generation_state_path {
    my ($s, $name) = @_;
    return "$s->{root}/purge-state/" . namespace_token($name) . '.state';
}

# The trusted-side lineage record lives OUTSIDE the state directory: anyone
# who made the directory untrusted cannot roll it back.
sub lineage_path {
    my ($s) = @_;
    return "$s->{root}/purge-state.p4-lineage";
}

sub running_marker_path {
    my ($s, $name) = @_;
    return "$s->{root}/purge-state/" . namespace_token($name) . '.running';
}

# Decode the committed snapshot's exact-rule set straight from its bytes,
# so a test can prove which generation state an early snapshot carried
# while the master is still alive.  Returns (serial, [[key, generation]]).
sub snapshot_exact_rules {
    my ($file) = @_;
    open my $fh, '<', $file or return (undef, []);
    binmode $fh;
    local $/;
    my $b = <$fh>;
    close $fh;
    return (undef, []) unless defined $b && length $b >= 64;
    my ($magic, $ver, $nslen, $count) = unpack('NNNN', substr($b, 0, 16));
    return (undef, []) unless $magic == 0x4e435047 && $ver == 2;
    my $serial = unpack('Q>', substr($b, 48, 8));
    my @rules;
    my $pos = 64 + $nslen;
    for (1 .. $count) {
        last if $pos + 11 > length $b;
        my ($kind, $klen) = unpack('Cn', substr($b, $pos, 3));
        my $gen = unpack('Q>', substr($b, $pos + 3, 8));
        my $key = substr($b, $pos + 11, $klen);
        $pos += 11 + $klen;
        push @rules, [$key, $gen] if $kind == 0;
    }
    return ($serial, \@rules);
}

# The control-directory restore lease names itself with the SHA-1 hex of
# the state path; its big-endian status word is 1 (RUNNING) or 2 (CLEAN).
sub lease_status {
    my ($s) = @_;
    my $path = '/var/lib/ngx-cache-purge/'
               . sha1_hex("$s->{root}/purge-state") . '.lease';
    open my $fh, '<', $path or return undef;
    binmode $fh;
    local $/;
    my $buf = <$fh>;
    close $fh;
    return undef unless defined $buf && length $buf >= 12;
    return unpack('N', substr($buf, 8, 4));
}

sub epoch_files {
    my ($s) = @_;
    opendir my $dh, "$s->{root}/purge-state" or return ();
    my @files = sort grep { /^\d{10}\z/ } readdir $dh;
    closedir $dh;
    return @files;
}

# The classification documented in docs/OPERATIONS.md: what a tool reading
# cache files can conclude from the status view and a file's KEY line alone.
sub classify_generation_file {
    my ($key, $view) = @_;
    return 'legacy'
        unless $key =~ /^p4:([A-Za-z0-9_-]{1,32}):(\d{10}):([0-9A-Fa-f]{16}):/;
    my ($name, $epoch, $generation) = ($1, $2, lc $3);
    return 'unknown' unless $name eq $view->{name};
    return 'stale' if $epoch ne $view->{epoch} || $generation lt $view->{baseline};
    return $view->{rules} ? 'unknown' : 'live';
}

sub drain {
    my ($s) = @_;
    await(sub { my $v = status($s); !$v->{cache}{pending}{total} && !$v->{cache}{active} },
          'pending work did not drain', 30);
}

# A controllable origin gives deterministic late-writer/probe races. It runs
# only as part of the container runtime suite (native macOS is the CI exception).
sub start_origin {
    my ($s) = @_;
    my $listener = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0,
                                       Listen => 64, ReuseAddr => 1) or die $!;
    $s->{origin_port} = $listener->sockport;
    write_file("$s->{root}/version", '1');
    my $pid = fork();
    die "origin fork: $!" unless defined $pid;
    if (!$pid) {
        setsid() >= 0 or POSIX::_exit(127);
        $SIG{CHLD} = 'IGNORE';
        $SIG{PIPE} = 'IGNORE';
        while (my $client = $listener->accept()) {
            my $child = fork();
            if (!defined $child) { close $client; next; }
            if ($child) { close $client; next; }
            close $listener;
            $client->autoflush(1);
            my $protocol = $s->{origin_protocol} || $s->{gateway} || '';
            if ($protocol && $protocol ne 'proxy') {
                gateway_respond($client, $protocol, $s);
                close $client;
                POSIX::_exit(0);
            }
            my $request = '';
            while (my $line = <$client>) {
                $request .= $line;
                last if $line eq "\r\n";
            }
            my $head = $request =~ /^HEAD /;
            write_file("$s->{root}/head-request-$$", $request) if $head;
            my $version = read_file("$s->{root}/version");
            my $etag = -f "$s->{root}/no-etag" ? ''
                : (-f "$s->{root}/weak-etag" ? 'W/' : '') . qq{"v$version"};
            my $modified = -f "$s->{root}/last-modified"
                ? 'Wed, 21 Oct 2015 07:28:00 GMT' : '';
            my $kind = $head ? 'head' : 'get';
            write_file("$s->{root}/get-request-$$", $request) if !$head && $s->{track_gets};
            if (-f "$s->{root}/$kind-block"
                && (!-f "$s->{root}/$kind-block-version"
                    || read_file("$s->{root}/$kind-block-version") eq $version)) {
                write_file("$s->{root}/$kind-started", $request);
                my $until = time + (-f "$s->{root}/$kind-block-version" ? 15 : 5);
                sleep 0.005 until -f "$s->{root}/$kind-release" || time >= $until;
                write_file("$s->{root}/$kind-unblocked-$version", '');
            }
            my $status = -f "$s->{root}/$kind-status"
                         ? read_file("$s->{root}/$kind-status")
                         : ($head || $s->{conditional_get})
                           && (($etag && $request =~ /If-None-Match: (?:W\/)?"v\Q$version\E"/i)
                            || (!$etag && $modified
                                && $request =~ /If-Modified-Since: \Q$modified\E/i))
                           ? 304 : 200;
            if ($status) {
                my $body = "object version $version\n";
                my $vary = -f "$s->{root}/vary" ? "Vary: Accept-Encoding\r\n" : '';
                if ($s->{vary_axes}) {
                    $vary = "Vary: X-Test-Variant, Accept-Language\r\n";
                    for my $name (qw(X-Test-Variant Accept-Language)) {
                        my ($value) = $request =~ /\r\n\Q$name\E: ([^\r\n]*)/i;
                        $body .= "$name=" . ($value || '') . "\n";
                    }
                }
                my $body_block = !$head && $status == 200 && -f "$s->{root}/body-block";
                $body = ('x' x 65536) . $body if $body_block;
                my $cache_control = $status == 200 || $status == 304
                    ? 'max-age=3600' : 'no-store';
                my $location = $head && $status >= 300 && $status < 400 && $status != 304
                    ? "Location: /origin/redirect-target\r\n" : '';
                print {$client} "HTTP/1.1 $status Test\r\nConnection: close\r\n"
                    . ($etag ? "ETag: $etag\r\n" : '')
                    . ($modified ? "Last-Modified: $modified\r\n" : '')
                    . "Cache-Control: $cache_control\r\n$vary$location"
                    . 'Content-Length: ' . length($body) . "\r\n\r\n";
                if ($body_block) {
                    print {$client} substr($body, 0, 65536);
                    write_file("$s->{root}/body-started", $request);
                    my $until = time + 15;
                    sleep 0.005 until -f "$s->{root}/body-release" || time >= $until;
                    print {$client} substr($body, 65536);
                    write_file("$s->{root}/body-finished", '');
                } elsif (!$head && $status != 304) {
                    print {$client} $body;
                }
            }
            close $client;
            POSIX::_exit(0);
        }
        POSIX::_exit(0);
    }
    close $listener;
    $s->{origin_pid} = $pid;
}

sub stop_origin {
    my ($s) = @_;
    if (my $pid = delete $s->{origin_pid}) {
        kill 'TERM', -$pid;
        waitpid($pid, 0);
    }
}

sub pending_request {
    my ($s, $uri, $method, $key, $headers) = @_;
    my $socket = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                     PeerPort => $s->{port}, Timeout => 5) or die $!;
    $socket->autoflush(1);
    print {$socket} "$method $uri HTTP/1.0\r\nHost: localhost\r\n"
        . (defined $key ? "X-Refresh-Key: $key\r\n" : '')
        . join('', map { "$_: $headers->{$_}\r\n" } sort keys %{$headers || {}})
        . "\r\n";
    return $socket;
}

sub finish_request {
    my ($socket) = @_;
    local $/;
    my $response = <$socket>;
    close $socket;
    die 'missing asynchronous response' unless defined $response;
    return $response;
}

# Read an HTTP response under one absolute, monotonic deadline. A peer that
# sends a partial response and stalls must not keep the test process alive.
sub finish_request_timeout {
    my ($socket, $seconds) = @_;
    my $select = IO::Select->new($socket);
    my $deadline = clock_gettime(CLOCK_MONOTONIC) + $seconds;
    my $response = '';

    while (1) {
        my $remaining = $deadline - clock_gettime(CLOCK_MONOTONIC);
        my @ready = $remaining > 0 ? $select->can_read($remaining) : ();
        if (!@ready) {
            close $socket;
            return;
        }

        my $n = sysread($socket, my $chunk, 8192);
        if (!defined $n) {
            close $socket;
            return;
        }
        last if $n == 0;
        $response .= $chunk;
    }

    close $socket;
    return $response;
}

sub start_server {
    my ($name, %options) = @_;
    my $s = { root => "$base/$name", generation => 0, background => 1,
              capacity => 100, batch => 10, throttle => '10ms', stopped => [],
              threads => $ENV{TEST_NGINX_THREADS}, %options };
    $s->{cache} = "$s->{root}/proxy_temp/cache-a";
    $s->{cache_b} = "$s->{root}/cache-b";
    $s->{temp} = "$s->{cache}/custom-spool";
    if ($s->{linked_root}) {
        make_path(dirname($s->{cache}), "$s->{cache}.real");
        symlink "$s->{cache}.real", $s->{cache} or die $!;
    }
    make_path($s->{cache}, $s->{cache_b}, "$s->{root}/origin", "$s->{root}/logs");
    write_file("$s->{root}/health", 'ready');
    write_file("$s->{root}/origin/$_", "cache fixture $_") for qw(warm item);
    start_origin($s) if $s->{controlled_origin};
    # Bind the origin first. Otherwise it can reuse the just-released NGINX
    # port and answer /health while NGINX is still retrying a failed bind.
    my $socket = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0,
                                     Listen => 1) or die $!;
    $s->{port} = $socket->sockport;
    close $socket;
    my $config_text = $s->{config_text};
    $config_text = $config_text->($s) if ref $config_text eq 'CODE';
    write_file("$s->{root}/nginx.conf", $config_text || config($s));
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        setsid() >= 0 or die "setsid: $!";
        open STDOUT, '>', "$s->{root}/process.log" or die $!;
        open STDERR, '>&', \*STDOUT or die $!;
        # The child only ever execs: assign directly so the variables are
        # still set at exec time (a statement-scoped local would unwind
        # before exec).  Under the sanitizer harness the instrumented
        # binary aborts when the runtime is not first in the initial
        # library list, so a test interposer must be chained after the
        # ASan runtime instead of replacing the whole preload list.
        if ($s->{ld_preload}) {
            my $asan = '';
            if ($ENV{TEST_NGINX_SANITIZE}) {
                my $candidate = `gcc -print-file-name=libasan.so 2>/dev/null`;
                chomp $candidate;
                $asan = $candidate if $candidate && $candidate ne 'libasan.so';
            }
            $ENV{LD_PRELOAD} = join(':', grep { length } $asan, $s->{ld_preload});
        }
        $ENV{$_} = $s->{env}{$_} for keys %{ $s->{env} || {} };
        exec $nginx, '-g', '', '-p', "$s->{root}/",
             '-c', "$s->{root}/nginx.conf" or POSIX::_exit(127);
    }
    $s->{pid} = $pid;
    push @servers, $s;
    if ($s->{expect_failure}) {
        await(sub { waitpid($pid, WNOHANG) == $pid },
              'nginx did not exit after the expected startup failure', 15);
        delete $s->{pid};
        stop_origin($s);
        return $s;
    }
    await(sub {
        if (!$s->{daemon} && waitpid($pid, WNOHANG) == $pid) {
            delete $s->{pid};
            stop_origin($s);
            die read_file("$s->{root}/process.log");
        }
        my $ready = request($s, '/status-a');
        $ready->{status} == 200;
    }, 'nginx did not start');
    if ($s->{daemon}) {
        waitpid($pid, WNOHANG);
        my $master = read_file("$s->{root}/nginx.pid");
        chomp $master;
        $s->{pid} = $master;
    }
    return $s;
}

sub pid_running {
    my ($pid) = @_;
    return 0 unless kill 0, $pid;

    # /proc/<pid>/stat is Linux-specific; elsewhere kill(0) is the fallback.
    return 1 unless $^O eq 'linux';

    my $fh;
    return 1 unless open($fh, '<', "/proc/$pid/stat");

    my $stat = <$fh>;
    close $fh;

    # Some platforms expose an empty or incomplete procfs entry.
    return 1 unless defined $stat && $stat =~ /^\d+ \(.*\) (\S) /;

    return $1 ne 'Z';
}

sub stop_server {
    my ($s) = @_;
    return unless my $pid = delete $s->{pid};
    kill 'CONT', @{$s->{stopped}} if @{$s->{stopped}};
    # A daemonized master cannot be reaped here, so its clean exit is the
    # "exit" notice nginx writes when it enters its final exit function; a
    # master that dies before reaching it leaves no such line. The notice is
    # written before the exit hooks run: what those leave behind is for each
    # test to check on its own.
    my $log = "$s->{root}/error.log";
    my $mark = -f $log ? length(read_file($log)) : 0;
    kill 'QUIT', $pid;
    my $rc;
    my $ok = eval {
        await(sub {
            if ($s->{daemon}) {
                return 0 if pid_running($pid);
                $rc = substr(read_file($log), $mark) =~ /\[notice\] \d+#\d+: exit$/m
                     ? 0 : 1;
                return 1;
            }
            return 0 unless waitpid($pid, WNOHANG) == $pid;
            $rc = $?;
            return 1;
        }, 'graceful exit stalled', 15);
        1;
    };
    if (!$ok) {
        my $error = $@;
        diag("shutdown failure for $s->{root}, master pid $pid: $error");
        for my $name (qw(error.log process.log)) {
            next unless -f "$s->{root}/$name";
            diag("$name:\n" . read_file("$s->{root}/$name"));
        }
        system("ps -L -o pid,tid,ppid,stat,wchan:32,comm -p $pid --ppid $pid");
        stop_origin($s);
        # TERM may be blocked by the very regression under test: both waits
        # are bounded, so a hung master fails the test instead of the suite.
        kill 'TERM', -$pid;
        await_exit($pid, 10);
        kill 'KILL', -$pid;
        await_exit($pid, 5);
        die $error;
    }
    stop_origin($s);
    is($rc, 0, 'master exited cleanly');
    my $log = read_file("$s->{root}/error.log");
    unlike($log, qr/exited on signal/, 'no worker crash');
    my $report = read_file("$s->{root}/process.log");
    if ($s->{empty_etag} && $ENV{TEST_NGINX_SANITIZE}) {
        # Some NGINX versions call memcpy(h->etag, NULL, 0) when an origin
        # omits ETag. Keep this upstream defect visible as a narrow TODO.
        # Match the exact source statement/line and UBSan category, never
        # suppress other core locations or any module diagnostic.
        my $source = read_file("$ENV{NGINX_SOURCE}/src/http/ngx_http_file_cache.c");
        if ($source =~ /^(.*?)(^[ \t]*ngx_memcpy\(h->etag, c->etag\.data, c->etag\.len\);)/ms) {
            my $prefix = $1;
            my $line = 1 + ($prefix =~ tr/\n/\n/);
            my $known = qr{^.*?src/http/ngx_http_file_cache\.c:\Q$line\E:\d+: runtime error: null pointer passed as argument 2, which is declared to never be null\r?\n}m;
            my $occurrences = ($report =~ s/$known//g) + ($log =~ s/$known//g);
            if ($occurrences) {
                TODO: {
                    local $TODO = 'upstream NGINX copies an absent ETag with a NULL source and zero length';
                    fail('NGINX core empty-ETag storage is free of nonnull UB');
                }
            }
        }
    }
    unlike($report . $log, qr/AddressSanitizer|runtime error:/,
           'no unexpected sanitizer report');
    my @severe = grep { /\[(?:crit|alert|emerg)\]/ } split /\n/, $log;
    @severe = grep {
        !/\[crit\].*stat\(\) "\Q$s->{cache}\E\/.*" failed \(2: No such file or directory\)/
    } @severe;
    if ($ENV{TEST_NGINX_ALLOW_INITGROUPS_WARNING}) {
        @severe = grep { !/\[emerg\].*initgroups\(root, 0\) failed \(1: Operation not permitted\)$/ } @severe;
    }
    if ($s->{resize_rejected}) {
        @severe = grep { !/\[emerg\].*cache_purge_queue_size changes/ } @severe;
    }
    if ($s->{scan_root_fault}) {
        @severe = grep {
            !/\[crit\].*ngx_cache_purge: .* "\Q$s->{cache}\E" failed \(\d+: Not a directory\)/
        } @severe;
    }
    if ($s->{class_rejected}) {
        @severe = grep { !/\[emerg\].*cache_purge_traffic_class needs more distinct/ } @severe;
    }
    if ($s->{listen_fault}) {
        @severe = grep { !/\[emerg\].*(?:bind\(\) to 127\.0\.0\.1:\d+ failed \(\d+: (?:Address already in use|Unknown error)\)|still could not bind\(\))/ } @severe;
    }
    if ($s->{expected_severe}) {
        my @expected = @{ $s->{expected_severe} };
        @severe = grep {
            my $line = $_;
            !grep { $line =~ $_ } @expected;
        } @severe;
    }
    diag("severe diagnostics:\n" . join("\n", @severe)) if @severe;
    is_deeply(\@severe, [], 'no unexpected severe diagnostic');

}

END {
    for my $s (@servers) {
        next unless $s->{pid};
        kill 'CONT', @{$s->{stopped}} if @{$s->{stopped}};
        kill 'TERM', -$s->{pid};
        # A master that ignores TERM must not hang the exit of the suite.
        await_exit($s->{pid}, 10);
        kill 'KILL', -$s->{pid};
        await_exit($s->{pid}, 5);
        stop_origin($s);
    }
}

sub warm {
    my ($s) = @_;
    my $last;
    my $ok = eval {
        await(sub {
            $last = request($s, '/cache/warm');
            ($last->{headers}{'x-cache'} || '') eq 'HIT';
        }, 'cache did not warm');
        1;
    };
    unless ($ok) {
        my $error = $@;
        diag("cache warmup failed: $s->{root}; nginx=$s->{port}; origin="
             . ($s->{origin_port} || $s->{port}));
        diag('last response: ' . JSON::PP::encode_json($last)) if $last;
        for my $name (qw(error.log process.log)) {
            next unless -f "$s->{root}/$name";
            my @lines = split /\n/, read_file("$s->{root}/$name");
            splice @lines, 0, @lines - 20 if @lines > 20;
            diag("$name tail:\n" . join("\n", @lines));
        }
        die $error;
    }
    my $path;
    find(sub { $path ||= $File::Find::name if -f $_ && /^[0-9a-f]{32}$/ }, abs_path($s->{cache}));
    my $bytes = read_file($path);
    my $offset = index($bytes, "\nKEY: ");
    die 'missing cache header' if $offset < 0;
    return substr($bytes, 0, $offset + 6);
}

sub fixture {
    my ($s, $key, $prefix, $directory) = @_;
    my $digest = md5_hex($key);
    $directory ||= "$s->{cache}/" . substr($digest, -1) . '/' . substr($digest, -3, 2);
    make_path($directory);
    my $path = "$directory/$digest";
    my $native = cache_header_layout();
    die 'fixture/header layout mismatch' unless length($prefix) == $native->{size} + 6;
    my %value = (crc32 => crc32($key), header_start => length($prefix) + length($key) + 1,
                 body_start => length($prefix) + length($key) + 1, etag_len => 0, vary_len => 0);
    for my $field (keys %value) {
        my ($offset, $size) = @{$native->{fields}{$field}};
        my $template = {1 => 'C', 2 => 'S', 4 => 'L', 8 => 'Q'}->{$size}
            or die "unsupported native field width: $size";
        substr($prefix, $offset, $size) = pack($template, $value{$field});
    }
    write_file($path, "$prefix$key\nbody\n");
    # Workers run as an unprivileged user and must be able to walk and delete
    # everything below the server root; the master chowns the configured
    # cache and temp paths, so mirror that for test-crafted entries.
    if ($> == 0) {
        my @pw = getpwnam('nobody');
        if (@pw) {
            chown $pw[2], $pw[3], $path;
            my $dir = $directory;
            while ($dir =~ /^\Q$s->{root}\E\//) {
                chown $pw[2], $pw[3], $dir;
                $dir = dirname($dir);
            }
        }
    }
    return $path;
}

# Worker pids the master has started and not yet reported as exited.
sub live_workers {
    my ($s) = @_;
    my $log = read_file("$s->{root}/error.log");
    my %live;
    $live{$1} = 1 while $log =~ /start worker process (\d+)/g;
    delete $live{$1} while $log =~ /worker process (\d+) exited/g;
    return sort { $a <=> $b } keys %live;
}

# With $settle, also wait until every worker of the previous generation has
# exited. A retiring worker keeps accepting connections until it handles the
# quit signal (accept_mutex is off), so a request sent right after the first
# new-generation reply can still be answered by the old configuration.
sub reload_server {
    my ($s, $settle) = @_;
    my %old = map { $_ => 1 } ($settle ? live_workers($s) : ());
    $s->{generation}++;
    my $config_text = $s->{config_text};
    $config_text = $config_text->($s) if ref $config_text eq 'CODE';
    write_file("$s->{root}/nginx.conf", $config_text || config($s));
    kill 'HUP', $s->{pid};
    await(sub { (request($s, '/status-a')->{headers}{'x-generation'} || '-1')
                eq $s->{generation} }, 'new generation did not serve a response');
    await(sub { !grep { $old{$_} } live_workers($s) },
          'the previous generation did not exit') if $settle;
}

sub nginx_version_number {
    my $pid = open my $pipe, '-|';
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        open STDERR, '>&', \*STDOUT or die $!;
        exec $nginx, '-v' or POSIX::_exit(127);
    }
    my $line = <$pipe>;
    close $pipe;
    die 'cannot determine nginx version' unless $line && $line =~ m{nginx/(\d+)\.(\d+)\.(\d+)};
    return $1 * 1000000 + $2 * 1000 + $3;
}
sub nginx_has_rewrite {
    # build_verify.pl builds without the rewrite module, so no "if" there
    my $version = `$nginx -V 2>&1`;
    die "cannot run $nginx -V" if $?;
    return $version !~ /--without-http_rewrite_module/;
}

sub nginx_supports_regex_locations {
    my $root = "$base/regex-capability";
    make_path("$root/logs");
    write_file("$root/nginx.conf", <<'EOF');
events {}
http {
    server {
        location ~ \.probe$ { return 204; }
    }
}
EOF
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        open STDOUT, '>', "$root/probe.log" or POSIX::_exit(127);
        open STDERR, '>&', \*STDOUT or POSIX::_exit(127);
        exec $nginx, '-g', '', '-t', '-p', "$root/",
             '-c', "$root/nginx.conf" or POSIX::_exit(127);
    }
    waitpid($pid, 0) == $pid or die "waitpid: $!";
    return 1 if $? == 0;
    my $log = read_file("$root/probe.log");
    return 0 if $log =~ /requires PCRE library/;
    die "regex capability probe failed:\n$log";
}

sub check_config {
    my ($s, $text, $dump) = @_;
    write_file("$s->{root}/invalid.conf", $text);
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        open STDOUT, '>', "$s->{root}/config.log" or die $!;
        open STDERR, '>&', \*STDOUT or die $!;
        my @check = $dump ? ('-T') : ('-t');
        exec $nginx, '-g', '', @check, '-p', "$s->{root}/",
             '-c', "$s->{root}/invalid.conf" or POSIX::_exit(127);
    }
    waitpid($pid, 0) == $pid or die "waitpid: $!";
    my $rc = $?;
    my $log = read_file("$s->{root}/config.log");
    unlike($log, qr/AddressSanitizer|LeakSanitizer|runtime error:/,
           'configuration check has no sanitizer report') or diag($log);
    return $rc;
}

subtest 'controlled origin cannot take the NGINX listener port' => sub {
    my $socket_new = IO::Socket::INET->can('new');
    my $last_listener;
    my $s;
    {
        no warnings 'redefine';
        # Model a legal allocator that immediately reuses a released port.
        # Keep real sockets: an occupied port must fall back to another port.
        local *IO::Socket::INET::new = sub {
            my ($class, %args) = @_;
            if (exists $args{LocalPort} && $args{LocalPort} == 0) {
                my $socket;
                $socket = $socket_new->($class, %args, LocalPort => $last_listener)
                    if $last_listener;
                $socket ||= $socket_new->($class, %args);
                $last_listener = $socket->sockport if $socket;
                return $socket;
            }
            return $socket_new->($class, %args);
        };
        $s = start_server('listener-reuse', workers => 1,
                          strict => trusted_deployment() ? 1 : 0,
                          controlled_origin => 1);
    }
    isnt($s->{port}, $s->{origin_port}, 'NGINX and origin have different listeners');
    warm($s);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'warmup reaches the NGINX cache rather than the origin directly');
    stop_server($s);
};

subtest 'response escaping and content lengths' => sub {
    for my $background (0, 1) {
        my $s = start_server("responses-$background", background => $background);
        for my $key ('', q{<script>"quoted" & \path ]]> ]]><tag>}) {
        for my $type (qw(html json xml text)) {
            my $r = request($s, "/response/$type", 'PURGE', { 'X-Purge-Key' => $key });
            is($r->{status}, $background ? 202 : 200, "$type status");
            is($r->{headers}{'content-length'}, length $r->{content}, "$type length");
            my $state = $background ? 'accepted' : 'no_match';
            is($r->{headers}{'cache-purge-code'}, $state, 'stable header code');
            is($r->{headers}{'cache-control'}, 'no-store', 'administrative response is not cacheable');
            if ($type eq 'json') {
                my $body = decode_json($r->{content});
                is($body->{key}, $key, 'JSON preserves the decoded key');
                is($body->{code}, $state, 'JSON and header codes agree');
                is($body->{complete}, $background ? 0 : 1, 'completion is explicit');
                is($body->{cleanup_pending}, $background ? 1 : 0, 'cleanup state is explicit');
                is($body->{deleted}, 0, 'empty synchronous scan has zero deletions') unless $background;
            } elsif ($type eq 'html') {
                unlike($r->{content}, qr/<script>|<tag>/, 'HTML key cannot add tags');
                like($r->{content}, $key ? qr/&lt;script&gt;&quot;quoted&quot; &amp;/
                                        : qr/<p>Key: <\/p>/,
                     'HTML key is escaped');
            } elsif ($type eq 'xml') {
                my ($encoded) = $r->{content} =~ m{<Key>(.*?)</Key>};
                my $decoded = join '', $encoded =~ /<!\[CDATA\[(.*?)\]\]>/g;
                is($decoded, $key, 'CDATA terminators preserve the decoded key');
            } else {
                is($r->{content}, "Key: $key\nCode: $state\nKey encoding: utf-8\n", 'text key is unchanged');
            }
        }
        }
        stop_server($s);
    }
};

sub cached_entries {
    my ($s) = @_;
    my @entries;
    find(sub {
        return unless -f $_ && /^[0-9a-f]{32}$/;
        my $data = read_file($File::Find::name);
        my ($key) = $data =~ /\nKEY: ([^\n]*)\n/;
        push @entries, [$File::Find::name, $key, $data] if defined $key;
    }, abs_path($s->{cache}));
    return @entries;
}

sub refresh {
    my ($s, $key, $cursor, $extra_headers) = @_;
    my %headers = (%{ $extra_headers || {} }, 'X-Refresh-Key' => $key);
    $headers{'X-Cache-Purge-Cursor'} = $cursor if defined $cursor;
    my $r = request($s, '/refresh', 'REFRESH', \%headers);
    is($r->{status}, 200, 'REFRESH returns its explicit result document');
    my $body = decode_json($r->{content});
    is($r->{headers}{'cache-purge-code'}, $body->{code},
       'REFRESH header and body codes agree');
    is($body->{code}, $body->{complete} ? 'refresh_complete' : 'refresh_incomplete',
       'REFRESH code describes scan completion');
    return $body;
}

subtest 'HTTP result contract and legacy directive migration' => sub {
    for my $legacy ('on', 'off') {
        my $s = start_server("contract-$legacy", workers => 1, background => 0,
                             legacy => $legacy, default_response => 1);
        for my $case (['/cache/absent', 'PURGE', 200, 'no_match'],
                      ['/cache/absent*', 'PURGE', 200, 'no_match'],
                      ['/denied/x', 'PURGE', 403, 'access_denied'],
                      ['/all', 'POST', 405, 'method_not_allowed'],
                      ['/missing-cache', 'PURGE', 500, 'cache_unavailable'],
                      ['/status-a', 'POST', 405, 'method_not_allowed']) {
            my ($uri, $method, $status, $code) = @$case;
            my $r = request($s, $uri, $method);
            is($r->{status}, $status, "$legacy: $code status");
            is($r->{headers}{'cache-purge-code'}, $code, "$legacy: header code");
            my $body = decode_json($r->{content});
            is($body->{code}, $code, "$legacy: body code");
            if ($status >= 400) {
                is($r->{headers}{'content-type'}, 'application/problem+json', 'problem media type');
                is($body->{status}, $status, 'problem status matches HTTP');
                is($body->{type}, 'about:blank', 'standard generic problem type');
                ok($body->{title} && $body->{detail}, 'human-readable problem fields');
            } else {
                is($r->{headers}{'content-type'}, 'application/json', 'JSON is the default');
            }
            is($r->{headers}{'allow'}, $uri eq '/status-a' ? 'GET, HEAD' : 'PURGE',
               '405 identifies supported methods') if $status == 405;
        }
        my $none = request($s, '/response/none', 'PURGE');
        is($none->{status}, 204, 'explicit bodyless completion');
        is($none->{content} // '', '', '204 has no body');
        is($none->{headers}{'cache-purge-code'}, 'no_match', 'bodyless response retains result');
        my $none_error = request($s, '/response/none', 'GET');
        is($none_error->{status}, 405, 'bodyless error retains HTTP status');
        is($none_error->{content} // '', '', 'bodyless error omits problem body');
        is($none_error->{headers}{'cache-purge-code'}, 'method_not_allowed',
           'bodyless error retains result code');
        my $socket = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                         PeerPort => $s->{port}, Timeout => 5) or die $!;
        $socket->autoflush(1);
        print {$socket} "PURGE /response/json HTTP/1.0\r\nHost: localhost\r\nX-Purge-Key: \xff\r\n\r\n";
        my $wire = finish_request($socket);
        my (undef, $json) = split /\r\n\r\n/, $wire, 2;
        my $body = decode_json($json);
        is($body->{key_encoding}, 'base64', 'binary key has an explicit encoding');
        is($body->{key}, '/w==', 'binary key is represented losslessly');
        like(read_file("$s->{root}/process.log") . read_file("$s->{root}/error.log"), qr/cache_purge_legacy_status is obsolete and ignored/,
             'legacy setting emits a configuration warning');
        stop_server($s);
    }
};

subtest 'strict empty selector never widens to the namespace' => sub {
    # The selector handling needs no trusted deployment.  Without one the
    # namespace comes up non-persistent and reports that in an alert.
    my %untrusted = trusted_deployment() ? ()
        : (expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    my $s = start_server('strict-empty', strict => 1, throttle => '60s',
                         %untrusted);
    warm($s);
    my $before = namespace_view($s, 'objects');
    my $log_size = -s "$s->{root}/error.log";
    for my $headers ({}, { 'X-Purge-Key' => '' }) {
        my $none = request($s, '/by-header', 'PURGE', $headers);
        is($none->{status}, 400, 'empty selector is a client error');
        is($none->{headers}{'cache-purge-code'}, 'empty_selector', 'empty selector header code');
        is(decode_json($none->{content})->{code}, 'empty_selector', 'empty selector problem code');
    }
    is_deeply(namespace_view($s, 'objects'), $before, 'empty selector leaves the generation state untouched');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT', 'empty selector does not invalidate cached entries');
    like(substr(read_file("$s->{root}/error.log"), $log_size),
         qr/empty selector for namespace "objects" rejected/, 'empty selector is logged');
    my $star = request($s, '/by-header', 'PURGE', { 'X-Purge-Key' => '*' });
    is($star->{status}, 200, 'a literal * still selects the whole namespace');
    is(decode_json($star->{content})->{code}, 'invalidated', 'literal * reports logical completion');
    my $view = namespace_view($s, 'objects');
    is($view->{baseline}, $view->{serial}, 'the literal * raises the baseline to the serial');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'the literal * invalidates cached entries');
    is(request($s, '/all', 'PURGE')->{status}, 200, 'purge_all still selects the whole namespace');
    stop_server($s);
};

subtest 'strict generation invalidation precedes deferred physical cleanup' => sub {
    skip_unless_trusted();
    my $s = start_server('strict', strict => 1, throttle => '60s');
    my $bad = request($s, '/bad-key', 'PURGE');
    is($bad->{status}, 500, 'namespace key mismatch is a server error');
    is($bad->{headers}{'cache-purge-code'}, 'key_mismatch', 'key mismatch header code');
    is(decode_json($bad->{content})->{code}, 'key_mismatch', 'key mismatch problem code');
    my $long = request($s, '/refresh', 'REFRESH', { 'X-Refresh-Key' => 'x' x 8097 });
    is($long->{status}, 400, 'oversized namespace selector is a client error');
    is($long->{headers}{'cache-purge-code'}, 'invalid_selector', 'selector header code');
    is(decode_json($long->{content})->{code}, 'invalid_selector', 'selector problem code');
    warm($s);
    my ($old) = grep { $_->[1] =~ m{/cache/warm$} } cached_entries($s);
    ok($old, 'native cache key includes the namespace');
    my $view = namespace_view($s, 'objects');
    like($view->{epoch}, qr/^\d{10}\z/, 'status reports the namespace epoch');
    is($view->{baseline}, '0000000000000001', 'fresh namespace baseline');
    is($view->{serial}, '0000000000000001', 'fresh namespace serial');
    ok(!$view->{rules}, 'fresh namespace has no per-key rules');
    is(classify_generation_file($old->[1], $view), 'live',
       'a file of the live generation is certainly live');
    my $r = request($s, '/cache/warm', 'PURGE');
    is($r->{status}, 200, 'logical invalidation returns 200');
    is(decode_json($r->{content})->{code}, 'invalidated', 'response states logical completion');
    $view = namespace_view($s, 'objects');
    ok($view->{rules}, 'exact invalidation registers a per-key rule');
    is($view->{baseline}, '0000000000000001', 'exact invalidation keeps the baseline');
    is($view->{serial}, '0000000000000002', 'exact invalidation advances the serial');
    is(classify_generation_file($old->[1], $view), 'unknown',
       'with per-key rules a file at the baseline is not claimed live or stale');
    ok(-e $old->[0], 'old file still exists while the executor is delayed');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'new request cannot hit old generation');
    await(sub { (request($s, '/cache/warm')->{headers}{'x-cache'} || '') eq 'HIT' }, 'new generation did not warm');
    my @entries = grep { $_->[1] =~ m{/cache/warm$} } cached_entries($s);
    is(scalar @entries, 2, 'new generation has a different physical filename');
    is(request($s, '/cache/*', 'PURGE')->{status}, 200, 'prefix generation invalidated');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'prefix invalidation affects exact lookups');
    is(request($s, '/all', 'PURGE')->{status}, 200, 'namespace baseline invalidated');
    $view = namespace_view($s, 'objects');
    is($view->{baseline}, $view->{serial}, 'namespace invalidation raises the baseline to the serial');
    ok(!$view->{rules}, 'namespace invalidation discards the per-key rules');
    my @earlier = cached_entries($s);
    ok(scalar @earlier, 'physical files remain while cleanup is delayed');
    is_deeply([ grep { classify_generation_file($_->[1], $view) ne 'stale' } @earlier ], [],
              'after a namespace invalidation every earlier file is certainly stale');
    my $before = status($s)->{cache}{logical}{invalidations};
    is($before, 3, 'logical invalidations have a separate metric');
    reload_server($s);
    is(status($s)->{cache}{logical}{invalidations}, $before, 'reload preserves namespace and counters');
    is_deeply(namespace_view($s, 'objects'), $view, 'reload preserves the generation state');
    stop_server($s);
    $s = start_server('strict', strict => 1, throttle => '60s');
    my $restarted = namespace_view($s, 'objects');
    is($restarted->{epoch}, $view->{epoch}, 'graceful restart reuses the persisted epoch');
    is($restarted->{baseline}, $view->{baseline}, 'graceful restart restores the baseline');
    is($restarted->{serial}, $view->{serial}, 'graceful restart restores the serial');
    my @carried = cached_entries($s);
    is_deeply([ grep { classify_generation_file($_->[1], $restarted) ne 'stale' } @carried ], [],
              'every file of the previous generation is certainly stale after a restart');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'a restart does not resurrect an invalidated entry');
    stop_server($s);
};

# The status reply lists every namespace unless that would not fit its fixed
# reply buffer. Then the list stops early and says so; it is never an error.
subtest 'status namespace list is bounded and reports when it is cut short' => sub {
    skip_unless_trusted();
    my $name  = sub { ('n' x 30) . sprintf('%02d', $_[0]) };
    my $names = sub { [ map { $_->{name} } @{ $_[0]->{namespaces} } ] };

    my $s = start_server('namespaces-few', strict => 1, workers => 1, extra_namespaces => 2);
    my $v = status($s);
    ok($v->{namespaces_complete}, 'a short list is complete');
    is_deeply($names->($v), [ 'objects', map { $name->($_) } 1 .. 2 ],
              'namespaces are listed in configuration order');
    stop_server($s);

    # 81 namespaces with 32-byte names need more than the 8 KiB reply buffer.
    my @all = ('objects', map { $name->($_) } 1 .. 80);
    $s = start_server('namespaces-many', strict => 1, workers => 1, extra_namespaces => 80);
    my $r = request($s, '/status-a');
    is($r->{status}, 200, 'more namespaces than fit never turn the status reply into an error');
    cmp_ok(length $r->{content}, '<', 8192, 'the reply stays inside the 8 KiB reply buffer');
    $v = status($s);   # also checks that the reply is valid JSON with all queue/cache fields
    ok(!$v->{namespaces_complete}, 'a list that does not fit says so');
    my $got = $names->($v);
    cmp_ok(scalar @$got, '<', scalar @all, 'the list was cut short');
    # The per-entry reserve includes the degraded fields (NGX_CACHE_PURGE
    # _STATUS_NS_MAX + margin), so fewer entries fit than with the legacy
    # 208-byte reserve; the guarantee is a useful prefix, never an error.
    cmp_ok(scalar @$got, '>=', 25, 'a useful part of the list is still reported');
    is_deeply($got, [ @all[0 .. $#$got] ], 'the reported part is the configuration-order prefix');
    is_deeply([ grep { $_->{epoch} !~ /^\d{10}\z/
                       || $_->{baseline} !~ /^[0-9a-f]{16}\z/
                       || $_->{serial} !~ /^[0-9a-f]{16}\z/ } @{ $v->{namespaces} } ], [],
              'the cut never leaves a partial entry');
    stop_server($s);
};


subtest 'FastCGI SCGI and uWSGI use real native caches with generation keys' => sub {
    for my $protocol (qw(fastcgi scgi uwsgi)) {
        for my $strict (0, 1) {
            # Generation keys come from a namespace.
            next if $strict && !trusted_deployment();
            my $s = start_server("gateway-$protocol-$strict", workers => 1,
                                 gateway => $protocol, strict => $strict,
                                 controlled_origin => 1, background => 0);
            for my $key (qw(first second)) {
                my $r = request($s, "/gateway/$key");
                is($r->{status}, 200, "$protocol: real upstream responds");
                is($r->{content}, "$protocol origin content\n", "$protocol: protocol body decoded");
                await(sub { (request($s, "/gateway/$key")->{headers}{'x-cache'} || '') eq 'HIT' },
                      "$protocol: native cache did not warm");
            }
            my $r = request($s, '/gateway/first', 'PURGE');
            is($r->{status}, 200, "$protocol: exact PURGE completed");
            is($r->{headers}{'cache-purge-code'}, $strict ? 'invalidated' : 'purged',
               "$protocol: exact result matches configured behavior");
            is(request($s, '/gateway/first')->{headers}{'x-cache'}, 'MISS',
               "$protocol: exact purge makes old entry unreachable");
            is(request($s, '/gateway/second')->{headers}{'x-cache'}, 'HIT',
               "$protocol: exact purge preserves other key");
            $r = request($s, '/gateway/*', 'PURGE');
            is($r->{status}, 200, "$protocol: prefix PURGE completed");
            is($r->{headers}{'cache-purge-code'}, $strict ? 'invalidated' : 'purged',
               "$protocol: prefix result matches configured behavior");
            is(request($s, '/gateway/second')->{headers}{'x-cache'}, 'MISS',
               "$protocol: prefix applies to native protocol cache");
            stop_server($s);
        }
    }
};

subtest 'inherited proxy_cache_purge does not take over *_pass locations' => sub {
    my $has_if = nginx_has_rewrite();
    for my $protocol (qw(fastcgi scgi uwsgi)) {
        for my $if (0, $has_if ? 1 : ()) {
            my $s = start_server("gateway-inherit-$protocol-$if", workers => 1,
                                 gateway => $protocol, gateway_inherit => 1,
                                 gateway_if => $if, controlled_origin => 1,
                                 background => 0);
            my $uri = $if ? '/gateway/first?t=1' : '/gateway/first';
            my $r = request($s, $uri);
            is($r->{status}, 200, "$protocol/if=$if: request reaches the upstream");
            is($r->{content}, "$protocol origin content\n", "$protocol/if=$if: protocol body decoded");
            await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' },
                  "$protocol/if=$if: native cache did not warm");
            $r = request($s, $uri, 'PURGE');
            is($r->{status}, 200, "$protocol/if=$if: PURGE completed");
            is($r->{headers}{'cache-purge-code'}, 'purged',
               "$protocol/if=$if: PURGE uses the $protocol cache, not proxy_cache");
            is(request($s, $uri)->{headers}{'x-cache'}, 'MISS',
               "$protocol/if=$if: purged entry is unreachable");
            stop_server($s);
        }
    }
};

subtest 'unrelated inherited purge does not intercept upstream PURGE' => sub {
    # the location's own purge is omitted, or "off" over an http-level one
    for my $mode (qw(no_purge purge_off)) {
    for my $protocol (qw(fastcgi scgi uwsgi)) {
        my $s = start_server("gateway-inherit-$mode-$protocol", workers => 1,
                             gateway => $protocol, gateway_inherit => 1,
                             "gateway_$mode" => 1, controlled_origin => 1,
                             background => 0);
        my $uri = '/gateway/first';
        my $health = request($s, '/health');
        is($health->{status}, 200,
           "$protocol/$mode: inherited purge leaves static GET alone");
        is($health->{content}, 'ready',
           "$protocol/$mode: static response body is preserved");
        my $r = request($s, $uri);
        is($r->{status}, 200, "$protocol/$mode: initial request reaches the upstream");
        await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' },
              "$protocol/$mode: native cache did not warm");

        $r = request($s, $uri, 'PURGE');
        is($r->{status}, 200, "$protocol/$mode: PURGE is forwarded to the upstream");
        is($r->{content}, "$protocol origin content\n",
           "$protocol/$mode: upstream response is preserved");
        is($r->{headers}{'x-origin-method'}, 'PURGE',
           "$protocol/$mode: the origin received the PURGE method");
        ok(!exists $r->{headers}{'cache-purge-code'},
           "$protocol/$mode: inherited proxy purge did not handle the request");
        is(request($s, $uri)->{headers}{'x-cache'}, 'HIT',
           "$protocol/$mode: unrelated PURGE did not invalidate the native cache");
        stop_server($s);
    }
    }
};

subtest 'server purge preserves static and purge-only locations' => sub {
    my $has_if = nginx_has_rewrite();

    for my $protocol (qw(fastcgi proxy scgi uwsgi)) {
        my $purge = "${protocol}_cache_purge PURGE from 127.0.0.1;";
        my $static_if = $has_if
            ? 'if ($arg_t) { set $static_test 1; }' : '';
        my $purge_if = $has_if
            ? 'if ($arg_t) { set $purge_test 1; }' : '';
        my $s = start_server("server-purge-static-$protocol", workers => 1,
                             server_purge => $purge,
                             static_location =>
                                 "location /static/ { $static_if }",
                             extra_locations =>
                                 "location = /purge-only { $purge "
                                 . "$purge_if }",
                             background => 0);

        make_path("$s->{root}/static");
        my $body = "$protocol static content\n";
        write_file("$s->{root}/static/item.txt", $body);
        my $root_body = "$protocol root content\n";
        write_file("$s->{root}/root.txt", $root_body);

        my $r = request($s, '/root.txt');
        is($r->{status}, 200,
           "server-level purge leaves default content intact for $protocol");
        is($r->{content}, $root_body,
           "$protocol: default static response body is preserved");

        my $static_uri = $has_if
            ? '/static/item.txt?t=1' : '/static/item.txt';
        $r = request($s, $static_uri);
        is($r->{status}, 200,
           "$protocol: inherited purge does not replace the static handler");
        is($r->{content}, $body,
           "$protocol: static file is served unchanged");

        $r = request($s, '/purge-only');
        is($r->{status}, 405,
           "$protocol: explicit purge-only location retains its method gate");
        is($r->{headers}{allow}, 'PURGE',
           "$protocol: purge-only location advertises PURGE");
        if ($has_if) {
            $r = request($s, '/purge-only?t=1');
            is($r->{status}, 405,
               "$protocol: an if block retains the explicit purge method gate");
            is($r->{headers}{allow}, 'PURGE',
               "$protocol: the if block retains the Allow header");
        }
        stop_server($s);
    }
};

subtest 'server-level purge respects NGINX location boundaries' => sub {
    my $supports_regex = nginx_supports_regex_locations();
    for my $protocol (qw(fastcgi proxy scgi uwsgi)) {
        my $purge = "${protocol}_cache_purge PURGE from 127.0.0.1;";
        my @routes = (
            'location /limit-static/ { limit_except POST { allow all; } }',
            'location /try-fallback/ { try_files $uri @try_fallback; }',
            'location @try_fallback { try_files /fallback.txt =404; }',
            'location /named-purge/ { try_files $uri @named_purge; }',
            "location \@named_purge { $purge }",
            "location = /limit-purge { $purge limit_except POST { allow all; } }",
            'location /error-source/ { error_page 404 =200 /error-target.txt; try_files $uri =404; }',
            'location = /error-target.txt { }',
        );
        if ($supports_regex) {
            unshift @routes,
                'location ~ ^/regex/[^/]+\.txt$ { }',
                'location /nested/ { location ~ \.txt$ { } }';
            push @routes, "location ~ ^/regex-purge/.*\$ { $purge }";
        }
        my $routes = join "\n", @routes;
        my $s = start_server("location-boundaries-$protocol", workers => 1,
                             server_purge => $purge, extra_locations => $routes,
                             background => 0);

        my %files = (
            "$s->{root}/regex/item.txt" => "$protocol regex content\n",
            "$s->{root}/nested/item.txt" => "$protocol nested content\n",
            "$s->{root}/limit-static/item.txt" => "$protocol limit content\n",
            "$s->{root}/error-target.txt" => "$protocol error target\n",
            "$s->{root}/fallback.txt" => "$protocol fallback content\n",
        );
        for my $path (keys %files) {
            make_path(dirname($path));
            write_file($path, $files{$path});
        }

        my $r;
        SKIP: {
            skip 'NGINX binary does not support regex locations (PCRE unavailable)', 4
                unless $supports_regex;
            $r = request($s, '/regex/item.txt');
            is($r->{status}, 200,
               "$protocol: inherited purge leaves regex-location static content intact");
            is($r->{content}, "$protocol regex content\n",
               "$protocol: regex location serves the expected file");

            $r = request($s, '/nested/item.txt');
            is($r->{status}, 200,
               "$protocol: inherited purge leaves nested regex content intact");
            is($r->{content}, "$protocol nested content\n",
               "$protocol: nested regex location serves the expected file");
        }

        $r = request($s, '/limit-static/item.txt');
        is($r->{status}, 200,
           "$protocol: inherited purge does not replace limit_except content handling");
        is($r->{content}, "$protocol limit content\n",
           "$protocol: limit_except location serves the expected file");

        $r = request($s, '/try-fallback/missing.txt');
        is($r->{status}, 200,
           "$protocol: inherited purge does not replace a named-location fallback handler");
        is($r->{content}, "$protocol fallback content\n",
           "$protocol: the named fallback location serves its file");

        $r = request($s, '/named-purge/missing.txt');
        is($r->{status}, 405,
           "$protocol: an explicitly configured named purge location keeps its method gate");
        is($r->{headers}{allow}, 'PURGE',
           "$protocol: named purge location advertises PURGE");

        SKIP: {
            skip 'NGINX binary does not support regex locations (PCRE unavailable)', 2
                unless $supports_regex;
            $r = request($s, '/regex-purge/item.txt');
            is($r->{status}, 405,
               "$protocol: an explicitly configured regex purge location keeps its method gate");
            is($r->{headers}{allow}, 'PURGE',
               "$protocol: regex purge location advertises PURGE");
        }

        $r = request($s, '/limit-purge');
        is($r->{status}, 405,
           "$protocol: explicit purge handler survives the limit_except child config");
        is($r->{headers}{allow}, 'PURGE',
           "$protocol: limit_except child retains the PURGE method gate");

        $r = request($s, '/error-source/missing.txt');
        is($r->{status}, 200,
           "$protocol: error_page internal redirect reaches the target location");
        is($r->{content}, "$protocol error target\n",
           "$protocol: error_page target retains static content handling");

        stop_server($s);
    }
};

# Each protocol gets a "from" list that rejects the test client, so a 403
# shows which purge settings handle a request without needing a cache entry.
my @protocols = qw(fastcgi proxy scgi uwsgi);
my $deny = 'PURGE from 192.0.2.1;';
my $allow = 'PURGE from 127.0.0.1;';

sub pass_directive {
    my ($protocol) = @_;
    return $protocol eq 'proxy' ? 'proxy_pass http://127.0.0.1:@ORIGIN@;'
        : "${protocol}_pass 127.0.0.1:\@ORIGIN\@;";
}

# *_param is not allowed inside "if", the block inherits it from the location
sub pass_params {
    my ($protocol) = @_;
    return '' if $protocol eq 'proxy';
    return "${protocol}_param REQUEST_METHOD \$request_method; "
        . ($protocol eq 'scgi' ? 'scgi_param SCGI "1";'
           : "${protocol}_param CONTENT_LENGTH \"0\";");
}

sub pass_to_origin {
    my ($protocol) = @_;
    return pass_directive($protocol) . ' ' . pass_params($protocol);
}

sub origin_options {
    my ($protocol) = @_;
    return (controlled_origin => 1, origin_protocol => $protocol);
}

sub is_denied {
    my ($s, $uri, $name) = @_;
    my $r = request($s, $uri, 'PURGE');
    is($r->{status}, 403, "$name: PURGE is rejected by the expected list");
    is($r->{headers}{'cache-purge-code'}, 'access_denied',
       "$name: the rejection comes from the purge handler");
}

sub is_forwarded {
    my ($s, $uri, $protocol, $name) = @_;
    my $r = request($s, $uri);
    is($r->{status}, 200, "$name: GET is passed to the upstream");
    is($r->{content}, $protocol eq 'proxy' ? "object version 1\n"
       : "$protocol origin content\n", "$name: the origin response is returned");
}

subtest 'if blocks keep their own *_pass handler' => sub {
    plan skip_all => 'rewrite module is not available' unless nginx_has_rewrite();
    for my $protocol (@protocols) {
        my $pass = pass_directive($protocol);
        my $params = pass_params($protocol);
        my $s = start_server("if-pass-$protocol", workers => 1,
                             origin_options($protocol),
                             server_purge => "${protocol}_cache_purge $allow",
                             extra_locations => "
            location /inherited/ { $params if (\$arg_t) { $pass } }
            location /local/ { ${protocol}_cache_purge $allow $params
                               if (\$arg_t) { $pass } }",
                             background => 0);
        is_forwarded($s, '/inherited/x?t=1', $protocol, "$protocol/inherited");
        is_forwarded($s, '/local/x?t=1', $protocol, "$protocol/local");
        is(request($s, '/local/x')->{status}, 405,
           "$protocol: the purge-only parent keeps its method gate");
        stop_server($s);
    }
};

subtest 'a local directive for another protocol is not ignored' => sub {
    for my $pass (@protocols) {
        my $locations = join "\n", map {
            "location /cross-$_/ { " . pass_to_origin($pass)
            . " ${_}_cache_purge $deny }"
        } grep { $_ ne $pass } @protocols;
        my $s = start_server("cross-$pass", workers => 1, server_purge => '',
                             origin_options($pass),
                             extra_locations => $locations, background => 0);
        for my $purge (grep { $_ ne $pass } @protocols) {
            is_denied($s, "/cross-$purge/x", "${pass}_pass/$purge");
            is_forwarded($s, "/cross-$purge/x", $pass, "${pass}_pass/$purge");
        }
        stop_server($s);
    }
};

subtest 'an inherited purge follows the location upstream' => sub {
    for my $own (@protocols) {
        # only the matching protocol rejects the client
        my $server = join "\n", map {
            "${_}_cache_purge " . ($_ eq $own ? $deny : $allow)
        } @protocols;
        my $pass = pass_to_origin($own);
        my $other = $own eq 'proxy' ? 'uwsgi' : 'proxy';
        my $limit = nginx_has_rewrite()
            ? "location /if/ { $pass if (\$arg_t) { set \$v 1; } }" : '';
        # an "if" with its own *_pass wins over the copied proxy_pass
        my $if_pass = nginx_has_rewrite() && $own ne 'proxy'
            ? "location /if-pass/ { " . pass_params($own) . ' '
              . pass_directive('proxy') . " if (\$arg_t) { "
              . pass_directive($own) . " } }"
            : '';
        my $s = start_server("match-$own", workers => 1, server_purge => $server,
                             origin_options($own),
                             extra_locations => "
            location /pass/ { $pass }
            location /limit/ { $pass limit_except POST { allow all; } }
            location /mixed/ { $pass ${other}_cache_purge $allow }
            $limit
            $if_pass", background => 0);
        is_denied($s, '/pass/x', "$own/pass");
        is_denied($s, '/limit/x', "$own/limit_except");
        is_forwarded($s, '/limit/x', $own, "$own/limit_except");
        # a matching inherited purge wins over a local one of another protocol
        is_denied($s, '/mixed/x', "$own/mixed");
        is_denied($s, '/if/x?t=1', "$own/if") if $limit;
        if ($if_pass) {
            is_denied($s, '/if-pass/x?t=1', "$own/if-pass");
            is_forwarded($s, '/if-pass/x?t=1', $own, "$own/if-pass");
        }
        stop_server($s);
    }
};

subtest 'an inherited purge still works without an upstream' => sub {
    my $has_if = nginx_has_rewrite();
    for my $protocol (@protocols) {
        my $static_if = $has_if ? 'if ($arg_t) { set $v 1; }' : '';
        my $s = start_server("inherited-$protocol", workers => 1,
                             server_purge => "${protocol}_cache_purge $deny",
                             extra_locations => "
            location /static/ { $static_if }
            location /indexed/ { index item.txt; }
            location /parent/ { ${protocol}_cache_purge $deny
                                location /parent/child/ { } }",
                             background => 0);
        for my $dir (qw(static indexed parent/child)) {
            make_path("$s->{root}/$dir");
            write_file("$s->{root}/$dir/item.txt", "$dir\n");
        }
        write_file("$s->{root}/root.txt", "root\n");

        is_denied($s, '/root.txt', "$protocol/server");
        is_denied($s, '/static/item.txt', "$protocol/static");
        is_denied($s, '/static/item.txt?t=1', "$protocol/static if") if $has_if;
        is_denied($s, '/parent/x', "$protocol/purge-only");
        is_denied($s, '/parent/child/item.txt', "$protocol/nested");

        my $r = request($s, '/parent/child/item.txt');
        is($r->{content}, "parent/child\n",
           "$protocol: a nested location serves static content");
        $r = request($s, '/indexed/');
        is($r->{content}, "indexed\n",
           "$protocol: the index handler runs after the purge handler declines");
        $r = request($s, '/static/item.txt', 'POST');
        is($r->{status}, 405, "$protocol: static POST is still not allowed");
        ok(!exists $r->{headers}{'cache-purge-code'},
           "$protocol: static POST is answered by the static handler");
        stop_server($s);
    }
};

subtest 'an inherited purge deletes from a cache-only location' => sub {
    my $s = start_server('cache-only', workers => 1, background => 0,
                         extra_locations => '
        location /cache-only/ { proxy_cache a; proxy_cache_key $arg_key; }');
    request($s, '/cache/item');
    await(sub { (request($s, '/cache/item')->{headers}{'x-cache'} || '') eq 'HIT' },
          'proxy cache did not warm');
    my $r = request($s, '/cache-only/x?key=/cache/item', 'PURGE');
    is($r->{status}, 200, 'inherited PURGE completed');
    is($r->{headers}{'cache-purge-code'}, 'purged', 'the entry was deleted');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS',
       'the purged entry is gone');
    stop_server($s);
};

subtest 'a local purge-only directive wins over an inherited one' => sub {
    my $has_if = nginx_has_rewrite();
    for my $own (@protocols) {
        my $server = join "\n", map { "${_}_cache_purge $allow" }
                     grep { $_ ne $own } @protocols;
        my $if = $has_if ? 'if ($arg_t) { set $v 1; }' : '';
        my $s = start_server("local-$own", workers => 1, server_purge => $server,
                             extra_locations => "
            location /own/ { ${own}_cache_purge $deny $if
                             limit_except POST { allow all; } }",
                             background => 0);
        is_denied($s, '/own/x', "$own/limit_except");
        is_denied($s, '/own/x?t=1', "$own/if") if $has_if;
        is(request($s, '/own/x')->{status}, 405,
           "$own: the purge-only location keeps its method gate");
        stop_server($s);
    }
};

subtest 'unreadable scan roots return an explicit HTTP problem' => sub {
    for my $strict (0, 1) {
        next if $strict && !trusted_deployment();
        my $s = start_server("scan-fault-$strict", workers => 1, strict => $strict,
                             background => 0, scan_root_fault => 1);
        warm($s);
        # ENOTDIR works even when the CI worker is root; chmod does not.
        rename $s->{cache}, "$s->{cache}.saved" or die $!;
        write_file($s->{cache}, 'not a cache directory');
        my $r = $strict
            ? request($s, '/refresh', 'REFRESH', { 'X-Refresh-Key' => '/cache/*' })
            : request($s, '/cache/*', 'PURGE');
        unlink $s->{cache} or die $!;
        rename "$s->{cache}.saved", $s->{cache} or die $!;
        is($r->{status}, 500, 'scan failure is not reported as success');
        is($r->{headers}{'cache-purge-code'}, 'scan_failed', 'specific scan error header');
        is($r->{headers}{'content-type'}, 'application/problem+json', 'scan error uses problem JSON');
        my $body = decode_json($r->{content});
        is($body->{code}, 'scan_failed', 'body and header agree');
        is($body->{status}, 500, 'problem status agrees with HTTP');
        unlike($r->{content}, qr/\Q$s->{cache}\E/, 'response does not disclose the cache path');
        like(read_file("$s->{root}/error.log"),
             qr/ngx_cache_purge: .* "\Q$s->{cache}\E" failed \(\d+: Not a directory\)/,
             'server log identifies the failed filesystem operation');
        is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT', 'failed scan preserves the entry');
        stop_server($s);
    }
};

subtest 'refresh batch size is configurable' => sub {
    skip_unless_trusted();
    my $s = start_server('refresh-batch', strict => 1, refresh_batch => 2);
    warm($s);
    write_file("$s->{root}/origin/third", 'cache fixture third');
    for my $path (qw(/cache/item /cache/third)) {
        await(sub { (request($s, $path)->{headers}{'x-cache'} || '') eq 'HIT' },
              "$path did not warm");
    }

    # Three matching entries and a page size of two: the first page must be
    # bounded by the configured value, and the cursor must return the rest.
    my $first = refresh($s, '/cache/*');
    is(scalar @{ $first->{results} }, 2, 'a page honours the configured batch');
    ok(!$first->{complete}, 'the first page reports remaining work');

    my $second = refresh($s, '/cache/*', $first->{next_cursor});
    is(scalar @{ $second->{results} }, 1, 'the continuation returns the remainder');
    ok($second->{complete}, 'the continuation completes the scan');

    my %hashes;
    $hashes{$_->{hash}}++ for @{ $first->{results} }, @{ $second->{results} };
    is(scalar keys %hashes, 3, 'pagination covers every matching entry');
    ok(!grep({ $_ > 1 } values %hashes), 'no entry is reported twice');
    stop_server($s);
};

subtest 'REFRESH conditional decisions and bounded continuation' => sub {
    skip_unless_trusted();
    my $s = start_server('refresh', strict => 1);
    warm($s);
    is(request($s, '/cache/warm', 'REFRESH')->{status}, 405,
       'legacy PURGE capability does not accept REFRESH');
    for my $method (qw(GET HEAD POST PURGE OPTIONS)) {
        my $wrong = request($s, '/refresh', $method);
        is($wrong->{status}, 405, "$method: REFRESH endpoint restricts its method");
        is($wrong->{headers}{'allow'}, 'REFRESH', "$method: Allow identifies the implemented method");
        is($wrong->{headers}{'cache-purge-code'}, 'method_not_allowed', "$method: stable error code");
        is($wrong->{headers}{'cache-control'}, 'no-store', "$method: error is not cacheable");
        if ($method eq 'HEAD') {
            # HTTP::Tiny omits content for HEAD itself; inspect the wire too.
            my (undef, $body) = split /\r\n\r\n/,
                finish_request(pending_request($s, '/refresh', 'HEAD')), 2;
            is($body // '', '', 'HEAD omits the error body on the wire');
        } else {
            is(decode_json($wrong->{content})->{status}, 405, 'problem status agrees with HTTP');
        }
    }
    is(request($s, '/probe')->{status}, 404, 'internal profile is inaccessible externally');
    my $r = refresh($s, '/cache/warm');
    ok($r->{scan_complete} && $r->{complete} && !$r->{timed_out}, 'single-entry scan completed');
    is($r->{results}[0]{upstream_status}, 304, 'raw conditional origin status');
    is($r->{results}[0]{result}, 'kept', '304 retains the entry');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT', '304 does not invalidate');
    write_file("$s->{root}/origin/warm", 'changed origin with a distinct entity length');
    $r = refresh($s, '/cache/warm');
    is($r->{results}[0]{upstream_status}, 200, 'changed origin responds 200');
    is($r->{results}[0]{result}, 'invalidated', '200 publishes a new generation');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'REFRESH invalidation is visible before unlink');
    await(sub { (request($s, '/cache/warm')->{headers}{'x-cache'} || '') eq 'HIT' }, 'entry did not refill');
    unlink "$s->{root}/origin/warm" or die $!;
    $r = refresh($s, '/cache/warm');
    is($r->{results}[0]{upstream_status}, 404, 'missing origin responds 404');
    is($r->{results}[0]{result}, 'invalidated', '404 invalidates');
    for (0 .. 36) {
        write_file("$s->{root}/origin/page$_", "page $_");
        await(sub { (request($s, "/cache/page$_")->{headers}{'x-cache'} || '') eq 'HIT' }, 'page entry did not warm');
    }
    my (%seen, $cursor, $pages);
    do {
        $r = refresh($s, '/cache/page*', $cursor);
        ok(@{$r->{results}} <= 32, 'HTTP request owns at most 32 probes');
        for my $result (@{$r->{results}}) {
            ok(!$seen{$result->{hash}}++, 'continuation does not repeat a kept entry');
            is($result->{result}, 'kept', 'conditional page entry retained');
        }
        $cursor = $r->{next_cursor};
        die 'continuation failed to finish' if ++$pages > 3;
    } until $r->{complete};
    is(scalar keys %seen, 37, 'all matching entries visited through bounded pages');
    stop_server($s);
};

subtest 'REFRESH rejects malformed cursors before probing or invalidating' => sub {
    skip_unless_trusted();
    my $s = start_server('cursor-input', workers => 1, strict => 1,
                         controlled_origin => 1);
    warm($s);
    write_file("$s->{root}/head-block", '');
    write_file("$s->{root}/head-release", '');
    my @cases = (
        ['empty', "X-Cache-Purge-Cursor: \r\n"],
        ['short', 'X-Cache-Purge-Cursor: ' . ('0' x 31) . "\r\n"],
        ['long', 'X-Cache-Purge-Cursor: ' . ('0' x 33) . "\r\n"],
        ['nonhex', 'X-Cache-Purge-Cursor: ' . ('z' x 32) . "\r\n"],
        ['duplicate', 'X-Cache-Purge-Cursor: ' . ('0' x 32) . "\r\n"
            . 'x-cache-purge-cursor: ' . ('0' x 32) . "\r\n"],
    );
    for my $case (@cases) {
        my ($name, $headers) = @$case;
        my $socket = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                             PeerPort => $s->{port}, Timeout => 5) or die $!;
        $socket->autoflush(1);
        print {$socket} "REFRESH /refresh HTTP/1.0\r\nHost: localhost\r\n"
            . "X-Refresh-Key: /cache/warm\r\n$headers\r\n";
        my ($head, $json) = split /\r\n\r\n/, finish_request($socket), 2;
        like($head, qr{^HTTP/1\.[01] 400 }, "$name: malformed cursor returns 400");
        like($head, qr/\r\nCache-Purge-Code: invalid_cursor\r?$/mi,
             "$name: stable error header");
        like($head, qr{\r\nContent-Type: application/problem\+json\r?$}mi,
             "$name: problem response remains available on REFRESH");
        my $body = decode_json($json);
        is($body->{code}, 'invalid_cursor', "$name: body agrees with header");
        is($body->{status}, 400, "$name: problem status agrees with HTTP");
        ok(!-e "$s->{root}/head-started", "$name: no origin HEAD");
        is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
           "$name: current generation is unchanged");
    }
    my $r = refresh($s, '/cache/warm', 'F' x 32);
    ok($r->{complete}, 'uppercase hexadecimal cursor is accepted');
    is_deeply($r->{results}, [], 'end cursor does not restart the scan');
    is(status($s)->{cache}{logical}{invalidations}, 0, 'cursor errors never invalidate');
    stop_server($s);
};

subtest 'REFRESH uses stored validators and does not rewrite metadata on 304' => sub {
    skip_unless_trusted();
    for my $kind (qw(weak date both none)) {
        my $s = start_server("validators-$kind", workers => 1, strict => 1,
                             controlled_origin => 1,
                             empty_etag => $kind eq 'date' || $kind eq 'none');
        write_file("$s->{root}/weak-etag", '') if $kind eq 'weak';
        write_file("$s->{root}/no-etag", '') if $kind eq 'date' || $kind eq 'none';
        write_file("$s->{root}/last-modified", '') if $kind eq 'date' || $kind eq 'both';
        warm($s);
        my ($entry) = cached_entries($s);
        write_file("$s->{root}/head-block", '');
        write_file("$s->{root}/head-release", '');
        my $r = refresh($s, '/cache/warm');
        my $head = read_file("$s->{root}/head-started");
        if ($kind eq 'weak') {
            like($head, qr/\r\nIf-None-Match: W\/"v1"\r\n/i, 'weak entity tag is preserved');
        } elsif ($kind eq 'date' || $kind eq 'both') {
            like($head, qr/\r\nIf-Modified-Since: Wed, 21 Oct 2015 07:28:00 GMT\r\n/i,
                 'cached Last-Modified becomes a valid HTTP-date condition');
            like($head, qr/\r\nIf-None-Match: "v1"\r\n/i, 'both cached validators are sent')
                if $kind eq 'both';
        }
        unlike($head, qr/\r\nIf-None-Match:/i, 'missing entity tag is omitted')
            if $kind eq 'date' || $kind eq 'none';
        if ($kind eq 'none') {
            unlike($head, qr/\r\nIf-Modified-Since:/i, 'missing modification time is omitted');
            is($r->{results}[0]{result}, 'invalidated', 'unconditional 200 invalidates conservatively');
            is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'no-validator outcome is visible');
        } else {
            is($r->{results}[0]{result}, 'kept', 'matching validator keeps current generation');
            is(read_file($entry->[0]), $entry->[2], '304 preserves file metadata, TTL and content');
            is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT', '304 retains a usable entry');
        }
        stop_server($s);
    }
};

subtest 'one namespace invalidates logical keys across cache paths' => sub {
    skip_unless_trusted();
    my $s = start_server('shared-namespace', workers => 1, strict => 1,
                         throttle => '60s', extra_locations => q{
        location = /cache-b/warm {
            cache_purge_key objects /cache/warm;
            proxy_cache b;
            proxy_cache_key $cache_purge_key;
            proxy_cache_valid 200 1h;
            proxy_pass http://127.0.0.1:$server_port/origin/warm;
            add_header X-Cache $upstream_cache_status always;
        }
    });
    warm($s);
    await(sub { (request($s, '/cache-b/warm')->{headers}{'x-cache'} || '') eq 'HIT' },
          'second path did not warm');
    my @old_b;
    find(sub { push @old_b, $File::Find::name if -f $_ && /^[0-9a-f]{32}$/ },
         abs_path($s->{cache_b}));
    is(scalar @old_b, 1, 'second path has one native cache file');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200, 'first path publishes invalidation');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'first path uses new generation');
    is(request($s, '/cache-b/warm')->{headers}{'x-cache'}, 'MISS', 'second path shares new generation');
    ok(@old_b == 1 && -e $old_b[0], 'logical invalidation does not require unlink in second path');
    is(status($s, '/status-b')->{cache}{pending}{total}, 0,
       'PURGE only schedules physical cleanup for its addressed path');
    await(sub { (request($s, '/cache-b/warm')->{headers}{'x-cache'} || '') eq 'HIT' },
          'second path did not refill');
    stop_server($s);
};

# Expire real entries without a wall-clock sleep. The offset/width comes from
# this NGINX build; the next HTTP request still takes the real core stale path.
sub expire_entries {
    my ($s) = @_;
    my ($offset, $size) = @{cache_header_layout()->{fields}{valid_sec}};
    my $template = {4 => 'L', 8 => 'Q'}->{$size} or die 'unsupported time_t';
    my $root = $s->{gateway} ? "$s->{root}/gateway-cache" : $s->{cache};
    my $count = 0;
    find(sub {
        return unless -f $_ && /^[0-9a-f]{32}$/;
        open my $fh, '+<', $_ or die $!;
        binmode $fh;
        seek($fh, $offset, 0) or die $!;
        print {$fh} pack($template, 1) or die $!;
        close $fh or die $!;
        $count++;
    }, $root);
    die 'no native entry to expire' unless $count;
}

for my $strict (0, 1) {
subtest "66 Vary representations, exact identity and reload, generation=$strict" => sub {
    skip_unless_trusted() if $strict;
    my $s = start_server("vary-many-$strict", strict => $strict,
                         controlled_origin => 1, vary_axes => 1);
    my @headers = map {
        my $variant = $_;
        map { { 'X-Test-Variant' => "$variant", 'Accept-Language' => $_ } } qw(en fr);
    } 1 .. 33;
    for my $neighbor ('/cache/VARIANTS', '/cache/variantsExtra') {
        await(sub { (request($s, $neighbor)->{headers}{'x-cache'} || '') eq 'HIT' },
              'neighbor did not warm');
    }
    for my $round (1, 2) {
        for my $h (@headers) {
            await(sub {
                (request($s, '/cache/variants', 'GET', $h)->{headers}{'x-cache'} || '') eq 'HIT';
            }, 'Vary representation did not warm');
        }
        my @entries = grep { $_->[1] =~ m{(?:^|:)/cache/variants$} } cached_entries($s);
        is(scalar @entries, 66, 'all representations exist as native files');
        # Settle: with accept_mutex off a retiring worker still accepts
        # connections and closes them unanswered, which fails the PURGE below.
        reload_server($s, 1) if $round == 2;
        write_file("$s->{root}/version", $round + 1);
        is(request($s, '/cache/variants', 'PURGE')->{status}, 200, 'exact PURGE succeeds');
        for my $h (@headers) {
            my $r = request($s, '/cache/variants', 'GET', $h);
            is($r->{headers}{'x-cache'}, 'MISS', 'representation cannot reuse an old entry');
            is($r->{content}, 'object version ' . ($round + 1) . "\n"
               . "X-Test-Variant=$h->{'X-Test-Variant'}\nAccept-Language=$h->{'Accept-Language'}\n",
               'origin body identifies the requested representation');
        }
        drain($s);
        for my $neighbor ('/cache/VARIANTS', '/cache/variantsExtra') {
            is(request($s, $neighbor)->{headers}{'x-cache'}, 'HIT',
               'case and key-boundary neighbors survive');
        }
        for my $h (@headers) {
            await(sub {
                (request($s, '/cache/variants', 'GET', $h)->{headers}{'x-cache'} || '') eq 'HIT';
            }, 'replacement did not survive cleanup');
        }
    }
    stop_server($s);
};
}

subtest 'a Vary body can finish after PURGE without publishing into the new generation' => sub {
    skip_unless_trusted();
    my $s = start_server('vary-body-race', strict => 1, controlled_origin => 1,
                         vary_axes => 1);
    my $headers = { 'X-Test-Variant' => 'late', 'Accept-Language' => 'en' };
    write_file("$s->{root}/body-block", '');
    my $socket = pending_request($s, '/cache/late-vary', 'GET', undef, $headers);
    await(sub { -f "$s->{root}/body-started" }, 'origin did not start its body');
    my $head = '';
    while (my $line = <$socket>) { $head .= $line; last if $line eq "\r\n"; }
    like($head, qr/^HTTP\/1\.[01] 200 /, 'headers passed through NGINX before PURGE');
    ok(!-f "$s->{root}/body-finished", 'origin still holds the unfinished body');
    is(request($s, '/cache/late-vary', 'PURGE')->{status}, 200, 'invalidate an unfinished body');
    drain($s);
    ok(!-f "$s->{root}/body-finished", 'PURGE completes before the held body');
    write_file("$s->{root}/version", '2');
    unlink "$s->{root}/body-block" or die $!;
    write_file("$s->{root}/body-release", '');
    like(finish_request($socket), qr/object version 1\n/, 'in-flight response may finish');
    await(sub { scalar grep { $_->[1] =~ m{/cache/late-vary$} } cached_entries($s) },
          'old Vary file was not published after cleanup');
    my $next = request($s, '/cache/late-vary', 'GET', $headers);
    is($next->{headers}{'x-cache'}, 'MISS', 'late variant is unreachable');
    like($next->{content}, qr/object version 2\n/, 'new generation uses current origin');
    stop_server($s);
};

for my $protocol (qw(proxy fastcgi scgi uwsgi)) {
    my %gateway = $protocol eq 'proxy' ? () : (gateway => $protocol);
    my $uri = $protocol eq 'proxy' ? '/cache/policy' : '/gateway/policy';
    for my $policy ('lock', 'timeout', 'age') {
    subtest "$protocol cache_lock $policy cannot hold or repopulate a new generation" => sub {
        skip_unless_trusted();
        my $timeout = $policy eq 'timeout' ? '50ms' : '3s';
        my $age = $policy eq 'age' ? '50ms' : '10s';
        my $s = start_server("lock-$protocol-$policy", strict => 1,
            controlled_origin => 1, track_gets => 1, %gateway,
            cache_settings => "proxy_cache_lock on; proxy_cache_lock_timeout $timeout; "
                              . "proxy_cache_lock_age $age;");
        write_file("$s->{root}/get-block", '');
        write_file("$s->{root}/get-block-version", '1');
        my @pending = (pending_request($s, $uri, 'GET'));
        await(sub { -f "$s->{root}/get-started" }, 'lock owner did not reach origin');
        if ($policy ne 'lock') {
            push @pending, pending_request($s, $uri, 'GET');
            await(sub { my @requests = glob "$s->{root}/get-request-*"; @requests == 2 },
                  'second old-generation request did not pass the lock deadline', 3);
        }
        is(request($s, $uri, 'PURGE')->{status}, 200, 'PURGE acknowledges while owner is blocked');
        write_file("$s->{root}/version", '2');
        my $replacement = request($s, $uri);
        is($replacement->{headers}{'x-cache'}, 'MISS', 'new key obtains an independent cache lock');
        like($replacement->{content}, qr/object version 2\n/, 'new key fetches current data');
        ok(!-f "$s->{root}/get-unblocked-1", 'old lock owners are still held at origin');
        write_file("$s->{root}/get-release", '');
        like(finish_request($_), qr/object version 1\n/, 'old request can finish') for @pending;
        await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' },
              'replacement did not warm');
        like(request($s, $uri)->{content}, qr/object version 2\n/, 'late writers cannot replace new data');
        stop_server($s);
    };
    }
    subtest "$protocol cache_use_stale cannot cross an invalidated generation" => sub {
        skip_unless_trusted();
        my $s = start_server("stale-$protocol", strict => 1, controlled_origin => 1,
            track_gets => 1, %gateway,
            cache_settings => 'proxy_cache_use_stale error timeout http_503;');
        await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'stale fixture did not warm');
        expire_entries($s);
        write_file("$s->{root}/get-status", '503');
        my $stale = request($s, $uri);
        is($stale->{headers}{'x-cache'}, 'STALE', 'precondition: core stale fallback is exercised');
        like($stale->{content}, qr/object version 1\n/, 'stale body exists before PURGE');
        is(request($s, $uri, 'PURGE')->{status}, 200, 'invalidate stale generation');
        my $after = request($s, $uri);
        is($after->{status}, 503, 'origin failure remains visible after PURGE');
        isnt($after->{headers}{'x-cache'} || '', 'STALE', 'old generation is not a stale fallback');
        unlink "$s->{root}/get-status" or die $!;
        write_file("$s->{root}/version", '2');
        like(request($s, $uri)->{content}, qr/object version 2\n/, 'origin recovery fills current data');
        stop_server($s);
    };
    subtest "$protocol cache_min_uses starts again for a new generation" => sub {
        skip_unless_trusted();
        my $s = start_server("min-uses-$protocol", strict => 1, controlled_origin => 1,
            track_gets => 1, %gateway, cache_settings => 'proxy_cache_min_uses 3;');
        for my $version (1, 2) {
            write_file("$s->{root}/version", $version);
            for (1 .. 2) {
                my $r = request($s, $uri);
                is($r->{headers}{'x-cache'}, 'MISS', 'pre-threshold request reaches origin');
                like($r->{content}, qr/object version $version\n/, 'current origin body is used');
            }
            await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' },
                  'minimum-use threshold did not allow a cache fill');
            if ($version == 1) {
                is(request($s, $uri, 'PURGE')->{status}, 200, 'invalidate the warmed generation');
            }
        }
        stop_server($s);
    };
}

for my $protocol (qw(proxy fastcgi scgi uwsgi)) {
subtest "$protocol bypass and no_cache retain distinct read/write policies across PURGE" => sub {
    skip_unless_trusted();
    my %gateway = $protocol eq 'proxy' ? () : (gateway => $protocol);
    my $s = start_server("cache-predicates-$protocol", strict => 1, controlled_origin => 1,
        track_gets => 1, %gateway,
        cache_settings => 'proxy_cache_bypass $http_x_test_bypass; proxy_no_cache $http_x_test_no_store;');
    my $uri = $protocol eq 'proxy' ? '/cache/predicates' : '/gateway/predicates';
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'predicate fixture did not warm');
    write_file("$s->{root}/version", '2');
    is(request($s, $uri, 'GET', { 'X-Test-No-Store' => 1 })->{headers}{'x-cache'}, 'HIT',
       'no_cache alone does not bypass a stored response');
    my $bypass = request($s, $uri, 'GET', { 'X-Test-Bypass' => 1, 'X-Test-No-Store' => 1 });
    is($bypass->{headers}{'x-cache'}, 'BYPASS', 'read bypass is exercised');
    like($bypass->{content}, qr/object version 2\n/, 'bypass fetches from origin');
    like(request($s, $uri)->{content}, qr/object version 1\n/, 'no_cache prevents replacement');
    is(request($s, $uri, 'PURGE')->{status}, 200, 'PURGE invalidates the stored generation');
    for (1 .. 2) {
        is(request($s, $uri, 'GET', { 'X-Test-No-Store' => 1 })->{headers}{'x-cache'}, 'MISS',
           'no_cache prevents storing a new generation');
    }
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'cache did not recover');
    like(request($s, $uri)->{content}, qr/object version 2\n/, 'ordinary requests cache current data');
    stop_server($s);
};
}

subtest 'late core revalidation cannot refresh a replacement generation' => sub {
    skip_unless_trusted();
    my $s = start_server('core-revalidation', strict => 1, controlled_origin => 1,
        conditional_get => 1, cache_settings => 'proxy_cache_revalidate on;');
    my $uri = '/cache/revalidated';
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'revalidation fixture did not warm');
    expire_entries($s);
    write_file("$s->{root}/get-block", '');
    write_file("$s->{root}/get-block-version", '1');
    my $old = pending_request($s, $uri, 'GET');
    await(sub { -f "$s->{root}/get-started" }, 'conditional GET did not start');
    like(read_file("$s->{root}/get-started"), qr/If-None-Match: "v1"/i, 'core supplies cached validator');
    is(request($s, $uri, 'PURGE')->{status}, 200, 'invalidate during revalidation');
    write_file("$s->{root}/version", '2');
    like(request($s, $uri)->{content}, qr/object version 2\n/, 'replacement uses current origin');
    ok(!-f "$s->{root}/get-unblocked-1", 'old conditional response is still held');
    write_file("$s->{root}/get-release", '');
    my $response = finish_request($old);
    like($response, qr/X-Cache: REVALIDATED/i, 'old request completes real core 304 path');
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'replacement did not warm');
    like(request($s, $uri)->{content}, qr/object version 2\n/, '304 did not change replacement identity');
    stop_server($s);
};

subtest 'background update cannot publish into a replacement generation' => sub {
    skip_unless_trusted();
    my $source = read_file("$ENV{NGINX_SOURCE}/src/http/modules/ngx_http_proxy_module.c");
    plan skip_all => 'core predates cache_background_update'
        unless $source =~ /"proxy_cache_background_update"/;
    my $s = start_server('core-background', strict => 1, controlled_origin => 1,
        cache_settings => 'proxy_cache_use_stale updating; proxy_cache_background_update on;');
    my $uri = '/cache/background';
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'background fixture did not warm');
    my ($old) = grep { $_->[1] =~ m{/cache/background$} } cached_entries($s);
    expire_entries($s);
    write_file("$s->{root}/version", '2');
    write_file("$s->{root}/get-block", '');
    write_file("$s->{root}/get-block-version", '2');
    is(request($s, $uri)->{headers}{'x-cache'}, 'STALE', 'first expired request starts background update');
    await(sub { -f "$s->{root}/get-started" }, 'background origin request did not start');
    is(request($s, $uri)->{headers}{'x-cache'}, 'UPDATING', 'concurrent old request serves stale while updating');
    is(request($s, $uri, 'PURGE')->{status}, 200, 'invalidate during background update');
    write_file("$s->{root}/version", '3');
    my $next = request($s, $uri);
    is($next->{headers}{'x-cache'}, 'MISS', 'new generation does not use updating entry');
    like($next->{content}, qr/object version 3\n/, 'replacement has current body');
    drain($s);
    ok(!-f "$s->{root}/get-unblocked-2", 'old background response is held through cleanup');
    write_file("$s->{root}/get-release", '');
    await(sub { -f $old->[0] && read_file($old->[0]) =~ /object version 2\n/ },
          'late background cache write did not complete');
    await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' }, 'replacement did not warm');
    like(request($s, $uri)->{content}, qr/object version 3\n/, 'late background body stays unreachable');
    stop_server($s);
};

subtest 'late writers and late REFRESH cannot invalidate replacement generations' => sub {
    skip_unless_trusted();
    my $s = start_server('races', strict => 1, controlled_origin => 1);
    write_file("$s->{root}/get-block", '');
    my $get = pending_request($s, '/cache/late', 'GET');
    await(sub { -f "$s->{root}/get-started" }, 'old generation GET did not reach origin');
    is(request($s, '/cache/late', 'PURGE')->{status}, 200, 'PURGE accepts an in-flight cold key');
    write_file("$s->{root}/version", '2');
    unlink "$s->{root}/get-block" or die $!;
    write_file("$s->{root}/get-release", '');
    like(finish_request($get), qr/object version 1/, 'already-started response may finish with old data');
    my $next = request($s, '/cache/late');
    is($next->{headers}{'x-cache'}, 'MISS', 'late old write is unreachable by a new GET');
    like($next->{content}, qr/object version 2/, 'new generation fills from new origin data');
    await(sub { (request($s, '/cache/late')->{headers}{'x-cache'} || '') eq 'HIT' }, 'replacement did not warm');
    write_file("$s->{root}/head-block", '');
    write_file("$s->{root}/head-status", '200');
    my $probe = pending_request($s, '/refresh', 'REFRESH', '/cache/late');
    await(sub { -f "$s->{root}/head-started" }, 'conditional probe did not reach origin');
    is(request($s, '/cache/late', 'PURGE')->{status}, 200, 'PURGE races with an active HEAD');
    await(sub { (request($s, '/cache/late')->{headers}{'x-cache'} || '') eq 'HIT' },
          'concurrent replacement did not become a HIT');
    write_file("$s->{root}/head-release", '');
    my (undef, $body) = split /\r\n\r\n/, finish_request($probe), 2;
    is(decode_json($body)->{results}[0]{result}, 'raced_replaced', 'old HEAD cannot invalidate a replacement');
    is(request($s, '/cache/late')->{headers}{'x-cache'}, 'HIT', 'replacement is still reachable');
    stop_server($s);
};

subtest 'REFRESH failure policy, URI identity and deadlines' => sub {
    skip_unless_trusted();
    my $s = start_server('probe-errors', strict => 1, controlled_origin => 1,
                         logical_key => '$request_uri');
    my $key = '/cache/query?part=a%2Fb&other=1';
    await(sub { (request($s, $key)->{headers}{'x-cache'} || '') eq 'HIT' }, 'query key did not warm');
    write_file("$s->{root}/head-block", '');
    write_file("$s->{root}/head-release", '');
    my $r = refresh($s, $key, undef, {
        'Authorization' => 'Bearer client-secret', 'Cookie' => 'session=client-secret',
        'If-None-Match' => '"client-tag"', 'If-Modified-Since' => 'client-date',
        'Accept-Language' => 'client-language', 'Range' => 'bytes=0-1',
    });
    is($r->{results}[0]{result}, 'kept', 'query representation receives a conditional 304');
    my $head = read_file("$s->{root}/head-started");
    like($head, qr{^HEAD /origin/query\?part=a%2Fb&other=1 HTTP/}, 'escaped URI and query survive the explicit mapping');
    like($head, qr/\r\nHost: origin\.test\r\n/i, 'literal profile Host is used');
    unlike($head, qr/\r\n(?:Authorization|Cookie):/i, 'administrative credentials are not forwarded');
    unlike($head, qr/client-secret|client-tag|client-date|client-language|\r\nRange:/i,
           'client headers cannot replace cached validators or select another representation');
    like($head, qr/\r\nIf-None-Match: "v1"\r\n/i, 'probe uses the cached entity tag');
    for my $status (301, 302, 303, 307, 308, 401, 403, 412, 429, 500, 503, 0, 410) {
        write_file("$s->{root}/head-status", "$status");
        my @before = glob "$s->{root}/head-request-*";
        $r = refresh($s, $key);
        my @after = glob "$s->{root}/head-request-*";
        is(scalar @after, 1 + @before, 'redirect Location does not trigger another origin request')
            if $status >= 300 && $status < 400;
        is($r->{results}[0]{upstream_status}, $status, 'raw origin status remains distinct from local errors');
        is($r->{results}[0]{result}, $status == 410 ? 'invalidated'
                                   : $status ? 'upstream_status' : 'transport_error',
           'explicit result for origin or transport failure');
        is(request($s, $key)->{headers}{'x-cache'}, 'HIT',
           'redirect or origin failure preserves the cached entry') unless $status == 410;
    }
    # The 410 decision invalidated the entry. A completed GET is not a cache
    # publication barrier: wait for an actual HIT before testing another probe.
    await(sub { (request($s, $key)->{headers}{'x-cache'} || '') eq 'HIT' },
          'entry did not refill after 410');
    $s->{refresh_timeout} = '500ms';
    # The new generation can serve requests while retiring workers still
    # accept them. Settle the old generation before testing its new timeout.
    reload_server($s, 1);
    unlink "$s->{root}/head-release" or die $!;
    write_file("$s->{root}/head-block-version", '1');
    write_file("$s->{root}/head-status", '200');
    unlink "$s->{root}/head-started" if -e "$s->{root}/head-started";
    unlink "$s->{root}/head-unblocked-1" if -e "$s->{root}/head-unblocked-1";

    # Keep the origin HEAD blocked until after REFRESH responds. This is an
    # event barrier, not a delay: it proves the probe is outstanding when the
    # configured deadline expires.
    my $probe = pending_request($s, '/refresh', 'REFRESH', $key);
    my $head_started = eval {
        await(sub { -f "$s->{root}/head-started" },
              'conditional HEAD did not reach the blocked origin', 5);
        1;
    } || 0;
    my $response = $head_started
        ? finish_request_timeout($probe, 3) : undef;
    close $probe unless $head_started;

    my $origin_still_blocked = $head_started
        && !-e "$s->{root}/head-unblocked-1"
        && !-e "$s->{root}/head-release";
    write_file("$s->{root}/head-release", '');
    my $origin_unblocked = eval {
        await(sub { -f "$s->{root}/head-unblocked-1" },
              'controlled origin did not observe release', 5);
        1;
    } || 0;

    ok($head_started, 'REFRESH HEAD reached the controlled origin');
    ok($origin_still_blocked,
       'origin remained blocked when the REFRESH response was read');
    ok($origin_unblocked, 'controlled origin was released after the response');
    ok(defined $response,
       'REFRESH returned within the bounded test deadline');
    if (defined $response) {
        my ($headers, $body) = split /\r\n\r\n/, $response, 2;
        like($headers, qr{^HTTP/1\.[01] 200 },
             'REFRESH returns its incomplete-page response');
        $r = decode_json($body);
        ok($r->{timed_out} && !$r->{complete},
           'REFRESH deadline reports incomplete work');
        is($r->{next_cursor}, '0' x 32,
           'unfinished probe does not advance the continuation');
    }
    is(request($s, $key)->{headers}{'x-cache'}, 'HIT', 'timed-out decision retains the current generation');
    stop_server($s);

    $s = start_server('vary-profile', strict => 1, controlled_origin => 1);
    write_file("$s->{root}/vary", '');
    await(sub { (request($s, '/cache/vary')->{headers}{'x-cache'} || '') eq 'HIT' }, 'Vary entry did not warm');
    $r = refresh($s, '/cache/vary');
    is($r->{results}[0]{result}, 'skipped_vary', 'single-representation profile never guesses a Vary request');
    is(request($s, '/cache/vary')->{headers}{'x-cache'}, 'HIT', 'skipped Vary entry is preserved');
    stop_server($s);
};

subtest 'REFRESH profile validation waits for a real cache candidate' => sub {
    skip_unless_trusted();
    my $s = start_server('profile-refill', workers => 1, strict => 1,
                         controlled_origin => 1, profile_host => '$http_host');
    my $key = '/cache/warm';
    warm($s);
    is(request($s, $key, 'PURGE')->{status}, 200, 'old generation invalidated');
    write_file("$s->{root}/get-block", '');
    my $get = pending_request($s, $key, 'GET');
    await(sub { -f "$s->{root}/get-started" }, 'refill did not reach origin');
    write_file("$s->{root}/head-block", '');
    write_file("$s->{root}/head-release", '');
    my $r = refresh($s, $key);
    ok($r->{scan_complete} && $r->{complete}, 'empty current generation is a complete scan');
    is_deeply($r->{results}, [], 'in-flight refill is not yet a REFRESH candidate');
    ok(!-e "$s->{root}/head-started", 'no HEAD without a current candidate');

    write_file("$s->{root}/get-release", '');
    like(finish_request($get), qr/object version 1/, 'refill response completed');
    await(sub { (request($s, $key)->{headers}{'x-cache'} || '') eq 'HIT' },
          'refill did not become a cache HIT');
    $r = refresh($s, $key);
    is(scalar @{$r->{results}}, 1, 'profile check has one current cache candidate');
    is($r->{results}[0]{result}, 'skipped_profile', 'client-controlled Host profile is rejected');
    like(read_file("$s->{root}/error.log"),
         qr/\[error\].*ngx_cache_purge: REFRESH profile "[^"]+" rejected: header "Host" must have a literal value/,
         'REFRESH diagnostic identifies the profile and rejected header');
    ok(!-e "$s->{root}/head-started", 'rejected Host never reaches the origin');
    is(request($s, $key)->{headers}{'x-cache'}, 'HIT', 'rejected profile preserves the cached entry');
    stop_server($s);
};

subtest 'disconnect cancels a REFRESH page and releases its worker' => sub {
    skip_unless_trusted();
    my $s = start_server('refresh-disconnect', workers => 1, strict => 1,
                         controlled_origin => 1, log_level => 'info');
    for my $key (qw(first second third)) {
        await(sub { (request($s, "/cache/$key")->{headers}{'x-cache'} || '') eq 'HIT' },
              'disconnect fixture did not warm');
    }
    write_file("$s->{root}/head-block", '');
    my $client = pending_request($s, '/refresh', 'REFRESH', '/cache/*');
    await(sub { -e "$s->{root}/head-started" }, 'REFRESH did not start its first probe');
    close $client;
    # Observe cancellation while the origin is still blocked, then let its
    # socket finish before a new page claims the scanner.
    await(sub {
        read_file("$s->{root}/error.log") =~ /client prematurely closed connection/;
    }, 'REFRESH client disconnect was not observed');
    write_file("$s->{root}/head-release", '');
    my $r = refresh($s, '/cache/first');
    ok($r->{complete}, 'next page can claim the worker after disconnect');
    is($r->{results}[0]{result}, 'kept', 'next page can obtain and release a probe credit');
    my @heads = glob "$s->{root}/head-request-*";
    is(scalar @heads, 2, 'cancelled page sent only its already-started HEAD');
    is(status($s)->{cache}{logical}{invalidations}, 0, 'disconnect causes no invalidation');
    for my $key (qw(first second third)) {
        is(request($s, "/cache/$key")->{headers}{'x-cache'}, 'HIT', 'entry survives cancelled page');
    }
    stop_server($s);
};

subtest 'REFRESH unsafe profiles cannot send origin probes' => sub {
    skip_unless_trusted();
    my @cases = (
        ['public', 'internal;', '# no internal restriction', 'location must be internal'],
        ['headers', 'proxy_pass_request_headers off;', 'proxy_pass_request_headers on;',
         '"proxy_pass_request_headers" must be off'],
        ['body', 'proxy_pass_request_body off;', 'proxy_pass_request_body on;',
         '"proxy_pass_request_body" must be off'],
        ['intercept', 'proxy_cache off;', 'proxy_cache off; proxy_intercept_errors on;',
         '"proxy_intercept_errors" must be off'],
        ['cache', 'proxy_cache off;', 'proxy_cache a;', '"proxy_cache" must be off'],
        ['method', 'proxy_method HEAD;', 'proxy_method GET;', '"proxy_method" must be HEAD'],
        ['host', 'proxy_set_header Host origin.test;', 'proxy_set_header Host "";',
         'a non-empty literal "Host" header is required'],
        ['etag', 'proxy_set_header If-None-Match $cache_purge_refresh_etag;',
         'proxy_set_header If-None-Match "";', '"If-None-Match" must be $cache_purge_refresh_etag'],
        ['modified', 'proxy_set_header If-Modified-Since $cache_purge_refresh_last_modified;',
         'proxy_set_header If-Modified-Since "";',
         '"If-Modified-Since" must be $cache_purge_refresh_last_modified'],
        ['representation', 'proxy_set_header Host origin.test;',
         'proxy_set_header Host origin.test; proxy_set_header Accept-Language $http_accept_language;',
         'header "Accept-Language" must have a literal value'],
        ['redirect', 'internal;', 'internal; try_files /missing-probe-fixture /probe-redirect;',
         'internal redirect changed the profile URI'],
    );
    for my $case (@cases) {
        my ($name, $from, $to, $reason) = @$case;
        my $s = start_server("profile-$name", workers => 1, strict => 1,
                             controlled_origin => 1, probe_replace => [$from, $to],
                             extra_locations => 'location = /probe-redirect { internal; }');
        warm($s);
        write_file("$s->{root}/head-block", '');
        write_file("$s->{root}/head-release", '');
        my $r = refresh($s, '/cache/warm');
        is(scalar @{$r->{results}}, 1, "$name: a current candidate was checked");
        is($r->{results}[0]{result}, 'skipped_profile', "$name: unsafe profile rejected");
        ok(!-e "$s->{root}/head-started", "$name: no origin HEAD was sent");
        is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT', "$name: entry remains usable");
        like(read_file("$s->{root}/error.log"), qr/\[error\].*ngx_cache_purge: REFRESH profile .*\Q$reason\E/,
             "$name: actionable diagnostic");
        stop_server($s);
    }
};

subtest 'PR72: every walk skips descendant links and accepts a linked root' => sub {
    for my $background (0, 1) {
        my $s = start_server("links-$background", background => $background, linked_root => 1);
        my $prefix = warm($s);
        my $outside = fixture($s, '/cache/item', $prefix, "$s->{root}/outside");
        my $before = read_file($outside);
        symlink "$s->{root}/outside", "$s->{cache}/linked-directory" or die $!;
        for my $operation ('/all', '/cache/*', '/cache/item') {
            await(sub { (request($s, '/cache/item')->{headers}{'x-cache'} || '') eq 'HIT' },
                  'genuine cache file did not warm');
            my $r = request($s, $operation, 'PURGE');
            is($r->{status}, $background && $operation ne '/cache/item' ? 202 : 200,
               "linked-root purge: $operation");
            drain($s) if $background;
            is(read_file($outside), $before, 'valid hash-named outside cache file is unchanged');
            is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS',
               'real entry below the configured root is removed');
        }
        stop_server($s);
    }
};

subtest 'path protection, concurrent walks and diagnostics' => sub {
    my $s = start_server('walks');
    is(status($s)->{cache}{pending}{total}, 0, 'empty initially');
    is(request($s, '/status-a', 'POST')->{status}, 405, 'method restriction');
    my $head = request($s, '/status-a', 'HEAD');
    ok($head->{status} == 200 && !$head->{content}
       && $head->{headers}{'content-length'} > 0, 'HEAD has no body');
    is(request($s, '/status-a/purge', 'PURGE')->{status}, 204,
       'child purge handler inherits bodyless format');
    is(request($s, '/denied/x', 'PURGE')->{status}, 403, 'access rejection');
    is(request($s, '/cache/' . ('x' x 600) . '*', 'PURGE')->{status}, 400,
       'long prefix rejected');
    my $prefix = warm($s);
    my @protected = (fixture($s, '/cache/batch0/protected', $prefix, "$s->{temp}/nested"));
    for my $name ('0000000123', ('a' x 32) . '.0000000123') {
        my $path = "$s->{cache}/$name";
        write_file($path, 'in-flight response');
        push @protected, $path;
    }
    my %bytes = map { $_ => read_file($_) } @protected;
    make_path("$s->{root}/outside");
    my $outside = fixture($s, '/cache/external', $prefix, "$s->{root}/outside");
    symlink "$s->{root}/outside", "$s->{cache}/linked-directory" or die $!;
    symlink $outside, "$s->{cache}/" . md5_hex('/cache/linked-file') or die $!;
    my @ordinary = map { fixture($s, '/cache/plain', $prefix, "$s->{cache}/$_") }
                       qw(main/app_proxy_temp_file app/proxy_temp custom-spool-backup);
    is(request($s, '/all', 'PURGE')->{status}, 202, 'purge-all accepted');
    drain($s);
    ok(!grep({ -e $_ } @ordinary), 'unconfigured and similar directory names deleted');
    ok(-e $outside, 'directory and file symlinks are not followed');
    is(status($s)->{cache}{files}{deleted}, 4, 'completed deletion total includes warm entry');
    my @targets = map { fixture($s, '/cache/batch' . ($_ % 4) . "/entry$_", $prefix) }
                      0 .. $files - 1;
    push @targets, fixture($s, '/cache/BATCH0/entry', $prefix);
    my @children;
    for my $batch (0 .. 3) {
        my $pid = fork();
        die $! unless defined $pid;
        if (!$pid) {
            my $r = request($s, "/cache/batch$batch*", 'PURGE');
            POSIX::_exit($r->{status} == 202 ? 0 : 1);
        }
        push @children, $pid;
    }
    for (@children) { waitpid($_, 0); is($?, 0, 'concurrent task accepted'); }
    drain($s);
    ok(!grep({ -e $_ } @targets), 'all wildcard targets deleted');
    is(read_file($_), $bytes{$_}, "protected file preserved: $_") for @protected;
    for my $encoding (qw(identity gzip)) {
        await(sub {
            (request($s, '/cache/item', 'GET', { 'Accept-Encoding' => $encoding })
             ->{headers}{'x-cache'} || '') eq 'HIT';
        }, "Vary fixture did not warm: $encoding");
    }
    my @distinct = map { fixture($s, $_, $prefix) }
                       ('/cache/ITEM', '/cache/itemExtra');
    is(request($s, '/cache/item', 'PURGE')->{status}, 200, 'exact Vary purge');
    ok(!grep({ !-e $_ } @distinct), 'exact match preserves case and key boundaries');
    for my $encoding (qw(identity gzip)) {
        is(request($s, '/cache/item', 'GET', { 'Accept-Encoding' => $encoding })
           ->{headers}{'x-cache'}, 'MISS', 'Vary entry invalidated');
    }
    my $log = read_file("$s->{root}/error.log");
    like($log, qr/\[error\].*ngx_cache_purge: access denied for 127\.0\.0\.1/,
         'access diagnostic retains level and client address');
    is(scalar(() = $log =~ /selector of \d+ bytes exceeds the supported limit, not purging/g),
       1, 'one long-prefix diagnostic');
    stop_server($s);
};

subtest 'exact PURGE preserves a native cache key with an embedded newline' => sub {
    my $s = start_server('embedded-newline-key', workers => 1,
                         extra_locations => q{
        location = /cache/newline-key {
            proxy_pass http://127.0.0.1:@ORIGIN@/origin/newline-key;
            proxy_cache a;
            proxy_cache_key "/cache/item\nsuffix";
            proxy_cache_valid 200 1h;
            add_header X-Cache $upstream_cache_status always;
        }
        location = /purge-short-key {
            proxy_cache a;
            proxy_cache_key /cache/item;
            proxy_cache_purge PURGE from 127.0.0.1;
        }
    });

    # start_server seeds only origin/warm and origin/item.
    write_file("$s->{root}/origin/newline-key", 'cache fixture newline-key');

    is(request($s, '/cache/newline-key')->{headers}{'x-cache'}, 'MISS',
       'newline-key response is initially stored');
    is(request($s, '/cache/newline-key')->{headers}{'x-cache'}, 'HIT',
       'native entry with embedded newline is reachable');
    is(request($s, '/purge-short-key', 'PURGE')->{status}, 200,
       'short exact PURGE completes');
    is(request($s, '/cache/newline-key')->{headers}{'x-cache'}, 'HIT',
       'purging the shorter key preserves the longer native cache entry');

    stop_server($s);
};

for my $pool ($ENV{TEST_NGINX_THREADS} ? (1) : (0)) {
subtest "batch limit survives traversal continuations, thread pool=$pool" => sub {
    my $s = start_server("batch-$pool", workers => 1, threads => $pool,
                         batch => 2, throttle => '60s');
    my $prefix = warm($s);
    for (1 .. 128) {
        fixture($s, "/cache/keep/$_", $prefix, "$s->{cache}/nonmatching/$_");
    }
    my @targets = map { fixture($s, "/cache/task$_/entry", $prefix) } 1 .. 3;
    for (1 .. 3) {
        is(request($s, "/cache/task$_/*", 'PURGE')->{status}, 202, 'task accepted');
    }
    is(status($s)->{cache}{pending}{total}, 3, 'three tasks await processing');
    $s->{throttle} = '1s';
    reload_server($s);
    my $v;
    await(sub { $v = status($s); $v->{cache}{files}{deleted} == 2 },
          'batch did not stop after two completed tasks');
    is($v->{cache}{pending}{total}, 1, 'third task waits for the next batch');
    is($v->{cache}{active}, 0, 'no active task during the batch pause');
    drain($s);
    is(status($s)->{cache}{files}{deleted}, 3, 'next batch completes the remaining task');
    ok(!grep({ -e $_ } @targets), 'all tasks completed after the batch pause');
    stop_server($s);
};

subtest "one worker serves HTTP and completes active work, thread pool=$pool" => sub {
    my $s = start_server("incremental-$pool", workers => 1, threads => $pool,
                         throttle => '1');
    my $prefix = warm($s);
    my @targets = map { fixture($s, "/cache/resume/$_", $prefix, $s->{cache}) }
                      1 .. $files;
    for (1 .. 128) {
        fixture($s, "/cache/keep/$_", $prefix, "$s->{cache}/nonmatching/$_");
    }
    is(request($s, '/cache/resume*', 'PURGE')->{status}, 202, 'work accepted');
    await(sub { status($s)->{cache}{active} },
          'single worker did not expose an active walk between events', 4);
    is(request($s, '/health')->{status}, 200, 'same worker serves HTTP during walk');
    my ($old) = read_file("$s->{root}/error.log") =~ /start worker process (\d+)/;
    reload_server($s);
    drain($s);
    ok(!grep({ -e $_ } @targets), 'active walk completed across reload');
    is(status($s)->{cache}{files}{deleted}, $files, 'active walk counted exactly once');
    await(sub { read_file("$s->{root}/error.log") =~ /worker process $old exited with code 0/ },
          'old worker did not finish graceful exit');
    like(read_file("$s->{root}/error.log"), qr/interpreting it as milliseconds/,
         'bare milliseconds keep their configuration warning');
    @targets = map { fixture($s, "/cache/terminate/$_", $prefix, $s->{cache}) }
                   1 .. $files;
    is(request($s, '/cache/terminate*', 'PURGE')->{status}, 202, 'exit work accepted');
    await(sub { status($s)->{cache}{active} }, 'exit walk never started', 4);
    my @running = read_file("$s->{root}/error.log") =~ /start worker process (\d+)/g;
    kill 'TERM', $running[-1] or die $!;
    eval {
        await(sub { read_file("$s->{root}/error.log")
                    =~ /worker process $running[-1] exited with code 0/ },
              'worker did not finish exit cleanup');
        1;
    } or do {
        my $error = $@;
        diag(read_file("$s->{root}/process.log"));
        diag(read_file("$s->{root}/error.log"));
        die $error;
    };
    await(sub { my $v = status($s); !$v->{cache}{active} && $v->{cache}{files}{deleted} == 2 * $files },
          'exit cleanup did not record completed work');
    ok(!grep({ -e $_ } @targets), 'worker exit records completed traversal once');
    @targets = map { fixture($s, "/cache/exit/$_", $prefix, $s->{cache}) } 1 .. $files;
    is(request($s, '/cache/exit*', 'PURGE')->{status}, 202, 'shutdown work accepted');
    await(sub { status($s)->{cache}{active} }, 'shutdown walk never started', 4);
    stop_server($s);
    ok(!grep({ -e $_ } @targets), 'graceful shutdown finishes the active walk');
};
}

subtest 'admission wait and disconnect do not perform request-bound I/O' => sub {
    my $s = start_server('admission', workers => 1, capacity => 1, throttle => '60s');
    my $prefix = warm($s);
    my @targets = map { fixture($s, "/cache/wait/$_", $prefix, $s->{cache}) } 1 .. 128;
    is(request($s, '/cache/pending*', 'PURGE')->{status}, 202, 'queue occupied');
    my $client = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $s->{port}) or die $!;
    print {$client} "PURGE /cache/wait* HTTP/1.0\r\nHost: localhost\r\n\r\n";
    await(sub { status($s)->{cache}{requests}{waiting} == 1 }, 'request never waited');
    is(request($s, '/health')->{status}, 200, 'worker serves HTTP while admission waits');
    ok(!grep({ !-e $_ } @targets), 'waiting request performs no deletion');
    close $client;
    await(sub { status($s)->{cache}{requests}{waiting} == 0 }, 'disconnected waiter leaked');
    is(status($s)->{cache}{requests}{overflow}, 1, 'one waiting request counted once');
    is(status($s)->{queue}{size}, 1, 'disconnect created no second task');
    stop_server($s);

    $s = start_server('admission-release', workers => 1, capacity => 1, throttle => '100ms');
    is(request($s, '/cache/first*', 'PURGE')->{status}, 202, 'first credit accepted');
    is(request($s, '/cache/second*', 'PURGE')->{status}, 202, 'second request admitted after release');
    drain($s);
    is(status($s)->{cache}{requests}{waiting}, 0, 'no waiter remains after admission');
    stop_server($s);
};

subtest 'log-phase HIT/MISS accounting and named pool validation' => sub {
    my $s = start_server('observation', workers => 1);
    warm($s);
    await(sub { my $v = status($s)->{cache}{responses}; $v->{hit} >= 1 && $v->{miss} >= 1 },
          'cache status was not observed');
    my $before = status($s)->{cache}{responses};
    request($s, '/health');
    is_deeply(status($s)->{cache}{responses}, $before, 'uncached traffic is not a MISS');
    if ($ENV{TEST_NGINX_THREADS}) {
        my $text = config($s);
        $text =~ s/cache_purge_thread_pool cleanup;/cache_purge_thread_pool unknown_pool;/;
        isnt(check_config($s, $text), 0, 'undefined named pool rejected');
        like(read_file("$s->{root}/config.log"), qr/unknown_pool.*unknown|unknown.*unknown_pool/,
             'core pool validation diagnostic');
    }
    stop_server($s);
};

subtest 'traffic class HIT/MISS counters are subsets of the totals' => sub {
    # Default worker count: the class counters of every process slot are summed.
    my $s = start_server('classes', classes => [qw(bot human)]);
    warm($s);
    my $totals = sub { my ($v) = class_status($s); $v->{cache}{responses} };
    await(sub { my $t = $totals->(); $t->{hit} >= 1 && $t->{miss} >= 1 },
          'warm-up was not observed');
    my ($v, $c, $raw) = class_status($s);
    like($raw, qr/"hit_ratio":\d\.\d{6},"by_class":\{"bot":\{"hit":0,"miss":0,"hit_ratio":0\.000000\},"human":\{"hit":0,"miss":0,"hit_ratio":0\.000000\}\}\}\},"namespaces":\[/,
         'by_class sits inside responses, in configuration order, all zero before any class traffic');
    ok(exists $v->{cache}{responses}{by_class}, 'the status reply exposes by_class');
    is_deeply([sort keys %$c], [qw(bot human)],
              'by_class contains every configured class');

    write_file("$s->{root}/origin/fresh", 'fresh fixture');
    my $before = $totals->();
    my (%seen, $counted);
    my $send = sub {
        my ($n, $uri, $class) = @_;
        for (1 .. $n) {
            my $x = send_class($s, $uri, $class)->{headers}{'x-cache'} || '';
            $seen{ defined $class ? $class : '-' }{$x}++;
            $seen{'*'}{$x}++;
            $counted++ if $x eq 'HIT' || $x eq 'MISS';
        }
    };
    $send->(12, '/cache/warm', 'bot');
    $send->(7,  '/cache/warm', 'human');
    $send->(5,  '/cache/warm', 'other');   # a value that names no class: totals only
    $send->(3,  '/cache/warm', undef);     # variable not found: totals only
    $send->(2,  '/cache/warm', 'bots');    # a prefix of a name is not the name
    $send->(2,  '/cache/warm', 'Bot');     # a different letter case is a different name
    $send->(2,  '/cache/fresh', 'human');  # a MISS, then (normally) a HIT
    # Never counted, whatever the header says: no cache is involved.
    send_class($s, '/health', 'bot');
    send_class($s, '/cache/none*', 'bot', 'PURGE');
    send_class($s, '/status-a', 'bot');

    await(sub {
        my $t = $totals->();
        ($t->{hit} + $t->{miss}) - ($before->{hit} + $before->{miss}) == $counted;
    }, 'counted requests were not observed');
    ($v, $c) = class_status($s);
    for my $name (qw(bot human)) {
        is($c->{$name}{hit},  $seen{$name}{HIT}  || 0, "$name HIT count");
        is($c->{$name}{miss}, $seen{$name}{MISS} || 0, "$name MISS count");
        my $n = $c->{$name}{hit} + $c->{$name}{miss};
        cmp_ok(abs($c->{$name}{hit_ratio} - ($n ? $c->{$name}{hit} / $n : 0)), '<', 1e-6,
               "$name hit_ratio");
    }
    cmp_ok($seen{human}{MISS} || 0, '>=', 1, 'the fresh URI produced a class MISS');
    is($v->{cache}{responses}{hit} - $before->{hit}, $seen{'*'}{HIT} || 0,
       'totals carry every HIT, classified or not');
    cmp_ok($c->{bot}{hit} + $c->{human}{hit}, '<', $v->{cache}{responses}{hit} - $before->{hit},
           'classes are a strict subset of the totals');
    stop_server($s);
};

subtest 'traffic class variable can be a map result' => sub {
    my $s = start_server('classes-map', workers => 1, classes => [qw(bot human)],
                         class_map => 1);
    warm($s);
    my $count = sub { my ($v, $c) = class_status($s); [ $c->{bot}{hit}, $c->{human}{hit} ] };
    await(sub { my $t = (class_status($s))[0]->{cache}{responses}; $t->{hit} >= 1 },
          'warm-up was not observed');
    my $b = $count->();
    request($s, '/cache/warm', 'GET', { 'User-Agent' => 'Googlebot/2.1' }) for 1 .. 4;
    request($s, '/cache/warm', 'GET', { 'User-Agent' => 'Mozilla/5.0' }) for 1 .. 3;
    await(sub { my $a = $count->(); $a->[0] - $b->[0] == 4 && $a->[1] - $b->[1] >= 3 },
          'map-derived classes were not counted');
    my $a = $count->();
    is($a->[0] - $b->[0], 4, 'bot user agents counted under bot');
    is($a->[1] - $b->[1], 3, 'other user agents counted under human');
    stop_server($s);
};

subtest 'traffic class refreshes a non-cacheable upstream variable' => sub {
    my $s = start_server('classes-upstream-variable', workers => 1,
                         classes => [qw(bot human)], class_upstream => 1);
    write_file("$s->{root}/origin/classed", 'classed fixture');

    my $r = request($s, '/cache/classed');
    is($r->{status}, 200, 'cache miss reaches the origin');
    is($r->{headers}{'x-cache'}, 'MISS', 'the first request is a MISS');

    my $classes;
    await(sub {
        (undef, $classes) = class_status($s);
        $classes->{bot}{miss} == 1;
    }, 'upstream header class was not observed');

    is($classes->{bot}{miss}, 1,
       'log phase refreshes an upstream header variable evaluated earlier');
    stop_server($s);
};

subtest 'without the directive the status reply is unchanged' => sub {
    my $s = start_server('classes-off', workers => 1);
    my $r = request($s, '/status-a');
    unlike($r->{content}, qr/by_class/, 'no by_class member');
    like($r->{content}, qr/"responses":\{"hit":\d+,"miss":\d+,"hit_ratio":\d\.\d{6}\}\},"namespaces":\[/,
         'responses closes right after hit_ratio');
    ok(!exists decode_json($r->{content})->{cache}{responses}{by_class}, 'no by_class key');
    status($s);   # the documented field set is still complete
    stop_server($s);
};

subtest 'class counters follow names across reload, reorder, drop and re-add' => sub {
    my $s = start_server('classes-reload', workers => 1, classes => [qw(bot human)]);
    warm($s);
    my $hits = sub {
        my (undef, $c) = class_status($s);
        return { map { $_ => $c->{$_}{hit} } keys %$c };
    };
    my $send = sub { my ($class, $n) = @_; send_class($s, '/cache/warm', $class) for 1 .. $n };

    $send->('bot', 3);
    $send->('human', 2);
    await(sub { my $h = $hits->(); ($h->{bot} // -1) == 3 && ($h->{human} // -1) == 2 },
          'initial class counts were not observed');

    $s->{classes} = [qw(human bot)];
    reload_server($s, 1);
    is_deeply($hits->(), { bot => 3, human => 2 }, 'reorder keeps every count under its name');
    my (undef, undef, $raw) = class_status($s);
    like($raw, qr/"by_class":\{"human":.*"bot":/, 'the reply follows the new order');

    $s->{classes} = [qw(human)];
    reload_server($s, 1);
    is_deeply($hits->(), { human => 2 }, 'a dropped name leaves the reply');
    $send->('human', 4);
    $send->('bot', 5);   # not a class any more: totals only
    await(sub { ($hits->()->{human} // -1) == 6 }, 'human traffic after the drop');

    $s->{classes} = [qw(bot human)];
    reload_server($s, 1);
    is_deeply($hits->(), { bot => 3, human => 6 },
              're-added name resumes its old count; traffic sent while dropped is not attributed');
    stop_server($s);
};

subtest 'a refused class reload keeps the old configuration and consumes no slot' => sub {
    my $s = start_server('classes-slots', workers => 1, classes => [qw(a b)]);
    $s->{class_rejected} = 1;
    my $refused = qr/\[emerg\].*cache_purge_traffic_class needs more distinct class names/;
    my $names = sub { my (undef, $c) = class_status($s); [ sort keys %$c ] };

    # Two new names, one free slot: refused as a whole.
    $s->{classes} = [qw(c d)];
    is(check_config($s, config($s)), 0, 'nginx -t cannot see the shared-zone limit')
        or diag(read_file("$s->{root}/config.log"));
    ok(reload_refused($s, $refused), 'two new names with one free slot: old generation keeps serving');
    is_deeply($names->($s), [qw(a b)], 'the live reply still reports the old classes');

    # The refused names did not take the free slot.
    $s->{classes} = [qw(a b c)];
    reload_server($s, 1);
    $s->{classes} = [qw(c b a)];
    reload_server($s, 1);
    is_deeply($names->($s), [qw(a b c)], 'all three slots are usable after a refusal');

    # Zone full: a fourth distinct name is refused, known names still work.
    $s->{classes} = [qw(a b d)];
    ok(reload_refused($s, $refused), 'a fourth distinct name is refused');
    $s->{classes} = [qw(c a b)];
    reload_server($s, 1);
    is_deeply($names->($s), [qw(a b c)], 'the refusal changed nothing');
    stop_server($s);
};

# A reload that fails after the zone is attached (here: a listener that cannot
# be bound) must leave every class slot free; see traffic_class_bind in queue.c.
subtest 'a reload that fails after the shared zone is attached keeps its slots free' => sub {
    my $busy = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0, Listen => 1)
        or die $!;
    my $s = start_server('classes-leak', workers => 1, classes => [qw(a b)]);
    $s->{listen_fault} = 1;
    $s->{class_rejected} = 1;   # only used if the later reload is refused

    $s->{classes} = [qw(a b c)];
    $s->{extra_locations} = 'listen 127.0.0.1:' . $busy->sockport . ';';
    my $mark = length read_file("$s->{root}/error.log");
    $s->{generation}++;
    write_file("$s->{root}/nginx.conf", config($s));
    kill 'HUP', $s->{pid};
    await(sub { substr(read_file("$s->{root}/error.log"), $mark)
                =~ /bind\(\) to 127\.0\.0\.1:\d+ failed \(\d+: (?:Address already in use|Unknown error)\)/ },
          'the provoked reload failure was not logged', 20);
    $s->{generation}--;
    is(request($s, '/status-a')->{headers}{'x-generation'}, $s->{generation},
       'the failed reload left the old configuration serving');

    $s->{extra_locations} = '';
    $s->{classes} = [qw(a b d)];
    ok(eval { reload_server($s, 1); 1 }, 'a later valid configuration still finds a free slot')
        or diag($@);
    stop_server($s);
};

subtest 'status reply with long class names and many namespaces stays bounded' => sub {
    skip_unless_trusted();
    my @long = map { ('c' x 31) . $_ } qw(a b c);   # three 32-byte names
    my $s = start_server('classes-budget', strict => 1, workers => 1,
                         extra_namespaces => 80, classes => \@long);
    my $r = request($s, '/status-a');
    is($r->{status}, 200, 'classes plus a cut namespace list is still a normal reply');
    cmp_ok(length $r->{content}, '<', 8192, 'the reply stays inside the 8 KiB reply buffer');
    my ($v, $c) = class_status($s);
    is_deeply([ sort keys %$c ], [ sort @long ], 'every class is reported ahead of the namespaces');
    ok(!$v->{namespaces_complete}, 'the cut is still flagged');
    cmp_ok(scalar @{ $v->{namespaces} }, '>=', 40, 'a useful part of the namespace list remains');
    stop_server($s);
};

subtest 'configuration and synchronous guards' => sub {
    my $s = start_server('configuration', background => 0);
    my $initial = status($s);
    is($initial->{queue}{size}, 0, 'empty queue with background disabled');
    is($initial->{queue}{max_size}, $s->{capacity}, 'status allocates its shared metrics zone');
    is($initial->{cache}{responses}{hit}, 0, 'no fabricated cache hit');
    for my $target ("$s->{cache}/missing", $s->{temp}, "$s->{root}/unknown") {
        my $text = config($s);
        $text =~ s{cache_purge_queue_status \Q$s->{cache}\E///;}{cache_purge_queue_status $target;};
        isnt(check_config($s, $text), 0, 'invalid cache path rejected');
        like(read_file("$s->{root}/config.log"),
             qr/\[emerg\].*cache_purge_queue_status: unknown cache path/,
             'configuration diagnostic');
    }
    for my $name (qw(background_queue legacy_status vary_aware)) {
        my $directive = "cache_purge_$name";
        my $text = config($s);
        $text =~ s/^\s*\Q$directive\E\s+\w+;\n//m;
        $text =~ s/http \{/http {\n    $directive on; $directive off;/;
        is(check_config($s, $text), 0, "$directive retains last-value-wins parsing")
            or diag(read_file("$s->{root}/config.log"));
        $text =~ s/\Q$directive\E on;/$directive invalid;/;
        isnt(check_config($s, $text), 0, "$directive rejects invalid value");
        like(read_file("$s->{root}/config.log"),
             qr/"\Q$directive\E" directive has invalid value "invalid", expected "on" or "off"/,
             'flag diagnostic identifies the directive and accepted values');
    }
    for my $batch (0, 64, 65) {
        my $text = config($s);
        $text =~ s/cache_purge_batch_size \d+;/cache_purge_batch_size $batch;/;
        my $rc = check_config($s, $text);
        if (!$batch) {
            isnt($rc, 0, 'zero batch limit rejected');
            like(read_file("$s->{root}/config.log"),
                 qr/\[emerg\].*cache_purge_batch_size must be greater than 0/,
                 'zero batch limit diagnostic');
        } else {
            is($rc, 0, 'positive batch limit accepted')
                or diag(read_file("$s->{root}/config.log"));
            my $log = read_file("$s->{root}/config.log");
            if ($batch > 64) {
                like($log, qr/\[warn\].*cache_purge_batch_size 65 exceeds 64, using 64/,
                     'batch limit clamped with a warning');
            } else {
                unlike($log, qr/cache_purge_batch_size.*exceeds/,
                       'maximum batch limit needs no warning');
            }
        }
    }
    for my $protocol (qw(proxy fastcgi scgi uwsgi)) {
        for my $rule ('PURGE purge_all from', 'PURGE from all 127.0.0.1') {
            my $text = config($s);
            $text =~ s!location /health \{!
                location = /invalid { ${protocol}_cache_purge $rule; }
                location /health {!;
            is(check_config($s, $text), 1 << 8,
               "$protocol rejects a malformed access list without a signal");
            like(read_file("$s->{root}/config.log"),
                 qr/missing address after "from"|invalid parameter .* after "all"/,
                 'access-list diagnostic names the invalid argument');
        }
    }
    my $prefix = warm($s);
    my $protected = fixture($s, '/cache/sync/keep', $prefix, "$s->{temp}/nested");
    my $normal = fixture($s, '/cache/sync/delete', $prefix);
    is(request($s, '/cache/sync*', 'PURGE')->{status}, 200, 'synchronous purge');
    ok(-e $protected && !-e $normal, 'synchronous path protection');
    is(status($s)->{cache}{files}{deleted}, 0, 'synchronous work excluded from metric');
    stop_server($s);
};

subtest 'capacity, duplicate tasks and reload ownership' => sub {
    my $s = start_server('reload', capacity => 1, throttle => '60s');
    my $prefix = warm($s);
    my $protected = fixture($s, '/cache/reload/keep', $prefix, "$s->{temp}/nested");
    my $normal = fixture($s, '/cache/reload/delete', $prefix);
    is(request($s, '/cache/reload*', 'PURGE')->{status}, 202, 'task queued');
    is(request($s, '/cache/reload*', 'PURGE')->{status}, 202, 'duplicate accepted at capacity');
    is(status($s, '/status-a/child')->{cache}{pending}{total}, 1, 'inherited endpoint');
    ok(status($s, '/status-b')->{queue}{full}, 'zone capacity visible from other cache');
    is(status($s, '/status-b')->{cache}{pending}{total}, 0, 'depth remains per path');
    is(status($s)->{cache}{requests}{deduplicated}, 1, 'duplicate counted once');
    $s->{resize_rejected} = 1;
    for my $size (2, 100000) {
        my $before = length read_file("$s->{root}/error.log");
        $s->{capacity} = $size;
        write_file("$s->{root}/nginx.conf", config($s));
        kill 'HUP', $s->{pid};
        await(sub {
            substr(read_file("$s->{root}/error.log"), $before)
                =~ /cache_purge_queue_size changes (?:from 1 to $size|the shared zone size)/;
        }, 'resize was accepted');
        is(status($s)->{queue}{max_size}, 1, 'failed reload retained old capacity');
    }
    $s->{capacity} = 1;
    my @old = read_file("$s->{root}/error.log") =~ /start worker process (\d+)/g;
    is(scalar @old, $workers, 'original worker generation identified');
    $s->{stopped} = \@old;
    kill 'STOP', @old;
    $s->{temp} = "$s->{cache}/new-custom-spool";
    reload_server($s);
    is(status($s)->{cache}{pending}{total}, 1, 'task still pending in new generation');
    ok(-e $normal && -e $protected, 'old generation did not finish the walk');
    kill 'CONT', @old;
    $s->{stopped} = [];
    await(sub {
        my $log = read_file("$s->{root}/error.log");
        !grep { $log !~ /worker process $_ exited with code 0/ } @old;
    }, 'old workers did not exit');
    $s->{throttle} = '10ms';
    reload_server($s);
    drain($s);
    ok(-e $protected && !-e $normal, 'new worker retained original protection');
    is(status($s)->{cache}{requests}{deduplicated}, 1, 'duplicate total survived reload');
    is(status($s)->{cache}{files}{deleted}, 1, 'completed walk recorded once');
    stop_server($s);

    $s = start_server('all', capacity => 2, throttle => '60s');
    is(request($s, '/all', 'PURGE')->{status}, 202, 'purge-all queued');
    is(status($s)->{cache}{pending}{full}, 1, 'one full-cache task is pending');
    is(request($s, '/all/other', 'PURGE')->{status}, 202,
       'equivalent purge-all coalesced');
    is(status($s)->{cache}{pending}{total}, 1, 'one pending purge-all');
    is(request($s, '/cache/*', 'PURGE')->{status}, 202,
       'wildcard remains a distinct task');
    is(status($s)->{cache}{pending}{total}, 2, 'both operation types retained');
    $s->{background} = 0;
    $s->{throttle} = '10ms';
    reload_server($s);
    drain($s);
    is(status($s)->{cache}{pending}{full}, 0, 'full-cache count clears after drain');
    stop_server($s);

    $s = start_server('disable', throttle => '60s');
    $prefix = warm($s);
    $normal = fixture($s, '/cache/disable/delete', $prefix);
    is(request($s, '/cache/disable*', 'PURGE')->{status}, 202, 'accepted before disable');
    $s->{background} = 0;
    $s->{throttle} = '10ms';
    reload_server($s);
    drain($s);
    ok(!-e $normal, 'accepted task drained after background disable');
    stop_server($s);
};

# A graceful shutdown commits the namespace state; a later start must reuse
# the epoch and the rule set.  Anything already invalidated has to stay
# unreachable, so the check runs once with a live entry and once with one
# that was invalidated before the restart.
subtest 'graceful restart keeps live generations and rejects stale ones' => sub {
    skip_unless_trusted();
    my $s = start_server('restart-state', workers => 1, strict => 1,
                             throttle => '60s');
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    ok(-e $marker, 'boot creates the namespace dirty marker');
    warm($s);
    await(sub { (request($s, '/cache/item')->{headers}{'x-cache'} || '') eq 'HIT' },
          'second entry did not warm');
    stop_server($s);
    ok(-e generation_state_path($s), 'shutdown committed the namespace state');
    ok(!-e $marker, 'graceful shutdown removes the dirty marker');

    my $live = start_server('restart-state', workers => 1, strict => 1,
                             throttle => '60s');
    ok(-e $marker, 'startup recreates the dirty marker');
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'graceful restart reuses the persisted epoch');
    is(request($live, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'an untouched entry survives a graceful restart');
    is(request($live, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the restored generation keeps matching');

    # Publish an invalidation and shut down without reading the key again:
    # a later GET would repopulate the new generation and hide a resurrection.
    is(request($live, '/cache/warm', 'PURGE')->{status}, 200,
       'invalidation is accepted before the second shutdown');
    stop_server($live);
    ok(-e generation_state_path($live), 'second shutdown committed the state');
    ok(!-e $marker, 'second shutdown removed the dirty marker');

    my $stale = start_server('restart-state', workers => 1, strict => 1,
                             throttle => '60s');
    is(namespace_view($stale, 'objects')->{epoch}, $epoch,
       'the second restart still reuses the epoch');
    is(request($stale, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'restart does not resurrect an invalidated entry');
    is(request($stale, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'restart still serves the entries that were never invalidated');
    stop_server($stale);
};

subtest 'daemon mode commits generation state at final master exit' => sub {
    skip_unless_trusted();
    my $s = start_server('daemon-state', workers => 1, strict => 1,
                         throttle => '60s', daemon => 1);
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    warm($s);
    await(sub { (request($s, '/cache/item')->{headers}{'x-cache'} || '') eq 'HIT' },
          'daemon-mode entry did not warm');
    stop_server($s);
    ok(-e generation_state_path($s), 'daemon-mode final exit commits state');
    ok(!-e $marker, 'daemon-mode final exit removes the dirty marker');
    unlike(read_file("$s->{root}/error.log"), qr/cannot join the shutdown watchdog/,
           'daemon master does not join a non-existent watchdog');

    my $live = start_server('daemon-state', workers => 1, strict => 1,
                            throttle => '60s', daemon => 1);
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'daemon-mode restart reuses the persisted epoch');
    is(request($live, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'daemon-mode restart keeps a live cache entry');
    stop_server($live);
};

subtest 'nginx -t and -T leave live namespace state untouched' => sub {
    skip_unless_trusted();
    my $s = start_server('state-check', workers => 1, strict => 1,
                         throttle => '60s');
    my $marker = running_marker_path($s);
    my $state = generation_state_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my @epochs = epoch_files($s);
    ok(-e $marker, 'the live master owns a dirty marker');
    ok(!-e $state, 'no snapshot exists before the first graceful shutdown');

    my @config_modes = (0);
    push @config_modes, 1 if nginx_version_number() >= 1009002;
    for my $dump (@config_modes) {
        my $name = $dump ? '-T' : '-t';
        is(check_config($s, config($s), $dump), 0, "$name accepts the live configuration")
            or diag(read_file("$s->{root}/config.log"));
        ok(-e $marker, "$name keeps the live dirty marker");
        is(namespace_view($s, 'objects')->{epoch}, $epoch,
           "$name leaves the live epoch unchanged");
        is_deeply([epoch_files($s)], \@epochs, "$name creates no epoch file");
        ok(!-e $state, "$name writes no namespace snapshot");
    }
    stop_server($s);
    ok(-e $state, 'the live master still commits its snapshot on shutdown');
    ok(!-e $marker, 'the live master removes its marker on shutdown');
};

subtest 'reload keeps the namespace and rejects zone identity changes' => sub {
    skip_unless_trusted();
    my $s = start_server('reload-state', workers => 1, strict => 1,
                         throttle => '60s');
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};

    reload_server($s, 1);
    ok(-e $marker, 'reload keeps the dirty marker');
    is(namespace_view($s, 'objects')->{epoch}, $epoch,
       'reload keeps the namespace epoch');

    $s->{expected_severe} = [
        qr/\[emerg\].*namespace "objects" changes shared memory size .*restart nginx/,
        qr/\[emerg\].*removing namespace shared zone .*requires a full restart/,
        qr/\[emerg\].*cache purge namespace zone identity changed; full restart required/,
    ];

    $s->{namespace_size} = '2m';
    ok(reload_refused($s, qr/\[emerg\].*namespace "objects" changes shared memory size/),
       'a size change is refused');
    $s->{namespace_size} = '1m';

    $s->{namespace_name} = 'renamed';
    ok(reload_refused($s, qr/\[emerg\].*removing namespace shared zone/),
       'a namespace rename is refused');
    $s->{namespace_name} = 'objects';

    $s->{extra_namespaces} = 1;
    ok(reload_refused($s, qr/\[emerg\].*cache purge namespace zone identity changed; full restart required/),
       'a new namespace zone is refused on reload');
    $s->{extra_namespaces} = 0;

    is(namespace_view($s, 'objects')->{epoch}, $epoch,
       'refused reloads leave the old epoch serving');
    ok(-e $marker, 'refused reloads leave the old marker in place');
    is(request($s, '/health')->{status}, 200, 'the old server still serves');
    stop_server($s);
};

subtest 'duplicate namespace state paths are rejected' => sub {
    skip_unless_trusted();
    my $s = start_server('duplicate-state', workers => 1, strict => 1,
                         throttle => '60s');
    my $text = config($s);
    my $duplicate = "cache_purge_namespace duplicate 128k $s->{root}/purge-state;";
    $text =~ s/(cache_purge_namespace [^\n]+purge-state;)/$1\n$duplicate/;
    isnt(check_config($s, $text), 0,
         'two namespaces must not share a state directory');
    stop_server($s);
};

subtest 'namespace rule-table exhaustion returns 507 and explicit refresh error' => sub {
    skip_unless_trusted();
    my $s = start_server('namespace-full', workers => 1, strict => 1,
                         namespace_size => ($^O eq 'darwin' ? '128k' : '64k'), throttle => '60s',
                         controlled_origin => 1);
    my $long = '/cache/' . ('f' x 2048);
    warm($s);

    my $purge = request($s, $long, 'PURGE');
    is($purge->{status}, 507, 'PURGE reports insufficient storage');
    is($purge->{headers}{'cache-purge-code'}, 'namespace_full',
       'PURGE identifies the full namespace');
    cmp_ok(namespace_view($s, 'objects')->{full}, '>', 0,
           'the namespace reports a zone-full event');
    like(read_file("$s->{root}/error.log"),
         qr/\[error\].*namespace "objects" rule table is full \(key length \d+, zone \d+ bytes\); all cache entries were invalidated; increase cache_purge_namespace and restart nginx/,
         'the full namespace is logged with key and zone sizes');

    my $last;
    my $warmed = eval {
        await(sub {
            $last = request($s, $long);
            ($last->{headers}{'x-cache'} || '') eq 'HIT';
        }, 'the long replacement entry did not warm');
        1;
    };
    unless ($warmed) {
        my $error = $@;
        diag('long replacement response: ' . JSON::PP::encode_json($last)) if $last;
        my @lines = split /\n/, read_file("$s->{root}/error.log");
        splice @lines, 0, @lines - 20 if @lines > 20;
        diag("error.log tail:\n" . join("\n", @lines));
        die $error;
    }

    write_file("$s->{root}/version", '2');
    my $refresh = request($s, '/refresh', 'REFRESH',
                          { 'X-Refresh-Key' => $long });
    is($refresh->{status}, 507, 'REFRESH reports insufficient storage');
    is($refresh->{headers}{'cache-purge-code'}, 'refresh_namespace_full',
       'REFRESH identifies the full namespace');
    my $body = decode_json($refresh->{content});
    is($body->{code}, 'refresh_namespace_full', 'refresh code matches the header');
    ok(!$body->{scan_complete}, 'refresh scan is explicitly incomplete');
    ok(!$body->{complete}, 'refresh is explicitly incomplete');
    ok(!$body->{timed_out}, 'refresh did not time out');
    ok($body->{scan_error}, 'refresh reports a scan error');
    ok($body->{namespace_reset}, 'refresh reports the namespace reset');
    is($body->{undispatched}, 0, 'no probes are left undispatched');
    is($body->{next_cursor}, '0' x 32, 'the cursor does not advance');
    is_deeply($body->{results}, [], 'the reset page returns no entry results');
    is($body->{error},
       'cache purge namespace "objects" rule table is full; all cache entries were invalidated; increase cache_purge_namespace and restart',
       'refresh carries the operator-facing error');

    # The slab allocator reports its own low-level failure before the module
    # converts it into the explicit 507 contract above.
    $s->{expected_severe} = [qr/\[crit\].*ngx_slab_alloc\(\) failed: no memory/];
    stop_server($s);

    my $restarted = start_server('namespace-full', workers => 1, strict => 1,
                                 namespace_size => '1m', throttle => '60s');
    is(request($restarted, $long, 'PURGE')->{status}, 200,
       'a larger namespace accepts the invalidation after restart');
    # The same root keeps the previous generation's slab diagnostics.
    $restarted->{expected_severe} = [qr/\[crit\].*ngx_slab_alloc\(\) failed: no memory/];
    stop_server($restarted);
};

subtest 'an oversized persisted snapshot keeps serving with everything invalidated' => sub {
    skip_unless_trusted();
    my $s = start_server('state-too-large', workers => 1, strict => 1,
                         throttle => '60s');
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my $long = '/cache/' . ('r' x 2048);
    is(request($s, $long, 'PURGE')->{status}, 200,
       'the large rule fits the initial namespace');
    stop_server($s);
    ok(-e generation_state_path($s), 'the large rule was persisted');

    my $again = start_server('state-too-large', workers => 1, strict => 1,
                             namespace_size => ($^O eq 'darwin' ? '128k' : '64k'),
                             throttle => '60s',
                             expected_severe => [
                                 qr/\[alert\].*persisted rules do not fit/]);
    like(read_file("$again->{root}/error.log"),
         qr/\[alert\].*namespace "objects" persisted rules do not fit its \d+ byte shared zone.*all cache entries were invalidated and the epoch rotated/,
         'startup keeps serving with an explicit size diagnostic');
    my $view = namespace_view($again, 'objects');
    ok(!exists $view->{persistence}, 'persistence stays active');
    isnt($view->{epoch}, $epoch, 'the epoch rotated instead of reusing the failed one');
    is($view->{baseline}, $view->{serial},
       'the rule set was reset, which invalidates every entry');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the cached entry was invalidated instead of being restored');
    ok(-e generation_state_path($again), 'the previous snapshot is kept');
    ok(-e running_marker_path($again), 'the boot creates its dirty marker');
    stop_server($again);
};

# The dirty marker is created at boot, so a killed master always leaves one
# behind.  The next start must rotate the epoch, not trust the snapshot.
subtest 'an unclean shutdown rotates the epoch' => sub {
    skip_unless_trusted();
    my $s = start_server('restart-unclean', workers => 1, strict => 1,
                         throttle => '60s');
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    ok(-e $marker, 'boot creates the dirty marker');
    warm($s);

    # Commit a snapshot first.  A later crash must not restore this snapshot:
    # it predates the invalidation below.  Without this step the test would
    # pass even if running_exists() failed to see the dirty marker, because a
    # missing snapshot also forces a new epoch.
    stop_server($s);
    ok(-e generation_state_path($s),
       'graceful shutdown commits the namespace state');
    ok(!-e $marker, 'graceful shutdown removes the dirty marker');

    my $live = start_server('restart-unclean', workers => 1, strict => 1,
                            throttle => '60s');
    ok(-e $marker, 'the restarted master recreates the dirty marker');
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'the restarted master reuses the committed epoch');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the committed entry is still cached after restart');
    is(request($live, '/cache/warm', 'PURGE')->{status}, 200,
       'the invalidation is accepted before the kill');
    my $live_epoch = namespace_view($live, 'objects')->{epoch};

    kill 'KILL', -$live->{pid};
    waitpid($live->{pid}, 0);
    delete $live->{pid};
    stop_origin($live);
    ok(-e $marker, 'a killed run leaves its marker behind');

    my $again = start_server('restart-unclean', workers => 1, strict => 1,
                             throttle => '60s');
    ok(-e $marker, 'the next boot recreates the dirty marker');
    isnt(namespace_view($again, 'objects')->{epoch}, $live_epoch,
         'the next boot rotates the epoch');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the rotated epoch does not resurrect an invalidated entry');
    stop_server($again);
};

subtest 'SIGQUIT after daemon-mode reload persists state before a forced master kill' => sub {
    skip_unless_trusted();
    my $s = start_server('restart-sigterm', workers => 1, strict => 1,
                         throttle => '60s');
    my $marker = running_marker_path($s);
    my $state = generation_state_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my $pid = $s->{pid};
    my ($worker, $mark);
    my $early;

    warm($s);
    $s->{daemon} = 1;
    reload_server($s, 1);
    ($worker) = live_workers($s);
    ok($worker, 'the off-to-on reload has a worker to keep draining');
    kill 'STOP', $worker or die "cannot pause worker $worker: $!";
    $s->{stopped} = [$worker];
    $mark = -f "$s->{root}/error.log"
        ? length read_file("$s->{root}/error.log") : 0;
    ok(kill('QUIT', $pid), 'SIGQUIT reaches the reloaded master');

    # The paused worker keeps the master alive.  The watchdog, rather than
    # exit_master, must therefore commit the snapshot and clear the marker.
    # The watchdog polls every 100ms and the publication syncs several
    # files, so a slow runner needs more than half a second; the wait matches
    # the watchdog's own budget, and the paused worker cannot let the master
    # exit and take the credit in the meantime.
    $early = eval {
        await(sub { -f $state && !-e $marker },
              'SIGQUIT did not persist state before master exit', 5);
        1;
    };
    # The watchdog's own budget is spent on its retries; its log lines tell a
    # spent budget from a commit that was merely slow.
    ok($early, 'the reloaded watchdog commits state while workers drain')
        or diag($@, substr(read_file("$s->{root}/error.log"), $mark));
    # A dead child of this test is a zombie, and kill 0 still succeeds on it.
    ok(pid_running($pid), 'the master is still alive before the forced kill');
    ok(-f $state, 'the snapshot exists before SIGKILL');
    ok(!-e $marker, 'the dirty marker is removed before SIGKILL');

    kill 'KILL', -$pid;
    is(waitpid($pid, 0), $pid, 'the forced master exit is reaped');
    $s->{stopped} = [];
    delete $s->{pid};
    stop_origin($s);
    write_file("$s->{root}/error.log", '');

    my $restarted = start_server('restart-sigterm', workers => 1, strict => 1,
                                 throttle => '60s');
    is(namespace_view($restarted, 'objects')->{epoch}, $epoch,
       'off-to-on reload, SIGQUIT and SIGKILL preserve the epoch');
    is(request($restarted, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the pre-shutdown cache entry remains reachable');
    stop_server($restarted);
};

subtest 'failed early snapshot leaves the dirty marker and rotates the epoch' => sub {
    skip_unless_trusted();
    my $s = start_server('restart-persist-failure', workers => 1, strict => 1,
                         throttle => '60s');
    my $marker = running_marker_path($s);
    my $state = generation_state_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my ($worker, $pid, $mark, $failed, $alive, $pending);
    my $before_hooks = 0;

    warm($s);
    stop_server($s);
    ok(-f $state, 'the initial graceful shutdown writes a snapshot');

    $s = start_server('restart-persist-failure', workers => 1, strict => 1,
                      throttle => '60s', controlled_origin => 1);
    is(namespace_view($s, 'objects')->{epoch}, $epoch,
       'the second boot starts from the committed epoch');

    # A directory at the atomic rename destination fails even for root.
    rename $state, "$state.saved" or die "cannot save snapshot: $!";
    make_path($state);

    # Stop the worker only after its cache miss reaches the blocked origin.
    # It is then in upstream I/O, not at an arbitrary point that might hold
    # the namespace shared-memory mutex needed by the shutdown watchdog.
    write_file("$s->{root}/get-block", '');
    write_file("$s->{root}/get-block-version", '1');
    $pending = pending_request($s, '/cache/snapshot-failure-probe', 'GET');
    await(sub { -f "$s->{root}/get-started" },
          'the cache miss did not reach the blocked origin', 5);

    ($worker) = live_workers($s);
    ok($worker, 'the failing-persist master has a worker to pause');
    kill 'STOP', $worker or die "cannot pause worker $worker: $!";
    $s->{stopped} = [$worker];
    $pid = $s->{pid};
    $mark = length read_file("$s->{root}/error.log");
    ok(kill('TERM', $pid), 'SIGTERM starts the failing early persist');
    $failed = eval {
        await(sub {
            my $slice = substr(read_file("$s->{root}/error.log"), $mark);
            my $line = index($slice, 'ngx_cache_purge: cannot replace');
            return 0 if $line < 0;
            # The final snapshot writes the same line from the exit hooks,
            # but only after the master's "exit" notice: being alive at that
            # moment proves nothing.  The watchdog's line has no such notice
            # in front of it.
            $before_hooks =
                substr($slice, 0, $line) !~ /\[notice\] \Q$pid\E#\d+: exit$/m;
            $alive = pid_running($pid);
            1;
        }, 'the early snapshot failure was not attempted', 5);
        1;
    };
    ok($failed && $before_hooks,
       'the watchdog observes the snapshot rename failure before the exit hooks')
        or diag($@);
    ok($alive, 'the master is still alive at that moment');
    ok(-e $marker, 'a failed snapshot leaves the dirty marker in place');

    kill 'KILL', -$pid;
    is(waitpid($pid, 0), $pid, 'the failed-persist master is reaped');
    $s->{stopped} = [];
    close $pending;
    delete $s->{pid};
    stop_origin($s);
    rmdir $state or die "cannot remove the rename obstacle: $!";
    rename "$state.saved", $state or die "cannot restore snapshot: $!";
    write_file("$s->{root}/error.log", '');

    my $restarted = start_server('restart-persist-failure', workers => 1,
                                 strict => 1, throttle => '60s');
    isnt(namespace_view($restarted, 'objects')->{epoch}, $epoch,
         'the dirty marker rotates the epoch after a failed early snapshot');
    is(request($restarted, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the safe fallback does not trust the pre-shutdown cache entry');
    stop_server($restarted);
};

# A symbolic link at the snapshot path must be rejected even when its target
# is a regular snapshot file; recovery never follows links.
subtest 'a symbolic link at the snapshot name is not restored' => sub {
    skip_unless_trusted();
    my $s = start_server('state-link', workers => 1, strict => 1,
                         throttle => '60s');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);

    my $state = generation_state_path($s);
    ok(-f $state, 'graceful shutdown committed a regular snapshot');
    rename $state, "$state.real" or die "cannot move snapshot: $!";
    symlink "$state.real", $state or die "cannot link snapshot: $!";
    write_file("$s->{root}/error.log", '');

    my $again = start_server('state-link', workers => 1, strict => 1,
                             throttle => '60s');
    isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
         'a linked snapshot is ignored and the epoch rotates');
    like(read_file("$again->{root}/error.log"),
         qr/\[alert\].*is a symbolic link; ignoring it and rotating the epoch of namespace "objects"/,
         'the ignored link is reported');
    $again->{expected_severe} = [
        qr/\[alert\].*is a symbolic link; ignoring it and rotating the epoch of namespace "objects"/,
    ];
    stop_server($again);
    ok(-f $state && !-l $state,
       'the next snapshot replaces the link with a regular file');
};

# open() of a FIFO blocks until a peer appears; a FIFO planted at the snapshot
# name must be rejected without hanging the master.
subtest 'a FIFO at the snapshot name does not block startup' => sub {
    skip_unless_trusted();
    my $s = start_server('state-fifo', workers => 1, strict => 1,
                         throttle => '60s');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);

    my $state = generation_state_path($s);
    ok(-f $state, 'graceful shutdown committed a regular snapshot');
    unlink $state or die "cannot remove snapshot: $!";
    POSIX::mkfifo($state, 0600) or die "cannot create fifo: $!";

    my $again = start_server('state-fifo', workers => 1, strict => 1,
                             throttle => '60s');
    isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
         'a FIFO is not a snapshot and the epoch rotates');
    stop_server($again);
    ok(-f $state, 'the next snapshot replaces the FIFO with a regular file');
};

# The lock is created in a directory that other users may be able to reach, so
# a link at its name must not redirect the open or the lock.
subtest 'a symbolic link at the lock name runs non-persistent' => sub {
    skip_unless_trusted();
    my $dir = "$base/state-lock/purge-state";
    make_path($dir);
    chmod 0700, $dir or die "cannot restrict the state directory: $!";
    write_file("$base/state-lock/victim", 'keep');
    symlink "$base/state-lock/victim", "$dir/.lock"
        or die "cannot link the lock: $!";

    my $s = start_server('state-lock', workers => 1, strict => 1,
                         throttle => '60s');
    like(read_file("$s->{root}/error.log"),
         qr/\[warn\].*cannot open namespace lock/,
         'startup warns about the link at the lock name');
    is(namespace_view($s, 'objects')->{persistence}, 'degraded',
       'the linked lock runs the namespace non-persistent');
    is(request($s, '/cache/warm')->{status}, 200,
       'the namespace keeps serving');
    stop_server($s);
    is(read_file("$base/state-lock/victim"), 'keep',
       'the link target is untouched');
};

# The master persists and trusts this directory, so it must not be writable by
# anyone else and nginx must not hand it to the worker user.  A violation
# demotes the namespace to non-persistent with a visible warning instead of
# stopping nginx.
subtest 'a state directory writable by others runs non-persistent' => sub {
    skip_unless_trusted();
    my $dir = "$base/state-open/purge-state";
    make_path($dir);
    chmod 0777, $dir or die "cannot open the state directory: $!";

    my $s = start_server('state-open', workers => 1, strict => 1,
                         throttle => '60s');
    like(read_file("$s->{root}/error.log"),
         qr/\[warn\].*state directory ".*purge-state" of namespace "objects" must be owned by the user running the nginx master/,
         'startup names the unsafe state directory');
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'degraded', 'the namespace runs degraded');
    is($view->{degraded_reason}, 'state-directory', 'the directory is the reason');
    ok(defined $view->{mutation_in_progress} && !$view->{mutation_in_progress},
       'a truly degraded namespace still carries the evidence counters');
    ok(-f lineage_path($s),
       'the degraded boot poisons the trusted lineage record');
    ok(!-e running_marker_path($s),
       'the degraded boot writes nothing into the untrusted directory');
    ok(!-e "$s->{root}/purge-state/.lock", 'no state lock is taken');
    ok(!-e generation_state_path($s), 'no snapshot is written');
    warm($s);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'caching keeps working in memory');

    reload_server($s);
    my $reloaded = namespace_view($s, 'objects');
    is($reloaded->{persistence}, 'degraded', 'reload keeps the degraded mode');
    is($reloaded->{degraded_reason}, 'state-directory',
       'reload keeps the degraded reason');
    is($reloaded->{epoch}, $view->{epoch}, 'reload keeps the in-memory epoch');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'caching keeps working across the reload');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'invalidation keeps working across the reload');

    stop_server($s);
    ok(-f lineage_path($s), 'the degraded shutdown keeps the lineage poisoned');
    ok(!-e generation_state_path($s), 'shutdown writes no snapshot');
    is_deeply([epoch_files($s)], [], 'shutdown writes no epoch marker');
};

subtest 'state files and epoch markers are owner-only' => sub {
    skip_unless_trusted();
    my $s = start_server('state-file-modes', workers => 1, strict => 1,
                         throttle => '60s');
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'fixture records an invalidation');
    my $dir = dirname(generation_state_path($s));
    stop_server($s);

    my @files = grep { -f } glob("$dir/*"), glob("$dir/.lock");
    ok(@files >= 2, 'the state directory holds the snapshot and an epoch marker');
    for my $file (@files) {
        is(sprintf('%04o', (stat($file))[2] & 07777), '0600',
           "$file is not readable by group or others");
    }
    ok(-f generation_state_path($s), 'the snapshot is among the checked files');
};

subtest 'state directory mode checks group and other writes independently' => sub {
    skip_unless_trusted();
    for my $case ([0770, 'group'], [0702, 'other']) {
        my ($mode, $label) = @$case;
        my $name = "state-mode-$label";
        my $dir = "$base/$name/purge-state";
        make_path($dir);
        chmod $mode, $dir or die "cannot set state directory mode: $!";

        my $s = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
        like(read_file("$s->{root}/error.log"),
             qr/\[warn\].*state directory ".*purge-state" of namespace "objects" must be owned by the user running the nginx master/,
             "a directory writable by $label is demoted");
        is(namespace_view($s, 'objects')->{persistence}, 'degraded',
           "a directory writable by $label runs non-persistent");
        ok(-f lineage_path($s),
           "a directory writable by $label poisons the trusted lineage record");
        is(request($s, '/cache/warm')->{status}, 200,
           "a directory writable by $label keeps serving");
        stop_server($s);
    }

    my $name = 'state-mode-readable';
    my $dir = "$base/$name/purge-state";
    make_path($dir);
    chmod 0755, $dir or die "cannot set readable state directory mode: $!";

    my $s = start_server($name, workers => 1, strict => 1,
                         throttle => '60s');
    unlike(read_file("$s->{root}/error.log"),
           qr/state directory .*must be owned/,
           'read and search permission for group and others are allowed');
    stop_server($s);
    ok(-f generation_state_path($s),
       'the master persists state in a non-group-writable 0755 directory');
};

subtest 'state directory ownership is enforced' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires root and a distinct nobody account' unless $> == 0;

    my @nobody = getpwnam('nobody');
    plan skip_all => 'the nobody account is unavailable'
        unless @nobody && defined $nobody[2] && defined $nobody[3]
               && $nobody[2] != 0;

    my ($uid, $gid) = @nobody[2, 3];
    my $probe = "$base/state-owner-probe";
    make_path($probe);
    plan skip_all => 'the test environment does not permit chown'
        unless chown($uid, $gid, $probe) == 1;

    my $name = 'state-owner';
    my $dir = "$base/$name/purge-state";
    make_path($dir);
    chmod 0700, $dir or die "cannot restrict state directory: $!";
    chown $uid, $gid, $dir
        or die "cannot transfer state directory ownership: $!";

    my $s = start_server($name, workers => 1, strict => 1,
                         throttle => '60s');
    like(read_file("$s->{root}/error.log"),
         qr/\[warn\].*state directory ".*purge-state" of namespace "objects" must be owned by the user running the nginx master/,
         'a foreign-owned directory is demoted');
    is(namespace_view($s, 'objects')->{persistence}, 'degraded',
       'the foreign-owned directory runs non-persistent');
    ok(-f lineage_path($s),
       'the degraded boot poisons the trusted lineage record');
    stop_server($s);
};

subtest 'a FIFO at the namespace lock name is rejected without blocking' => sub {
    skip_unless_trusted();
    {
        my $name = 'state-lock-fifo';
        my $dir = "$base/$name/purge-state";
        make_path($dir);
        chmod(0700, $dir)
            or die "cannot set lock directory mode: $!";
        POSIX::mkfifo("$dir/.lock", 0600)
            or die "cannot create lock fifo: $!";

        my $started = time;
        my %options = (workers => 1, strict => 1, throttle => '60s');
        my $s = start_server($name, %options);

        cmp_ok(time - $started, '<', 5,
               'a FIFO lock is bypassed without waiting for a peer');
        like(read_file("$s->{root}/error.log"),
             qr/\[warn\].*(?:cannot open namespace lock|namespace lock .* is not a regular file)/,
             'the non-regular lock demotes the namespace');
        is(namespace_view($s, 'objects')->{persistence}, 'degraded',
           'the FIFO lock runs the namespace non-persistent');
        ok(-f lineage_path($s),
           'the degraded boot poisons the trusted lineage record');
        ok(-p "$dir/.lock",
           'the lock FIFO remains a FIFO after the degraded startup');
        stop_server($s);
    }
};

subtest 'invalid persisted snapshots rotate the namespace epoch' => sub {
    skip_unless_trusted();
    for my $kind (qw(checksum truncated version)) {
        my $name = "snapshot-invalid-$kind";
        my $s = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
        warm($s);
        is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
           "$kind fixture records an invalidation");
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);

        my $state = generation_state_path($s);
        ok(-f $state, "$kind fixture has a persisted snapshot");
        my $snapshot = read_file($state);
        cmp_ok(length($snapshot), '>', 64,
               "$kind fixture contains a complete header and payload");

        if ($kind eq 'checksum') {
            substr($snapshot, -1, 1) =
                chr(ord(substr($snapshot, -1, 1)) ^ 0x01);
        } elsif ($kind eq 'truncated') {
            $snapshot = substr($snapshot, 0, 20);
        } else {
            # The low byte of the big-endian version field is at offset 7.
            substr($snapshot, 7, 1) =
                chr(ord(substr($snapshot, 7, 1)) ^ 0x01);
        }
        write_file($state, $snapshot);

        my $again = start_server($name, workers => 1, strict => 1,
                                 throttle => '60s');
        isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
             "$kind snapshot is rejected and the epoch rotates");
        is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
           "$kind snapshot cannot restore an invalidated cache entry");
        stop_server($again);
    }
};
# When the master and its workers share one UID, no owner/mode check can
# tell who wrote a state file; the namespace must never restore or persist
# snapshots, it runs with an in-memory epoch instead.  Service continuity
# comes first: caching and invalidation keep working, only durability is lost.
subtest 'same-UID master and workers run non-persistent' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %options = (workers => 1, strict => 1, throttle => '60s',
                   worker_user => 'root',
                   expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    my $s = start_server('same-uid', %options);
    like(read_file("$s->{root}/error.log"),
         qr/\[alert\].*master and worker processes run as the same user \(uid 0\)/,
         'startup reports the lost trust boundary');
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'degraded', 'the namespace runs degraded');
    is($view->{degraded_reason}, 'same-uid', 'same-UID is the reason');
    ok(!-e "$s->{root}/purge-state/.lock", 'no state lock is taken');
    ok(-f lineage_path($s),
       'the degraded boot poisons the trusted lineage record');
    ok(!-e running_marker_path($s),
       'the degraded boot leaves no marker in the untrusted directory');
    ok(!-e generation_state_path($s), 'no snapshot is written');
    warm($s);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'caching keeps working in memory');

    # A reload re-evaluates nothing: mode, reason and epoch are inherited.
    reload_server($s);
    my $reloaded = namespace_view($s, 'objects');
    is($reloaded->{persistence}, 'degraded', 'reload keeps the degraded mode');
    is($reloaded->{degraded_reason}, 'same-uid', 'reload keeps the reason');
    is($reloaded->{epoch}, $view->{epoch}, 'reload keeps the in-memory epoch');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'caching keeps working across the reload');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'invalidation keeps working across the reload');

    stop_server($s);
    ok(-f lineage_path($s), 'the degraded shutdown keeps the lineage poisoned');
    ok(!-e generation_state_path($s), 'shutdown persists no snapshot');

    my $again = start_server('same-uid', %options);
    isnt(namespace_view($again, 'objects')->{epoch}, $view->{epoch},
         'a restart rotates the epoch instead of reusing it');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'cached entries of the previous run stay unreachable');
    stop_server($again);
};

# A snapshot written by a trusted run must not come back to life after a
# degraded run: the degraded boot dirties the namespace, so the next trusted
# start rotates instead of restoring, and invalidated entries stay dead.
subtest 'a degraded run never resurrects a previous clean snapshot' => sub {
    skip_unless_trusted();

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('uid-snapshot', %trusted);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    ok(-e running_marker_path($s), 'the trusted boot creates the dirty marker');
    stop_server($s);
    ok(-e generation_state_path($s), 'the trusted run committed a snapshot');
    ok(-f lineage_path($s), 'the trusted shutdown commits the lineage record');
    ok(!-e running_marker_path($s),
       'the trusted shutdown claims the snapshot clean');

    my $u = start_server('uid-snapshot', %trusted, worker_user => 'root',
                         expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    my $view = namespace_view($u, 'objects');
    is($view->{persistence}, 'degraded', 'the same-UID run runs degraded');
    isnt($view->{epoch}, $epoch, 'the persisted epoch is not reused');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 200,
       'new invalidation activity happens during the degraded run');
    ok(-f lineage_path($u),
       'the degraded boot poisons the trusted lineage record');
    ok(!-e running_marker_path($u),
       'the degraded boot writes nothing into the state directory');
    stop_server($u);
    ok(-f lineage_path($u),
       'the degraded shutdown keeps the lineage poisoned');
    ok(-e generation_state_path($u),
       'the degraded run never rewrites the snapshot');

    my $t = start_server('uid-snapshot', %trusted,
                         expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    my $back = namespace_view($t, 'objects');
    ok(!exists $back->{persistence}, 'the trusted run serves with persistence');
    isnt($back->{epoch}, $epoch,
         'the trusted restart rotates instead of restoring the stale snapshot');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the cached object of the old epoch is not resurrected');
    like(read_file("$t->{root}/error.log"),
         qr/\[warn\].*refusing to restore the persisted state.*restore lease.*lineage record does not match/s,
         'the trusted restart names the lineage refusal');
    stop_server($t);
};

# Adversarial: whoever made the directory untrusted can delete or replace
# anything INSIDE it.  Restoration must not depend on in-directory
# evidence: the trusted lineage record outside the directory decides, and
# it stays poisoned.
subtest 'a degraded run stays unrecoverable when the marker is deleted or replaced' => sub {
    skip_unless_trusted();

    for my $attack ([qw(delete)], [qw(replace)]) {
        my ($kind) = @$attack;
        my %trusted = (workers => 1, strict => 1, throttle => '60s');
        my $s = start_server("uid-attack-$kind", %trusted);
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);

        my $u = start_server("uid-attack-$kind", %trusted, worker_user => 'root',
                             expected_severe => [ qr/\[alert\].*run as the same user/ ]);
        is(namespace_view($u, 'objects')->{persistence}, 'degraded',
           "$kind: the degraded run serves");
        is(request($u, '/cache/warm', 'PURGE')->{status}, 200,
           "$kind: the degraded run records an invalidation");
        stop_server($u);
        ok(-f lineage_path($u), "$kind: the lineage record is poisoned");

        # The attacker erases or forges the in-directory evidence.
        if ($kind eq 'delete') {
            unlink running_marker_path($u);
            ok(!-e running_marker_path($u), "$kind: the marker is gone");
        } else {
            write_file(running_marker_path($u), 'planted clean claim');
            ok(-e running_marker_path($u), "$kind: the marker is replaced");
        }

        my $t = start_server("uid-attack-$kind", %trusted,
                             expected_severe => [ qr/\[alert\].*run as the same user/ ]);
        my $back = namespace_view($t, 'objects');
        isnt($back->{epoch}, $epoch,
             "$kind: the old epoch is not reused");
        is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
             "$kind: the old cached object never becomes a HIT");
        stop_server($t);
    }
};

# Operator recovery: deleting the state (or pointing the directive at a new
# path) is the explicit reset boundary.  After it, warm restarts work again.
subtest 'operator state reset re-enables warm restarts' => sub {
    skip_unless_trusted();

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('uid-reset', %trusted);
    warm($s);
    stop_server($s);

    my $u = start_server('uid-reset', %trusted, worker_user => 'root',
                         expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    is(request($u, '/cache/warm', 'PURGE')->{status}, 200,
       'the degraded run records an invalidation');
    stop_server($u);

    # The operator resets the state directory and the lineage record.
    unlink glob("$u->{root}/purge-state/*");
    unlink "$u->{root}/purge-state/.lock", lineage_path($u);

    my $t = start_server('uid-reset', %trusted,
                         expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the reset run starts cold');
    warm($t);
    my $epoch = namespace_view($t, 'objects')->{epoch};
    stop_server($t);

    my $w = start_server('uid-reset', %trusted,
                         expected_severe => [ qr/\[alert\].*run as the same user/ ]);
    is(namespace_view($w, 'objects')->{epoch}, $epoch,
       'a rebuilt lineage record restores warm restarts');
    is(request($w, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the cached object survives the restart again');
    stop_server($w);
};

# getrandom(2) fails hard: the master cannot mint a safe new epoch, so the
# namespace cache must be disabled for the run and every request must pass
# through to the origin without reading or writing the cache.
subtest 'unavailable entropy disables the namespace cache and passes through' => sub {
    skip_unless_trusted();
    my $preload = "$base/entropy-fail.so";
    my $source = "$base/entropy-fail.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    (void) buf;
    (void) buflen;
    (void) flags;
    errno = EPERM;
    return -1;
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $preload) == 0 or die 'cannot compile the entropy failure preload';

    my $s = start_server('entropy-bypass', workers => 1, strict => 1,
                         throttle => '60s', ld_preload => $preload,
                         expected_severe => [
                             qr/\[alert\].*cannot obtain random bytes from the operating system/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);

    my $log = read_file("$s->{root}/error.log");
    like($log, qr/\[alert\].*cannot obtain random bytes from the operating system/,
         'startup reports the entropy failure explicitly');
    like($log, qr/\[alert\].*namespace "objects": no safe cache epoch can be established/,
         'startup names the affected namespace');
    like($log, qr/\[alert\].*cache is disabled and requests pass through without caching/,
         'startup announces the cache-disabled pass-through');

    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'disabled', 'status exposes the disabled persistence');
    is($view->{degraded_reason}, 'no-entropy', 'status names the entropy reason');
    ok(defined $view->{mutation_in_progress} && !$view->{mutation_in_progress},
       'a disabled namespace still carries the evidence counters');

    for my $round (1, 2) {
        my $r = request($s, '/cache/warm');
        is($r->{status}, 200, "origin answers while the cache is disabled (round $round)");
        is($r->{content}, 'cache fixture warm', "response body reaches the client (round $round)");
        is($r->{headers}{'x-cache'}, 'BYPASS', "nothing is served from the cache (round $round)");
    }

    my @cached = glob("$s->{cache}/*/*");
    is(scalar @cached, 0, 'no cache entry is written while the cache is disabled');

    my $purge = request($s, '/cache/warm', 'PURGE');
    is($purge->{status}, 500, 'purge is refused while the cache is disabled');
    like($purge->{content}, qr/cache_unavailable/, 'purge names the unavailable cache');
    my $refresh = request($s, '/refresh', 'REFRESH', { 'X-Refresh-Key' => 'host:/warm' });
    is($refresh->{status}, 500, 'refresh is refused while the cache is disabled');

    ok(!-d "$s->{root}/purge-state",
       'the state directory is never created, locks and markers included');

    # Reload re-evaluates nothing: the cache stays disabled and untouched.
    reload_server($s);
    my $reloaded = namespace_view($s, 'objects');
    is($reloaded->{persistence}, 'disabled', 'reload keeps the cache disabled');
    is($reloaded->{degraded_reason}, 'no-entropy', 'reload keeps the reason');
    my $r = request($s, '/cache/warm');
    is($r->{headers}{'x-cache'}, 'BYPASS', 'requests keep passing through');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 500,
       'purge stays refused across the reload');

    stop_server($s);
    ok(!-d "$s->{root}/purge-state",
       'shutdown writes no snapshot, marker, epoch or lock');
};

# The OS CSPRNG can fail after the very first draw.  Every epoch candidate
# must be prepared before anything touches the state directory, so a
# transient failure disables the run without leaving a single artifact.
# Both subtests share the preload.  The root-only one also runs where the
# trusted deployment cannot be set up, so it is built outside that gate.
sub entropy_fault_preload {
    my $preload = "$base/entropy-transient.so";
    my $source = "$base/entropy-transient.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/types.h>
static ssize_t (*real_fn)(void *, size_t, unsigned int);
static long allowed = -1;
static long seen;
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    /* The module draws epochs as 8-byte buffers with GRND_NONBLOCK;
     * other callers keep working so the failure is precisely targeted. */
    if (buflen == 8 && flags == 1) {
        if (allowed < 0) {
            const char *e = getenv("GETRANDOM_FAIL_AFTER");
            allowed = e ? strtol(e, NULL, 10) : 1;
            if (allowed < 0) { allowed = 0; }
        }
        if (++seen > allowed) { errno = EPERM; return -1; }
    }
    if (real_fn == NULL) { real_fn = dlsym(RTLD_NEXT, "getrandom"); }
    return real_fn(buf, buflen, flags);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $preload, '-ldl') == 0
        or die 'cannot compile the transient entropy preload';
    return $preload;
}

subtest 'entropy failing after the first draw disables the trusted boot before any state write' => sub {
    skip_unless_trusted();
    my $preload = entropy_fault_preload();

    my %env = (ld_preload => $preload, env => { GETRANDOM_FAIL_AFTER => 1 });

    my $s = start_server('entropy-transient', workers => 1, strict => 1,
                         throttle => '60s', %env,
                         expected_severe => [
                             qr/\[alert\].*cannot obtain random bytes/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'disabled', 'the trusted boot ends disabled');
    is($view->{degraded_reason}, 'no-entropy', 'the transient failure is the reason');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'service continues with the cache disabled');
    ok(!-d "$s->{root}/purge-state",
       'the state directory is never created');
    ok(!-e lineage_path($s), 'the lineage record is never created');
    stop_server($s);
};

subtest 'entropy failing after the first draw disables the same-UID boot before any state write' => sub {
    plan skip_all => 'requires root' unless $> == 0;
    my $preload = entropy_fault_preload();
    my %env = (ld_preload => $preload, env => { GETRANDOM_FAIL_AFTER => 1 });
    my $u = start_server('entropy-transient-uid', workers => 1, strict => 1,
                         throttle => '60s', %env, worker_user => 'root',
                         ld_preload => $preload,
                         env => { GETRANDOM_FAIL_AFTER => 1 },
                         expected_severe => [
                             qr/\[alert\].*cannot obtain random bytes/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    my $uid_view = namespace_view($u, 'objects');
    is($uid_view->{persistence}, 'disabled',
       'the same-UID boot ends disabled when the spare draw fails');
    is($uid_view->{degraded_reason}, 'no-entropy', 'the reason survives the same-UID path');
    ok(!-d "$u->{root}/purge-state",
       'no directory appears on the same-UID path either');
    ok(!-e lineage_path($u), 'no lineage record appears either');
    stop_server($u);
};

# Degraded and disabled entries carry persistence fields; near the 8 KiB
# reply boundary the list must truncate cleanly instead of failing the reply.
subtest 'degraded entries near the status reply boundary stay well formed' => sub {
    skip_unless_trusted();
    my $name = 'state-budget';
    for my $i (1 .. 60) {
        my $dir = "$base/$name/purge-state-" . sprintf('%02d', $i);
        make_path($dir);
        chmod 0777, $dir or die "cannot open $dir: $!";
    }
    my $s = start_server($name, workers => 1, strict => 1,
                         extra_namespaces => 60);
    my $r = request($s, '/status-a');
    is($r->{status}, 200,
       'a reply full of degraded entries never turns into an error');
    cmp_ok(length $r->{content}, '<', 8192, 'the reply stays inside the buffer');
    my $v = status($s);
    ok(!$v->{namespaces_complete}, 'the list says it was cut short');
    my @reported = @{ $v->{namespaces} };
    cmp_ok(scalar @reported, '<', 61, 'not every namespace fit');
    cmp_ok(scalar @reported, '>=', 20, 'a useful prefix is reported');
    for my $entry (@reported) {
        if ($entry->{name} eq 'objects') {
            ok(!exists $entry->{persistence},
               'the healthy entry keeps the legacy shape');
        } else {
            is($entry->{persistence}, 'degraded',
               "degraded entry $entry->{name} exposes its mode");
            is($entry->{degraded_reason}, 'state-directory',
               "degraded entry $entry->{name} exposes its reason");
        }
    }
    stop_server($s);
};

# Fixed-entropy preload: the first two module draws (8-byte buffers) return
# the configured values, everything else uses the real getrandom.
my $fixed_epoch_preload = "$base/entropy-fixed.so";
{
    my $source = "$base/entropy-fixed.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
static ssize_t (*real_fn)(void *, size_t, unsigned int);
static int call;
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    /* The module draws epochs with GRND_NONBLOCK; glibc internals use
     * other flag combinations and must not consume the fixed draws. */
    if (buflen == 8 && flags == 1 && call < 2) {
        /* Both module candidates get the SAME value: no matter how many
         * matching draws glibc consumed first, primary and spare collide
         * with the same planted marker. */
        const char *e1 = getenv("FIXED_EPOCH_1");
        const char *e2 = getenv("FIXED_EPOCH_2");
        unsigned long long v = call == 0
            ? (e1 ? strtoull(e1, NULL, 10) : 4242424242ULL)
            : (e2 ? strtoull(e2, NULL, 10)
                  : (e1 ? strtoull(e1, NULL, 10) : 4242424242ULL));
        unsigned char *p = (unsigned char *) buf;
        int i;
        v %= 10000000000ULL;
        for (i = 0; i < 8; i++) {
            p[i] = (unsigned char) (v >> ((7 - i) * 8));
        }
        call++;
        return 8;
    }
    if (real_fn == NULL) { real_fn = dlsym(RTLD_NEXT, "getrandom"); }
    return real_fn(buf, buflen, flags);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $fixed_epoch_preload, '-ldl') == 0
        or die 'cannot compile the fixed-entropy preload';
}

# Both pre-drawn epoch candidates collide with pre-existing markers: the
# candidates are exhausted, none of them is safe to reuse, so the namespace
# must be disabled and pass through instead of caching under a known
# conflicting epoch.
subtest 'epoch candidates exhausted by planted markers disables the cache' => sub {
    skip_unless_trusted();
    my %env = (ld_preload => $fixed_epoch_preload,
               env => { FIXED_EPOCH_1 => 1111111111 });
    my $s = start_server('epoch-collision', workers => 1, strict => 1,
                         throttle => '60s', %env);
    warm($s);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the object warms under the fixed epoch');
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    # An attacker pre-plants the only possible candidate before the
    # restart (the first boot's own marker already occupies the name).
    write_file("$s->{root}/purge-state/1111111111", '');

    my $again = start_server('epoch-collision', workers => 1, strict => 1,
                             throttle => '60s', %env,
                             expected_severe => [
                                 qr/\[alert\].*both epoch candidates collide/,
                                 qr/\[alert\].*cache is disabled and requests pass through/,
                             ]);
    my $view = namespace_view($again, 'objects');
    is($view->{persistence}, 'disabled',
       'candidate exhaustion disables the cache');
    is($view->{degraded_reason}, 'state-directory',
       'the manipulated directory is the reason');
    my $r = request($again, '/cache/warm');
    is($r->{headers}{'x-cache'}, 'BYPASS',
       'nothing is served from a conflicting epoch');
    is(request($again, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while the candidates are exhausted');
    stop_server($again);
};

# A trailing-slash state path must keep the lineage record outside the
# directory: an attacker who makes the directory untrusted can save and
# restore anything inside it, but never the record outside it.
subtest 'a trailing-slash state path keeps the lineage outside the attack' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s',
                   state_trailing_slash => 1);
    my $s = start_server('trailing-slash', %trusted);
    warm($s);
    stop_server($s);
    ok(-f generation_state_path($s), 'the trusted run committed a snapshot');
    ok(-f lineage_path($s), 'the lineage record sits next to the directory');
    ok(!-e "$s->{root}/purge-state/.p4-lineage",
       'the lineage record never lives inside the directory');

    my $dir = "$s->{root}/purge-state";
    chmod 0777, $dir or die "cannot open the state directory: $!";
    # The directory writer saves everything it can reach.
    my $saved = "$s->{root}/saved-lineage";
    rename "$dir/.p4-lineage", $saved if -e "$dir/.p4-lineage";

    my $u = start_server('trailing-slash', %trusted);
    is(namespace_view($u, 'objects')->{persistence}, 'degraded',
       'the degraded run serves');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 200,
       'the degraded run records an invalidation');
    my $u_epoch = namespace_view($u, 'objects')->{epoch};
    stop_server($u);

    # The attacker restores every in-directory byte it saved and clears
    # the crash evidence; only the directory owner/mode gets repaired.
    rename $saved, "$dir/.p4-lineage" if -e $saved;
    unlink "$dir/" . namespace_token('objects') . ".running";
    chmod 0700, $dir or die "cannot repair the state directory: $!";

    my $t = start_server('trailing-slash', %trusted);
    my $back = namespace_view($t, 'objects');
    isnt($back->{epoch}, $u_epoch,
         'the degraded epoch is not reused');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the old object is not resurrected through the in-directory copy');
    like(read_file("$t->{root}/error.log"),
         qr/\[warn\].*refusing to restore the persisted state/s,
         'the final trusted start names the lineage refusal');
    stop_server($t);
};

# pthread_create failure preload: forces the shutdown watchdog to fail.
my $pthread_preload = "$base/pthread-fail.so";
{
    my $source = "$base/pthread-fail.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
static int (*real_fn)(pthread_t *, const pthread_attr_t *, void *(*)(void *),
                      void *);
int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start_routine)(void *), void *arg)
{
    const char *trigger = getenv("PTHREAD_FAIL_TRIGGER");
    if (getenv("FAIL_PTHREAD_CREATE")
        || (trigger && access(trigger, F_OK) == 0)) { return EAGAIN; }
    if (real_fn == NULL) {
        real_fn = dlsym(RTLD_NEXT, "pthread_create");
    }
    return real_fn(thread, attr, start_routine, arg);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $pthread_preload, '-ldl') == 0
        or die 'cannot compile the pthread failure preload';
}

# A runtime demote (watchdog unavailable) must not keep degraded caching
# when the lineage record cannot be poisoned: without the revocation the
# old snapshot would become restorable again.
subtest 'a runtime demote disables the cache when the lineage cannot be poisoned' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    # daemon off: the watchdog starts in init_module, so the forced
    # pthread_create failure demotes every namespace mid-boot.
    my %base = (workers => 1, strict => 1, throttle => '60s', daemon => 0);
    my @watchdog_alert = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
        qr/\[warn\].*revoked.*lease/,
    ]);
    my $s = start_server('demote-parent', %base);
    warm($s);
    my $s_epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);

    # A directory at the lineage path keeps the parent trusted but makes
    # poisoning fail, so the runtime demote disables the cache and
    # quarantines the durable state.
    unlink "$s->{root}/purge-state.p4-lineage";
    mkdir "$s->{root}/purge-state.p4-lineage" or die "cannot block the lineage path: $!";

    my $u = start_server('demote-parent', @watchdog_alert,
                         %base, ld_preload => $pthread_preload,
                         env => { FAIL_PTHREAD_CREATE => 1 });
    my $view = namespace_view($u, 'objects');
    is($view->{persistence}, 'disabled',
       'the demote disables the cache when poisoning fails');
    is($view->{degraded_reason}, 'watchdog', 'the watchdog reason is visible');
    like(read_file("$u->{root}/error.log"),
         qr/\[alert\].*shutdown watchdog is unavailable.*every namespace is degraded/s,
         'the watchdog failure is explicit');
    is(request($u, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without caching');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while the cache is disabled');
    stop_server($u);

    # The unrevoked runtime demote revoked the durable state through the
    # precommitted running lease; the snapshot and lineage are never
    # deleted, and the lease still blocks any later restore.
    ok(-e generation_state_path($u), 'the snapshot is never deleted');
    ok(-e "$u->{root}/purge-state.p4-lineage",
       'the lineage record is never deleted');
    ok(-f lease_path($u), 'the running lease is still in place');

    my $t = start_server('demote-parent', @watchdog_alert, %base);
    isnt(namespace_view($t, 'objects')->{epoch}, $s_epoch,
         'the final trusted start rotates instead of restoring');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the revoked state cannot be restored');
    like(read_file("$t->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the refusal names the missing clean lease');
    stop_server($t);
    unlink lease_path($t);

    # Parent trusted: the same demote poisons the lineage and keeps the
    # in-memory cache running.
    my $w = start_server('demote-ok', @watchdog_alert,
                         %base, ld_preload => $pthread_preload,
                         env => { FAIL_PTHREAD_CREATE => 1 });
    my $ok = namespace_view($w, 'objects');
    is($ok->{persistence}, 'degraded',
       'the demote keeps caching when the lineage is poisoned');
    is($ok->{degraded_reason}, 'watchdog', 'the watchdog reason is visible');
    warm($w);
    is(request($w, '/cache/warm', 'PURGE')->{status}, 200,
       'invalidation keeps working in the degraded run');
    ok(-f lineage_path($w), 'the lineage record is poisoned');
    stop_server($w);
};

# An untrusted lineage parent must be visible: the run demotes with an
# explicit reason, and commits are skipped loudly, not silently.
subtest 'an untrusted lineage parent disables the run with a visible reason' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('parent-bad', %base);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the trusted run records an invalidation');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    my $snapshot = generation_state_path($s);
    my $bytes = read_file($snapshot);
    # Saved before the next boot: $u shares this root, so reading the record
    # again afterwards would compare the file with itself.
    my $lineage = read_file(lineage_path($s));

    # The lineage parent becomes writable: revocation is impossible, so
    # the run must be disabled (never degraded caching with an unrevoked
    # snapshot), it must refuse PURGE, and it must leave the dirty marker
    # that keeps the old snapshot from coming back after a repair.
    chmod 0777, $s->{root} or die "cannot open the lineage parent: $!";
    my $u = start_server('parent-bad', %base,
                         expected_severe => [
                             qr/\[warn\].*parent directory.*not be writable by its group or others/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    like(read_file("$u->{root}/error.log"),
         qr/\[warn\].*parent directory.*not be writable by its group or others/s,
         'startup names the untrusted lineage parent');
    my $view = namespace_view($u, 'objects');
    is($view->{persistence}, 'disabled', 'the run is disabled');
    is($view->{degraded_reason}, 'parent-directory', 'the reason is visible');
    is(request($u, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without caching');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while revocation is impossible');
    ok(-e running_marker_path($u),
       'the disabled boot dirties the namespace for the next start');
    stop_server($u);
    is(read_file($snapshot), $bytes,
       'no shutdown commit rewrote the previous snapshot');
    is(read_file(lineage_path($u)), $lineage,
       'no shutdown commit rewrote the previous lineage record');

    # The operator repairs only the parent directory.
    chmod 0755, $u->{root} or die "cannot repair the lineage parent: $!";
    my $t = start_server('parent-bad', %base,
                         expected_severe => [
                             qr/\[warn\].*parent directory/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    isnt(namespace_view($t, 'objects')->{epoch}, $epoch,
         'the repaired start rotates instead of restoring');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the old snapshot cannot come back after a disabled window');
    stop_server($t);

    # A parent that turns untrusted mid-run must not skip the final commit
    # silently either.
    my $m = start_server('parent-midrun', %base);
    chmod 0777, $m->{root} or die "cannot open the lineage parent: $!";
    stop_server($m);
    like(read_file("$m->{root}/error.log"),
         qr/cannot commit the trusted lineage record.*parent directory/s,
         'shutdown reports the commit refusal');
};

# open/open64 failure preload: fails opens whose path contains the
# configured substring, to inject I/O errors behind a specific marker.
my $open_preload = "$base/open-fail.so";
{
    my $source = "$base/open-fail.c";
    write_file($source, <<'C');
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
static int fail_hit(const char *path)
{
    const char *hit = getenv("OPEN_FAIL_SUBSTR");
    const char *hit2 = getenv("OPEN_FAIL_SUBSTR2");
    if (hit && *hit && strstr(path, hit) != NULL) { return 1; }
    if (hit2 && *hit2 && strstr(path, hit2) != NULL) { return 1; }
    return 0;
}
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fail_hit(path)) { errno = EMFILE; return -1; }
    if (real_open == NULL) { real_open = dlsym(RTLD_NEXT, "open"); }
    return (flags & O_CREAT) ? real_open(path, flags, mode)
                             : real_open(path, flags);
}
int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fail_hit(path)) { errno = EMFILE; return -1; }
    if (real_open64 == NULL) { real_open64 = dlsym(RTLD_NEXT, "open64"); }
    return (flags & O_CREAT) ? real_open64(path, flags, mode)
                             : real_open64(path, flags);
}
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fail_hit(path)) { errno = EMFILE; return -1; }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    return (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                             : real_openat(dirfd, path, flags);
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fail_hit(path)) { errno = EMFILE; return -1; }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    return (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                             : real_openat(dirfd, path, flags);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $open_preload, '-ldl') == 0
        or die 'cannot compile the open failure preload';
}

# A primary collision followed by an ordinary I/O error on the spare is
# still a candidate that can no longer be proven safe: the namespace must
# be disabled, not degraded under the known-conflicting primary.
subtest 'a spare I/O error after a primary collision disables the cache' => sub {
    skip_unless_trusted();
    my %fixed = (ld_preload => $fixed_epoch_preload,
                 env => { FIXED_EPOCH_1 => 1111111111, FIXED_EPOCH_2 => 2222222222 });
    my $s = start_server('epoch-mixed', workers => 1, strict => 1,
                         throttle => '60s', %fixed);
    warm($s);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the object warms under the fixed epoch');
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    write_file("$s->{root}/purge-state/1111111111", '');

    my $again = start_server('epoch-mixed', workers => 1, strict => 1,
                             throttle => '60s', %fixed,
                             ld_preload => "$fixed_epoch_preload:$open_preload",
                             env => { FIXED_EPOCH_1 => 1111111111,
                                      FIXED_EPOCH_2 => 2222222222,
                                      OPEN_FAIL_SUBSTR => '2222222222' },
                             expected_severe => [
                                 qr/\[alert\].*collide|candidate|epoch/,
                                 qr/\[alert\].*cache is disabled and requests pass through/,
                             ]);
    my $view = namespace_view($again, 'objects');
    is($view->{persistence}, 'disabled',
       'the post-collision I/O error disables the cache');
    is($view->{degraded_reason}, 'state-directory',
       'the manipulated directory is the reason');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'nothing is served from a conflicting epoch');
    is(request($again, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while the candidates are unproven');
    stop_server($again);
};

# The lineage record binds the whole snapshot: replacing rule bodies and
# recomputing the snapshot's own CRC must not make the forgery restorable.
subtest 'a replaced snapshot body fails the lineage binding' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('body-replace', %trusted);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the trusted run purges the object');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    my $state = generation_state_path($s);

    # A disabled window: no entropy, so the boot writes nothing at all.
    my $dir = dirname($state);
    chmod 0777, $dir or die "cannot open the state directory: $!";
    my $u = start_server('body-replace', %trusted,
                         ld_preload => "$base/entropy-fail.so",
                         expected_severe => [
                             qr/\[alert\].*cannot obtain random bytes/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    is(namespace_view($u, 'objects')->{persistence}, 'disabled',
       'the no-entropy window runs disabled');
    stop_server($u);

    # The directory writer forges the rule body: the purged key loses its rule
    # under another name, and the snapshot CRC is recomputed so the file is a
    # valid snapshot on its own. Only the lineage record can tell it from the
    # committed one: restored, the purged object would be reachable again.
    my $snapshot = read_file($state);
    my $ns_len = unpack('N', substr($snapshot, 8, 4));
    my $count = unpack('N', substr($snapshot, 12, 4));
    my $off = 64 + $ns_len;
    my $found = 0;
    for (1 .. $count) {
        my $len = unpack('n', substr($snapshot, $off + 1, 2));
        my $gen = unpack('Q>', substr($snapshot, $off + 3, 8));
        my $key = substr($snapshot, $off + 11, $len);
        if ($key eq '/cache/warm' && $gen == 2) {
            substr($snapshot, $off + 11, $len) = '/cache/warn';
            $found = 1;
        }
        $off += 11 + $len;
    }
    ok($found, 'the fixture found the purged rule in the snapshot');
    substr($snapshot, 56, 4) = pack('N', 0);
    substr($snapshot, 56, 4) = pack('N', crc32($snapshot));
    write_file($state, $snapshot);
    chmod 0700, $dir or die "cannot repair the state directory: $!";

    my $t = start_server('body-replace', %trusted,
                         expected_severe => [
                             qr/\[alert\].*cannot obtain random bytes/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    isnt(namespace_view($t, 'objects')->{epoch}, $epoch,
         'the forged body is not restored');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object stays purged');
    like(read_file("$t->{root}/error.log"),
         qr/\[warn\].*refusing to restore the persisted state/s,
         'the final trusted start names the lineage refusal');
    stop_server($t);
};

# A state path must be free of "." and ".." components: they would put the
# trusted lineage record back inside the untrusted directory.
subtest 'dot path components in the state path are rejected' => sub {
    my %options = (workers => 1, strict => 1, throttle => '60s',
                   state_dot_path => 1, expect_failure => 1);
    my $failed = start_server('state-dot', %options);
    like(read_file("$failed->{root}/process.log"),
         qr/\[emerg\].*must not contain "\." or "\.\." components/s,
         'a trailing dot component is refused at configuration time');
    ok(!-e "$failed->{root}/purge-state.p4-lineage",
       'no lineage record is derived from a dot component');
};

# open/fsync failure preload: fsync fails on fds opened for a configured
# marker path or for the exact state directory (directory fsync).
my $fsync_preload = "$base/fsync-fail.so";
{
    my $source = "$base/fsync-fail.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_fsync)(int);
static int tracked[64];
static size_t ntracked;
static int match(const char *path)
{
    const char *file = getenv("FSYNC_FAIL_OPEN_SUBSTR");
    const char *dir = getenv("FSYNC_FAIL_DIR_SUBSTR");
    const char *any = getenv("FD_TRACK_SUBSTR");
    if (any && *any && strstr(path, any)) { return 1; }
    if (file && *file && strstr(path, file)) { return 1; }
    if (dir && *dir && strcmp(path, dir) == 0) { return 1; }
    return 0;
}
static int track_open(const char *path, int fd)
{
    if (fd >= 0 && match(path) && ntracked < 64) {
        tracked[ntracked++] = fd;
    }
    return fd;
}
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_open == NULL) { real_open = dlsym(RTLD_NEXT, "open"); }
    return track_open(path, (flags & O_CREAT) ? real_open(path, flags, mode)
                                               : real_open(path, flags));
}
int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_open64 == NULL) { real_open64 = dlsym(RTLD_NEXT, "open64"); }
    return track_open(path, (flags & O_CREAT) ? real_open64(path, flags, mode)
                                               : real_open64(path, flags));
}
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    return track_open(path, (flags & O_CREAT)
                             ? real_openat(dirfd, path, flags, mode)
                             : real_openat(dirfd, path, flags));
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    return track_open(path, (flags & O_CREAT)
                             ? real_openat(dirfd, path, flags, mode)
                             : real_openat(dirfd, path, flags));
}
static int (*real_close)(int);
static long fail_after = -1;
static long seen_count;
int close(int fd)
{
    size_t i;
    int inject = 0;
    if (real_close == NULL) { real_close = dlsym(RTLD_NEXT, "close"); }
    for (i = 0; i < ntracked; i++) {
        if (tracked[i] == fd) {
            const char *cf = getenv("CLOSE_FAIL_SUBSTR");
            inject = cf && *cf;
            tracked[i] = tracked[--ntracked];
            break;
        }
    }
    /* Linux releases the descriptor even when close() reports EIO. */
    if (inject) { (void) real_close(fd); errno = EIO; return -1; }
    return real_close(fd);
}
static void record_fsync_fail(void)
{
    const char *stats = getenv("FSYNC_FAIL_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (f == NULL) { return; }
    fprintf(f, "%ld\n", seen_count);
    fclose(f);
}
int fsync(int fd)
{
    size_t i;
    if (real_fsync == NULL) { real_fsync = dlsym(RTLD_NEXT, "fsync"); }
    if (fail_after < 0) {
        const char *after = getenv("FSYNC_FAIL_AFTER");
        fail_after = after && *after ? atol(after) : 1;
    }
    if (!getenv("FSYNC_FAIL_OPEN_SUBSTR") && !getenv("FSYNC_FAIL_DIR_SUBSTR")) {
        return real_fsync(fd);
    }
    for (i = 0; i < ntracked; i++) {
        if (tracked[i] == fd) {
            if (++seen_count >= fail_after) { errno = EIO; record_fsync_fail(); return -1; }
        }
    }
    return real_fsync(fd);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $fsync_preload, '-ldl') == 0
        or die 'cannot compile the fsync failure preload';
}

# open/replace preload: on the Nth open of a configured path, overwrites the
# file with the prepared replacement bytes right after the open succeeds.
# This drives the controlled replacement between the validation reads and
# the parsing read of the old three-open restore path.
my $open_replace_preload = "$base/open-replace.so";
{
    my $source = "$base/open-replace.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static long seen;
static void record_fire(void)
{
    const char *stats = getenv("OPEN_REPLACE_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (f == NULL) { return; }
    fprintf(f, "%ld\n", seen);
    fclose(f);
}

/* A rejection line proves the injection fired and was refused at the
 * named gate; only record_fire() claims a completed replacement. */
static void record_reject(const char *gate)
{
    const char *stats = getenv("OPEN_REPLACE_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (f == NULL) { return; }
    fprintf(f, "reject %s %ld\n", gate, seen);
    fclose(f);
}
/*
 * Replace the intercepted path with the forged body.  Contract: this
 * interposer swaps an existing snapshot for a SAME-SIZE bounded regular
 * source -- the snapshot files it substitutes are always built from the
 * live bytes, so the source and target sizes must match exactly.  The
 * descriptor-relative hooks pass the real dirfd: a relative name must
 * be written through that descriptor, not through the process working
 * directory.  The success statistic is recorded only after the source
 * bound gates, the target same-size gate, the full write and the closes
 * all succeeded, so a statistic always proves real, complete, on-disk
 * replacement bytes.
 */
static void maybe_replace(int dirfd, const char *path)
{
    const char *substr = getenv("OPEN_REPLACE_SUBSTR");
    const char *src = getenv("OPEN_REPLACE_SRC");
    const char *at = getenv("OPEN_REPLACE_AT");
    char *buf;
    ssize_t total = 0, r, w, off;
    int sfd, tfd;
    if (!substr || !*substr || !src || !*src || !at || !*at) { return; }
    if (strstr(path, substr) == NULL) { return; }
    if (++seen != atol(at)) { return; }
    /*
     * Each hook initialises only its own pointer, and the module opens the
     * snapshot through openat(): resolve real_open here, or an uninitialised
     * call jumps to address 0 and kills the process under test.
     */
    if (real_open == NULL) { real_open = dlsym(RTLD_NEXT, "open"); }
    if (real_open == NULL) { return; }
    sfd = real_open(src, O_RDONLY);
    if (sfd < 0) { return; }
    /*
     * Bounded source contract: the replacement source must be a regular
     * file no larger than the product snapshot bound (64 MiB).  Larger
     * or non-regular sources are rejected before the target is touched;
     * the source descriptor is closed exactly once on every path.
     */
    {
        struct stat sb;
        if (fstat(sfd, &sb) != 0 || !S_ISREG(sb.st_mode)
            || sb.st_size > 64 * 1024 * 1024)
        {
            record_reject("source");
            (void) close(sfd);
            return;
        }
    }
    buf = malloc(64 * 1024 * 1024);
    if (buf == NULL) { (void) close(sfd); return; }
    {
        int read_failed = 0;
        int inject_fail = getenv("OPEN_REPLACE_SRC_READ_FAIL") != NULL;
        while (total < 64 * 1024 * 1024) {
            if (inject_fail) {
                r = -1;
                errno = EIO;
            } else {
                r = read(sfd, buf + total, 64 * 1024 * 1024 - total);
            }
            if (r < 0) {
                read_failed = 1;
                if (inject_fail) { record_reject("source-read"); }
                break;
            }
            if (r == 0) { break; }
            total += r;
        }
        /*
         * A buffer that filled exactly needs one more byte of reading to
         * tell a true EOF apart from a source that grew past the bound
         * after fstat; only a real EOF completes the source contract.
         */
        if (!read_failed && total == 64 * 1024 * 1024) {
            char extra;
            r = read(sfd, &extra, 1);
            if (r != 0) { read_failed = 1; }
        }
        /*
         * The source close is independent of the read outcome and runs
         * exactly once after every successful source open: an error path
         * must never leak the descriptor.  The close result is saved
         * first so a short-circuited condition can never skip it.
         */
        {
            int close_failed = close(sfd) != 0;
            if (read_failed || close_failed) { free(buf); return; }
        }
    }
    if (dirfd == AT_FDCWD) {
        tfd = real_open(path, O_WRONLY);
    } else {
        tfd = real_openat(dirfd, path, O_WRONLY);
    }
    if (tfd < 0) { free(buf); return; }
    /*
     * Same-size gate, before any target byte is written: a shorter or
     * longer source must not splice a prefix over an old target suffix,
     * and an empty source must not count as replacing anything.  Prove
     * the exact target size first; on mismatch or fstat failure close
     * the target once, leave every target byte untouched and record no
     * success.
     */
    {
        struct stat tsb;
        if (fstat(tfd, &tsb) != 0 || tsb.st_size != total) {
            record_reject("target");
            (void) close(tfd);
            free(buf);
            return;
        }
    }
    off = 0;
    {
        /*
         * Directed fault modes for the write-failure regressions:
         * WRITE_FAIL makes the very first target write fail with EIO;
         * WRITE_LIMIT stops the target write once the given offset is
         * reached, leaving provably partial target bytes behind.
         */
        const char *wfail = getenv("OPEN_REPLACE_WRITE_FAIL");
        const char *wlimit = getenv("OPEN_REPLACE_WRITE_LIMIT");
        long        limit = wlimit && *wlimit ? atol(wlimit) : -1;
        while (off < total) {
            size_t chunk = (size_t) (total - off);
            if (wfail && *wfail) {
                w = -1;
            } else {
                if (limit >= 0 && (long long) off + chunk > limit) {
                    chunk = limit > off ? (size_t) (limit - off) : 0;
                }
                if (chunk == 0) { errno = EIO; w = -1; }
                else { w = write(tfd, buf + off, chunk); }
            }
            if (w <= 0) { break; }
            off += w;
        }
        /* A directed write failure is evidence of the injection, never a hit. */
        if (off < total && ((wfail && *wfail) || limit >= 0)) {
            record_reject("write");
        }
    }
    /*
     * The target is always closed.  The success statistic requires the
     * whole source consumed, the whole target written (a short or failed
     * write may leave partial target bytes but must never report a hit),
     * and a clean target close.
     */
    if (close(tfd) == 0 && off == total) { record_fire(); }
    free(buf);
}
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_open == NULL) { real_open = dlsym(RTLD_NEXT, "open"); }
    fd = (flags & O_CREAT) ? real_open(path, flags, mode)
                           : real_open(path, flags);
    if (fd >= 0) { maybe_replace(AT_FDCWD, path); }
    return fd;
}
int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_open64 == NULL) { real_open64 = dlsym(RTLD_NEXT, "open64"); }
    fd = (flags & O_CREAT) ? real_open64(path, flags, mode)
                           : real_open64(path, flags);
    if (fd >= 0) { maybe_replace(AT_FDCWD, path); }
    return fd;
}
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                           : real_openat(dirfd, path, flags);
    if (fd >= 0) { maybe_replace(dirfd, path); }
    return fd;
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (real_openat == NULL) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                           : real_openat(dirfd, path, flags);
    if (fd >= 0) { maybe_replace(dirfd, path); }
    return fd;
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $open_replace_preload, '-ldl') == 0
        or die 'cannot compile the open/replace preload';
}

# An atfork watchdog-restart failure demotes the namespaces while real
# workers are running: every worker, old and new, must immediately pass
# requests through, refuse PURGE/REFRESH, and report the disabled mode.
subtest 'an atfork demote reaches every live worker' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my @watchdog = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*cannot restart the shutdown watchdog after fork/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
    ]);
    my %base = (workers => 2, strict => 1, throttle => '60s', daemon => 0,
                @watchdog);
    my $trigger = "$base/atfork-workers.pthread-trigger";
    unlink $trigger;
    my $s = start_server('atfork-workers', %base,
                         ld_preload => $pthread_preload,
                         env => { PTHREAD_FAIL_TRIGGER => $trigger });
    # Poisoning will be impossible once the demote happens.
    unlink "$s->{root}/purge-state.p4-lineage";
    mkdir "$s->{root}/purge-state.p4-lineage" or die "cannot block the lineage path: $!";
    my $ok = eval {
        await(sub { my @w = live_workers($s); scalar @w >= 2 },
              'the workers did not both start', 10);
        1;
    };
    diag("worker start log:\n" . read_file("$s->{root}/error.log")) unless $ok;
    die $@ unless $ok;
    my @pids = live_workers($s);
    is(scalar @pids, 2, 'two workers are running');

    # Switch the preload into failure mode and force a worker respawn:
    # the master forks through the atfork hooks with the watchdog stopped.
    write_file($trigger, '');
    kill 'TERM', $pids[0];
    await(sub { grep { $_ != $pids[0] && $_ != $pids[1] } live_workers($s) },
          'the master did not respawn the worker', 20);

    for my $round (1 .. 3) {
        my $r = request($s, '/cache/warm');
        is($r->{headers}{'x-cache'}, 'BYPASS',
           "every worker passes through after the atfork demote (round $round)");
    }
    for my $round (1 .. 3) {
        is(request($s, '/cache/warm', 'PURGE')->{status}, 500,
           "every worker refuses purge after the atfork demote (round $round)");
    }
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'disabled', 'the status shows the disabled mode');
    is($view->{degraded_reason}, 'watchdog', 'the watchdog reason is visible');
    if ($view->{persistence} ne 'disabled') {
        diag("post-respawn log:\n"
             . join("\n", grep { /watchdog|same user|epoch|degraded|disabled/i }
                     split /\n/, read_file("$s->{root}/error.log")));
    }
    stop_server($s);
};

# A spare marker that was created but cannot be proven durable (file
# fsync, close, or directory fsync failure) must disable the cache.
subtest 'an unproven spare marker after a collision disables the cache' => sub {
    skip_unless_trusted();
    my %fixed = (ld_preload => $fixed_epoch_preload,
                 env => { FIXED_EPOCH_1 => 1111111111, FIXED_EPOCH_2 => 2222222222 });
    my $s = start_server('epoch-fsync', workers => 1, strict => 1,
                         throttle => '60s', %fixed);
    warm($s);
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    write_file("$s->{root}/purge-state/1111111111", '');

    my $again = start_server('epoch-fsync', workers => 1, strict => 1,
                             throttle => '60s', %fixed,
                             ld_preload => "$fixed_epoch_preload:$fsync_preload",
                             env => {
                                 FIXED_EPOCH_1 => 1111111111,
                                 FIXED_EPOCH_2 => 2222222222,
                                 FSYNC_FAIL_OPEN_SUBSTR => '2222222222',
                                 FSYNC_FAIL_DIR_SUBSTR => "$s->{root}/purge-state",
                             },
                             expected_severe => [
                                 qr/\[alert\].*no safe epoch candidate remains/,
                                 qr/\[alert\].*cache is disabled and requests pass through/,
                             ]);
    my $view = namespace_view($again, 'objects');
    is($view->{persistence}, 'disabled',
       'the unproven spare marker disables the cache');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'nothing is served from an unproven epoch');
    is(request($again, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while the marker is unproven');
    stop_server($again);
};

# A snapshot that exists but is truncated, oversized, or not a regular
# file is not "nothing committed yet": the refusal must be explicit.
subtest 'a malformed committed snapshot is refused loudly' => sub {
    skip_unless_trusted();
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'snapshot-malformed';

    my $s = start_server($name, %base);
    warm($s);
    stop_server($s);
    my $state = generation_state_path($s);

    truncate $state, 20;
    my $t = start_server($name, %base);
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the truncated snapshot is not restored');
    stop_server($t);

    truncate $state, 64 * 1024 * 1024 + 1;
    my $o = start_server($name, %base);
    stop_server($o);

    unlink $state;
    POSIX::mkfifo($state, 0600) or die "cannot create the snapshot fifo: $!";
    my $f = start_server($name, %base);
    stop_server($f);

    # Fresh boots stay silent; each malformed snapshot is refused loudly:
    # exactly three refusals in the shared log.
    my $log = read_file("$t->{root}/error.log");
    my $refusals = () = $log =~ /\[warn\].*refusing to restore the persisted state/g;
    is($refusals, 3, 'each malformed snapshot is refused loudly');
};

# Poisoning must never read the snapshot: even a huge sparse snapshot
# cannot delay a degraded boot.
subtest 'poisoning a namespace never reads the snapshot' => sub {
    skip_unless_trusted();
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('poison-large', %base);
    warm($s);
    stop_server($s);

    my $dir = dirname(generation_state_path($s));
    truncate generation_state_path($s), 4 * 1024 * 1024 * 1024;
    chmod 0777, $dir or die "cannot open the state directory: $!";

    my $started = time;
    my $u = start_server('poison-large', %base);
    cmp_ok(time - $started, '<', 8,
           'the degraded boot with a 4 GiB sparse snapshot stays fast');
    is(namespace_view($u, 'objects')->{persistence}, 'degraded',
       'the degraded run serves');
    ok(-f lineage_path($u), 'the lineage record is poisoned');
    stop_server($u);
};

# Repeated separators name the same real directory and must not bypass
# the per-namespace state directory rule.
subtest 'repeated separators cannot alias state directories' => sub {
    skip_unless_trusted();
    # Two namespaces whose state paths differ only by a doubled slash.
    my $failed = start_server('state-alias', workers => 1, strict => 1,
                              throttle => '60s', expect_failure => 1,
                              extra_raw_namespace => 1);
    like(read_file("$failed->{root}/process.log"),
         qr/\[emerg\].*use a separate directory per namespace/s,
         'a doubled-slash alias of an existing state path is rejected');
};

# A runtime demote that cannot revoke durable state has already accepted
# uncommitted invalidations, so the old snapshot and lineage -- however
# authentic -- must be quarantined from future restores.
# The non-destructive revocation record lives in an independent
# master-private control location and is never deleted by the module.
sub lease_path {
    my ($s) = @_;
    require Digest::SHA;
    return '/var/lib/ngx-cache-purge/'
        . Digest::SHA::sha1_hex("$s->{root}/purge-state") . '.lease';
}

# Contradictory committed states are not "nothing committed yet".
subtest 'contradictory lineage and snapshot states are refused loudly' => sub {
    skip_unless_trusted();
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'contradictory-state';

    # No lineage record, but the snapshot is a symlink: refuse loudly.
    my $s = start_server($name, %base);
    warm($s);
    stop_server($s);
    my $state = generation_state_path($s);
    unlink $state;
    symlink "$s->{root}/saved-snapshot", $state
        or die "cannot link the snapshot: $!";
    unlink lineage_path($s);
    my $a = start_server($name, %base,
                         expected_severe => [
                             qr/\[alert\].*is a symbolic link; ignoring it/,
                         ]);
    like(read_file("$a->{root}/error.log"),
         qr/\[warn\].*refusing to restore the persisted state/s,
         'a missing record with a linked snapshot is refused loudly');
    stop_server($a);
    unlink $state;

    # A valid lineage record proves a commit happened; a missing snapshot
    # is a contradiction, not a fresh directory.  The log is cleared so
    # the assertion below can only be satisfied by THIS start.
    my @link_alert = (expected_severe => [
        qr/\[alert\].*is a symbolic link; ignoring it/,
    ]);
    my $b = start_server($name, %base, @link_alert);
    warm($b);
    stop_server($b);
    unlink generation_state_path($b);
    write_file("$b->{root}/error.log", '');
    my $c = start_server($name, %base, @link_alert);
    like(read_file("$c->{root}/error.log"),
         qr/\[warn\].*refusing to restore the persisted state/s,
         'a valid record with a missing snapshot is refused loudly');
    stop_server($c);
};

# Each post-collision durability failure disables through its own branch:
# the running marker must keep its directory fsync, and every variant
# must reach and log its specific failure.
subtest 'each unproven-epoch durability failure names its branch' => sub {
    skip_unless_trusted();
    my %fixed = (ld_preload => $fixed_epoch_preload,
                 env => { FIXED_EPOCH_1 => 1111111111, FIXED_EPOCH_2 => 2222222222 });

    # File fsync failure on the spare marker (file injection only, so the
    # dirty-path running marker creation succeeds first).
    my $s = start_server('epoch-file-fsync', workers => 1, strict => 1,
                         throttle => '60s', %fixed);
    warm($s);
    kill 'KILL', -$s->{pid};
    waitpid($s->{pid}, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);
    write_file("$s->{root}/purge-state/1111111111", '');
    my $f = start_server('epoch-file-fsync', workers => 1, strict => 1,
                         throttle => '60s', %fixed,
                         ld_preload => "$fixed_epoch_preload:$fsync_preload",
                         env => {
                             FIXED_EPOCH_1 => 1111111111,
                             FIXED_EPOCH_2 => 2222222222,
                             FSYNC_FAIL_OPEN_SUBSTR => '2222222222',
                         },
                         expected_severe => [
                             qr/\[alert\].*cannot sync the new epoch/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    like(read_file("$f->{root}/error.log"),
         qr/\[alert\].*cannot sync the new epoch.*cache is disabled/s,
         'the spare file fsync failure names its branch');
    is(namespace_view($f, 'objects')->{persistence}, 'disabled',
       'the file fsync failure disables the cache');
    stop_server($f);

    # Directory fsync failure after a successful spare marker: reach the
    # epoch directory fsync via a clean boot whose snapshot was removed
    # (valid record, missing snapshot -> cold rotation).
    my $d = start_server('epoch-dir-fsync', workers => 1, strict => 1,
                         throttle => '60s', %fixed);
    warm($d);
    stop_server($d);
    unlink generation_state_path($d);
    write_file("$d->{root}/purge-state/1111111111", '');
    my $g = start_server('epoch-dir-fsync', workers => 1, strict => 1,
                         throttle => '60s', %fixed,
                         ld_preload => "$fixed_epoch_preload:$fsync_preload",
                         env => {
                             FIXED_EPOCH_1 => 1111111111,
                             FIXED_EPOCH_2 => 2222222222,
                             FSYNC_FAIL_DIR_SUBSTR => "$d->{root}/purge-state",
                         },
                         expected_severe => [
                             qr/\[alert\].*cannot sync the state directory/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    like(read_file("$g->{root}/error.log"),
         qr/\[alert\].*cannot sync the state directory.*cache is disabled/s,
         'the epoch directory fsync failure names its branch');
    is(namespace_view($g, 'objects')->{persistence}, 'disabled',
       'the directory fsync failure disables the cache');
    stop_server($g);

    # Close failure on the spare marker.
    my $h = start_server('epoch-close', workers => 1, strict => 1,
                         throttle => '60s', %fixed);
    warm($h);
    kill 'KILL', -$h->{pid};
    waitpid($h->{pid}, 0);
    delete $h->{pid};
    $h->{stopped} = [];
    stop_origin($h);
    write_file("$h->{root}/purge-state/1111111111", '');
    my $k = start_server('epoch-close', workers => 1, strict => 1,
                         throttle => '60s', %fixed,
                         ld_preload => "$fixed_epoch_preload:$fsync_preload",
                         env => {
                             FIXED_EPOCH_1 => 1111111111,
                             FIXED_EPOCH_2 => 2222222222,
                             FD_TRACK_SUBSTR => '2222222222',
                             CLOSE_FAIL_SUBSTR => '1',
                         },
                         expected_severe => [
                             qr/\[alert\].*cannot close the new epoch/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    like(read_file("$k->{root}/error.log"),
         qr/\[alert\].*cannot close the new epoch.*cache is disabled/s,
         'the spare close failure names its branch');
    is(namespace_view($k, 'objects')->{persistence}, 'disabled',
       'the close failure disables the cache');
    stop_server($k);
};

# Every persistent run precommits a running restore lease in the control
# directory before it may accept a mutation, and only a fully committed
# snapshot turns that lease clean.  A runtime demote therefore revokes
# restore without writing anything after the fact and without deleting
# anything: the lease simply stays running, survives crashes, blocked
# artifacts and reloads, and the snapshot and lineage are never deleted.
subtest 'an unrevoked runtime demote revokes through the precommitted lease' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my @watchdog = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*cannot restart the shutdown watchdog after fork/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
        qr/\[warn\].*revoked.*lease/,
    ]);
    my %base = (workers => 1, strict => 1, throttle => '60s', daemon => 0,
                @watchdog);
    my $trigger = "$base/lease.pthread-trigger";
    unlink $trigger;
    my @pre = (ld_preload => $pthread_preload,
               env => { PTHREAD_FAIL_TRIGGER => $trigger });

    my $s = start_server('lease-revocation', %base, @pre);
    warm($s);
    stop_server($s);

    my $t = start_server('lease-revocation', %base, @pre);
    is(request($t, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted before the demote');
    my $epoch = namespace_view($t, 'objects')->{epoch};

    # The window: the master still holds the lock, but the directories are
    # untrusted, so the demote cannot poison the lineage path either.
    chmod 0777, $t->{root}, "$t->{root}/purge-state"
        or die "cannot open the state directories: $!";
    write_file($trigger, '');
    my @pids = live_workers($t);
    kill 'TERM', $pids[0];
    await(sub { my @w = live_workers($t); grep { $_ != $pids[0] } @w },
          'the master did not respawn the worker', 20);
    unlink $trigger;
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'the demoted run passes through');

    # The precommit happened before the first mutation, so the revocation
    # is already durable: no post-failure write is needed to keep it.
    ok(-f lease_path($t), 'the running lease exists before the shutdown');
    my $lease = eval { read_file(lease_path($t)) } || '';
    like($lease, qr/\Q$t->{root}\/purge-state\E/,
         'the lease names its state path');

    stop_server($t);
    ok(-e generation_state_path($t),
       'the shutdown never deletes the snapshot');
    ok(-e lineage_path($t), 'the shutdown never deletes the lineage record');

    unlink "$t->{root}/purge-state/" . namespace_token('objects') . ".running";
    chmod 0755, $t->{root}, "$t->{root}/purge-state"
        or die "cannot repair the state directories: $!";

    my $r = start_server('lease-revocation', %base, @pre);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the final trusted start cannot restore the revoked state');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object never comes back');
    like(read_file("$r->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the refusal names the operator reset');
    warm($r);
    stop_server($r);

    # Operator reset: removing the running lease AND the revoked state, as
    # documented, starts a fresh lineage and warm restarts work again.
    unlink lease_path($r);
    unlink glob("$r->{root}/purge-state/*");
    unlink "$r->{root}/purge-state/.lock", lineage_path($r);

    my $w = start_server('lease-revocation', %base, @pre);
    is(request($w, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the reset run starts cold');
    warm($w);
    my $w_epoch = namespace_view($w, 'objects')->{epoch};
    stop_server($w);
    my $v = start_server('lease-revocation', %base, @pre);
    is(namespace_view($v, 'objects')->{epoch}, $w_epoch,
       'after the operator reset the warm restart works again');
    stop_server($v);
};

# The precommitted lease survives a crash of the demoted master: it was
# published before the first mutation, so a forced kill loses nothing.
subtest 'the revocation survives a crash of the demoted master' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my @watchdog = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*cannot restart the shutdown watchdog after fork/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
        qr/\[warn\].*revoked.*lease/,
    ]);
    my %base = (workers => 1, strict => 1, throttle => '60s', daemon => 0,
                @watchdog);
    my $trigger = "$base/lease-crash.pthread-trigger";
    unlink $trigger;
    my @pre = (ld_preload => $pthread_preload,
               env => { PTHREAD_FAIL_TRIGGER => $trigger });

    my $s = start_server('lease-crash', %base, @pre);
    warm($s);
    stop_server($s);
    my $t = start_server('lease-crash', %base, @pre);
    is(request($t, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted before the demote');
    my $epoch = namespace_view($t, 'objects')->{epoch};

    chmod 0777, $t->{root}, "$t->{root}/purge-state"
        or die "cannot open the state directories: $!";
    write_file($trigger, '');
    my @pids = live_workers($t);
    kill 'TERM', $pids[0];
    await(sub { my @w = live_workers($t); grep { $_ != $pids[0] } @w },
          'the master did not respawn the worker', 20);
    unlink $trigger;
    ok(-f lease_path($t), 'the running lease was written before the crash');

    # Crash: the shutdown never runs.
    my $master = $t->{pid};
    kill 'KILL', -$master;
    waitpid($master, 0);
    delete $t->{pid};
    $t->{stopped} = [];
    stop_origin($t);
    ok(-f lease_path($t), 'the running lease survived the crash');

    unlink "$t->{root}/purge-state/" . namespace_token('objects') . ".running";
    chmod 0755, $t->{root}, "$t->{root}/purge-state"
        or die "cannot repair the state directories: $!";

    my $r = start_server('lease-crash', %base, @pre);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the crashed demote still cannot be restored');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object stays purged after the crash');
    stop_server($r);
    unlink lease_path($r);
};

# Lease revocation cannot be blocked by games in the untrusted state
# directory: the attacker saves the authentic files, blocks the paths with
# non-empty directories, and restores everything afterwards; the running
# lease in the independent control directory still forbids the restore.
subtest 'blocked revocation artifacts still leave the lease effective' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my @watchdog = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*cannot restart the shutdown watchdog after fork/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
        qr/\[warn\].*revoked.*lease/,
    ]);
    my %base = (workers => 1, strict => 1, throttle => '60s', daemon => 0,
                @watchdog);
    my $trigger = "$base/lease-blocked.pthread-trigger";
    unlink $trigger;
    my @pre = (ld_preload => $pthread_preload,
               env => { PTHREAD_FAIL_TRIGGER => $trigger });

    my $s = start_server('lease-blocked', %base, @pre);
    warm($s);
    stop_server($s);
    my $t = start_server('lease-blocked', %base, @pre);
    is(request($t, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted before the demote');
    my $epoch = namespace_view($t, 'objects')->{epoch};

    # The window: both directories writable; the authentic files are
    # saved away and replaced with non-empty directories, so even the
    # poison rename fails.
    chmod 0777, $t->{root}, "$t->{root}/purge-state"
        or die "cannot open the state directories: $!";
    my $state = generation_state_path($t);
    rename $state, "$t->{root}/saved-state" or die "cannot save the snapshot: $!";
    rename lineage_path($t), "$t->{root}/saved-lineage"
        or die "cannot save the lineage record: $!";
    mkdir "$state.d" or die $!;
    mkdir lineage_path($t) . ".d" or die $!;
    write_file("$state.d/keep", '');
    write_file(lineage_path($t) . ".d/keep", '');
    rename "$state.d", $state or die $!;
    rename lineage_path($t) . ".d", lineage_path($t) or die $!;

    write_file($trigger, '');
    my @pids = live_workers($t);
    kill 'TERM', $pids[0];
    await(sub { my @w = live_workers($t); grep { $_ != $pids[0] } @w },
          'the master did not respawn the worker', 20);
    unlink $trigger;
    ok(-f lease_path($t),
       'the running lease exists despite the blocked artifacts');

    stop_server($t);

    # The attacker removes the blockers, restores the authentic files,
    # and deletes the running marker.
    unlink "$state/keep", lineage_path($t) . "/keep";
    rmdir $state or die $!;
    rmdir lineage_path($t) or die $!;
    rename "$t->{root}/saved-state", $state or die $!;
    rename "$t->{root}/saved-lineage", lineage_path($t) or die $!;
    unlink "$t->{root}/purge-state/" . namespace_token('objects') . ".running";
    chmod 0755, $t->{root}, "$t->{root}/purge-state"
        or die "cannot repair the state directories: $!";

    my $r = start_server('lease-blocked', %base, @pre);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the restored authentic pair is still refused');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object never comes back');
    stop_server($r);
    unlink lease_path($r);
};

# The revocation state survives a reload of the demoted master: the lease
# lives in the control directory, not in the master's memory.
subtest 'the revocation survives a reload of the demoted master' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my @watchdog = (expected_severe => [
        qr/\[alert\].*cannot create the shutdown watchdog/,
        qr/\[alert\].*cannot restart the shutdown watchdog after fork/,
        qr/\[alert\].*shutdown watchdog is unavailable/,
        qr/\[alert\].*no safe cache epoch can be established/,
        qr/\[warn\].*revoked.*lease/,
    ]);
    my %base = (workers => 1, strict => 1, throttle => '60s', daemon => 0,
                @watchdog);
    my $trigger = "$base/lease-reload.pthread-trigger";
    unlink $trigger;
    my @pre = (ld_preload => $pthread_preload,
               env => { PTHREAD_FAIL_TRIGGER => $trigger });

    my $s = start_server('lease-reload', %base, @pre);
    warm($s);
    stop_server($s);
    my $t = start_server('lease-reload', %base, @pre);
    is(request($t, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted before the demote');
    my $epoch = namespace_view($t, 'objects')->{epoch};

    chmod 0777, $t->{root}, "$t->{root}/purge-state"
        or die "cannot open the state directories: $!";
    write_file($trigger, '');
    my @pids = live_workers($t);
    kill 'TERM', $pids[0];
    await(sub { my @w = live_workers($t); grep { $_ != $pids[0] } @w },
          'the master did not respawn the worker', 20);
    unlink $trigger;
    ok(-f lease_path($t), 'the running lease was written before the reload');

    reload_server($t);
    is(namespace_view($t, 'objects')->{persistence}, 'disabled',
       'the reload keeps the disabled mode');
    stop_server($t);

    unlink "$t->{root}/purge-state/" . namespace_token('objects') . ".running";
    chmod 0755, $t->{root}, "$t->{root}/purge-state"
        or die "cannot repair the state directories: $!";

    my $r = start_server('lease-reload', %base, @pre);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the reloaded demote still cannot be restored');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object stays purged after the reload');
    stop_server($r);
    unlink lease_path($r);
};

# The control location has a real trust chain: with prior persistent state,
# a missing control directory is not proof of safety.  The attacker moves
# the whole control directory away before the next start.
subtest 'a renamed-away control directory cannot make prior state restorable' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('lease-moved', %base);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted before the move');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    ok(-f lease_path($s), 'the clean lease was committed');

    rename '/var/lib/ngx-cache-purge', '/var/lib/ngx-cache-purge-held'
        or die "cannot move the control directory: $!";

    my $r = start_server('lease-moved', %base,
                         expected_severe => [
                             qr/\[warn\].*refusing to restore.*lease/,
                         ]);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the start without the control directory rotates');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the prior state is not restored');
    like(read_file("$r->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the missing control directory is refused loudly');
    stop_server($r);

    # The restarted run rebuilt a fresh control directory for its own
    # lease; drop it and bring the original directory back.
    system('rm', '-rf', '/var/lib/ngx-cache-purge') == 0
        or die "cannot drop the rebuilt control directory: $!";
    rename '/var/lib/ngx-cache-purge-held', '/var/lib/ngx-cache-purge'
        or die "cannot restore the control directory: $!";
    unlink lease_path($r);
    unlink glob("$r->{root}/purge-state/*");
    unlink "$r->{root}/purge-state/.lock", lineage_path($r);
};

# A symbolic link planted at the control directory path is not followed:
# the start must fail closed instead of trusting an unrelated location.
subtest 'a symlink replacement of the control directory is refused' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('lease-link', %base);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    ok(-f lease_path($s), 'the clean lease was committed');

    system('rm', '-rf', '/var/lib/ngx-cache-purge') == 0
        or die "cannot clear the control directory: $!";
    symlink '/tmp/unrelated', '/var/lib/ngx-cache-purge'
        or die "cannot link the control directory: $!";

    my $r = start_server('lease-link', %base,
                         expected_severe => [
                             qr/\[warn\].*refusing to restore.*lease/,
                             qr/\[alert\].*cannot precommit.*lease/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the linked control directory cannot authorize a restore');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'the cache stays disabled behind the linked control directory');
    is(request($r, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused behind the linked control directory');
    like(read_file("$r->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the linked control directory is refused loudly');
    stop_server($r);

    unlink '/var/lib/ngx-cache-purge';
    unlink glob("$r->{root}/purge-state/*");
    unlink "$r->{root}/purge-state/.lock", lineage_path($r);
};

# Only a fully committed snapshot may turn the lease clean.  When the clean
# transition itself fails (here: the file fsync of the lease record), the
# lease stays running and the next start refuses to restore even though the
# snapshot and lineage were committed.
subtest 'a failed clean transition keeps the lease non-restorable' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $digest = Digest::SHA::sha1_hex("$base/lease-fsync/purge-state");
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('lease-fsync', %base,
                         ld_preload => $fsync_preload,
                         env => {
                             FSYNC_FAIL_OPEN_SUBSTR => $digest,
                             FSYNC_FAIL_AFTER => 2,
                         },
                         expected_severe => [
                             qr/\[alert\].*cannot commit the clean restore lease/,
                         ]);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the purge is accepted with the precommitted lease');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    ok(-f lease_path($s), 'the running lease was precommitted');
    stop_server($s);

    # The snapshot and lineage committed; only the clean transition failed.
    ok(-e generation_state_path($s), 'the snapshot was committed');
    ok(-e lineage_path($s), 'the lineage record was committed');

    my $r = start_server('lease-fsync', %base,
                         expected_severe => [
                             qr/\[warn\].*refusing to restore.*lease/,
                         ]);
    isnt(namespace_view($r, 'objects')->{epoch}, $epoch,
         'the committed snapshot is still refused without the clean lease');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object stays purged');
    stop_server($r);
    unlink lease_path($r);
    unlink glob("$r->{root}/purge-state/*");
    unlink "$r->{root}/purge-state/.lock", lineage_path($r);
};

# Without the precommit the run may not accept restorable invalidations at
# all: the cache is disabled and requests pass through.
subtest 'a run that cannot precommit its lease does not accept mutations' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $digest = Digest::SHA::sha1_hex("$base/lease-precommit/purge-state");
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('lease-precommit', %base,
                         ld_preload => $open_preload,
                         env => { OPEN_FAIL_SUBSTR => $digest },
                         expected_severe => [
                             qr/\[alert\].*cannot precommit.*lease/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'disabled',
       'the run cannot start without its precommit');
    is($view->{degraded_reason}, 'control-directory',
       'the control directory is the reason');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without the lease');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused without the lease');
    stop_server($s);
};

# The operator reset boundary: removing only one half never restores the
# OLD snapshot, but the next clean run rebuilds a fresh RUNNING and later a
# new CLEAN state, so warm restarts recover on their own; deleting both at
# once simply clears everything immediately.
subtest 'the operator reset boundary covers each half and the pair' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my @refused_warn = (expected_severe => [
        qr/\[warn\].*refusing to restore.*lease/,
    ]);

    # Half 1: only the lease removed.  The committed old state stays
    # unrecoverable; the next clean run rebuilds both halves and the
    # following start restores it.
    my $s = start_server('lease-reset', %base);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the original run purges before the reset');
    my $epoch0 = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    unlink lease_path($s);
    my $a = start_server('lease-reset', %base, @refused_warn);
    isnt(namespace_view($a, 'objects')->{epoch}, $epoch0,
         'the leaseless start rotates instead of restoring the old snapshot');
    warm($a);
    my $epoch_a = namespace_view($a, 'objects')->{epoch};
    stop_server($a);
    my $a2 = start_server('lease-reset', %base);
    is(namespace_view($a2, 'objects')->{epoch}, $epoch_a,
       'after only-lease removal the next clean run restores warm restarts on its own');
    stop_server($a2);

    # Half 2: only the state removed.  The leftover lease must neither
    # resurrect the deleted state nor block the fresh clean run, and the
    # next start restores that run again.  The log is cleared so the
    # warning assertion can only be satisfied by THIS start.
    unlink glob("$a2->{root}/purge-state/*");
    unlink "$a2->{root}/purge-state/.lock", lineage_path($a2);
    write_file("$a2->{root}/error.log", '');
    my $b = start_server('lease-reset', %base, @refused_warn);
    isnt(namespace_view($b, 'objects')->{epoch}, $epoch_a,
         'the stateless start rotates cold instead of restoring');
    like(read_file("$b->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the clean lease with a deleted snapshot warns loudly');
    warm($b);
    my $epoch_b = namespace_view($b, 'objects')->{epoch};
    stop_server($b);
    my $b2 = start_server('lease-reset', %base);
    is(namespace_view($b2, 'objects')->{epoch}, $epoch_b,
       'after only-state removal the next clean run restores warm restarts on its own');
    stop_server($b2);

    # The pair: deleting both at once is the immediate full reset.
    unlink lease_path($b2);
    unlink glob("$b2->{root}/purge-state/*");
    unlink "$b2->{root}/purge-state/.lock", lineage_path($b2);
    my $c = start_server('lease-reset', %base);
    is(request($c, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the full reset starts cold');
    warm($c);
    my $epoch_c = namespace_view($c, 'objects')->{epoch};
    stop_server($c);
    my $d = start_server('lease-reset', %base);
    is(namespace_view($d, 'objects')->{epoch}, $epoch_c,
       'after the full reset the warm restart works again');
    stop_server($d);
};

# The control directory's parent directory is part of the trust chain: an
# attacker-writable parent can roll the whole control directory away.
subtest 'an untrusted control parent disables the cache' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    chmod 0777, '/var/lib' or die "cannot open the control parent: $!";
    my $s = start_server('lease-parent', %base,
                         expected_severe => [
                             qr/\[alert\].*cannot precommit.*lease/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    my $view = namespace_view($s, 'objects');
    is($view->{persistence}, 'disabled',
       'the run cannot precommit against an untrusted parent');
    is($view->{degraded_reason}, 'control-directory',
       'the control directory is the reason');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without the lease');
    is(request($s, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused without the lease');
    stop_server($s);
    chmod 0755, '/var/lib' or die "cannot repair the control parent: $!";

    # Repairing the parent alone is not proof: the leftover running marker
    # still forces a cold start, and a clean run rebuilds the lease chain.
    unlink "$s->{root}/purge-state/" . namespace_token('objects') . ".running";
    my @precommit_alert = (expected_severe => [
        qr/\[alert\].*cannot precommit.*lease/,
        qr/\[alert\].*no safe cache epoch can be established/,
    ]);
    my $t = start_server('lease-parent', %base, @precommit_alert);
    ok(!exists namespace_view($t, 'objects')->{persistence},
       'the repaired parent allows a fresh precommit');
    warm($t);
    my $t_epoch = namespace_view($t, 'objects')->{epoch};
    stop_server($t);
    my $u = start_server('lease-parent', %base, @precommit_alert);
    is(namespace_view($u, 'objects')->{epoch}, $t_epoch,
       'the repaired control chain restores warm restarts again');
    stop_server($u);
};

# The supported trust chain is a lifetime contract: the control path, the
# state path, their parents and the relevant ancestors must remain
# non-attacker-writable for the entire supported lifetime.  The attack
# below REQUIRES violating that contract: the windows make the control
# parent and the state parent attacker-writable, so this fixture is an
# UNSUPPORTED TRUST VIOLATION, not a limitation of a supported
# deployment.  Nothing stored on the same writable disk can prove the
# violation happened once the permissions are repaired, so the module
# cannot auto-detect it -- a trusted path that was compromised is not
# restored merely by chmod, and automatic restoration after such a
# violation is NOT supported behavior.  This test keeps the chain honest
# about that: it demonstrates the resurrection an unsupported deployment
# suffers, and immediately shows the two boundaries the supported model
# enforces -- the explicit operator reset, and the still-untrusted path
# which never restores.  Deployments that must survive this attacker
# model need a non-rollbackable trust anchor (for example a TPM or remote
# attestation), which is out of scope for this module.
subtest 'an unsupported trust violation rolls back until the reset boundary' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'lease-saved-dir';
    my $s = start_server($name, %base);
    warm($s);
    my $epoch0 = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    ok(-f lease_path($s), 'the clean lease C0 was committed inside the control directory');

    # Window 1: save the whole control directory and the authentic state
    # set.  The attacker never reads or modifies any file content.
    rename '/var/lib/ngx-cache-purge', '/var/lib/ngx-cache-purge-saved'
        or die "cannot save the control directory: $!";
    rename "$s->{root}/purge-state", "$s->{root}/purge-state-saved"
        or die "cannot save the state directory: $!";
    rename "$s->{root}/purge-state.p4-lineage", "$s->{root}/saved-lineage"
        or die "cannot save the lineage record: $!";

    # Intermediate run: cold start, warm the object again, purge it, and
    # commit a fully new state set.
    my $m = start_server($name, %base);
    isnt(namespace_view($m, 'objects')->{epoch}, $epoch0,
         'the intermediate run starts cold without any lease');
    warm($m);
    is(request($m, '/cache/warm', 'PURGE')->{status}, 200,
       'the intermediate run accepts the purge');
    is(request($m, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purge takes effect in the intermediate run');
    my $epoch1 = namespace_view($m, 'objects')->{epoch};
    isnt($epoch1, $epoch0, 'the intermediate run rotated the epoch');
    stop_server($m);

    # Window 2: drop the intermediate set, bring the saved authentic trio
    # back, and repair permissions.  Every file is genuine; the attack
    # needs no forgery.
    system('rm', '-rf', '/var/lib/ngx-cache-purge') == 0
        or die "cannot drop the intermediate control directory: $!";
    rename '/var/lib/ngx-cache-purge-saved', '/var/lib/ngx-cache-purge'
        or die "cannot restore the saved control directory: $!";
    system('rm', '-rf', "$s->{root}/purge-state") == 0
        or die "cannot drop the intermediate state directory: $!";
    rename "$s->{root}/purge-state-saved", "$s->{root}/purge-state"
        or die "cannot restore the saved state directory: $!";
    rename "$s->{root}/saved-lineage", "$s->{root}/purge-state.p4-lineage"
        or die "cannot restore the saved lineage record: $!";
    chmod 0755, $s->{root} or die "cannot repair the server root: $!";

    # Honest demonstration, kept explicit on purpose: this is an
    # UNSUPPORTED trust violation.  With the path repaired and every
    # artifact authentic, no same-disk check can prove the window
    # happened, and the old set restores.  Supported deployments exclude
    # the writable windows by contract; surviving this attacker model
    # requires a non-rollbackable trust anchor, which this module does
    # not provide.
    my $r = start_server($name, %base);
    is(namespace_view($r, 'objects')->{epoch}, $epoch0,
       'UNSUPPORTED VIOLATION: the repaired authentic set restores the old epoch');
    is(request($r, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'UNSUPPORTED VIOLATION: the intermediate purge is lost and the old object is back');
    stop_server($r);

    # Mandated boundary 1: the operator reset.  Deleting the state files
    # AND the lease record invalidates the old lineage; old content must
    # not return and warm restarts rebuild cleanly.
    unlink lease_path($r);
    unlink glob("$r->{root}/purge-state/*");
    unlink "$r->{root}/purge-state/.lock", lineage_path($r);
    my $w = start_server($name, %base);
    is(request($w, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'after the operator reset the old object does not return');
    warm($w);
    my $epoch_w = namespace_view($w, 'objects')->{epoch};
    stop_server($w);
    my $v = start_server($name, %base);
    is(namespace_view($v, 'objects')->{epoch}, $epoch_w,
       'after the operator reset the warm restart works again');
    stop_server($v);

    # Mandated boundary 2: a path that is STILL untrusted serves degraded
    # without any restoration at all.
    chmod 0777, "$v->{root}/purge-state" or die "cannot open the state directory: $!";
    my $u = start_server($name, %base);
    my $uv = namespace_view($u, 'objects');
    is($uv->{persistence}, 'degraded',
       'the still-untrusted path runs degraded, not restored');
    isnt($uv->{epoch}, $epoch_w,
         'the still-untrusted path rotates instead of restoring');
    is(request($u, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'nothing is restored while the path is untrusted');
    stop_server($u);
    chmod 0755, "$v->{root}/purge-state" or die "cannot repair the state directory: $!";
    unlink lease_path($v);
    unlink glob("$v->{root}/purge-state/*");
    unlink "$v->{root}/purge-state/.lock", lineage_path($v);
};

# Validation and parsing must read the same bytes.  The old path opened
# the snapshot three times (lease header check, full digest, parse), so a
# body swapped in after the digest check was parsed unvalidated.  The
# injection fires on the third open of the snapshot -- the parsing open of
# the old path -- and must never resurrect the purged object.
subtest 'a body swapped on the loading read is refused by the trusted digest' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'toctou-body';
    my $s = start_server($name, %trusted);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the trusted run purges the object');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    my $state = generation_state_path($s);

    # The attacker keeps a writable window and prepares a same-size body
    # whose purged rule generation is lowered back to 1 with a recomputed
    # snapshot CRC, exactly like the at-rest forgery.
    my $forged = read_file($state);
    my $ns_len = unpack('N', substr($forged, 8, 4));
    my $count = unpack('N', substr($forged, 12, 4));
    my $off = 64 + $ns_len;
    my $found = 0;
    for (1 .. $count) {
        my $len = unpack('n', substr($forged, $off + 1, 2));
        my $gen = unpack('Q>', substr($forged, $off + 3, 8));
        my $key = substr($forged, $off + 11, $len);
        if ($key eq '/cache/warm' && $gen == 2) {
            substr($forged, $off + 3, 8) = pack('Q>', 1);
            $found = 1;
        }
        $off += 11 + $len;
    }
    ok($found, 'the fixture found the purged rule in the snapshot');
    substr($forged, 56, 4) = pack('N', 0);
    substr($forged, 56, 4) = pack('N', crc32($forged));
    write_file("$s->{root}/forged-snapshot", $forged);

    # The anchored boot resolves the snapshot by its relative name below
    # the verified descriptor: the has_state probe goes through fstatat and
    # the lineage digest is computed from the same serialization buffer,
    # so the single loading read is the only open of this name.  Swapping
    # exactly on it must be refused by the trusted full-snapshot digest.
    my $stats = "$base/$name.replace-stats";
    unlink $stats;
    my $t = start_server($name, %trusted,
                         ld_preload => $open_replace_preload,
                         env => {
                             OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                 . '.state',
                             OPEN_REPLACE_SRC => "$s->{root}/forged-snapshot",
                             OPEN_REPLACE_AT => 1,
                             OPEN_REPLACE_STATS => $stats,
                         });
    is(read_file($stats), "1\n",
       'the injection fired exactly on the single anchored read');
    is(read_file(generation_state_path($t)), $forged,
       'the injection actually rewrote the snapshot bytes on disk');
    isnt(namespace_view($t, 'objects')->{epoch}, $epoch,
         'the trusted digest refused the swapped body and the epoch rotated');
    ok(!exists namespace_view($t, 'objects')->{persistence},
       'the run stays healthy around the refused body');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the purged object stays purged');
    like(read_file("$t->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the refusal is explicit in the log');
    stop_server($t);
};

subtest 'the absolute-path swap injection stays inert on the anchored boot' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'toctou-single-read';
    my $s = start_server($name, %trusted);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the trusted run purges the object');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);

    my $forged = read_file(generation_state_path($s));
    my $ns_len = unpack('N', substr($forged, 8, 4));
    my $count = unpack('N', substr($forged, 12, 4));
    my $off = 64 + $ns_len;
    my $found = 0;
    for (1 .. $count) {
        my $len = unpack('n', substr($forged, $off + 1, 2));
        my $gen = unpack('Q>', substr($forged, $off + 3, 8));
        my $key = substr($forged, $off + 11, $len);
        if ($key eq '/cache/warm' && $gen == 2) {
            substr($forged, $off + 3, 8) = pack('Q>', 1);
            $found = 1;
        }
        $off += 11 + $len;
    }
    ok($found, 'the fixture found the purged rule in the snapshot');
    substr($forged, 56, 4) = pack('N', 0);
    substr($forged, 56, 4) = pack('N', crc32($forged));
    write_file("$s->{root}/forged-snapshot", $forged);

    # Replacing on the first descriptor-anchored open (the lease has_state
    # probe) lands before the single loading read: the read then consumes
    # the forged bytes, and the trusted digest is recomputed over exactly
    # those bytes and must refuse them.
    my $stats = "$base/$name.replace-stats";
    unlink $stats;
    my $t = start_server($name, %trusted,
                         ld_preload => $open_replace_preload,
                         env => {
                             OPEN_REPLACE_SUBSTR => '/purge-state/'
                                 . unpack('H*', 'objects') . '.state',
                             OPEN_REPLACE_SRC => "$s->{root}/forged-snapshot",
                             OPEN_REPLACE_AT => 1,
                             OPEN_REPLACE_STATS => $stats,
                         });
    ok(!-e $stats, 'the absolute-path injection never fired');
    is(namespace_view($t, 'objects')->{epoch}, $epoch,
       'the committed snapshot restores normally');
    is(request($t, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the committed purge is still in effect');
    stop_server($t);
};

# Success lines of a replacement statistic are bare numbers; a reject line
# names the gate that refused the injection. replace_rejects() returns the
# gates it saw, joined, or undef when nothing was recorded at all.
sub replace_hits {
    my ($stats) = @_;
    return 0 unless -e $stats;
    return scalar grep { /^\d+$/ } split /\n/, read_file($stats);
}

sub replace_rejects {
    my ($stats) = @_;
    return undef unless -e $stats;
    my %seen = map { /^reject (\S+) \d+$/ ? ($1 => 1) : () } split /\n/, read_file($stats);
    return %seen ? join(',', sort keys %seen) : '';
}

# -- PR80 M3: OFD locks and close-only descriptor abandonment -------------

# Pids of the cache manager and cache loader helpers of one nginx master.
# The parent pid selects them: a helper of another nginx on the same machine
# must not stand in for a helper of the fixture.
sub cache_helpers {
    my ($master) = @_;
    my @pids;
    opendir my $proc, '/proc' or die $!;
    for my $pid (grep /^\d+$/, readdir $proc) {
        open my $fh, '<', "/proc/$pid/cmdline" or next;
        local $/;
        my $cmd = <$fh>;
        close $fh;
        next unless defined $cmd;
        $cmd =~ s/\0/ /g;
        next unless $cmd =~ /nginx: cache (?:manager|loader) process/;
        push @pids, $pid if (process_parent($pid) // 0) == $master;
    }
    closedir $proc;
    return sort { $a <=> $b } @pids;
}

# The parent pid of a process, or undef when it is already gone.
sub process_parent {
    my ($pid) = @_;
    open my $fh, '<', "/proc/$pid/stat" or return undef;
    my $line = <$fh>;
    close $fh;
    return undef unless defined $line;
    my $state = substr($line, rindex($line, ')') + 1);
    return undef unless $state =~ /^ \S (\d+) /;
    return $1;
}

# How many of a process's descriptors resolve into the namespace state path.
sub state_descriptor_count {
    my ($pid, $state_dir) = @_;
    my $count = 0;
    opendir my $fds, "/proc/$pid/fd" or return 0;
    for my $fd (grep /^\d+$/, readdir $fds) {
        my $target = readlink "/proc/$pid/fd/$fd";
        $count++ if defined $target && index($target, $state_dir) == 0;
    }
    closedir $fds;
    return $count;
}

sub assert_no_state_descriptors {
    my ($s, $pids, $label) = @_;
    my $state_dir = abs_path("$s->{root}/purge-state");
    for my $pid (@$pids) {
        is(state_descriptor_count($pid, $state_dir), 0,
           "$label $pid holds no state descriptor");
    }
}

# How many of the given processes still hold an fd referencing path_part.
sub path_fd_holders {
    my ($pids, $path_part) = @_;
    my $holders = 0;
    for my $pid (@$pids) {
        opendir my $fds, "/proc/$pid/fd" or next;
        for my $fd (grep /^\d+$/, readdir $fds) {
            my $target = readlink "/proc/$pid/fd/$fd";
            $holders++ if defined $target && index($target, $path_part) >= 0;
        }
        closedir $fds;
    }
    return $holders;
}

sub shared_state_config {
    my ($s, $state_root) = @_;
    $s->{state_path} = "$state_root/purge-state";
    return config($s);
}

subtest 'a live state lock excludes a second master until the final close (daemon on)' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $s = start_server('second-master-daemon', workers => 1, strict => 1,
                         throttle => '60s', daemon => 1);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};

    # A second master on the same state directory must be refused while the
    # first one lives: the OFD lock survives daemonization, so the intruder
    # cannot take ownership of the state files.
    my $other = start_server('second-master-daemon-intruder', workers => 1,
                             strict => 1, throttle => '60s', daemon => 1,
                             config_text => sub {
                                 shared_state_config(shift, "$base/second-master-daemon")
                             },
                             expected_severe => [
                                 qr/\[alert\].*no safe cache epoch can be established/,
                             ]);
    my $view = namespace_view($other, 'objects');
    is($view->{persistence}, 'disabled', 'the intruder namespace is disabled');
    is($view->{degraded_reason}, 'lock-contention',
       'the live first master owns the state lock');
    like(read_file("$other->{root}/error.log"),
         qr/\[warn\].*locked by another live nginx master/,
         'the intruder names the contended state lock');
    my $r = request($other, '/cache/warm');
    is($r->{status}, 200, 'the intruder keeps serving requests');
    is($r->{headers}{'x-cache'}, 'BYPASS', 'the intruder serves without caching');
    is(request($other, '/cache/warm', 'PURGE')->{status}, 500,
       'the intruder refuses invalidation');

    stop_server($other);
    stop_server($s);

    # A successor after the final close owns the state again and restores it.
    my $live = start_server('second-master-daemon', workers => 1, strict => 1,
                            throttle => '60s', daemon => 1);
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'the successor restores the committed epoch');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the successor keeps the live cache entry');
    stop_server($live);
};

subtest 'a live state lock excludes a second master until the final close (daemon off)' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $s = start_server('second-master-foreground', workers => 1, strict => 1,
                         throttle => '60s');
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};

    my $other = start_server('second-master-foreground-intruder', workers => 1,
                             strict => 1, throttle => '60s',
                             config_text => sub {
                                 shared_state_config(shift, "$base/second-master-foreground")
                             },
                             expected_severe => [
                                 qr/\[alert\].*no safe cache epoch can be established/,
                             ]);
    my $view = namespace_view($other, 'objects');
    is($view->{persistence}, 'disabled', 'the intruder namespace is disabled');
    is($view->{degraded_reason}, 'lock-contention',
       'the live first master owns the state lock');
    is(request($other, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'the intruder serves without caching');
    is(request($other, '/cache/warm', 'PURGE')->{status}, 500,
       'the intruder refuses invalidation');

    stop_server($other);
    stop_server($s);

    my $live = start_server('second-master-foreground', workers => 1,
                            strict => 1, throttle => '60s');
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'the successor restores the committed epoch');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the successor keeps the live cache entry');
    stop_server($live);
};

subtest 'workers and cache helpers abandon every inherited state descriptor' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $s = start_server('descriptor-abandonment', workers => 2, strict => 1,
                         throttle => '60s', daemon => 1);
    warm($s);
    my @workers = live_workers($s);
    is(scalar @workers, 2, 'two workers are running');
    my @helpers = cache_helpers($s->{pid});
    ok(scalar @helpers >= 1, 'cache manager and loader helpers are running');

    my $state_dir = abs_path("$s->{root}/purge-state");
    ok(state_descriptor_count($s->{pid}, $state_dir) >= 2,
       'the daemon master retains the state directory and lock descriptors');

    assert_no_state_descriptors($s, \@workers, 'worker');
    assert_no_state_descriptors($s, \@helpers, 'cache helper');

    reload_server($s, 1);
    my @reloaded = live_workers($s);
    is(scalar @reloaded, 2, 'two workers run after the reload');
    ok(state_descriptor_count($s->{pid}, $state_dir) >= 2,
       'the master keeps the descriptors across a reload');
    assert_no_state_descriptors($s, \@reloaded, 'reloaded worker');
    my @reloaded_helpers = cache_helpers($s->{pid});
    ok(scalar @reloaded_helpers >= 1, 'cache helpers are running after the reload');
    assert_no_state_descriptors($s, \@reloaded_helpers, 'reloaded cache helper');

    stop_server($s);
};

subtest 'the single-process master retains the state descriptors' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $single = sub {
        my $s = shift;
        return "master_process off;\n" . config($s);
    };
    my $s = start_server('single-process-retention', workers => 1,
                         strict => 1, throttle => '60s',
                         config_text => $single);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my $state_dir = abs_path("$s->{root}/purge-state");
    ok(state_descriptor_count($s->{pid}, $state_dir) >= 2,
       'the single process retains the state directory and lock descriptors');
    stop_server($s);

    my $live = start_server('single-process-retention', workers => 1,
                            strict => 1, throttle => '60s',
                            config_text => $single);
    is(namespace_view($live, 'objects')->{epoch}, $epoch,
       'the single-process restart restores the committed epoch');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the single-process restart keeps the live cache entry');
    stop_server($live);
};

subtest 'state directory aliases are refused and the boot rolls back' => sub {
    skip_unless_trusted();
    # objects resolves its state path through a mid-path link; objects2
    # names the real directory.  Both open the same device and inode, which
    # the boot-wide deduplication must refuse instead of letting two
    # namespaces share one set of state files.
    my $name = 'state-alias-rollback';
    make_path("$base/$name/target");
    make_path("$base/$name/target/state");
    chmod 0755, "$base/$name/target/state"
        or die "cannot set up the alias fixture: $!";
    symlink "$base/$name/target", "$base/$name/through"
        or die "cannot link the alias fixture: $!";

    my $s = start_server($name, workers => 1, strict => 1,
                         throttle => '60s', expect_failure => 1,
                         config_text => sub {
                             my $s = shift;
                             $s->{state_path} = "$base/$name/through/state";
                             my $text = config($s);
                             my $extra = "    cache_purge_namespace objects2 "
                                         . "128k $base/$name/target/state;\n";
                             $text =~ s/\}\n\z/$extra}\n/
                                 or die 'cannot place the second namespace';
                             return $text;
                         });
    like(read_file("$s->{root}/error.log"),
         qr/\[emerg\].*resolve to the same state directory/,
         'the boot refuses the aliased state directories');
    is((stat("$base/$name/target/state"))[2] & 07777, 0755,
       'rollback restores the directory mode the boot tightened');
    ok(!-e "$base/$name/target/state/.lock",
       'rollback removes the lock file this boot created');
    is_deeply([grep { !/alias\.lock$/ } glob("$base/$name/target/state/*")], [],
              'rollback leaves no state artifacts behind');
};

subtest 'a lock file with a hardlink alias or foreign access is refused' => sub {
    plan skip_all => 'requires root' unless $> == 0;
    my @nobody = getpwnam('nobody');
    for my $label (qw(hardlink group-writable foreign-owned)) {
        my $name = "lock-alias-$label";
        my $dir = "$base/$name/purge-state";
        make_path($dir);
        chmod 0700, $dir or die $!;
        write_file("$dir/.lock", '');
        if ($label eq 'hardlink') {
            link "$dir/.lock", "$base/$name/alias.lock"
                or die "cannot hardlink the lock: $!";
        } elsif ($label eq 'group-writable') {
            chmod 0660, "$dir/.lock" or die $!;
        } else {
            die 'requires nobody' unless @nobody;
            chown $nobody[2], $nobody[3], "$dir/.lock" or die $!;
        }

        my $s = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
        like(read_file("$s->{root}/error.log"),
             qr/\[warn\].*namespace lock file is not a regular file owned by the nginx master/,
             "$label: startup warns about the untrusted lock file");
        my $view = namespace_view($s, 'objects');
        is($view->{persistence}, 'degraded', "$label: the namespace runs non-persistent");
        is($view->{degraded_reason}, 'state-lock', "$label: the lock is the reason");
        is(request($s, '/cache/warm')->{status}, 200,
           "$label: the namespace keeps serving");
        stop_server($s);
    }
};


subtest 'a parent-directory disabled namespace keeps its mode across reload' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server('parent-disabled-reload', %base);
    warm($s);
    stop_server($s);

    chmod 0777, $s->{root} or die "cannot open the lineage parent: $!";
    my $u = start_server('parent-disabled-reload', %base,
                         expected_severe => [
                             qr/\[warn\].*parent directory.*not be writable by its group or others/,
                             qr/\[alert\].*cache is disabled and requests pass through/,
                         ]);
    my $view = namespace_view($u, 'objects');
    is($view->{persistence}, 'disabled', 'the run starts disabled');
    is($view->{degraded_reason}, 'parent-directory', 'the reason is visible');
    is(request($u, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without caching');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while revocation is impossible');

    reload_server($u);
    my $reloaded = namespace_view($u, 'objects');
    is($reloaded->{persistence}, 'disabled',
       'reload keeps the disabled mode');
    is($reloaded->{degraded_reason}, 'parent-directory',
       'reload keeps the disabled reason');
    is($reloaded->{epoch}, $view->{epoch},
       'reload keeps the in-memory epoch');
    is(request($u, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests keep passing through after the reload');
    is(request($u, '/cache/warm', 'PURGE')->{status}, 500,
       'purge keeps being refused after the reload');
    unlike(read_file("$u->{root}/error.log"),
           qr/has no active master persistence registry/,
           'reload never rejects the disabled registry');
    stop_server($u);
    chmod 0755, $u->{root} or die "cannot repair the lineage parent: $!";
};

subtest 'a failed running-marker sync closes its descriptor and leaks nothing' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $name = 'marker-sync-fail';
    my %base = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server($name, %base);
    warm($s);
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    # The dirty boot recreates the marker first; failing its fsync must
    # not leak the temporary descriptor even though the boot then disables
    # the namespace.
    my $stats = "$base/$name.fsync-stats";
    unlink $stats;
    my $token = unpack('H*', 'objects');
    my $f = start_server($name, %base,
                         ld_preload => $fsync_preload,
                         env => {
                             FSYNC_FAIL_OPEN_SUBSTR => "$token.",
                             FSYNC_FAIL_STATS => $stats,
                         },
                         expected_severe => [
                             qr/\[emerg\].*cannot sync the running marker/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    is(read_file($stats), "1\n",
       'the fsync injection fired on the marker temporary file');
    my $view = namespace_view($f, 'objects');
    is($view->{persistence}, 'disabled', 'the failed marker disables the run');
    my $state_dir = abs_path("$f->{root}/purge-state");
    my $master = $f->{pid};
    my $leaked = 0;
    for my $probe ($master, live_workers($f), cache_helpers($master)) {
        opendir my $fds, "/proc/$probe/fd" or next;
        for my $fd (grep /^\d+$/, readdir $fds) {
            my $target = readlink "/proc/$probe/fd/$fd";
            $leaked++ if defined $target
                         && index($target, "$state_dir/") == 0
                         && $target =~ /\.tmp \(deleted\)\z/;
        }
        closedir $fds;
    }
    is($leaked, 0, 'no deleted marker temporary leaks in any process');
    stop_server($f);
};

subtest 'a SIGKILLed master releases the state lock for a successor (daemon on)' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $s = start_server('sigkill-successor-daemon', workers => 1,
                         strict => 1, throttle => '60s', daemon => 1);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    # The daemon master is not a child of the test: waitpid() returns at
    # once, and a successor started too early measures the lock of a master
    # that is still being torn down.
    await(sub { !pid_running($pid) }, 'the killed master did not exit', 10);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    my $live = start_server('sigkill-successor-daemon', workers => 1,
                            strict => 1, throttle => '60s', daemon => 1);
    my $view = namespace_view($live, 'objects');
    ok(!exists $view->{persistence},
       'the successor acquires the state lock and runs persistent');
    isnt($view->{epoch}, $epoch,
         'the crashed run left dirty evidence and the epoch rotates');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the rotated generation does not serve the old body');
    stop_server($live);
};

subtest 'a SIGKILLed master releases the state lock for a successor (daemon off)' => sub {
    skip_unless_trusted();
    plan skip_all => 'requires /proc fd inspection' unless -d '/proc/self/fd';

    my $s = start_server('sigkill-successor-foreground', workers => 1,
                         strict => 1, throttle => '60s');
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    my $live = start_server('sigkill-successor-foreground', workers => 1,
                            strict => 1, throttle => '60s');
    my $view = namespace_view($live, 'objects');
    ok(!exists $view->{persistence},
       'the successor acquires the state lock and runs persistent');
    isnt($view->{epoch}, $epoch,
         'the crashed run left dirty evidence and the epoch rotates');
    stop_server($live);
};



subtest 'an epoch I/O degraded run revokes restore before accepting PURGE' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %fixed = (ld_preload => $fixed_epoch_preload,
                 env => { FIXED_EPOCH_1 => 1111111111,
                          FIXED_EPOCH_2 => 2222222222 });
    my $name = 'epoch-degrade-revoke';
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         %fixed);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    my $lineage = read_file(lineage_path($s));
    ok(-f lease_path($s), 'the clean run committed a CLEAN lease');

    # Both the lease open and the first epoch creation fail with EMFILE:
    # restore is refused and epoch creation hits the ordinary I/O error
    # branch.  The degraded run accepts invalidations, so it must revoke
    # automatic restore BEFORE serving; otherwise the next clean boot
    # would resurrect the purged object from the untouched CLEAN set.
    my $lease_name = substr(lease_path($s), length(lease_path($s)) - 46);
    my $f = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         %fixed,
                         ld_preload => "$fixed_epoch_preload:$open_preload",
                         env => {
                             FIXED_EPOCH_1 => 1111111111,
                             FIXED_EPOCH_2 => 2222222222,
                             OPEN_FAIL_SUBSTR => $lease_name,
                             OPEN_FAIL_SUBSTR2 => '1111111111',
                         },
                         expected_severe => [
                             qr/\[emerg\].*cannot create a new epoch/,
                             qr/\[alert\].*running non-persistent for this run \(state-directory\)/,
                         ]);
    my $view = namespace_view($f, 'objects');
    is($view->{persistence}, 'degraded',
       'the ordinary epoch error runs the namespace degraded');
    is($view->{degraded_reason}, 'state-directory',
       'the state directory is the reason');
    isnt(read_file(lineage_path($f)), $lineage,
         'the degraded boot revoked the trusted lineage record before serving');
    is(request($f, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the degraded run still serves the warmed object');
    is(request($f, '/cache/warm', 'PURGE')->{status}, 200,
       'the degraded run accepts the invalidation');
    stop_server($f);

    # A plain restart must never restore the pre-degraded snapshot: the
    # poisoned lineage record forbids it and the epoch rotates.
    my $live = start_server($name, workers => 1, strict => 1,
                            throttle => '60s',
                            expected_severe => [
                                qr/\[emerg\].*cannot create a new epoch/,
                            ]);
    isnt(namespace_view($live, 'objects')->{epoch}, $epoch,
         'the revoked run starts cold with a rotated epoch');
    is(request($live, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the invalidated object is never resurrected by a clean boot');
    like(read_file("$live->{root}/error.log"),
         qr/\[warn\].*refusing to restore.*lease/s,
         'the refusal names the revoked lineage');
    stop_server($live);
};

subtest 'a degraded epoch error without a reliable revocation stays disabled' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %fixed = (ld_preload => $fixed_epoch_preload,
                 env => { FIXED_EPOCH_1 => 1111111111,
                          FIXED_EPOCH_2 => 2222222222 });
    my $name = 'epoch-degrade-norevoke';
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         %fixed);
    warm($s);
    stop_server($s);

    # The lineage path occupied by a directory makes the revocation
    # poison fail; the epoch I/O error may not degrade-cache without a
    # revocation, so the run stays disabled and refuses invalidation.
    unlink lineage_path($s) or die "cannot clear the lineage record: $!";
    mkdir lineage_path($s) or die "cannot occupy the lineage path: $!";
    my $lease_name = substr(lease_path($s), length(lease_path($s)) - 46);
    my $f = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         %fixed,
                         ld_preload => "$fixed_epoch_preload:$open_preload",
                         env => {
                             FIXED_EPOCH_1 => 1111111111,
                             FIXED_EPOCH_2 => 2222222222,
                             OPEN_FAIL_SUBSTR => $lease_name,
                             OPEN_FAIL_SUBSTR2 => '1111111111',
                         },
                         expected_severe => [
                             qr/\[emerg\].*cannot create a new epoch/,
                             qr/\[alert\].*no safe cache epoch can be established/,
                         ]);
    my $view = namespace_view($f, 'objects');
    is($view->{persistence}, 'disabled',
       'no revocation means no degraded caching');
    is(request($f, '/cache/warm')->{headers}{'x-cache'}, 'BYPASS',
       'requests pass through without caching');
    is(request($f, '/cache/warm', 'PURGE')->{status}, 500,
       'purge is refused while the revocation is impossible');
    stop_server($f);

    rmdir lineage_path($f) or die "cannot free the lineage path: $!";
};



subtest 'a short or failed swap write never records a success hit' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');

    # WRITE_FAIL: the very first target write fails.  The snapshot must
    # stay byte-identical and no success statistic may appear.
    {
        my $name = 'swap-write-fail';
        my $s = start_server($name, %trusted);
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);
        my $body = read_file(generation_state_path($s));

        my $forged = $body;
        substr($forged, 56, 4) = pack('N', 0);
        substr($forged, 56, 4) = pack('N', crc32($forged) ^ 0xFFFFFFFF);
        write_file("$s->{root}/forged-snapshot", $forged);

        my $stats = "$base/$name.replace-stats";
        unlink $stats;
        my $t = start_server($name, %trusted,
                             ld_preload => $open_replace_preload,
                             env => {
                                 OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                     . '.state',
                                 OPEN_REPLACE_SRC => "$s->{root}/forged-snapshot",
                                 OPEN_REPLACE_AT => 1,
                                 OPEN_REPLACE_STATS => $stats,
                                 OPEN_REPLACE_WRITE_FAIL => 1,
                             });
        is(replace_rejects($stats), 'write', 'the failed write is recorded as a rejected injection');
        is(replace_hits($stats), 0, 'a failed write records no success hit');
        is(read_file(generation_state_path($t)), $body,
           'the failed write left the snapshot bytes untouched');
        is(namespace_view($t, 'objects')->{epoch}, $epoch,
           'the untouched snapshot restores normally');
        stop_server($t);
    }

    # WRITE_LIMIT: the target write stops mid-file.  Provably partial
    # forged bytes land, the corrupted body is refused and the epoch
    # rotates -- but the success statistic must stay absent.
    {
        my $name = 'swap-short-write';
        my $s = start_server($name, %trusted);
        warm($s);
        is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
           'the trusted run purges the object');
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);
        my $body = read_file(generation_state_path($s));

        my $forged = $body;
        my $ns_len = unpack('N', substr($forged, 8, 4));
        my $count = unpack('N', substr($forged, 12, 4));
        my $off = 64 + $ns_len;
        my $found = 0;
        for (1 .. $count) {
            my $len = unpack('n', substr($forged, $off + 1, 2));
            my $gen = unpack('Q>', substr($forged, $off + 3, 8));
            my $key = substr($forged, $off + 11, $len);
            if ($key eq '/cache/warm' && $gen == 2) {
                substr($forged, $off + 3, 8) = pack('Q>', 1);
                $found = 1;
            }
            $off += 11 + $len;
        }
        ok($found, 'the fixture found the purged rule in the snapshot');
        substr($forged, 56, 4) = pack('N', 0);
        substr($forged, 56, 4) = pack('N', crc32($forged));
        write_file("$s->{root}/forged-snapshot", $forged);

        my $stats = "$base/$name.replace-stats";
        unlink $stats;
        my $t = start_server($name, %trusted,
                             ld_preload => $open_replace_preload,
                             env => {
                                 OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                     . '.state',
                                 OPEN_REPLACE_SRC => "$s->{root}/forged-snapshot",
                                 OPEN_REPLACE_AT => 1,
                                 OPEN_REPLACE_STATS => $stats,
                                 OPEN_REPLACE_WRITE_LIMIT => 64,
                             });
        is(replace_rejects($stats), 'write', 'the short write is recorded as a rejected injection');
        is(replace_hits($stats), 0, 'a short write records no success hit');
        my $mixed = read_file(generation_state_path($t));
        is(substr($mixed, 56, 4), substr($forged, 56, 4),
           'the forged CRC prefix landed on disk');
        isnt(substr($mixed, 56, 4), substr($body, 56, 4),
             'the landed bytes really are the forged prefix');
        isnt($mixed, $forged, 'the full forged body did not land');
        isnt(namespace_view($t, 'objects')->{epoch}, $epoch,
             'the corrupted body is refused and the epoch rotates');
        like(read_file("$t->{root}/error.log"),
             qr/\[warn\].*refusing to restore.*lease/s,
             'the refusal is explicit in the log');
        stop_server($t);
    }

    # SRC_READ_FAIL: a regular source whose read fails must record no
    # success statistic and must not leak the source descriptor in any
    # process.  (A directory as source is refused earlier by the fstat
    # regular-file gate; this mode drives the real read-error branch.)
    {
        my $name = 'swap-src-read-fail';
        my $s = start_server($name, %trusted);
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);
        my $body = read_file(generation_state_path($s));

        my $forged = $body;
        substr($forged, 56, 4) = pack('N', 0);
        substr($forged, 56, 4) = pack('N', crc32($forged) ^ 0xFFFFFFFF);
        my $srcfile = "$s->{root}/forged-snapshot";
        write_file($srcfile, $forged);

        my $stats = "$base/$name.replace-stats";
        unlink $stats;
        my $t = start_server($name, %trusted,
                             ld_preload => $open_replace_preload,
                             env => {
                                 OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                     . '.state',
                                 OPEN_REPLACE_SRC => $srcfile,
                                 OPEN_REPLACE_AT => 1,
                                 OPEN_REPLACE_STATS => $stats,
                                 OPEN_REPLACE_SRC_READ_FAIL => 1,
                             });
        is(replace_rejects($stats), 'source-read', 'the failed source read is recorded as a rejected injection');
        is(replace_hits($stats), 0, 'a source read error records no success hit');
        my @pids = ($t->{pid}, live_workers($t), cache_helpers($t->{pid}));
        is(path_fd_holders(\@pids, $srcfile), 0,
           'the failed source read closed its descriptor everywhere');
        is(read_file(generation_state_path($t)), $body,
           'the failed source read left the snapshot untouched');
        is(namespace_view($t, 'objects')->{epoch}, $epoch,
           'the untouched snapshot restores normally');
        stop_server($t);
    }
};



subtest 'an oversized replacement source is rejected before the target' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'swap-oversize-source';
    my $s = start_server($name, %trusted);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);
    my $body = read_file(generation_state_path($s));

    # A sparse source one byte past the 64 MiB snapshot bound: the bound
    # gate must refuse it before any target write, with no success hit.
    my $bigsrc = "$s->{root}/oversize-source";
    write_file($bigsrc, $body);
    truncate $bigsrc, 64 * 1024 * 1024 + 1
        or die "cannot size the oversized source: $!";

    my $stats = "$base/$name.replace-stats";
    unlink $stats;
    my $t = start_server($name, %trusted,
                         ld_preload => $open_replace_preload,
                         env => {
                             OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                 . '.state',
                             OPEN_REPLACE_SRC => $bigsrc,
                             OPEN_REPLACE_AT => 1,
                             OPEN_REPLACE_STATS => $stats,
                         });
    is(read_file($stats), "reject source 1\n",
       'the oversized source was rejected at the bound gate');
    is(read_file(generation_state_path($t)), $body,
       'the oversized source never reached the target');
    is(namespace_view($t, 'objects')->{epoch}, $epoch,
       'the untouched snapshot restores normally');
    stop_server($t);
};


subtest 'a mismatched-size replacement source leaves the target untouched' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');

    # Short source: a proper prefix of the snapshot.  The same-size gate
    # must refuse before any write, so the old suffix can never be
    # spliced with a forged prefix, and no success may be recorded.
    {
        my $name = 'swap-short-source';
        my $s = start_server($name, %trusted);
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);
        my $body = read_file(generation_state_path($s));

        my $srcfile = "$s->{root}/short-source";
        write_file($srcfile, substr($body, 0, 37));

        my $stats = "$base/$name.replace-stats";
        unlink $stats;
        my $t = start_server($name, %trusted,
                             ld_preload => $open_replace_preload,
                             env => {
                                 OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                     . '.state',
                                 OPEN_REPLACE_SRC => $srcfile,
                                 OPEN_REPLACE_AT => 1,
                                 OPEN_REPLACE_STATS => $stats,
                             });
        is(read_file($stats), "reject target 1\n",
           'the short source was rejected at the same-size gate');
        is(read_file(generation_state_path($t)), $body,
           'the short source left the snapshot byte-identical');
        my @pids = ($t->{pid}, live_workers($t), cache_helpers($t->{pid}));
        is(path_fd_holders(\@pids, $srcfile), 0,
           'the rejected short source closed its descriptor everywhere');
        is(namespace_view($t, 'objects')->{epoch}, $epoch,
           'the untouched snapshot restores normally');
        stop_server($t);
    }

    # Empty source: nothing can replace a nonempty snapshot.  The gate
    # must refuse, leave the target byte-identical and record no success.
    {
        my $name = 'swap-empty-source';
        my $s = start_server($name, %trusted);
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        stop_server($s);
        my $body = read_file(generation_state_path($s));

        my $srcfile = "$s->{root}/empty-source";
        write_file($srcfile, '');

        my $stats = "$base/$name.replace-stats";
        unlink $stats;
        my $t = start_server($name, %trusted,
                             ld_preload => $open_replace_preload,
                             env => {
                                 OPEN_REPLACE_SUBSTR => unpack('H*', 'objects')
                                     . '.state',
                                 OPEN_REPLACE_SRC => $srcfile,
                                 OPEN_REPLACE_AT => 1,
                                 OPEN_REPLACE_STATS => $stats,
                             });
        is(read_file($stats), "reject target 1\n",
           'the empty source was rejected at the same-size gate');
        is(read_file(generation_state_path($t)), $body,
           'the empty source left the snapshot byte-identical');
        my @pids = ($t->{pid}, live_workers($t), cache_helpers($t->{pid}));
        is(path_fd_holders(\@pids, $srcfile), 0,
           'the rejected empty source closed its descriptor everywhere');
        is(namespace_view($t, 'objects')->{epoch}, $epoch,
           'the untouched snapshot restores normally');
        stop_server($t);
    }
};

# Publication-failure preload: every injection is gated on an arm file the
# test creates only inside the window it drives, so boot-time operations stay
# untouched.  Opens track the snapshot temporary file, the snapshot file and
# the state directory descriptor; the armed hooks fail exactly one named
# operation and record an honest hit line per firing.  The zero-progress
# write modes deliberately leave errno untouched: the product must treat
# them as hard errors on its own.
my $publish_preload = "$base/publish-fail.so";
{
    my $source = "$base/publish-fail.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_openat64)(int, const char *, int, ...);
static ssize_t (*real_write)(int, const void *, size_t);
static ssize_t (*real_read)(int, void *, size_t);
static int (*real_fstat)(int, struct stat *);
static int (*real_fstat64)(int, struct stat64 *);
static int (*real_fsync)(int);
static int (*real_close)(int);
static int (*real_renameat)(int, const char *, int, const char *);
static int (*real_unlinkat)(int, const char *, int);
static DIR *(*real_fdopendir)(int);
static struct dirent *(*real_readdir)(DIR *);
static struct dirent64 *(*real_readdir64)(DIR *);
static int tmp_fd = -1, dir_fd = -1, snap_fd = -1;
static long short_zero_progress;
static const char *which(void) { return getenv("PUBLISH_FAIL_WHICH"); }
static int armed(void)
{
    const char *a = getenv("PUBLISH_FAIL_ARM");
    int saved, ready;
    if (!a || !*a) { return 0; }
    /* access(2) on the absent arm file sets ENOENT; hooks must not leak
     * errno into the caller, whose contract allows libc to leave errno
     * arbitrary across these very calls. */
    saved = errno;
    errno = 0;
    ready = access(a, F_OK) == 0;
    errno = saved;
    return ready;
}
static int has_suffix(const char *path, const char *suffix)
{
    size_t lp = strlen(path), ls = strlen(suffix);
    return lp >= ls && memcmp(path + lp - ls, suffix, ls) == 0;
}
static void note(const char *what)
{
    const char *stats = getenv("PUBLISH_FAIL_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (!f) { return; }
    fprintf(f, "%s\n", what);
    fclose(f);
}
static void track_open(const char *path, int flags, int fd)
{
    if (fd < 0) { return; }
    if ((flags & O_EXCL) && has_suffix(path, ".tmp")) { tmp_fd = fd; }
    if ((flags & O_DIRECTORY) && strstr(path, "purge-state")) { dir_fd = fd; }
    if (!(flags & O_EXCL) && has_suffix(path, ".state")) { snap_fd = fd; }
}
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_open) { real_open = dlsym(RTLD_NEXT, "open"); }
    fd = (flags & O_CREAT) ? real_open(path, flags, mode) : real_open(path, flags);
    track_open(path, flags, fd);
    return fd;
}
int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_open64) { real_open64 = dlsym(RTLD_NEXT, "open64"); }
    fd = (flags & O_CREAT) ? real_open64(path, flags, mode) : real_open64(path, flags);
    track_open(path, flags, fd);
    return fd;
}
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_openat) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                           : real_openat(dirfd, path, flags);
    track_open(path, flags, fd);
    return fd;
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_openat64) { real_openat64 = dlsym(RTLD_NEXT, "openat64"); }
    fd = (flags & O_CREAT) ? real_openat64(dirfd, path, flags, mode)
                           : real_openat64(dirfd, path, flags);
    track_open(path, flags, fd);
    return fd;
}
ssize_t write(int fd, const void *buf, size_t count)
{
    if (!real_write) { real_write = dlsym(RTLD_NEXT, "write"); }
    if (armed() && which()) {
        if (fd == tmp_fd) {
            if (strcmp(which(), "write-zero") == 0) {
                /* Zero progress without touching errno: the product must
                 * hard-fail this on its own. */
                note("write-zero");
                return 0;
            }
            if (strcmp(which(), "write-short-zero") == 0) {
                /* One byte of real progress, then a stuck zero-progress write. */
                note("write-short-zero");
                if (short_zero_progress++ == 0) { return real_write(fd, buf, 1); }
                return 0;
            }
            if (strcmp(which(), "write") == 0) {
                note("write");
                errno = EIO;
                return -1;
            }
        }
    }
    return real_write(fd, buf, count);
}
ssize_t read(int fd, void *buf, size_t count)
{
    if (!real_read) { real_read = dlsym(RTLD_NEXT, "read"); }
    if (armed() && which() && strcmp(which(), "snap-read") == 0
        && fd == snap_fd)
    {
        note("snap-read");
        errno = EIO;
        return -1;
    }
    return real_read(fd, buf, count);
}
static int snapshot_stat_fault(int fd)
{
    if (armed() && which() && strcmp(which(), "snap-fstat") == 0
        && fd == snap_fd)
    {
        note("snap-fstat");
        errno = EIO;
        return 1;
    }
    return 0;
}
#if defined(__GLIBC__) && __GLIBC__ == 2 && __GLIBC_MINOR__ < 33
/*
 * glibc before 2.33 calls fstat through __fxstat and exports no fstat of its
 * own: a hook named fstat is never entered, and dlsym would find no real
 * fstat to pass through to. The versioned entry points are hooked instead.
 */
static int (*real_fxstat)(int, int, struct stat *);
static int (*real_fxstat64)(int, int, struct stat64 *);
int __fxstat(int ver, int fd, struct stat *sb)
{
    if (!real_fxstat) { real_fxstat = dlsym(RTLD_NEXT, "__fxstat"); }
    return snapshot_stat_fault(fd) ? -1 : real_fxstat(ver, fd, sb);
}
int __fxstat64(int ver, int fd, struct stat64 *sb)
{
    if (!real_fxstat64) { real_fxstat64 = dlsym(RTLD_NEXT, "__fxstat64"); }
    return snapshot_stat_fault(fd) ? -1 : real_fxstat64(ver, fd, sb);
}
int fstat(int fd, struct stat *sb) { return __fxstat(_STAT_VER, fd, sb); }
int fstat64(int fd, struct stat64 *sb) { return __fxstat64(_STAT_VER, fd, sb); }
#else
int fstat(int fd, struct stat *sb)
{
    if (!real_fstat) { real_fstat = dlsym(RTLD_NEXT, "fstat"); }
    return snapshot_stat_fault(fd) ? -1 : real_fstat(fd, sb);
}
int fstat64(int fd, struct stat64 *sb)
{
    if (!real_fstat64) { real_fstat64 = dlsym(RTLD_NEXT, "fstat64"); }
    return snapshot_stat_fault(fd) ? -1 : real_fstat64(fd, sb);
}
#endif
int fsync(int fd)
{
    if (!real_fsync) { real_fsync = dlsym(RTLD_NEXT, "fsync"); }
    if (armed() && which()) {
        if (strcmp(which(), "file-fsync") == 0 && fd == tmp_fd) {
            note("file-fsync");
            errno = EIO;
            return -1;
        }
        if (strcmp(which(), "dir-fsync") == 0 && fd == dir_fd) {
            note("dir-fsync");
            errno = EIO;
            return -1;
        }
    }
    return real_fsync(fd);
}
int close(int fd)
{
    int fail = 0;
    if (!real_close) { real_close = dlsym(RTLD_NEXT, "close"); }
    if (armed() && which() && strcmp(which(), "close") == 0 && fd == tmp_fd) {
        note("close");
        errno = EIO;
        fail = 1;
    }
    if (fd == tmp_fd) { tmp_fd = -1; }
    if (fd == dir_fd) { dir_fd = -1; }
    if (fd == snap_fd) { snap_fd = -1; }
    /* Linux releases the descriptor even when close() reports EIO. */
    if (fail) { (void) real_close(fd); errno = EIO; return -1; }
    return real_close(fd);
}
int renameat(int oldfd, const char *oldp, int newfd, const char *newp)
{
    if (!real_renameat) { real_renameat = dlsym(RTLD_NEXT, "renameat"); }
    if (armed() && which() && strcmp(which(), "rename") == 0
        && has_suffix(oldp, ".tmp"))
    {
        note("rename");
        errno = EIO;
        return -1;
    }
    return real_renameat(oldfd, oldp, newfd, newp);
}
int unlinkat(int dirfd, const char *path, int flags)
{
    if (!real_unlinkat) { real_unlinkat = dlsym(RTLD_NEXT, "unlinkat"); }
    if (armed() && which() && strcmp(which(), "unlink") == 0
        && has_suffix(path, ".running"))
    {
        note("unlink");
        errno = EIO;
        return -1;
    }
    return real_unlinkat(dirfd, path, flags);
}
DIR *fdopendir(int fd)
{
    if (!real_fdopendir) { real_fdopendir = dlsym(RTLD_NEXT, "fdopendir"); }
    if (armed() && which() && strcmp(which(), "fdopendir") == 0) {
        note("fdopendir");
        errno = EIO;
        return NULL;
    }
    return real_fdopendir(fd);
}
struct dirent *readdir(DIR *d)
{
    if (!real_readdir) { real_readdir = dlsym(RTLD_NEXT, "readdir"); }
    if (armed() && which() && strcmp(which(), "readdir") == 0) {
        /* The directory stream exists; this is the iteration failure. */
        note("readdir");
        errno = EIO;
        return NULL;
    }
    return real_readdir(d);
}
struct dirent64 *readdir64(DIR *d)
{
    if (!real_readdir64) { real_readdir64 = dlsym(RTLD_NEXT, "readdir64"); }
    if (armed() && which() && strcmp(which(), "readdir") == 0) {
        /* The LFS alias reports under the same logical hit. */
        note("readdir");
        errno = EIO;
        return NULL;
    }
    return real_readdir64(d);
}
C
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', $source,
           '-o', $publish_preload, '-ldl') == 0
        or die 'cannot compile the publish failure preload';
}

# Every contract of the committed snapshot format is validated through the
# temporary model.  The trusted lineage record binds the whole snapshot with
# a SHA-1 digest, so exercising the format validator end to end means
# resealing the committed state exactly as an honest writer of a malformed
# image would: the snapshot CRC32, the lineage digest and record CRC, and --
# for the one case that edits the epoch digits -- the restore-lease epoch
# too.  Without that reforge the digest layer refuses first, which the
# body-replacement tests already cover; with it, the boot reaches the format
# validator and the named contract must appear in the log.
subtest 'malformed persisted snapshots are refused loudly and rotated' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $name = 'snapshot-validate-corpus';
    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $s = start_server($name, %trusted);
    warm($s);
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the fixture records an invalidation');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    stop_server($s);

    my $state = generation_state_path($s);
    my $lineage = lineage_path($s);
    my $lease = lease_path($s);

    my $reforge = sub {
        my ($snapshot, %opts) = @_;
        if ($opts{snapshot_crc}) {
            substr($snapshot, 56, 4) = pack('N', 0);
            substr($snapshot, 56, 4) = pack('N', crc32($snapshot));
        }
        write_file($state, $snapshot);
        my $record = read_file($lineage);
        if ($opts{lease_epoch}) {
            substr($record, 8, 10) = substr($snapshot, 24, 10);
        }
        substr($record, 34, 20) = sha1('objects' . $snapshot);
        substr($record, 54, 4) = pack('N', 0);
        substr($record, 54, 4) = pack('N', crc32($record));
        write_file($lineage, $record);
        if ($opts{lease_epoch}) {
            my $lrec = read_file($lease);
            substr($lrec, 16, 10) = substr($snapshot, 24, 10);
            # The lease checksum covers the record without its trailing
            # four checksum bytes, exactly like the C reader verifies.
            my $total = length($lrec);
            my $body = substr($lrec, 0, $total - 4);
            substr($lrec, $total - 4, 4) = pack('N', crc32($body));
            write_file($lease, $lrec);
        }
    };

    my @cases = (
        { label => 'unknown rule kind',
          mutate => sub { substr($_[0], 64 + 7, 1) = chr(2) },
          refusal => 'snapshot rule kind is unknown' },
        { label => 'zero key length',
          mutate => sub { substr($_[0], 64 + 7 + 1, 2) = pack('n', 0) },
          refusal => 'snapshot rule key length is out of range' },
        { label => 'oversized key length',
          mutate => sub { substr($_[0], 64 + 7 + 1, 2) = pack('n', 8097) },
          refusal => 'snapshot rule key length is out of range' },
        { label => 'zero rule generation',
          mutate => sub { substr($_[0], 64 + 7 + 3, 8) = pack('Q>', 0) },
          refusal => 'snapshot rule generation is outside the persisted range' },
        { label => 'rule generation above serial',
          mutate => sub { substr($_[0], 64 + 7 + 3, 8) = pack('Q>', 3) },
          refusal => 'snapshot rule generation is outside the persisted range' },
        { label => 'rule generation at the baseline',
          mutate => sub { substr($_[0], 64 + 7 + 3, 8) = pack('Q>', 1) },
          refusal => 'snapshot rule generation is outside the persisted range' },
        { label => 'reserved header field',
          mutate => sub { substr($_[0], 16, 1) = chr(1) },
          refusal => 'snapshot reserved header fields are not zero' },
        { label => 'non-decimal epoch',
          mutate => sub { substr($_[0], 24, 1) = 'x' },
          refusal => 'snapshot epoch is not ten decimal digits',
          lease_epoch => 1 },
        { label => 'rule count beyond the image',
          mutate => sub { substr($_[0], 12, 4) = pack('N', 9) },
          refusal => 'snapshot rule count exceeds the image' },
        { label => 'corrupt checksum',
          mutate => sub {
              substr($_[0], -1, 1) =
                  chr(ord(substr($_[0], -1, 1)) ^ 0x01);
          },
          refusal => 'snapshot CRC32 mismatch',
          snapshot_crc => 0 },
        # The remaining two shape violations need a second rule: duplicates
        # and trailing bytes.
        { label => 'duplicate rule',
          mutate => sub {
              my $count = unpack('N', substr($_[0], 12, 4));
              my $nslen = unpack('N', substr($_[0], 8, 4));
              my $first = substr($_[0], 64 + $nslen,
                                 11 + length('/cache/warm'));
              substr($_[0], 12, 4) = pack('N', $count + 1);
              $_[0] .= $first;
          },
          refusal => 'snapshot has duplicate rules' },
        { label => 'trailing byte',
          mutate => sub { $_[0] .= 'Z' },
          refusal => 'snapshot has trailing bytes after its rules' },
    );

    for my $case (@cases) {
        my $snapshot = read_file($state);
        $case->{mutate}->($snapshot);
        $reforge->($snapshot,
                   snapshot_crc => $case->{snapshot_crc} // 1,
                   $case->{lease_epoch} ? (lease_epoch => 1) : ());
        write_file("$s->{root}/error.log", '');

        my $again = start_server($name, %trusted);
        my $log = read_file("$again->{root}/error.log");
        my $now = namespace_view($again, 'objects')->{epoch};
        isnt($now, $epoch,
             "$case->{label}: the epoch rotates instead of restoring");
        like($log,
             qr/\[warn\].*refusing to restore the persisted state: \Q$case->{refusal}\E/,
             "$case->{label}: the named contract is in the log")
            or diag("boot log:\n$log");
        is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
           "$case->{label}: no invalidated entry can come back");
        # Record the invalidation again and stop cleanly: every iteration
        # then mutates the same canonical one-rule snapshot, and the lease
        # and lineage records are freshly committed and consistent.
        is(request($again, '/cache/warm', 'PURGE')->{status}, 200,
           "$case->{label}: the rotated boot records the invalidation again");
        $epoch = $now;
        stop_server($again);
    }
};

# Each durable-publication failure window must preserve dirty evidence and
# never report a clean committed state falsely: the marker stays, the lease
# never turns clean (or, for the marker-removal window, the marker outlives
# the clean lease), and the next boot rotates instead of restoring.
subtest 'publication failure windows preserve dirty evidence' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');

    # window: name, expected log, whether the committed snapshot file must
    # stay byte-identical (the failed publication never replaced it)
    for my $window (['write', qr/cannot publish the snapshot temporary file/, 1],
                    ['write-zero', qr/cannot publish the snapshot temporary file/, 1],
                    ['write-short-zero', qr/cannot publish the snapshot temporary file/, 1],
                    ['close', qr/cannot publish the snapshot temporary file/, 1],
                    ['file-fsync', qr/cannot publish the snapshot temporary file/, 1],
                    ['rename', qr/cannot replace/, 1],
                    ['dir-fsync', qr/cannot sync the state directory/, 0])
    {
        my ($which, $log, $target_unchanged) = @$window;
        my $name = "publish-fail-$which";
        my $stats = "$base/$name.stats";
        my $arm = "$base/$name.arm";
        unlink $stats, $arm;

        my $s = start_server($name, %trusted,
                             ld_preload => $publish_preload,
                             env => { PUBLISH_FAIL_WHICH => $which,
                                      PUBLISH_FAIL_STATS => $stats,
                                      PUBLISH_FAIL_ARM => $arm });
        warm($s);
        is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
           "$which: the run records an invalidation");
        my $epoch = namespace_view($s, 'objects')->{epoch};
        write_file($arm, '');
        stop_server($s);
        unlink $arm;

        # daemon-off shutdown may persist twice (the early watchdog and the
        # final shutdown); every attempt must hit the same window and no
        # other mechanism may fire.
        my @hits = split /\n/, read_file($stats);
        ok(@hits >= 1 && (grep { $_ ne $which } @hits) == 0,
           "$which: every persist attempt hit the $which window and none other");
        like(read_file("$s->{root}/error.log"), $log,
             "$which: the failure is named in the log");
        ok(-e running_marker_path($s),
           "$which: the dirty marker survives the failed publication");
        if ($target_unchanged) {
            ok(!-e generation_state_path($s),
               "$which: the failed publication never created the snapshot");
        } else {
            ok(-f generation_state_path($s),
               "$which: the directory-fsync failure keeps the renamed snapshot");
        }

        my $again = start_server($name, %trusted);
        isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
             "$which: the next boot rotates instead of restoring");
        is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
           "$which: the purged entry cannot resurrect");
        stop_server($again);
    }

    # The marker-removal window is different: the snapshot, the lineage
    # record and the CLEAN lease all committed; only the marker unlink
    # failed.  The next boot must still treat the namespace as dirty and
    # rotate -- a conservative, never-false-clean reading of the evidence.
    {
        my $name = 'publish-fail-unlink';
        my $stats = "$base/$name.stats";
        my $arm = "$base/$name.arm";
        unlink $stats, $arm;

        my $s = start_server($name, %trusted,
                             ld_preload => $publish_preload,
                             env => { PUBLISH_FAIL_WHICH => 'unlink',
                                      PUBLISH_FAIL_STATS => $stats,
                                      PUBLISH_FAIL_ARM => $arm });
        warm($s);
        my $epoch = namespace_view($s, 'objects')->{epoch};
        write_file($arm, '');
        stop_server($s);
        unlink $arm;

        my @uhits = split /\n/, read_file($stats);
        ok(@uhits >= 1 && (grep { $_ ne 'unlink' } @uhits) == 0,
           'unlink: every marker-removal attempt hit the unlink window and none other');
        like(read_file("$s->{root}/error.log"),
             qr/cannot remove the running marker/,
             'unlink: the failed marker removal is named');
        ok(-e running_marker_path($s),
           'unlink: the marker outlives the clean lease');

        my $again = start_server($name, %trusted);
        isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
             'unlink: a conservative boot rotates despite the clean lease');
        is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
           'unlink: the old epoch cannot come back');
        stop_server($again);
    }
};

# The boot-time snapshot load itself must fail closed under fstat and read
# faults: the committed snapshot is refused loudly, the epoch rotates and
# no stale entry can be served.  The arm file exists from boot here, so the
# injection is inert without it -- that dormant case proves the restore
# really drove the observed behavior.
subtest 'snapshot load fstat and read faults refuse the restore' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'snapshot-load-fault';
    my $stats = "$base/$name.stats";

    my $s = start_server($name, %trusted);
    warm($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the fixture confirms a warm committed entry');
    stop_server($s);

    # The epoch of the committed state a fault boot is given, and the log
    # of that boot alone: each case must refuse what it was handed, not
    # repeat a rotation or a refusal of the case before.
    my $input = $epoch;
    for my $mode (['snap-read', 'read'], ['snap-fstat', 'fstat']) {
        my ($which, $label) = @$mode;
        my $arm = "$base/$name-$which.arm";
        my $log = "$base/$name/error.log";
        my $logmark = -f $log ? length read_file($log) : 0;
        unlink $stats, $arm;
        write_file($arm, '');

        my $failing = start_server($name, %trusted,
                                   ld_preload => $publish_preload,
                                   env => { PUBLISH_FAIL_WHICH => $which,
                                            PUBLISH_FAIL_STATS => $stats,
                                            PUBLISH_FAIL_ARM => $arm });
        my @hits = split /\n/, read_file($stats);
        ok((grep { $_ eq $which } @hits) >= 1,
           "$label fault: the injection hit the snapshot load");
        isnt(namespace_view($failing, 'objects')->{epoch}, $input,
             "$label fault: the epoch rotates instead of restoring");
        like(substr(read_file($log), $logmark),
             qr/\[warn\].*refusing to restore the persisted state/,
             "$label fault: the refusal is loud");
        is(request($failing, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
           "$label fault: the stale committed entry cannot be served");
        is(request($failing, '/cache/warm')->{status}, 200,
           "$label fault: the namespace keeps serving");
        # The rotated boot commits its own epoch with a CLEAN state on stop.
        $input = namespace_view($failing, 'objects')->{epoch};
        stop_server($failing);
        unlink $arm;
    }

    # Recommit the warm entry: the fault boots rotated the epoch and
    # re-fetched it under the new one, so a normal boot serves it again
    # and commits a reachable CLEAN state for the dormant proof.
    my $recommit_epoch;
    {
        my $recommit = start_server($name, %trusted);
        is(request($recommit, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
           'recommit: the warm entry is cached again');
        $recommit_epoch = namespace_view($recommit, 'objects')->{epoch};
        stop_server($recommit);
    }

    # Dormant proof: the same preload with an arm path that never exists
    # must stay inert -- the namespace restores normally and serves the
    # committed HIT, so the refusals above were driven by the injection.
    {
        my $arm = "$base/$name-dormant.arm";
        unlink $stats, $arm;
        my $restored = start_server($name, %trusted,
                                    ld_preload => $publish_preload,
                                    env => { PUBLISH_FAIL_WHICH => 'snap-read',
                                             PUBLISH_FAIL_STATS => $stats,
                                             PUBLISH_FAIL_ARM => $arm });
        is(-e $stats ? read_file($stats) : '', '',
           'dormant injection: no hit was recorded');
        my $dw = request($restored, '/cache/warm');
        is($dw->{headers}{'x-cache'}, 'HIT',
           'dormant injection: the committed snapshot restores and serves')
            or do {
                my @lines = grep /ngx_cache_purge/,
                    split /\n/, read_file("$restored->{root}/error.log");
                diag("dormant x-cache=$dw->{headers}{'x-cache'} " .
                     "status=$dw->{status} epoch=" .
                     namespace_view($restored, 'objects')->{epoch} .
                     " recommit_epoch=$recommit_epoch log:\n" .
                     join("\n", @lines > 6 ? @lines[-6 .. -1] : @lines) .
                     "\nprocess:\n" .
                     (grep /RDEX1/, split /\n/,
                      read_file("$restored->{root}/process.log"))[-1]);
            };
        stop_server($restored);
    }
};

# A crashed publication leaves an unpredictable <token>.<random>.tmp behind.
# The next persistent boot, holding the exclusive state lock, sweeps only
# that namespace's own temporary names; a sibling namespace and the snapshot
# itself are never touched.  A failed sweep must not fail the boot either.
subtest 'stale publication temporaries are swept at boot' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'tmp-sweep';
    my $s = start_server($name, %trusted);
    warm($s);
    my $pid = $s->{pid};
    kill 'KILL', -$pid;
    waitpid($pid, 0);
    delete $s->{pid};
    $s->{stopped} = [];
    stop_origin($s);

    my $state_dir = "$s->{root}/purge-state";
    my $token = unpack('H*', 'objects');
    write_file("$state_dir/$token.deadbeefcafe.tmp", 'stale one');
    write_file("$state_dir/$token.$pid.tmp", 'stale legacy');
    write_file("$state_dir/$token.1111111111", 'epoch marker stays');
    write_file("$state_dir/" . unpack('H*', 'other') . ".ffff.tmp",
               'other namespace stays');

    my $again = start_server($name, %trusted);
    ok(!-e "$state_dir/$token.deadbeefcafe.tmp",
       'the crashed temporary is swept');
    ok(!-e "$state_dir/$token.$pid.tmp",
       'the legacy predictable temporary is swept too');
    ok(-e "$state_dir/$token.1111111111", 'the epoch marker is untouched');
    ok(-e "$state_dir/" . unpack('H*', 'other') . '.ffff.tmp',
       'another namespace\'s temporary is untouched');
    stop_server($again);
    ok(-f generation_state_path($again),
       'a clean stop still commits a snapshot after the sweep');

    # A failed sweep warns and leaves the boot fully functional, whether
    # the directory stream cannot be created (fdopendir) or its iteration
    # fails after creation (readdir/readdir64).  Both cases keep the stale
    # temporary, keep serving, and the next boot sweeps it.
    my $stats = "$base/$name.stats";
    for my $mode (['fdopendir', qr/cannot sweep stale snapshot temporary files of namespace "objects"/],
                  ['readdir', qr/cannot iterate the state directory while sweeping stale snapshot temporary files of namespace "objects"/])
    {
        my ($which, $warn) = @$mode;
        my $arm = "$base/$name-$which.arm";
        unlink $stats, $arm;
        write_file("$state_dir/$token.deadbeefcafe.tmp", "stale under $which");
        write_file($arm, '');

        my $failing = start_server($name, %trusted,
                                   ld_preload => $publish_preload,
                                   env => { PUBLISH_FAIL_WHICH => $which,
                                            PUBLISH_FAIL_STATS => $stats,
                                            PUBLISH_FAIL_ARM => $arm });
        my @hits = split /\n/, read_file($stats);
        ok((grep { $_ eq $which } @hits) >= 1,
           "$which: the directory failure hit");
        like(read_file("$failing->{root}/error.log"), $warn,
             "$which: the failed sweep is named with the real error");
        ok(-e "$state_dir/$token.deadbeefcafe.tmp",
           "$which: a failed sweep leaves the stale temporary in place");
        is(request($failing, '/cache/warm')->{status}, 200,
           "$which: a failed sweep does not break the boot");
        stop_server($failing);
        unlink $arm;

        my $swept = start_server($name, %trusted);
        ok(!-e "$state_dir/$token.deadbeefcafe.tmp",
           "$which: the next boot sweeps the leftover");
        stop_server($swept);
    }
};

# A failed commit never resurrects: purge, lose the commit to a publication
# failure, rotate, and prove both the pre-purge and the uncommitted state
# stayed unreachable through the whole chain until a fresh clean commit
# restores exactly the committed generation view.
subtest 'a failed commit never resurrects across a restart chain' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my %trusted = (workers => 1, strict => 1, throttle => '60s');
    my $name = 'restart-chain';
    my $stats = "$base/$name.stats";
    my $arm = "$base/$name.arm";
    unlink $stats, $arm;

    # Boot A: commit a purge of /cache/warm.
    my $a = start_server($name, %trusted);
    warm($a);
    is(request($a, '/cache/warm', 'PURGE')->{status}, 200,
       'A records the purge');
    stop_server($a);

    # Boot B: the purge is visible; re-warm the sibling, then lose the
    # commit to a failed publication write.
    my $b = start_server($name, %trusted,
                         ld_preload => $publish_preload,
                         env => { PUBLISH_FAIL_WHICH => 'write',
                                  PUBLISH_FAIL_STATS => $stats,
                                  PUBLISH_FAIL_ARM => $arm });
    is(request($b, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'B restores the committed purge');
    is(request($b, '/cache/item')->{status}, 200, 'B warms the sibling');
    is(request($b, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'B observes the sibling HIT');
    my $epoch = namespace_view($b, 'objects')->{epoch};
    write_file($arm, '');
    stop_server($b);
    unlink $arm;
    ok(-e running_marker_path($b), 'B leaves the dirty marker behind');

    # Boot C: refused restore and rotation.  The origin content changes
    # first, so anything served later provably comes from a fresh fetch
    # under the new epoch, never from a resurrected pre-rotation entry.
    my $c = start_server($name, %trusted);
    isnt(namespace_view($c, 'objects')->{epoch}, $epoch,
         'C rotates after the failed commit');
    write_file("$c->{root}/origin/warm", 'cache fixture warm v2');
    write_file("$c->{root}/origin/item", 'cache fixture item v2');
    my $cw = request($c, '/cache/warm');
    is($cw->{headers}{'x-cache'}, 'MISS', 'C keeps the purged entry purged');
    is($cw->{content}, 'cache fixture warm v2',
       'C fetches the purged key fresh under the new epoch');
    my $ci = request($c, '/cache/item');
    is($ci->{headers}{'x-cache'}, 'MISS',
       'C never resurrects the uncommitted sibling HIT');
    is($ci->{content}, 'cache fixture item v2',
       'C fetches the sibling fresh under the new epoch');
    is(request($c, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'C re-warms the sibling under the new epoch');
    stop_server($c);

    # Boot D: the fresh clean commit restores exactly the committed view;
    # the pre-rotation content never comes back.
    my $d = start_server($name, %trusted);
    my $dw = request($d, '/cache/warm');
    is($dw->{headers}{'x-cache'}, 'HIT', 'D restores the re-fetched purge key');
    is($dw->{content}, 'cache fixture warm v2',
       'D serves only the post-rotation content');
    my $di = request($d, '/cache/item');
    is($di->{headers}{'x-cache'}, 'HIT', 'D restores the re-warmed sibling');
    is($di->{content}, 'cache fixture item v2',
       'D serves only the post-rotation sibling body');
    stop_server($d);
};


# ---------------------------------------------------------------------------
# Mutation commit evidence, bounded early snapshots and late-mutation
# rejection.  The mutation hook seam is env-gated and test-only: with
# NGX_CACHE_PURGE_MUTATION_HOOK_DIR set, a mutation pauses at each durable
# step until <dir>/<step>.go appears, dropping <dir>/<step>.paused first, so
# a test can kill a real worker at an exact point of the mutation sequence
# with the namespace lock released.
# ---------------------------------------------------------------------------

# Publication pause preload: parks fsync of a snapshot temporary while an arm
# file exists, so a test can hold the early snapshot between the draining
# freeze and the commit-complete marker removal.  Bounded, so a crashed test
# can never wedge the shutdown.
my $pause_preload = "$base/persist-pause.so";
{
    my $source = "$base/persist-pause.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_openat64)(int, const char *, int, ...);
static int (*real_fsync)(int);
static int (*real_close)(int);
static int tmp_fd = -1;
static int armed(void)
{
    const char *a = getenv("PERSIST_PAUSE_ARM");
    int saved, ready;
    if (!a || !*a) { return 0; }
    saved = errno;
    errno = 0;
    ready = access(a, F_OK) == 0;
    errno = saved;
    return ready;
}
static int has_suffix(const char *path, const char *suffix)
{
    size_t lp = strlen(path), ls = strlen(suffix);
    return lp >= ls && memcmp(path + lp - ls, suffix, ls) == 0;
}
static void note(void)
{
    const char *stats = getenv("PERSIST_PAUSE_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (!f) { return; }
    fprintf(f, "fsync-pause\n");
    fclose(f);
}
static void track_open(const char *path, int flags, int fd)
{
    if (fd < 0) { return; }
    if ((flags & O_EXCL) && has_suffix(path, ".tmp")) { tmp_fd = fd; }
}
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_open) { real_open = dlsym(RTLD_NEXT, "open"); }
    fd = (flags & O_CREAT) ? real_open(path, flags, mode) : real_open(path, flags);
    track_open(path, flags, fd);
    return fd;
}
int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_open64) { real_open64 = dlsym(RTLD_NEXT, "open64"); }
    fd = (flags & O_CREAT) ? real_open64(path, flags, mode) : real_open64(path, flags);
    track_open(path, flags, fd);
    return fd;
}
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_openat) { real_openat = dlsym(RTLD_NEXT, "openat"); }
    fd = (flags & O_CREAT) ? real_openat(dirfd, path, flags, mode)
                           : real_openat(dirfd, path, flags);
    track_open(path, flags, fd);
    return fd;
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    int fd;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    if (!real_openat64) { real_openat64 = dlsym(RTLD_NEXT, "openat64"); }
    fd = (flags & O_CREAT) ? real_openat64(dirfd, path, flags, mode)
                           : real_openat64(dirfd, path, flags);
    track_open(path, flags, fd);
    return fd;
}
int close(int fd)
{
    if (!real_close) { real_close = dlsym(RTLD_NEXT, "close"); }
    if (fd == tmp_fd) { tmp_fd = -1; }
    return real_close(fd);
}
int fsync(int fd)
{
    if (!real_fsync) { real_fsync = dlsym(RTLD_NEXT, "fsync"); }
    if (armed() && fd == tmp_fd) {
        long spins;
        note();
        /* Park the publication until the test disarms; 30s bounds a crashed
         * test.  The pause happens with the namespace lock released. */
        for (spins = 0; spins < 6000; spins++) {
            if (!armed()) { break; }
            usleep(5000);
        }
    }
    return real_fsync(fd);
}
C
    my $asan = '';
    if ($ENV{TEST_NGINX_SANITIZE}) {
        my $candidate = `gcc -print-file-name=libasan.so 2>/dev/null`;
        chomp $candidate;
        $asan = $candidate if $candidate && $candidate ne 'libasan.so';
    }
    my @preload = $asan ? ("-Wl,--no-as-needed", $asan) : ();
    system('cc', '-shared', '-fPIC', '-O1', '-g', @preload, $source,
           '-o', $pause_preload, '-ldl') == 0
        or die "cannot build persist-pause interposer: $?\n";
}


# Pthread probe preload: counts pthread_create and pthread_atfork into
# PROBE_STATS, and fails the post-create SIG_SETMASK with EINVAL when
# PROBE_SIGMASK_FAIL=always|once or while the PROBE_SIGMASK_FAIL_ARM file
# exists.  Used to prove -t/-T purity and the signal-mask rollback rules.
my $probe_preload = "$base/pthread-probe.so";
{
    my $source = "$base/pthread-probe.c";
    write_file($source, <<'C');
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int (*real_sigmask)(int, const sigset_t *, sigset_t *);
static int (*real_create)(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);
static int (*real_atfork)(void (*)(void), void (*)(void), void (*)(void));
static int once_done;
static int restore_failing(void)
{
    const char *m = getenv("PROBE_SIGMASK_FAIL");
    const char *arm = getenv("PROBE_SIGMASK_FAIL_ARM");
    if (m && strcmp(m, "always") == 0) { return 1; }
    if (m && strcmp(m, "once") == 0 && !once_done) { once_done = 1; return 1; }
    if (arm && *arm && access(arm, F_OK) == 0) { return 1; }
    return 0;
}
static void note(const char *what)
{
    const char *stats = getenv("PROBE_STATS");
    FILE *f;
    if (!stats || !*stats) { return; }
    f = fopen(stats, "a");
    if (!f) { return; }
    fprintf(f, "%s\n", what);
    fclose(f);
}
int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset)
{
    if (!real_sigmask) { real_sigmask = dlsym(RTLD_NEXT, "pthread_sigmask"); }
    if (how == SIG_SETMASK && restore_failing()) { return EINVAL; }
    return real_sigmask(how, set, oldset);
}
int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start_routine) (void *), void *arg)
{
    if (!real_create) { real_create = dlsym(RTLD_NEXT, "pthread_create"); }
    note("create");
    return real_create(thread, attr, start_routine, arg);
}
int pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void))
{
    if (!real_atfork) { real_atfork = dlsym(RTLD_NEXT, "pthread_atfork"); }
    note("atfork");
    return real_atfork(prepare, parent, child);
}
C
    my $asan = '';
    if ($ENV{TEST_NGINX_SANITIZE}) {
        my $candidate = `gcc -print-file-name=libasan.so 2>/dev/null`;
        chomp $candidate;
        $asan = $candidate if $candidate && $candidate ne 'libasan.so';
    }
    my @preload = $asan ? ("-Wl,--no-as-needed", $asan) : ();
    system('cc', '-shared', '-fPIC', '-O1', '-g', @preload, $source,
           '-o', $probe_preload, '-ldl', '-lpthread') == 0
        or die "cannot build pthread-probe interposer: $?\n";
}

# A tiny persistent namespace config for checks that must not start nginx.
sub probe_config {
    my ($root, $single) = @_;
    make_path("$root/state", "$root/cache");
    chmod 0700, "$root/state" or die "cannot restrict the state directory: $!";
    my $socket = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0,
                                     Listen => 1) or die $!;
    my $port = $socket->sockport;
    close $socket;
    write_file("$root/probe.txt", 'ok');
    my $single_directive = $single ? "master_process off;\n" : '';
    # The namespace stays persistent only when the workers drop privileges;
    # a same-UID run demotes before the watchdog decision and the probe
    # would inject nothing.
    my @pw = getpwnam('nobody');
    die 'nobody account required' unless @pw;
    my $group = (getgrgid($pw[3]))[0] || 'nogroup';
    my $conf = <<EOF;
daemon off;
$single_directive
user nobody $group;
pid $root/nginx.pid;
error_log $root/error.log notice;
events { worker_connections 64; }
http {
    # the strict/sanitizer harness builds default access.log to a
    # prefix-relative path that does not exist; never open it
    access_log off;
    proxy_cache_path $root/cache levels=1:2 keys_zone=a:1m inactive=1h;
    cache_purge_namespace objects 1m $root/state;
    cache_purge_key objects \$uri;
    server {
        listen 127.0.0.1:$port;
        root $root;
        location / { }
    }
}
EOF
    write_file("$root/nginx.conf", $conf);
    return $port;
}

# Run nginx under the probe preload; returns the exit status.
# The probe preload must stay behind the ASan runtime under the sanitizer
# harness, or the instrumented nginx binary aborts at startup.
sub probe_preload_value {
    my $asan = '';
    if ($ENV{TEST_NGINX_SANITIZE}) {
        my $candidate = `gcc -print-file-name=libasan.so 2>/dev/null`;
        chomp $candidate;
        $asan = $candidate if $candidate && $candidate ne 'libasan.so';
    }
    return join(':', grep { length } $asan, $probe_preload);
}

sub probe_run {
    my ($root, @args) = @_;
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        open STDOUT, '>', "$root/probe.out" or POSIX::_exit(127);
        open STDERR, '>&', \*STDOUT or POSIX::_exit(127);
        exec $nginx, '-p', "$root/", '-c', "$root/nginx.conf", @args
            or POSIX::_exit(127);
    }
    return ($pid, "$root/probe.out");
}

subtest 'configuration checks never create the watchdog lifecycle' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $root = "$base/config-check-purity";
    probe_config($root, 0);

    for my $check (['t', '-t'], ['T', '-T']) {
        my ($tag, $flag) = @$check;
        my $stats = "$root/$tag.stats";
        unlink $stats;
        local $ENV{LD_PRELOAD} = probe_preload_value();
        local $ENV{PROBE_STATS} = $stats;
        local $ENV{PROBE_SIGMASK_FAIL} = 'always';
        my ($pid, $out) = probe_run($root, $flag);
        is(waitpid($pid, 0), $pid, "nginx $flag ran");
        is($? >> 8, 0, "nginx $flag exits zero");
        my $counts = -f $stats ? read_file($stats) : '';
        is(() = $counts =~ /^create$/mg, 0, "no pthread_create during $flag");
        is(() = $counts =~ /^atfork$/mg, 0, "no pthread_atfork during $flag");
        unlike(read_file($out), qr/cannot block watchdog signals/,
               "no signal-mask change attempted during $flag");
    }
};

# Start nginx under the probe with a mask-failure mode and return the
# running server handle plus the probe stats path.
sub mask_probe_server {
    my (%opt) = @_;
    my $name = $opt{name};
    my $root = "$base/$name";
    my $port = probe_config($root, $opt{single});
    my $stats = "$root/stats";
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        setsid() >= 0 or POSIX::_exit(127);
        open STDOUT, '>', "$root/process.log" or POSIX::_exit(127);
        open STDERR, '>&', \*STDOUT or POSIX::_exit(127);
        $ENV{LD_PRELOAD} = probe_preload_value();
        $ENV{PROBE_STATS} = $stats;
        $ENV{PROBE_SIGMASK_FAIL} = $opt{fail};
        $ENV{PROBE_SIGMASK_FAIL_ARM} = "$root/mask-arm" if $opt{armed};
        delete $ENV{PROBE_SIGMASK_FAIL} unless $opt{fail};
        exec $nginx, '-g', '', '-p', "$root/", '-c', "$root/nginx.conf"
            or POSIX::_exit(127);
    }
    return { name => $name, root => $root, port => $port, pid => $pid,
             stats => $stats, single => $opt{single} };
}

subtest 'an unrecoverable signal mask fails startup explicitly, never stays blocked' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    # master_process off: without the fix this process would start, demote,
    # keep serving, and ignore TERM/HUP forever (review R2 P1).
    my $s = mask_probe_server(name => 'mask-fatal-single', single => 1,
                              fail => 'always');
    my $rc;
    my $exited = eval {
        await(sub { my $done = waitpid($s->{pid}, WNOHANG) == $s->{pid};
                    $rc = $? if $done; return $done; },
              'the fatally-masked single process did not exit promptly', 15);
        1;
    };
    ok($exited, 'master_process off exits promptly instead of serving blocked')
        or diag($@);
    is($rc >> 8, 2, 'the explicit fatal exit status is 2');
    like(read_file("$s->{root}/error.log"),
         qr/can no longer receive termination or reload signals and exits now/,
         'the fatal reason is loud');
    unlike(read_file("$s->{root}/error.log"),
           qr/every namespace is degraded to non-persistent for this run/,
           'unrecoverable process-control state is not downgraded to service');
    kill 'KILL', -$s->{pid};
    waitpid($s->{pid}, 0);
    delete $s->{pid};
};

subtest 'a transient mask failure keeps the watchdog and restores control' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $s = mask_probe_server(name => 'mask-transient-single', single => 1,
                              fail => 'once');
    my $alive = eval {
        await(sub {
                  my $r = request({ port => $s->{port} }, '/probe.txt');
                  $r->{status} == 200;
              }, 'the transiently-demasked process never served', 10);
        1;
    };
    ok($alive, 'the single process keeps serving after the retry restored the mask')
        or do { kill 'KILL', -$s->{pid}; waitpid($s->{pid}, 0); die $@ };
    like(read_file("$s->{root}/error.log"), qr/bounded retry/,
         'the bounded retry is loud');
    my $counts = -f $s->{stats} ? read_file($s->{stats}) : '';
    is(() = $counts =~ /^create$/mg, 1, 'exactly one watchdog thread exists');

    # The mask is observably restored: TERM shuts the process down cleanly.
    ok(kill('TERM', $s->{pid}), 'SIGTERM reaches the recovered process');
    my $rc;
    my $exited = eval {
        await(sub { my $done = waitpid($s->{pid}, WNOHANG) == $s->{pid};
                    $rc = $? if $done; return $done; },
              'the recovered process ignored SIGTERM', 15);
        1;
    };
    ok($exited, 'SIGTERM shuts the recovered process down') or diag($@);
    is($rc, 0, 'the shutdown is clean');
    delete $s->{pid};
};

subtest 'an unrecoverable signal mask fails a normal master startup explicitly' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    my $s = mask_probe_server(name => 'mask-fatal-master', single => 0,
                              fail => 'always');
    my $rc;
    my $exited = eval {
        await(sub { my $done = waitpid($s->{pid}, WNOHANG) == $s->{pid};
                    $rc = $? if $done; return $done; },
              'the fatally-masked master did not exit promptly', 15);
        1;
    };
    ok($exited, 'the master exits promptly') or do {
        kill 'KILL', -$s->{pid};
        await_exit($s->{pid}, 5);
        delete $s->{pid};
        die $@;
    };
    is($rc >> 8, 2, 'the explicit fatal exit status is 2');
    like(read_file("$s->{root}/error.log"),
         qr/can no longer receive termination or reload signals and exits now/,
         'the fatal reason is loud');
    kill 'KILL', -$s->{pid};
    waitpid($s->{pid}, 0);
    delete $s->{pid};
};

subtest 'an unrecoverable mask at the atfork restart exits the old master explicitly' => sub {
    plan skip_all => 'requires root' unless $> == 0;

    # The failure arms only after boot, so the restart during the reload
    # fork hits it in the parent's watchdog restart.
    my $s = mask_probe_server(name => 'mask-fatal-atfork', single => 0,
                              armed => 1);
    my $up = eval {
        await(sub {
                  my $r = request({ port => $s->{port} }, '/probe.txt');
                  $r->{status} == 200;
              }, 'the unarmed server never served', 10);
        1;
    };
    die $@ unless $up;

    my $old = $s->{pid};
    write_file("$s->{root}/mask-arm", '');
    kill 'HUP', $old;
    my $rc;
    my $exited = eval {
        await(sub { my $done = waitpid($old, WNOHANG) == $old;
                    $rc = $? if $done; return $done; },
              'the old master survived the fatally-masked restart', 15);
        1;
    };
    ok($exited, 'the old master exits promptly at the restart failure') or diag($@);
    is($rc >> 8, 2, 'the explicit fatal exit status is 2');
    like(read_file("$s->{root}/error.log"),
         qr/can no longer receive termination or reload signals and exits now/,
         'the fatal reason is loud');
    kill 'KILL', -$old;
    waitpid($old, 0);
    delete $s->{pid};
};

# Drive one real worker through the named mutation pause, kill it with
# SIGKILL while the commit evidence is unfinished, and prove that no
# snapshot may publish clean afterwards: the early attempts refuse and the
# dirty marker stays, so the next boot rotates instead of reviving
# anything.  Runtime stops there (the group is force-killed); the final
# snapshot's refusal and the poison latch are proven by the native
# generation fixture, not here.
sub expect_interrupted_mutation {
    my (%opt) = @_;
    my $s = $opt{server};
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};

    my $pending = pending_request($s, $opt{purge}, 'PURGE');
    # The paused purge occupies its worker; a second worker keeps the
    # status endpoint alive, and <step>.paused proves the mutation sits
    # exactly at the requested step with the namespace lock released.
    # NB: the pause holds the admission (queue) mutex, so neither the
    # status endpoint nor any queue operation can be used while the
    # mutation is parked; the <step>.paused file is the only handshake,
    # and everything after the kill is observed through cache behavior
    # and the master shutdown logs.
    my $reached = eval {
        await(sub { -f "$opt{hooks}/$opt{hook}.paused" },
              "the mutation did not pause at the $opt{hook} step", 10);
        1;
    };
    if (!$reached) {
        my $error = $@;
        close $pending;
        diag($error);
        stop_server($s);
        fail("the mutation paused at the $opt{hook} step");
        return;
    }

    my @workers = live_workers($s);
    ok(scalar @workers >= 1, 'the paused server has live workers');
    kill 'KILL', @workers;
    close $pending;

    # The master respawns its workers; the shared evidence of the
    # interrupted mutation survives in the namespace zone.  The status
    # snapshot itself is lock-free, so it keeps working even though the
    # wedged admission mutex blocks new purges; only the connection
    # routing needs a retry while the respawned worker starts.
    await(sub {
              grep { my $w = $_; !grep { $_ == $w } @workers } live_workers($s)
          }, 'the master did not respawn a worker', 10);
    my $loud;
    for my $try (1 .. 10) {
        $loud = eval { namespace_view($s, 'objects') };
        last if $loud && $loud->{mutation_in_progress};
        undef $loud;
        sleep 0.2;
    }
    ok($loud && $loud->{mutation_in_progress},
       'the interrupted mutation evidence survives the worker death');
    isnt($loud ? $loud->{committed_serial} : undef,
         $loud ? $loud->{serial} : undef,
         'the commit record lags the serial after the kill');
    ok($loud && !defined $loud->{persistence},
       'loud evidence on an active namespace never fakes a degraded status');
    ok($loud && !defined $loud->{degraded_reason},
       'no degraded_reason is invented for loud evidence');

    if ($opt{before_shutdown}) {
        is(request($s, $opt{before_shutdown}{uri})->{headers}{'x-cache'},
           $opt{before_shutdown}{cache}, $opt{before_shutdown}{why});
    }

    my $mark = length read_file("$s->{root}/error.log");
    kill 'QUIT', $s->{pid};
    await(sub {
              substr(read_file("$s->{root}/error.log"), $mark)
                  =~ /refusing to publish a clean snapshot/
          }, 'the evidence gate refusal was not logged', 10);
    ok(-e $marker, 'the dirty marker outlives the refused early snapshot');

    # The killed worker may have died holding the admission mutex (nginx
    # shared mutexes are not robust), in which case a graceful worker exit
    # wedges in exit_worker and the final snapshot can never run; that
    # impossibility is documented, not worked around.  These runtime tests
    # therefore prove the early-refusal gate and the fail-closed restart;
    # the final-refusal and poison-latch behavior is covered by the native
    # generation fixture (t/fixtures/generation_main.c).  Either way the
    # dirty marker must still be there for the next boot: force the group
    # down.
    kill 'KILL', -$s->{pid};
    is(waitpid($s->{pid}, 0), $s->{pid}, 'the master group is reaped');
    delete $s->{pid};
    stop_origin($s);
    ok(-e $marker, 'fail-closed evidence survives the forced group kill');
    # the respawned server below reuses this root; its crash scan must not
    # see the killed worker of the previous server
    write_file("$s->{root}/error.log", '');

    my $again = start_server($opt{name}, workers => 1, strict => 1,
                             throttle => '60s');
    isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
         'the next boot rotates the epoch instead of trusting a snapshot');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'no cached content is revived');
    if ($opt{after_restart}) {
        is(request($again, $opt{after_restart}{uri})->{headers}{'x-cache'},
           $opt{after_restart}{cache}, $opt{after_restart}{why});
    }
    stop_server($again);
}

subtest 'the status view exposes the mutation commit evidence' => sub {
    skip_unless_trusted();
    my $s = start_server('mutation-evidence-view', workers => 1, strict => 1,
                         throttle => '60s');
    my $view = namespace_view($s, 'objects');
    ok(!defined $view->{mutation_in_progress},
       'a healthy namespace omits the quiet evidence counters');
    ok(!defined $view->{poisoned}, 'nothing is poisoned');

    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the invalidation is accepted');
    $view = namespace_view($s, 'objects');
    ok(!defined $view->{mutation_in_progress},
       'a committed mutation leaves no in-flight evidence');
    stop_server($s);
};


subtest 'SIGKILL after the serial increment fails closed' => sub {
    skip_unless_trusted();
    my $hooks = "$base/kill-serial/mutation-hooks";
    make_path($hooks);
    chmod 0777, $hooks or die "cannot open the hook directory: $!";
    local $ENV{NGX_CACHE_PURGE_MUTATION_HOOK_DIR} = $hooks;
    my $s = start_server('kill-serial', workers => 2, strict => 1,
                         throttle => '60s',
                         mutation_hook_env => 1);
    warm($s);
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the purge target is cached');

    expect_interrupted_mutation(
        name => 'kill-serial', server => $s, hooks => $hooks,
        hook => 'serial', purge => '/cache/item',
        before_shutdown => { uri => '/cache/item', cache => 'HIT',
            why => 'the interrupted purge never invalidated the entry' },
        after_restart => { uri => '/cache/item', cache => 'MISS',
            why => 'the rotated epoch keeps the entry unreachable' },
    );
};

subtest 'SIGKILL after the trie changes fails closed' => sub {
    skip_unless_trusted();
    my $hooks = "$base/kill-trie/mutation-hooks";
    make_path($hooks);
    chmod 0777, $hooks or die "cannot open the hook directory: $!";
    write_file("$hooks/serial.go", '');
    local $ENV{NGX_CACHE_PURGE_MUTATION_HOOK_DIR} = $hooks;
    my $s = start_server('kill-trie', workers => 2, strict => 1,
                         throttle => '60s',
                         mutation_hook_env => 1);
    warm($s);
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the purge target is cached');

    expect_interrupted_mutation(
        name => 'kill-trie', server => $s, hooks => $hooks,
        hook => 'trie', purge => '/cache/item',
        before_shutdown => { uri => '/cache/item', cache => 'HIT',
            why => 'an unpublished rule change stays invisible' },
        after_restart => { uri => '/cache/item', cache => 'MISS',
            why => 'the rotated epoch keeps the entry unreachable' },
    );
};

subtest 'SIGKILL after the generation publication fails closed' => sub {
    skip_unless_trusted();
    my $hooks = "$base/kill-publish/mutation-hooks";
    make_path($hooks);
    chmod 0777, $hooks or die "cannot open the hook directory: $!";
    write_file("$hooks/serial.go", '');
    write_file("$hooks/trie.go", '');
    local $ENV{NGX_CACHE_PURGE_MUTATION_HOOK_DIR} = $hooks;
    my $s = start_server('kill-publish', workers => 2, strict => 1,
                         throttle => '60s',
                         mutation_hook_env => 1);
    warm($s);
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the purge target is cached');

    expect_interrupted_mutation(
        name => 'kill-publish', server => $s, hooks => $hooks,
        hook => 'publish', purge => '/cache/item',
        before_shutdown => { uri => '/cache/item', cache => 'MISS',
            why => 'the published rule invalidated the entry in memory' },
        after_restart => { uri => '/cache/item', cache => 'MISS',
            why => 'the rotated epoch keeps it unreachable after restart' },
    );
};

subtest 'SIGKILL after the namespace reset fails closed' => sub {
    skip_unless_trusted();
    my $hooks = "$base/kill-reset/mutation-hooks";
    make_path($hooks);
    chmod 0777, $hooks or die "cannot open the hook directory: $!";
    write_file("$hooks/serial.go", '');
    local $ENV{NGX_CACHE_PURGE_MUTATION_HOOK_DIR} = $hooks;
    my $s = start_server('kill-reset', workers => 2, strict => 1,
                         throttle => '60s',
                         mutation_hook_env => 1);
    warm($s);

    expect_interrupted_mutation(
        name => 'kill-reset', server => $s, hooks => $hooks,
        hook => 'trie', purge => '/all',
        before_shutdown => { uri => '/cache/warm', cache => 'MISS',
            why => 'the reset raised the baseline before the kill' },
    );
};

subtest 'a late purge after the frozen serial is rejected, never applied' => sub {
    skip_unless_trusted();
    my $name = 'late-purge';
    my $stats = "$base/$name.stats";
    my $arm = "$base/$name.arm";
    unlink $stats, $arm;
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         controlled_origin => 1,
                         ld_preload => $pause_preload,
                         env => { PERSIST_PAUSE_ARM => $arm,
                                  PERSIST_PAUSE_STATS => $stats });
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    warm($s);

    # A blocked GET keeps the single worker in upstream I/O; the purge
    # arrives on its own connection during the freeze and can only be
    # processed after the draining mark, so it must be rejected rather
    # than silently accepted.
    my $socket = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                         PeerPort => $s->{port}, Timeout => 5) or die $!;
    $socket->autoflush(1);
    write_file("$s->{root}/get-block", '');
    print {$socket} "GET /cache/frozen-probe HTTP/1.1\r\nHost: localhost\r\n\r\n";
    await(sub { -f "$s->{root}/get-started" },
          'the probe did not reach the blocked origin', 5);

    # The purge connection must exist before SIGQUIT, while the listener
    # is still open; its bytes are sent only after the freeze is parked,
    # so the request is read with the draining mark already set.
    my $purge = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                        PeerPort => $s->{port}, Timeout => 5) or die $!;
    $purge->autoflush(1);

    write_file($arm, '');
    ok(kill('QUIT', $s->{pid}), 'SIGQUIT starts the early snapshot');
    await(sub { -f $stats && read_file($stats) =~ /^fsync-pause$/m },
          'the early snapshot did not park inside the freeze', 10);
    ok(-e $marker, 'the parked snapshot leaves the dirty marker in place');

    print {$purge} "PURGE /cache/warm HTTP/1.1\r\nHost: localhost\r\n"
                   . "Connection: close\r\n\r\n";

    write_file("$s->{root}/get-release", '');
    my $rejected = eval {
        await(sub {
                  read_file("$s->{root}/error.log")
                      =~ /(?:is draining for a shutdown snapshot; the invalidation is rejected|nginx is shutting down; the purge request is rejected)/
              }, 'the late purge rejection was not logged', 10);
        1;
    };
    if (!$rejected) {
        my $error = $@;
        diag($error);
        unlink $arm;
        finish_request_timeout($socket, 5);
        finish_request_timeout($purge, 5);
        stop_server($s);
        fail('the late purge was rejected loudly');
        return;
    }
    ok(kill('QUIT', $s->{pid}), 'a repeated signal changes nothing');
    unlink $arm;

    await(sub { !-e $marker }, 'the disarmed snapshot completes', 10);
    my $response = finish_request_timeout($socket, 10);
    ok(defined $response && $response =~ m{\AHTTP/1\.1 200 },
       'the held GET completed');
    my $purge_reply = finish_request_timeout($purge, 10);
    ok(!defined $purge_reply || $purge_reply !~ m{\AHTTP/1\.[01] 200 },
       'the late purge got no success reply');

    is(waitpid($s->{pid}, 0), $s->{pid}, 'the master exits');
    delete $s->{pid};
    stop_origin($s);

    my $again = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
    is(namespace_view($again, 'objects')->{epoch}, $epoch,
       'the completed early snapshot authorizes the warm restart');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the rejected purge never invalidated the entry');
    stop_server($again);
};

subtest 'early success stands when the redundant final snapshot fails' => sub {
    skip_unless_trusted();
    my $name = 'early-ok-final-fail';
    my $stats = "$base/$name.stats";
    my $arm = "$base/$name.arm";
    unlink $stats, $arm;
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         controlled_origin => 1,
                         ld_preload => $publish_preload,
                         env => { PUBLISH_FAIL_WHICH => 'rename',
                                  PUBLISH_FAIL_STATS => $stats,
                                  PUBLISH_FAIL_ARM => $arm });
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    warm($s);

    # Hold the worker in upstream I/O so the master stays alive after the
    # early snapshot; the arm file is created only after that commit.
    write_file("$s->{root}/get-block", '');
    my $blocked = pending_request($s, '/cache/held-probe', 'GET');
    await(sub { -f "$s->{root}/get-started" },
          'the held probe did not reach the blocked origin', 5);

    ok(kill('QUIT', $s->{pid}), 'SIGQUIT starts the early snapshot');
    await(sub { !-e $marker && -f generation_state_path($s) },
          'the early snapshot committed and dropped the marker', 10);

    write_file($arm, '');
    write_file("$s->{root}/get-release", '');
    finish_request($blocked);
    is(waitpid($s->{pid}, 0), $s->{pid}, 'the master exits');
    delete $s->{pid};
    stop_origin($s);
    ok(!-e $marker, 'the failed final snapshot never restores the marker');
    like(read_file("$s->{root}/error.log"), qr/cannot replace/,
         'the final failure is loud');

    my $again = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
    is(namespace_view($again, 'objects')->{epoch}, $epoch,
       'the early success still authorizes the warm restart');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the final failure never turned the clean state back into dirty');
    stop_server($again);
};

subtest 'a bounded early failure keeps the marker and the final snapshot succeeds' => sub {
    skip_unless_trusted();
    my $name = 'early-fail-final-ok';
    my $stats = "$base/$name.stats";
    my $arm = "$base/$name.arm";
    unlink $stats, $arm;
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         ld_preload => $publish_preload,
                         env => { PUBLISH_FAIL_WHICH => 'rename',
                                  PUBLISH_FAIL_STATS => $stats,
                                  PUBLISH_FAIL_ARM => $arm });
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    warm($s);

    # Pause the worker so the master stays alive while the bounded early
    # snapshot spends its whole budget on failed attempts.  The arm file is
    # created only now: at boot the same rename hook would break the
    # marker's own rename.
    my ($worker) = live_workers($s);
    ok($worker, 'the server has a worker to pause');
    kill 'STOP', $worker or die "cannot pause worker $worker: $!";
    $s->{stopped} = [$worker];
    write_file($arm, '');

    ok(kill('QUIT', $s->{pid}), 'SIGQUIT starts the failing early snapshot');
    my $bounded = eval {
        await(sub {
                  my $hits = -f $stats ? () = read_file($stats) =~ /^rename$/mg : 0;
                  $hits >= 2;
              }, 'the bounded early snapshot kept retrying', 15);
        await(sub {
                  read_file("$s->{root}/error.log")
                      =~ /early shutdown snapshot attempt budget is exhausted/
              }, 'the early snapshot gave up its budget honestly', 15);
        1;
    };
    if (!$bounded) {
        my $error = $@;
        diag($error);
        unlink $arm;
        kill 'CONT', $worker;
        $s->{stopped} = [];
        stop_server($s);
        fail('the early snapshot spent a bounded retry budget');
        return;
    }
    ok(-e $marker, 'the dirty marker survives the exhausted early attempts');

    unlink $arm;
    kill 'CONT', $worker;
    $s->{stopped} = [];
    is(waitpid($s->{pid}, 0), $s->{pid}, 'the master exits');
    delete $s->{pid};
    stop_origin($s);
    ok(!-e $marker, 'the final snapshot succeeded and dropped the marker');

    my $again = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
    is(namespace_view($again, 'objects')->{epoch}, $epoch,
       'the final success authorizes the warm restart');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the state committed by the final snapshot restores normally');
    stop_server($again);
};

subtest 'both failed snapshots leave fail-closed restart evidence' => sub {
    skip_unless_trusted();
    my $name = 'both-failed';
    my $stats = "$base/$name.stats";
    my $arm = "$base/$name.arm";
    unlink $stats, $arm;
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s',
                         ld_preload => $publish_preload,
                         env => { PUBLISH_FAIL_WHICH => 'rename',
                                  PUBLISH_FAIL_STATS => $stats,
                                  PUBLISH_FAIL_ARM => $arm });
    my $marker = running_marker_path($s);
    my $epoch = namespace_view($s, 'objects')->{epoch};
    warm($s);

    my ($worker) = live_workers($s);
    ok($worker, 'the server has a worker to pause');
    kill 'STOP', $worker or die "cannot pause worker $worker: $!";
    $s->{stopped} = [$worker];
    write_file($arm, '');

    ok(kill('QUIT', $s->{pid}), 'SIGQUIT starts the failing early snapshot');
    my $bounded = eval {
        await(sub {
                  read_file("$s->{root}/error.log")
                      =~ /early shutdown snapshot attempt budget is exhausted/
              }, 'the early snapshot gave up its budget honestly', 15);
        1;
    };
    if (!$bounded) {
        my $error = $@;
        diag($error);
        unlink $arm;
        kill 'CONT', $worker;
        $s->{stopped} = [];
        stop_server($s);
        fail('the early snapshot spent a bounded retry budget');
        return;
    }

    kill 'CONT', $worker;
    $s->{stopped} = [];
    is(waitpid($s->{pid}, 0), $s->{pid}, 'the master exits');
    delete $s->{pid};
    stop_origin($s);
    ok(-e $marker, 'both failed snapshots keep the dirty marker');
    is(lease_status($s), 1,
       'the restore lease never turned CLEAN after the double failure');

    my $again = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
    isnt(namespace_view($again, 'objects')->{epoch}, $epoch,
         'fail-closed restart evidence rotates the epoch');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'nothing stale is revived after the double failure');
    stop_server($again);
};

subtest 'committed invalidations survive a restart through the authenticated snapshot' => sub {
    skip_unless_trusted();
    my $name = 'commit-restore';
    my $s = start_server($name, workers => 1, strict => 1, throttle => '60s');
    warm($s);
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the sibling entry is cached');
    my $epoch = namespace_view($s, 'objects')->{epoch};
    is(request($s, '/cache/warm', 'PURGE')->{status}, 200,
       'the invalidation commits in memory');

    stop_server($s);

    my $again = start_server($name, workers => 1, strict => 1,
                             throttle => '60s');
    is(namespace_view($again, 'objects')->{epoch}, $epoch,
       'a fully durable commit restores only through the clean lease');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'MISS',
       'the committed invalidation survives the restart');
    is(request($again, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the untouched sibling survives with it');
    stop_server($again);
};


subtest 'a foreground reload hands the active watchdog to the newest cycle under the mutex' => sub {
    skip_unless_trusted();
    # A daemon-off master always owns the watchdog.  Reloading replaces the
    # cycle the serving thread must inspect: the reload-time init_module
    # publishes that newest cycle under the same mutex the thread reads it
    # with.  The proof stops a worker so the master cannot reach its final
    # snapshot: while the master is still alive and the running marker is
    # already gone, the only possible commit is the early watchdog snapshot
    # on the newest cycle, and its bytes must carry the post-reload purge.
    # The probe records which cycle identity the watchdog published and
    # which one the early snapshot actually used: shared generation state
    # cannot serve as cycle identity, and one reload is the scope here --
    # the new cycle is allocated while the old one is still alive, so the
    # two published pointers are necessarily distinct, whereas a later
    # generation may legitimately reuse the first cycle's address.  The
    # consecutive-reload no-duplicate-thread property is covered by its
    # own scenario below.
    my $probe_dir = "$base/reload-watchdog-cycle/probe";
    make_path($probe_dir);
    local $ENV{NGX_CACHE_PURGE_WATCHDOG_PROBE_DIR} = $probe_dir;

    my $s = start_server('reload-watchdog-cycle', workers => 1, strict => 1,
                         throttle => '60s');
    warm($s);
    my $marker = running_marker_path($s);
    my $state = generation_state_path($s);

    reload_server($s, 1);
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the reloaded master keeps serving');

    # Distinguishable new-cycle state: a mutation accepted only after the
    # reload, invisible to any stale cycle.
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS');
    is(request($s, '/cache/item')->{headers}{'x-cache'}, 'HIT',
       'the sibling is cached after the reload');
    is(request($s, '/cache/item', 'PURGE')->{status}, 200,
       'the post-reload invalidation is accepted');

    # Freeze the worker so the master must wait: whatever removes the
    # marker now cannot be the final exit snapshot.
    my ($worker) = live_workers($s);
    ok($worker, 'the reloaded server has a worker to pause');
    kill 'STOP', $worker or die "cannot pause worker $worker: $!";
    $s->{stopped} = [$worker];

    ok(kill('QUIT', $s->{pid}), 'SIGQUIT reaches the reloaded master');
    await(sub { !-e $marker && kill(0, $s->{pid}) },
          'the early snapshot did not drop the marker while the master lives',
          10);
    ok(kill(0, $s->{pid}), 'the master is still alive: this is the early snapshot');
    ok(!-e $marker, 'the running marker is already gone');

    my ($serial, $rules) = snapshot_exact_rules($state);
    ok(defined $serial, 'the early snapshot bytes are readable while the master lives');
    my ($item) = grep { $_->[0] eq '/cache/item' } @$rules;
    ok(defined $item, 'the early snapshot carries the post-reload purge rule')
        or diag('exact rules: ' . join(', ', map { $_->[0] } @$rules));
    is($item->[1], $serial, 'the purge rule was published at the snapshot serial');

    # Cycle identity: exactly two generations were published (the new
    # cycle was allocated while the old one still lived, so their
    # addresses cannot collide), and the successful early snapshot used
    # the newest published identity -- not the stale pre-reload one and
    # not any unpublished value.  A middle-old generation cannot satisfy
    # the newest-token equality, and a correct later address reuse cannot
    # false-fail it: the assertion never looks past the latest
    # generation.  (Publish lines repeat on every start/restart hand-off,
    # so compare the deduplicated identities in order.)
    my @published = split /\n/, read_file("$probe_dir/published.log");
    my @used = split /\n/, read_file("$probe_dir/used.log");
    my %seen;
    my @distinct = grep { !$seen{$_}++ } @published;
    cmp_ok(scalar @distinct, '==', 2,
           'exactly two cycle identities were published (boot and reload)');
    ok(scalar @used, 'the early snapshot recorded the cycle it used');
    is($used[-1], $published[-1],
       'the early snapshot used the newest published cycle identity');
    isnt($used[-1], $distinct[0],
         'the early snapshot did not use the stale pre-reload cycle');

    kill 'CONT', $worker;
    $s->{stopped} = [];
    is(waitpid($s->{pid}, 0), $s->{pid}, 'the reloaded master exits after the worker');
    delete $s->{pid};
    stop_origin($s);

    my $again = start_server('reload-watchdog-cycle', workers => 1,
                             strict => 1, throttle => '60s');
    is(request($again, '/cache/item')->{headers}{'x-cache'}, 'MISS',
       'the reloaded watchdog committed the post-reload purge');
    is(request($again, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the pre-reload state restores with it');
    stop_server($again);

    # Supplementary pins (the runtime evidence above stands on its own):
    # init_module reaches the lifecycle state only through the locked
    # decision helper, never through a lock-free cycle write of its own.
    my $module = read_file(dirname(abs_path(__FILE__))
                           . '/../ngx_cache_purge_module.c');
    $module =~ /ngx_http_cache_purge_init_module\(ngx_cycle_t \*cycle\)\n\{(.*?)\n\}/s
        or die 'missing init_module';
    my $body = $1;
    ok(index($body, 'ngx_cache_purge_shutdown_cycle = cycle') < 0,
       'init_module no longer publishes the watchdog cycle without the mutex');
    ok(index($body, 'ngx_http_cache_purge_shutdown_watchdog_start_for_cycle') >= 0,
       'init_module delegates the decision to the locked helper');
};

# The no-duplicate-watchdog property across generations needs no cycle
# identity at all: thread count after consecutive reloads is the
# observable, and it stays in its own scenario so the identity evidence
# above never depends on address-reuse-prone third generations.
subtest 'consecutive reloads keep exactly one watchdog thread on the serving master' => sub {
    skip_unless_trusted();
    my $s = start_server('reload-watchdog-count', workers => 1, strict => 1,
                         throttle => '60s');
    warm($s);

    reload_server($s, 1);
    reload_server($s, 1);
    my @tasks = glob("/proc/$s->{pid}/task/*");
    is(scalar @tasks, 2,
       'after consecutive reloads the master still runs exactly one watchdog thread');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'HIT',
       'the twice-reloaded master keeps serving');
    stop_server($s);
};

# Direct discrimination evidence for the cycle-identity assertions: the
# predicate from the previous round false-fails a correct A/B/A run
# (address reuse across the third generation) and false-passes a
# middle-old cycle, while the current predicate accepts the reuse and
# rejects both stale-generation directions.
subtest 'cycle identity assertions discriminate address reuse and stale generations' => sub {
    my $old_predicate = sub {
        my ($published, $used) = @_;
        my %seen;
        my @distinct = grep { !$seen{$_}++ } @$published;
        return @$used > 0
               && (grep { $_ eq $used->[-1] } @distinct) > 0
               && $used->[-1] ne $distinct[0];
    };
    # The current design asserts identity over a single reload: the used
    # token must equal the newest published token.  Comparing against the
    # newest publication (not against the first address, and not over a
    # chain of generations) cannot false-fail a correct run whose newest
    # generation legitimately reused an older address, and a stale token
    # from any older generation still differs from the newest one.
    my $new_predicate = sub {
        my ($published, $used) = @_;
        return @$used > 0 && $used->[-1] eq $published->[-1];
    };

    ok($new_predicate->([qw(A A B B A A)], [qw(A)]),
       'a correct run whose newest generation reused an address (A/B/A) is accepted');
    ok(!$old_predicate->([qw(A A B B A A)], [qw(A)]),
       'the previous predicate false-failed exactly that correct reuse');
    ok(!$new_predicate->([qw(A A B B C C)], [qw(B)]),
       'using the middle-old generation cannot pass the newest-token assertion');
    ok($old_predicate->([qw(A A B B C C)], [qw(B)]),
       'the previous predicate let the middle-old generation pass');
    ok(!$new_predicate->([qw(A A B B)], [qw(A)]),
       'using the first generation cannot pass the newest-token assertion');
    ok($new_predicate->([qw(A A B B)], [qw(B)]),
       'the correct newest-generation use still passes');
};

done_testing();
