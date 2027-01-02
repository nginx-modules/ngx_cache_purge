use strict;
use warnings;
use Test::More;
use Digest::MD5 qw(md5_hex);
use Compress::Raw::Zlib qw(crc32);
use Cwd qw(abs_path);
use File::Basename qw(basename dirname);
use File::Find qw(find);
use File::Path qw(make_path);
use File::Temp qw(tempdir);
use HTTP::Tiny;
use IO::Socket::INET;
use JSON::PP qw(decode_json);
use POSIX qw(setsid WNOHANG);
use Time::HiRes qw(time sleep);
use Text::ParseWords qw(shellwords);

my $nginx = $ENV{TEST_NGINX_BINARY} || 'nginx';
my $workers = $ENV{TEST_NGINX_WORKERS} || 8;
my $files = $ENV{TEST_NGINX_FILES} || 4096;
my $base = tempdir('purge-runtime-XXXXXX', TMPDIR => 1, CLEANUP => 1);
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

sub open_gate {
    my $library = "$base/open-gate.so";
    return $library if -e $library;
    my $fixture = dirname(abs_path(__FILE__)) . '/fixtures/open_gate.c';
    system(shellwords($ENV{CC} || 'cc'), '-shared', '-fPIC', '-O0', '-U_FORTIFY_SOURCE',
           $fixture, '-o', $library, '-ldl') == 0
        or die 'cannot compile the open gate';
    return $library;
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

sub spawn_logged {
    my ($dir, $log, @command) = @_;
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        setsid() >= 0 or POSIX::_exit(127);
        chdir $dir or POSIX::_exit(127);
        open STDOUT, '>', $log or POSIX::_exit(127);
        open STDERR, '>&', \*STDOUT or POSIX::_exit(127);
        exec @command or POSIX::_exit(127);
    }
    return $pid;
}

sub run_logged {
    my $pid = spawn_logged(@_);
    waitpid($pid, 0) == $pid or die "waitpid: $!";
    return $?;
}

sub worker_user { $> == 0 ? 'user root;' : '' }

sub config {
    my ($s) = @_;
    my $user = worker_user();
    my $background = $s->{background} ? 'on' : 'off';
    my $vary_aware = $s->{vary_aware} ? 'on' : 'off';
    my $legacy = exists $s->{legacy} ? "cache_purge_legacy_status $s->{legacy};" : '';
    my $response = $s->{default_response} ? '' : 'cache_purge_response_type json;';
    my $extra_locations = $s->{extra_locations} || '';
    my $server_purge = exists $s->{server_purge} ? $s->{server_purge}
        : 'proxy_cache_purge PURGE from 127.0.0.1;';
    my $static_location = $s->{static_location} || '';
    my $log_level = $s->{log_level} || 'notice';
    my $cache_settings = $s->{cache_settings} || '';
    my $cache_valid = exists $s->{cache_valid} ? $s->{cache_valid}
        : 'proxy_cache_valid 200 1h;';
    my $count = $s->{workers} || $workers;
    my $daemon = $s->{daemon} ? 'on' : 'off';
    my $pool = !$s->{threads} ? ''
        : $s->{thread_pool} // 'thread_pool cleanup threads=2 max_queue=1;';
    my $selection = !$s->{threads} ? ''
        : $s->{selection} // 'cache_purge_thread_pool cleanup;';
    # cache_purge_traffic_class: classes => [names]; the class comes from the
    # X-Class header, class_map from the User-Agent, or an upstream response
    # header in the class_upstream regression case.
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
    my $refresh_batch = $s->{refresh_batch}
        ? "cache_purge_refresh_batch $s->{refresh_batch};" : '';
    my $namespace = $s->{strict}
        ? "cache_purge_namespace objects 1m $s->{root}/purge-state;\n"
          . "cache_purge_key objects $logical;" : '';
    # Unused extra namespaces with the longest allowed name (32 bytes). They only
    # exist to make the status "namespaces" list outgrow its reply buffer.
    $namespace .= join '', map {
        sprintf "\ncache_purge_namespace %s%02d 128k %s/purge-state;", 'n' x 30, $_, $s->{root}
    } 1 .. $s->{extra_namespaces} if $s->{strict} && $s->{extra_namespaces};
    my $vary = $s->{strict} ? '' : 'add_header Vary Accept-Encoding always;';
    my $index = $s->{index} ? "cache_purge_index $s->{index};" : '';
    $index .= " cache_purge_index_reconcile $s->{reconcile};" if $s->{reconcile};
    my $inactive = $s->{inactive} || '1h';
    my $keys_zone = $s->{keys_zone} || '2m';
    my $refresh = $s->{strict} ? <<"REFRESH" : '';
        location = /refresh {
            cache_purge_response_type none;
            cache_purge_key objects \$http_x_refresh_key;
            proxy_cache_refresh a \$cache_purge_key;
            cache_purge_refresh_profile /probe /cache;
            cache_purge_refresh_timeout $refresh_timeout;
            $refresh_batch
            allow 127.0.0.1; deny all;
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
    proxy_cache_path $s->{cache} levels=1:2 keys_zone=a:$keys_zone inactive=$inactive;
    proxy_cache_path $s->{cache_b} levels=1:2 keys_zone=b:2m inactive=1h;
    cache_purge_background_queue $background;
    cache_purge_queue_size $s->{capacity};
    cache_purge_batch_size $s->{batch};
    cache_purge_throttle_ms $s->{throttle};
    cache_purge_vary_aware $vary_aware;
    $index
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
            $cache_valid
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
    await(sub { substr(read_file("$s->{root}/error.log"), $mark) =~ $pattern },
          'the refused reload was not logged', 20);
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
    my ($s, $uri) = @_;
    await(sub { my $v = status($s, $uri); !$v->{cache}{pending}{total} && !$v->{cache}{active} },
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
                $body = ('x' x ($s->{body_size} || 65536)) . $body if $body_block;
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
                    my $until = time + ($s->{body_hold} || 15);
                    my ($name) = $request =~ m{([^/ ]+) HTTP/};
                    sleep 0.005 until -f "$s->{root}/body-release"
                        || -f "$s->{root}/body-release-$name" || time >= $until;
                    print {$client} substr($body, 65536);
                    write_file("$s->{root}/body-finished", '');
                } elsif (!$head && $status != 304) {
                    print {$client} -f "$s->{root}/body-truncate"
                                    ? substr($body, 0, 1) : $body;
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

sub start_server {
    my ($name, %options) = @_;
    my $s = { root => "$base/$name", generation => 0, background => 1, vary_aware => 1,
              capacity => 100, batch => 10, throttle => '10ms', stopped => [],
              threads => $ENV{TEST_NGINX_THREADS}, %options };
    $s->{cache} = "$s->{root}/proxy_temp/cache-a";
    $s->{cache_b} = "$s->{root}/cache-b";
    $s->{temp} = "$s->{cache}/custom-spool";
    if ($s->{linked_root}) {
        make_path(dirname($s->{cache}), "$s->{cache}.real");
        symlink "$s->{cache}.real", $s->{cache} or die $!;
    }
    make_path($s->{cache}, "$s->{root}/origin", "$s->{root}/logs");
    if ($s->{cache_b_file}) {
        write_file($s->{cache_b}, 'not a cache directory');
    } else {
        make_path($s->{cache_b});
    }
    write_file("$s->{root}/health", 'ready');
    write_file("$s->{root}/origin/$_", "cache fixture $_") for qw(warm item);
    start_origin($s) if $s->{controlled_origin};
    # Bind the origin first. Otherwise it can reuse the just-released NGINX
    # port and answer /health while NGINX is still retrying a failed bind.
    my $socket = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0,
                                     Listen => 1) or die $!;
    $s->{port} = $socket->sockport;
    close $socket;
    write_file("$s->{root}/nginx.conf", config($s));
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        setsid() >= 0 or die "setsid: $!";
        open STDOUT, '>', "$s->{root}/process.log" or die $!;
        open STDERR, '>&', \*STDOUT or die $!;
        if (my $gate = $s->{gate}) {
            $ENV{LD_PRELOAD} = open_gate();
            $ENV{OPEN_GATE_NAME} = $gate;
            $ENV{OPEN_GATE_FIFO} = "$s->{root}/gate";
            $ENV{OPEN_GATE_CALL} = $s->{gate_call} if $s->{gate_call};
            $ENV{OPEN_GATE_HELD} = $s->{gate_held} if $s->{gate_held};
            $ENV{ASAN_OPTIONS} = join ':', grep { length } $ENV{ASAN_OPTIONS} // '',
                                 'verify_asan_link_order=0';
        }
        exec $nginx, '-g', '', '-p', "$s->{root}/",
             '-c', "$s->{root}/nginx.conf" or POSIX::_exit(127);
    }
    if ($s->{daemon}) {
        waitpid($pid, 0);
        die read_file("$s->{root}/process.log") if $?;
        await(sub { $pid = pid_file($s) }, 'the daemon did not write its pid file');
        $s->{group} = $pid;
    }
    $s->{pid} = $pid;
    push @servers, $s;
    await(sub {
        if (waitpid($pid, WNOHANG) == $pid) {
            delete $s->{pid};
            stop_origin($s);
            die read_file("$s->{root}/process.log");
        }
        my $ready = request($s, '/status-a');
        $ready->{status} == 200;
    }, 'nginx did not start');
    return $s;
}

sub pid_file {
    my ($s, $suffix) = @_;
    my $path = "$s->{root}/nginx.pid" . ($suffix // '');
    return -s $path && read_file($path) =~ /^(\d+)$/m ? $1 : 0;
}

sub stop_server {
    my ($s) = @_;
    return unless my $pid = delete $s->{pid};
    kill 'CONT', @{$s->{stopped}} if @{$s->{stopped}};
    kill 'QUIT', $pid;
    my $rc;
    my $ok = eval {
        await(sub { return 0 unless waitpid($pid, WNOHANG) == $pid;
                    $rc = $?; return 1; }, 'graceful exit stalled', 15);
        1;
    };
    if (!$ok) { kill 'TERM', -($s->{group} || $pid); waitpid($pid, 0); die $@; }
    stop_origin($s);
    is($rc, 0, 'master exited cleanly');
    my $log = read_file("$s->{root}/error.log");
    unlike($log, qr/exited on signal/, 'no worker crash') unless $s->{worker_killed};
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
    if ($s->{undeletable}) {
        @severe = grep {
            !/\[crit\].*ngx_cache_purge: unlink(?:at)?\(\) ".*\/\Q$s->{gate}\E" failed \(5: /
        } @severe;
    }
    if ($s->{worker_killed}) {
        @severe = grep { !/\[alert\].*worker process \d+ exited on signal 9/ } @severe;
    }
    if ($s->{index_full}) {
        my $full = index_full_log();
        @severe = grep { !/\[crit\].*ngx_cache_purge: $full/ } @severe;
    }
    if ($s->{cache_b_file}) {
        my $failure = cache_b_failure_log($s);
        @severe = grep {
            !/\[crit\].*ngx_cache_purge: .* $failure/
            && !/\[crit\].*ngx_cache_purge: key index of cache "b" is not built/
        } @severe;
    }
    if ($s->{class_rejected}) {
        @severe = grep { !/\[emerg\].*cache_purge_traffic_class needs more distinct/ } @severe;
    }
    if ($s->{listen_fault}) {
        @severe = grep { !/\[emerg\].*(?:bind\(\) to 127\.0\.0\.1:\d+ failed \(\d+: (?:Address already in use|Unknown error)\)|still could not bind\(\))/ } @severe;
    }
    is_deeply(\@severe, [], 'no unexpected severe diagnostic');

}

END {
    for my $s (@servers) {
        next unless $s->{pid};
        kill 'CONT', @{$s->{stopped}} if @{$s->{stopped}};
        kill 'TERM', -($s->{group} || $s->{pid});
        waitpid($s->{pid}, 0);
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

sub hashed_directory {
    my ($s, $key) = @_;
    my $digest = md5_hex($key);
    return "$s->{cache}/" . substr($digest, -1) . '/' . substr($digest, -3, 2);
}

sub fixture {
    my ($s, $key, $prefix, $directory) = @_;
    my $digest = md5_hex($key);
    $directory ||= hashed_directory($s, $key);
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
    write_file("$s->{root}/nginx.conf", config($s));
    kill 'HUP', $s->{pid};
    await(sub { (request($s, '/status-a')->{headers}{'x-generation'} || '-1')
                eq $s->{generation} }, 'new generation did not serve a response');
    await(sub { !grep { $old{$_} } live_workers($s) },
          'the previous generation did not exit') if $settle;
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
    return 1 if run_logged($root, "$root/probe.log", $nginx, '-g', '', '-t',
                           '-p', "$root/", '-c', "$root/nginx.conf") == 0;
    my $log = read_file("$root/probe.log");
    return 0 if $log =~ /requires PCRE library/;
    die "regex capability probe failed:\n$log";
}

sub check_config {
    my ($s, $text) = @_;
    write_file("$s->{root}/invalid.conf", $text);
    my $rc = run_logged($s->{root}, "$s->{root}/config.log", $nginx, '-g', '', '-t',
                        '-p', "$s->{root}/", '-c', "$s->{root}/invalid.conf");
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
        $s = start_server('listener-reuse', workers => 1, strict => 1,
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

subtest 'strict generation invalidation precedes deferred physical cleanup' => sub {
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
    isnt($restarted->{epoch}, $view->{epoch}, 'full restart creates a new epoch');
    is($restarted->{baseline}, '0000000000000001', 'full restart starts from a fresh baseline');
    my @carried = cached_entries($s);
    is_deeply([ grep { classify_generation_file($_->[1], $restarted) ne 'stale' } @carried ], [],
              'every file of the previous epoch is certainly stale after a restart');
    is(request($s, '/cache/warm')->{headers}{'x-cache'}, 'MISS', 'full restart never reuses a persisted epoch');
    stop_server($s);
};

# The status reply lists every namespace unless that would not fit its fixed
# reply buffer. Then the list stops early and says so; it is never an error.
subtest 'status namespace list is bounded and reports when it is cut short' => sub {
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
    cmp_ok(scalar @$got, '>=', 40, 'a useful part of the list is still reported');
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
    $s->{refresh_timeout} = '20ms';
    reload_server($s);
    unlink "$s->{root}/head-release" or die $!;
    write_file("$s->{root}/head-status", '200');
    $r = refresh($s, $key);
    ok($r->{timed_out} && !$r->{complete}, 'deadline reports incomplete work');
    is($r->{next_cursor}, '0' x 32, 'unfinished probe does not advance the continuation');
    write_file("$s->{root}/head-release", '');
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

# Eight pages for each of the two cache zones, the smallest index allowed,
# and a file count that fills it at any page size and pointer width.
my $page_size = POSIX::sysconf(POSIX::_SC_PAGESIZE);
my $small_index = 16 * $page_size;
my $full_files = 1024 * $page_size / 4096;

my %shard = read_file(dirname(dirname(abs_path(__FILE__))) . '/ngx_cache_purge.h')
            =~ /^#define NGX_CACHE_PURGE_(BUCKETS|SHARDS)\s+(\d+)/mg;
my $pool_task = qr/task #(\d+) added to thread pool (?:name: )?/;
my $debug_pool_log = $ENV{TEST_NGINX_THREADS} && !$ENV{TEST_NGINX_SANITIZE}
                     && `$nginx -V 2>&1` =~ /--with-debug/
    ? '' : 'needs thread pools and the debug log, which trips UBSan in NGINX core';

sub uses_epoll_fallback {
    my ($s) = @_;
    return read_file("$s->{root}/error.log")
           =~ /thread notification race; using incremental execution/;
}

sub index_built {
    my ($s, $zone) = @_;
    my $entries;
    await(sub {
        ($entries) = read_file("$s->{root}/error.log")
                     =~ /key index of cache "\Q$zone\E" built with (\d+) entries/;
        defined $entries;
    }, "key index of cache $zone was not built", 20);
    return $entries;
}

sub index_builds {
    my ($s) = @_;
    my @entries = read_file("$s->{root}/error.log")
                  =~ /key index of cache "a" built with (\d+) entries/g;
    return @entries;
}

sub keyed_files {
    my ($s, $key) = @_;
    my @found;
    find(sub {
        return unless -f $_ && /^[0-9a-f]{32}$/;
        push @found, $File::Find::name if index(read_file($_), "\nKEY: $key\n") >= 0;
    }, $s->{cache});
    return @found;
}

sub index_full_log { qr/key index of cache "a" is full/ }

sub index_full {
    my ($s) = @_;
    return read_file("$s->{root}/error.log") =~ index_full_log();
}

# Stores responses until the index is full and deletes their files, so that the
# index that is built again has room.
sub fill_index {
    my ($s) = @_;
    for (my $i = 0; $i < $full_files && !index_full($s); $i++) {
        write_file("$s->{root}/origin/fill-$i", 'fill') unless $s->{controlled_origin};
        request($s, "/cache/fill-$i");
    }
    await(sub { index_full($s) }, 'the index did not run full');
    find(sub {
        unlink $_ if -f $_ && /^[0-9a-f]{32}$/ && read_file($_) =~ /\nKEY: [^\n]*\/cache\/fill-/;
    }, $s->{cache});
}

sub cache_b_failure_log {
    my ($s) = @_;
    return qr/"\Q$s->{cache_b}\E" failed \(\d+: Not a directory\)/;
}

sub cache_b_failures {
    my ($s) = @_;
    my $failure = cache_b_failure_log($s);
    return scalar(() = read_file("$s->{root}/error.log") =~ /$failure/g);
}

sub build_b_queued {
    my ($s) = @_;
    return status($s, '/status-b')->{cache}{pending}{total} == 1;
}

# Holds a response in a worker so that it outlives a reload.
sub hold_old_worker {
    my ($s, $name) = @_;
    $name ||= 'late';
    my %workers;
    await(sub {
        %workers = map { $_ => 1 } live_workers($s);
        keys %workers >= ($s->{workers} || $workers);
    }, 'the workers did not start');
    unlink "$s->{root}/body-started";
    write_file("$s->{root}/body-block", '');
    my $socket = pending_request($s, "/cache/$name", 'GET');
    await(sub { -e "$s->{root}/body-started" }, 'the late response did not start');
    unlink "$s->{root}/body-block" or die $!;
    return { name => $name, socket => $socket, workers => \%workers };
}

# A worker logs this in the same step that closes its listening sockets.
sub await_retiring {
    my ($s, $held) = @_;
    await(sub {
        my %retiring = map { $_ => 1 } read_file("$s->{root}/error.log")
                                       =~ /(\d+)#\d+: gracefully shutting down/g;
        !grep { !$retiring{$_} } keys %{$held->{workers}};
    }, 'the old workers still accept connections', 20);
}

sub release_old_worker {
    my ($s, $held) = @_;
    write_file("$s->{root}/body-release-$held->{name}", '');
    like(finish_request($held->{socket}), qr/^HTTP\/1\.1 200 /,
         'the old worker completes the response');
    await(sub { !grep { $held->{workers}{$_} } live_workers($s) },
          'the old workers did not exit', 20);
}

subtest 'key index serves wildcard and purge_all purges' => sub {
    for my $case ([0], [1], $ENV{TEST_NGINX_THREADS} ? [1, selection => ''] : ()) {
        my ($background, %pool) = @$case;
        my $name = join '-', 'index', $background, keys %pool;
        my %server = (background => $background, index => '1m', %pool);
        my $s = start_server($name, %server);
        my $prefix = warm($s);
        stop_server($s);
        my @targets = map { fixture($s, "/cache/indexed/$_", $prefix) } 1 .. 64;
        my @kept = map { fixture($s, "/cache/other/$_", $prefix) } 1 .. 8;
        my $stray = fixture($s, '/cache/indexed/stray', $prefix, "$s->{cache}/stray");
        my %used = map { dirname($_) => 1 } @targets, @kept;
        my ($level_key) = grep { !$used{hashed_directory($s, $_)} }
                          map { "/cache/indexed/level-$_" } 1 .. 1000;
        my @odd = map { fixture($s, $_, $prefix) }
                  '/cache/indexed/leaf-link', '/cache/indexed/leaf-dir', $level_key;
        unlink "$s->{root}/error.log";
        $s = start_server($name, %server);
        is(index_built($s, 'a'), 1 + @targets + @kept + @odd,
           'the build indexes the files at their own paths');
        my $index = status($s)->{cache}{index};
        is_deeply([ @{$index}{qw(state entries builds resets dropped)} ],
                  [ 'ready', 1 + @targets + @kept + @odd, 1, 0, 0 ],
                  'status reports the built index');
        ok($index->{size} > $index->{free} && $index->{free} > 0,
           'status reports the index memory');
        write_file("$s->{root}/outside-leaf", 'kept');
        unlink $odd[0];
        symlink "$s->{root}/outside-leaf", $odd[0] or die $!;
        unlink $odd[1];
        mkdir $odd[1] or die $!;
        rename dirname($odd[2]), "$s->{root}/outside-level" or die $!;
        symlink "$s->{root}/outside-level", dirname($odd[2]) or die $!;
        my $r = request($s, '/cache/indexed/*', 'PURGE');
        is($r->{status}, $background ? 202 : 200, 'wildcard accepted');
        drain($s) if $background;
        ok(!grep({ -e $_ } @targets), 'every indexed match is deleted');
        ok(!grep({ !-e $_ } @kept), 'keys outside the prefix are kept');
        ok(-e $stray, 'a file outside its hashed path is not walked to');
        ok(!-l $odd[0] && -e "$s->{root}/outside-leaf",
           'a symlinked file is unlinked, not its target');
        ok(-d $odd[1], 'a directory at a file path is kept');
        ok(-e "$s->{root}/outside-level/" . basename($odd[2]),
           'a symlinked directory is not followed');
        await(sub { (request($s, '/cache/item')->{headers}{'x-cache'} || '') eq 'HIT' },
              'item did not warm');
        my @fresh = keyed_files($s, '/cache/item');
        is(scalar @fresh, 1, 'item stored');
        $r = request($s, '/cache/ITE*', 'PURGE');
        is($r->{status}, $background ? 202 : 200, 'case-insensitive wildcard accepted');
        drain($s) if $background;
        ok(!-e $fresh[0], 'an entry recorded by a fill is purged');
        is(request($s, '/cache/item')->{headers}{'x-cache'}, 'MISS',
           'its cache node is invalidated');
        $r = request($s, '/all', 'PURGE');
        is($r->{status}, $background ? 202 : 200, 'purge_all accepted');
        drain($s) if $background;
        ok(!grep({ -e $_ } @kept), 'purge_all deletes every indexed file');
        ok(-e $stray, 'purge_all does not walk either');
        stop_server($s);
    }
};

sub release_gate {
    my ($s) = @_;
    open my $gate, '>', "$s->{root}/gate" or die $!;
    close $gate or die $!;
}

SKIP: {
skip 'a worker is held inside unlinkat() on Linux', 2 unless $^O eq 'linux';

# Holds the worker at the first file of a purge that matches every target.
my $hold_purge = sub {
    my ($name, %options) = @_;
    my %held = (index => '1m', workers => 1, gate => md5_hex('/cache/held/-'),
                gate_call => 'unlinkat', %options);
    my $s = start_server($name, %held);
    my $prefix = warm($s);
    stop_server($s);
    my @targets = map { fixture($s, "/cache/held/$_", $prefix) } '-', 1 .. 200;
    my $stray = fixture($s, '/cache/held/stray', $prefix, "$s->{cache}/stray");
    unlink "$s->{root}/error.log";
    POSIX::mkfifo("$s->{root}/gate", 0600) or die "mkfifo: $!";
    $s = start_server($name, %held);
    is(index_built($s, 'a'), 1 + @targets, 'the targets are indexed');
    my $purge = pending_request($s, '/cache/held/*', 'PURGE');
    await(sub { -e "$s->{root}/gate.reached" }, 'the purge did not reach the gate');
    ok(-e $targets[-1], 'the purge is held before its last file');
    return ($s, $purge, $stray, @targets);
};
subtest 'an indexed purge outlives the worker that runs it' => sub {
    for my $signal ('KILL', 'TERM') {
        my ($s, $purge, $stray, @targets)
            = $hold_purge->("index-worker-$signal", worker_killed => $signal eq 'KILL');
        like(finish_request($purge), qr/^HTTP\/1\.1 202 /, 'the purge is accepted');
        my ($worker) = live_workers($s);
        kill $signal, $worker or die $!;
        release_gate($s) if $signal eq 'TERM';
        await(sub { !grep { $_ == $worker } live_workers($s) },
              "the worker did not exit after SIG$signal", 20);
        await(sub { !grep { -e $_ } @targets },
              "the purge did not continue after SIG$signal", 20);
        drain($s);
        ok(-e $stray, 'the next worker continues from the index');
        stop_server($s);
    }
};

subtest 'an indexed purge walks the directory once its index is emptied' => sub {
    my ($s, $purge, $stray, @targets) = $hold_purge->('index-emptied', background => 0);
    $s->{keys_zone} = '4m';
    reload_server($s);
    release_gate($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 200 /, 'the purge completes');
    ok(!grep({ -e $_ } @targets), 'every match is deleted');
    ok(!-e $stray, 'the rest of the purge is a walk');
    stop_server($s);
};
}

# The test adopts the daemon, whose parent exits, to wait for both masters.
sub adopt_orphans {
    my %prctl = (x86_64 => 157, aarch64 => 167);
    my $number = $prctl{(POSIX::uname())[4]};
    return $^O eq 'linux' && defined $number && syscall($number, 36, 1, 0, 0, 0) == 0;
}

sub nginx_version {
    my ($major, $minor, $patch) = `$nginx -v 2>&1` =~ m{/(\d+)\.(\d+)\.(\d+)}
        or die "cannot read the version of $nginx";
    return $major * 1_000_000 + $minor * 1000 + $patch;
}

# NGINX before 1.13.8 accepts SIGUSR2 only as a child of init.
sub nginx_upgrades_below_any_parent { nginx_version() >= 1_013_008 }

SKIP: {
skip 'a module loaded by a reload is tested in the sanitizer build on Linux with NGINX 1.9.11 or later', 1
    unless $ENV{TEST_NGINX_SANITIZE} && $^O eq 'linux' && nginx_version() >= 1_009_011;
# NGX_DEBUG_PALLOC gives every pool allocation a block of its own, so that
# AddressSanitizer reports a read past the configuration of the old cycle.
subtest 'a reload that loads the module binds its key index' => sub {
    my $build = "$base/dynamic";
    my $s = { root => "$build/root", cache => "$build/root/cache", stopped => [] };
    make_path("$s->{root}/logs");
    my $run = sub {
        my ($step, @command) = @_;
        run_logged($build, "$build/$step.log", @command) == 0
            or die read_file("$build/$step.log");
    };
    $run->('copy', 'cp', '-R', (map { "$ENV{NGINX_SOURCE}/$_" } qw(auto src configure)), $build);
    $run->('configure', './configure', '--with-cc=' . ($ENV{CC} || 'cc'),
           '--with-ld-opt=-fsanitize=address', '--without-http_rewrite_module',
           '--without-http_gzip_module', '--without-http_auth_basic_module',
           '--add-dynamic-module=' . dirname(dirname(abs_path(__FILE__))));
    $run->('make', 'make', '-f', 'objs/Makefile', '-j2', 'objs/nginx', 'modules',
           'CFLAGS=-O0 -g -fsanitize=address -DNGX_DEBUG_PALLOC=1');
    my $configure = sub {
        my ($load, $index) = @_;
        write_file("$s->{root}/nginx.conf", <<EOF);
${load}daemon off;
${\ worker_user()}
error_log error.log notice;
pid nginx.pid;
events {}
http {
    access_log off;
    proxy_cache_path cache keys_zone=a:1m;
    $index
}
EOF
    };
    $configure->('', '');
    {
        # A dynamic module defines ngx_modules and ngx_module_names as the
        # binary does, which is how NGINX links one.
        local $ENV{ASAN_OPTIONS} = join ':', grep { length } $ENV{ASAN_OPTIONS} // '',
                                   'detect_leaks=0', 'detect_odr_violation=0';
        $s->{pid} = spawn_logged($s->{root}, "$s->{root}/process.log", "$build/objs/nginx",
                                 '-p', "$s->{root}/", '-c', 'nginx.conf');
    }
    push @servers, $s;
    await(sub { pid_file($s) && (live_workers($s))[0] },
          'the server without the module did not start');
    $configure->("load_module $build/objs/ngx_http_cache_purge_module.so;\n",
                 'cache_purge_index 1m;');
    kill 'HUP', $s->{pid} or die $!;
    await(sub {
        die read_file("$s->{root}/error.log") if waitpid($s->{pid}, WNOHANG) == $s->{pid};
        read_file("$s->{root}/error.log") =~ /key index of cache "a" built/;
    }, 'the new cycle did not build the key index', 20);
    pass('the master survives the reload and the new cycle builds the key index');
    stop_server($s);
};
}

SKIP: {
skip 'a binary upgrade is tested on Linux with NGINX 1.13.8 or later', 1
    unless nginx_upgrades_below_any_parent() && adopt_orphans();
subtest 'an index is not used while two binaries fill the cache' => sub {
    my $s = start_server('index-binary-upgrade', daemon => 1, workers => 1,
                         index => '1m', background => 0);
    my $prefix = warm($s);
    my $stray = fixture($s, '/cache/stray', $prefix, "$s->{cache}/stray");
    index_built($s, 'a');
    my $store = sub {
        my ($name) = @_;
        write_file("$s->{root}/origin/$name", 'stored');
        is(request($s, "/cache/$name")->{status}, 200, "$name is requested");
        my @files;
        await(sub { @files = keyed_files($s, "/cache/$name") }, "$name was not stored");
        return @files;
    };
    my $upgrade = sub {
        my $old = $s->{pid};
        kill 'USR2', $old or die $!;
        await(sub { pid_file($s, '.oldbin') == $old && pid_file($s)
                    && pid_file($s) != $old }, 'the new binary did not start', 20);
        return ($old, pid_file($s));
    };

    my ($old, $new) = $upgrade->();
    for my $n (1 .. 8) {
        my @files = $store->("shared-$n");
        is(request($s, "/cache/shared-$n*", 'PURGE')->{status}, 200, 'purged');
        ok(!grep({ -e $_ } @files), 'a purge finds the files of both binaries');
    }
    my ($old_worker) = live_workers($s);
    kill 'WINCH', $old or die $!;
    await(sub { !grep { $_ == $old_worker } live_workers($s) },
          'the old worker did not exit', 20);
    my @files = $store->('rollback');
    is(scalar(index_builds($s)), 1, 'the new binary does not build its index yet');
    kill 'QUIT', $new or die $!;
    await(sub { pid_file($s) == $old }, 'the old binary did not take over', 20);
    await(sub { index_builds($s) == 2 }, 'the old binary kept its index', 20);
    write_file($stray, '');
    $stray = fixture($s, '/cache/rollback-stray', $prefix, "$s->{cache}/stray");
    is(request($s, '/cache/rollback*', 'PURGE')->{status}, 200, 'purged');
    ok(!grep({ -e $_ } @files), 'the file of the new binary is purged after a rollback');
    ok(-e $stray, 'the purge is served from the rebuilt index');

    ($old, $new) = $upgrade->();
    $s->{pid} = $new;
    $s->{keys_zone} = '4m';
    reload_server($s);
    sleep 3;
    is(scalar(index_builds($s)), 2, 'a reload does not forget the old binary');
    @files = $store->('finished');
    kill 'QUIT', $old or die $!;
    await(sub { waitpid($old, WNOHANG) == $old }, 'the old binary did not exit', 20);
    await(sub { index_builds($s) == 3 }, 'the new binary did not build its index', 20);
    is(request($s, '/cache/finished*', 'PURGE')->{status}, 200, 'purged');
    ok(!grep({ -e $_ } @files), 'a file stored during the upgrade is purged');
    stop_server($s);
};
}

subtest 'a full key index falls back to the directory walk' => sub {
    my $s = start_server('index-full', index => $small_index, index_full => 1);
    my $prefix = warm($s);
    stop_server($s);
    my @targets = map { fixture($s, "/cache/full/$_", $prefix) } 1 .. $full_files;
    my $stray = fixture($s, '/cache/full/stray', $prefix, "$s->{cache}/stray");
    unlink "$s->{root}/error.log";
    $s = start_server('index-full', index => $small_index, index_full => 1);
    await(sub { index_full($s) }, 'the index did not run full', 20);
    is(request($s, '/cache/full/*', 'PURGE')->{status}, 202, 'wildcard accepted');
    drain($s);
    ok(!grep({ -e $_ } @targets, $stray), 'the walk deletes every match');
    stop_server($s);
};

subtest 'only responses that are stored are recorded in the key index' => sub {
    # Keys of about 500 bytes take 1024-byte entries, so few requests fill the
    # index. Each request opens two connections, and macOS has 16K ports.
    my $pad = join '/', ('k' x 240) x 2;
    my $long_entries = 2 * $small_index / 1024;
    my $expect = sub {
        my ($want, $via) = @_;
        return sub {
            my ($s, $uri) = @_;
            $uri = "$via$uri" if defined $via;
            my $status = request($s, $uri)->{status};
            die "GET $uri returned $status" if $status != $want;
        };
    };
    my $fills = sub {
        my ($name, $settings, $path, %options) = @_;
        my $get = delete $options{get} || $expect->(200);
        my $first = delete $options{first};
        my $files = delete $options{files} || 'stored';
        my $release = delete $options{release} || sub { };
        my $s = start_server($name, index => $small_index, index_full => 1,
                             cache_settings => $settings, %options);
        is(index_built($s, 'a'), 0, "$name: the empty cache is indexed");
        make_path("$s->{root}/origin/$files/$pad");
        my @uris = map {
            write_file("$s->{root}/origin/$files/$pad/$_", "object $_\n");
            "/cache/$path/$pad/$_"
        } 0 .. $long_entries - 1;
        if ($first) {
            $first->($s, $_) for @uris;
            ok(!index_full($s), "$name: the first responses are not recorded");
            sleep 2;
        }
        for (my $i = 0; $i < @uris && !index_full($s); $i++) {
            $get->($s, $uris[$i]);
        }
        my $filled = index_full($s) ? 1 : 0;
        $release->($s);
        stop_server($s);
        return $filled;
    };
    is($fills->('index-no-cache-off', 'proxy_no_cache 0;', 'stored'), 1,
       'stored responses fill the index');
    is($fills->('index-no-cache-on', 'proxy_no_cache 1;', 'stored'), 0,
       'responses excluded by proxy_no_cache are not recorded');
    is($fills->('index-no-valid', '', 'stored', cache_valid => ''), 0,
       'responses without a cache validity are not recorded');
    is($fills->('index-no-cache-header',
                'add_header X-No-Store 1; proxy_no_cache $sent_http_x_no_store;', 'stored'), 0,
       'proxy_no_cache sees the headers that later filters add');
    is($fills->('index-unbuffered', 'proxy_buffering off;', 'stored'), 0,
       'responses with proxy_buffering off are not recorded');
    is($fills->('index-accel-unbuffered', '', 'accel', files => 'accel',
                extra_locations => 'location /origin/accel/ { add_header X-Accel-Buffering no; }'),
       0, 'responses with X-Accel-Buffering: no are not recorded');
    my $refused = sub {
        my ($valid) = @_;
        return 'location /refused { proxy_pass http://127.0.0.1:1; '
               . "proxy_cache a; proxy_cache_key \$arg_key; proxy_cache_valid 502 $valid; }";
    };
    is($fills->('index-upstream-error', '', 'stored', get => $expect->(502, '/refused?key='),
                extra_locations => $refused->('1h')),
       0, 'cached upstream errors without a file are not recorded');
    is($fills->('index-upstream-error-renewed', '', 'stored',
                first => $expect->(502, '/refused?key='), extra_locations => $refused->('1s')),
       1, 'responses stored once a cached upstream error expires are recorded');
    my $bad_gateway = sub {
        my ($s, $uri) = @_;
        write_file("$s->{root}/get-status", '502');
        $expect->(502)->($s, $uri);
    };
    is($fills->('index-upstream-502', 'proxy_ignore_headers Cache-Control;', 'stored',
                controlled_origin => 1, empty_etag => 1,
                cache_valid => 'proxy_cache_valid 502 1h;', get => $bad_gateway),
       1, 'stored upstream 502 responses are recorded');
    my @held;
    my $hold = sub {
        my ($s, $uri) = @_;
        write_file("$s->{root}/body-block", '');
        push @held, pending_request($s, $uri, 'GET');
        my $status = readline $held[-1];
        die "GET $uri returned no 200" unless defined $status && $status =~ / 200 /;
    };
    my $release_held = sub {
        my ($s) = @_;
        write_file("$s->{root}/body-release", '');
        finish_request($_) for @held;
    };
    is($fills->('index-held-body', '', 'stored', controlled_origin => 1,
                body_hold => 120, get => $hold, release => $release_held),
       1, 'responses are recorded before their body ends');
    my $upgrade = sub {
        my ($s, $uri) = @_;
        write_file("$s->{root}/get-status", '101');
        finish_request(pending_request($s, $uri, 'GET', undef,
                                       { Upgrade => 'test', Connection => 'Upgrade' }));
    };
    is($fills->('index-upgrade',
                'proxy_cache_valid any 1h; proxy_ignore_headers Cache-Control; '
                . 'proxy_http_version 1.1; proxy_set_header Upgrade $http_upgrade; '
                . 'proxy_set_header Connection upgrade;', 'stored',
                controlled_origin => 1, get => $upgrade), 0,
       'upgraded responses are not recorded');
};

# Waits until the build of cache b, whose directory is a file, sits in its
# 10 second retry. Its task stays queued until then.
sub await_build_retry {
    my ($s) = @_;
    my ($failures, $since) = (0, time);
    await(sub {
        my $n = cache_b_failures($s);
        ($failures, $since) = ($n, time) if $n != $failures;
        $failures && time - $since >= 3 && build_b_queued($s)
    }, 'the build of cache b did not reach its 10 second retry', 20);
}

subtest 'a key index build takes no queue capacity from PURGE or REFRESH' => sub {
    my $s = start_server('index-admission', strict => 1, index => '1m', cache_b_file => 1,
                         capacity => 1, workers => 1);
    warm($s);
    write_file("$s->{root}/origin/warm", 'changed origin with a distinct entity length');
    await_build_retry($s);
    is(refresh($s, '/cache/warm')->{results}[0]{result}, 'invalidated',
       'REFRESH publishes its invalidation');
    ok(build_b_queued($s), 'REFRESH is admitted while the build is queued');
    drain($s);
    is(request($s, '/all', 'PURGE')->{status}, 200, 'namespace PURGE succeeds');
    my $view = namespace_view($s, 'objects');
    is($view->{baseline}, $view->{serial}, 'the namespace PURGE publishes its generation');
    ok(build_b_queued($s), 'PURGE is admitted while the build is queued');
    stop_server($s);
};

SKIP: {
skip 'the build is held in a thread pool task on Linux', 1
    unless $^O eq 'linux' && $ENV{TEST_NGINX_THREADS};
subtest 'a held key index build delays queued cleanup, not admission or publication' => sub {
    my %held = (strict => 1, index => '1m', capacity => 1, workers => 1, threads => 1);
    my $s = start_server('index-held-build', %held);
    my $prefix = warm($s);
    stop_server($s);
    SKIP: {
    skip 'this NGINX runs queue tasks in the event loop', 1 if uses_epoll_fallback($s);
    my $gate = fixture($s, '/cache/gate', $prefix);
    unlink "$s->{root}/error.log";
    POSIX::mkfifo("$s->{root}/gate", 0600) or die "mkfifo: $!";
    $s = start_server('index-held-build', %held, gate => basename($gate));
    await(sub { -e "$s->{root}/gate.reached" }, 'the build did not reach the gate');
    is(status($s)->{cache}{active}, 1, 'the build is the active task of the worker');
    warm($s);
    write_file("$s->{root}/origin/warm", 'changed origin with a distinct entity length');
    is(refresh($s, '/cache/warm')->{results}[0]{result}, 'invalidated',
       'REFRESH publishes its invalidation during the build');
    is(request($s, '/all', 'PURGE')->{status}, 200,
       'a namespace PURGE is admitted during the build');
    my $view = namespace_view($s, 'objects');
    is($view->{baseline}, $view->{serial}, 'the namespace PURGE publishes its generation');
    my $v = status($s);
    cmp_ok($v->{cache}{pending}{total}, '>', 0, 'their cleanup waits behind the build');
    is($v->{cache}{files}{deleted}, 0, 'no cleanup runs during the build');
    open my $release, '>', "$s->{root}/gate" or die $!;
    close $release or die $!;
    cmp_ok(index_built($s, 'a'), '>=', 2, 'the build completes once released');
    drain($s);
    cmp_ok(status($s)->{cache}{files}{deleted}, '>', 0, 'the cleanup runs after the build');
    stop_server($s);
    }
};
}

subtest 'a reload that adds the key index builds it after the old workers exit' => sub {
    my $s = start_server('index-reload-late', controlled_origin => 1, body_hold => 120);
    my $held = hold_old_worker($s);
    $s->{index} = '1m';
    reload_server($s);
    like(read_file("$s->{root}/error.log"),
         qr/key index of cache "a" is built once the \d+ processes started before it have exited/,
         'the reload reports the processes it waits for');
    sleep 2;
    unlike(read_file("$s->{root}/error.log"), qr/key index of cache "a" built/,
           'the index is not built while an old worker still writes');
    release_old_worker($s, $held);
    is(index_built($s, 'a'), 1, 'the build indexes the file the old worker stored');
    stop_server($s);
};

subtest 'a build queued before a reload waits for the old workers too' => sub {
    my $s = start_server('index-reload-queued', index => '1m', cache_b_file => 1,
                         controlled_origin => 1, body_hold => 120);
    my $held = hold_old_worker($s);
    await_build_retry($s);
    unlink $s->{cache_b} or die $!;
    make_path($s->{cache_b});
    $s->{index} = '2m';
    reload_server($s);
    ok(build_b_queued($s), 'the retry is still queued');
    drain($s, '/status-b');
    unlike(read_file("$s->{root}/error.log"), qr/key index of cache "b" built/,
           'the queued build does not run while an old worker still writes');
    release_old_worker($s, $held);
    is(index_built($s, 'b'), 0, 'the index of cache b is built afterwards');
    stop_server($s);
};

subtest 'a reload that changes the protected paths builds the key index again' => sub {
    my $s = start_server('index-protection');
    my $prefix = warm($s);
    my $file = fixture($s, '/cache/protection/later', $prefix);
    # A fixed share, so that resizing keys_zone leaves the index size alone.
    $s->{index} = '1m a=512k';
    reload_server($s, 1);
    my $all = index_built($s, 'a');
    $s->{temp} = dirname($file);
    reload_server($s, 1);
    await(sub { index_builds($s) == 2 }, 'the index was not built again', 20);
    is((index_builds($s))[1], $all - 1, 'the rebuilt index leaves out the newly protected file');
    reload_server($s, 1);
    sleep 2;
    is(scalar index_builds($s), 2, 'a reload that keeps the protected paths keeps the index');
    $s->{keys_zone} = '4m';
    reload_server($s, 1);
    await(sub { index_builds($s) == 3 },
          'the index was not built again for the replaced cache metadata', 20);
    stop_server($s);
};

subtest 'an index emptied by a reload waits for the workers of that reload too' => sub {
    my $s = start_server('index-reload-twice', index => '1m', reconcile => '1s',
                         controlled_origin => 1, body_hold => 120);
    is(index_built($s, 'a'), 0, 'the empty cache is indexed');
    my $first = hold_old_worker($s);
    $s->{temp} = "$s->{cache}/second-spool";
    reload_server($s);
    await_retiring($s, $first);
    my $second = hold_old_worker($s, 'later');
    $s->{temp} = "$s->{cache}/third-spool";
    reload_server($s);
    release_old_worker($s, $first);
    sleep 3;
    is(scalar index_builds($s), 1,
       'the index is not built while a worker of the first reload still writes');
    release_old_worker($s, $second);
    await(sub { index_builds($s) == 2 }, 'the index was not built again', 20);
    is((index_builds($s))[1], 2, 'the build indexes the files both workers stored');
    stop_server($s);
};

subtest 'the index build takes one thread of the default pool and more of another' => sub {
    plan skip_all => $debug_pool_log if $debug_pool_log;
    my @zones = qw(a b);
    for my $case (['unset', '', 'default', 1, 1],
                  ['default', 'cache_purge_thread_pool default;', 'default', 1, 1],
                  ['other', 'cache_purge_thread_pool build;', 'build', @shard{qw(BUCKETS SHARDS)}]) {
        my ($name, $selection, $pool, $tasks, $at_once) = @$case;
        my $s = start_server("index-pool-$name", index => '1m', log_level => 'debug', workers => 1,
                             thread_pool => 'thread_pool build threads=2;',
                             selection => $selection);
        index_built($s, $_) for @zones;
        SKIP: {
            skip 'this NGINX runs queue tasks in the event loop', 2 if uses_epoll_fallback($s);
            my ($posted, $most, %queued) = (0, 0);
            for (split /\n/, read_file("$s->{root}/error.log")) {
                if (/$pool_task"\Q$pool\E"/) {
                    $posted++;
                    $queued{$1} = 1;
                    $most = keys %queued if keys %queued > $most;
                } elsif (/run completion handler for task #(\d+)/) {
                    delete $queued{$1};
                }
            }
            is($posted, @zones * $tasks, "$name: tasks posted to pool $pool, $tasks per build");
            is($most, $at_once, "$name: $at_once of them queued or running at once");
        }
        stop_server($s);
    }
};

subtest 'work queued during a key index build runs before the rest of it' => sub {
    plan skip_all => $debug_pool_log if $debug_pool_log;
    plan skip_all => 'the build is held in a thread pool task on Linux' unless $^O eq 'linux';
    my %held = (strict => 1, index => '1m', workers => 1, threads => 1, log_level => 'debug',
                thread_pool => 'thread_pool build threads=1;',
                selection => 'cache_purge_thread_pool build;');
    my $s = start_server('index-build-yields', %held);
    my $prefix = warm($s);
    stop_server($s);
    SKIP: {
    skip 'this NGINX runs queue tasks in the event loop', 2 if uses_epoll_fallback($s);
    my ($first) = grep { md5_hex($_) =~ /0\z/ } map { "/cache/gate$_" } 0 .. 999;
    my $gate = fixture($s, $first, $prefix);
    unlink "$s->{root}/error.log";
    POSIX::mkfifo("$s->{root}/gate", 0600) or die "mkfifo: $!";
    $s = start_server('index-build-yields', %held, gate => basename($gate));
    await(sub { -e "$s->{root}/gate.reached" }, 'the build did not reach the gate');
    my $posted = sub { scalar(() = $_[0] =~ /$pool_task"build"/g) };
    my $held = $posted->(read_file("$s->{root}/error.log"));
    my $refresh = pending_request($s, '/refresh', 'REFRESH', '/cache/warm');
    await(sub { $posted->(read_file("$s->{root}/error.log")) > $held },
          'REFRESH did not queue its scan');
    release_gate($s);
    like(finish_request($refresh), qr/^HTTP\/1\.\d 200 /, 'REFRESH is answered');
    index_built($s, 'a');
    my ($build) = read_file("$s->{root}/error.log") =~ /\A(.*key index of cache "a" built)/s;
    cmp_ok($posted->($build) - $held - 1, '>=', $shard{BUCKETS} - $shard{SHARDS},
           'the build queued its other directories behind the REFRESH scan');
    stop_server($s);
    }
};

subtest 'an unreadable cache directory fails the index build once' => sub {
    my $s = start_server('index-unreadable', index => '1m', cache_b_file => 1);
    await(sub { read_file("$s->{root}/error.log")
                =~ /key index of cache "b" is not built, \d+ files or directories could not be read/ },
          'the failed build was not reported', 30);
    my $walks = cache_b_failures($s);
    cmp_ok($walks, '>', 0, 'the build met the unreadable directory');
    sleep 3;
    is(cache_b_failures($s), $walks, 'the failed build is not retried');
    my $b = status($s, '/status-b')->{cache};
    is_deeply([@{ $b->{cleanup} }{qw(scan_errors retries exhausted)}], [0, 0, 0],
              'the failed build is not counted as failed cleanup');
    is($b->{index}{state}, 'failed', 'status reports the failed build');
    unlike(read_file("$s->{root}/error.log"), qr/cleanup of .* exhausted three retries/,
           'the failed build does not ask for another PURGE');
    is(index_built($s, 'a'), 0, 'the index of the other, empty cache is built');
    stop_server($s);
};

subtest 'a full key index is emptied and rebuilt from the disk' => sub {
    my %options = (index => $small_index, index_full => 1, reconcile => '3s',
                   controlled_origin => 1, background => 0);
    my $s = start_server('index-rebuild', %options);
    my $prefix = warm($s);
    stop_server($s);
    my @fixtures = map { fixture($s, "/cache/fill/$_", $prefix) } 1 .. $full_files;
    my $stray = fixture($s, '/cache/late-stray', $prefix, "$s->{cache}/stray");
    unlink "$s->{root}/error.log";
    $s = start_server('index-rebuild', %options);
    await(sub { read_file("$s->{root}/error.log") =~ /key index of cache "a" is full/ },
          'the index did not run full', 20);
    write_file("$s->{root}/body-block", '');
    my $late = pending_request($s, '/cache/late', 'GET');
    await(sub { -e "$s->{root}/body-started" }, 'the late response did not start');
    unlink @fixtures;
    is(index_built($s, 'a'), 1, 'the rebuild indexes only the files left on disk');
    my $index = status($s)->{cache}{index};
    is($index->{state}, 'ready', 'status reports the rebuilt index');
    cmp_ok($index->{resets}, '>=', 1, 'status counts the reset');
    cmp_ok($index->{generation}, '>=', 1, 'the reset starts a new generation');
    write_file("$s->{root}/body-release", '');
    my $response = do { local $/; <$late> };
    close $late;
    like($response, qr/^HTTP\/1\.1 200 /, 'the late response completes');
    my @stored;
    await(sub { @stored = keyed_files($s, '/cache/late'); @stored == 1 },
          'the late response was not stored');
    is(request($s, '/cache/late*', 'PURGE')->{status}, 200, 'wildcard purged');
    ok(!-e $stored[0], 'a response stored while the index was full is recorded');
    ok(-e $stray, 'the purge is served from the rebuilt index');
    stop_server($s);
};

subtest 'a response in flight across an index reset is recorded once stored' => sub {
    # The client reads nothing until the end, so the body must outgrow the
    # socket buffers.
    my $body_size = 32 * 1024 * 1024;
    my %options = (index => $small_index, index_full => 1, reconcile => '1s',
                   controlled_origin => 1, background => 0,
                   body_hold => 120, body_size => $body_size);
    my $s = start_server('index-reset-late', %options);
    is(index_built($s, 'a'), 0, 'the empty cache is indexed');
    write_file("$s->{root}/body-block", '');
    my $late = pending_request($s, '/cache/late', 'GET');
    await(sub { -e "$s->{root}/body-started" }, 'the late response did not start');
    unlink "$s->{root}/body-block" or die $!;
    fill_index($s);
    await(sub { index_builds($s) >= 2 }, 'the index was not rebuilt', 60);
    ok(!-e "$s->{root}/body-finished", 'the late response is held across the rebuild');
    is((index_builds($s))[-1], 0, 'the rebuilt index is empty');
    write_file("$s->{root}/body-release", '');
    my @stored;
    await(sub { @stored = keyed_files($s, '/cache/late'); @stored == 1 },
          'the late response was not stored');
    is(request($s, '/cache/late*', 'PURGE')->{status}, 200, 'wildcard purged');
    ok(!-e $stored[0], 'the response is recorded before the client reads it');
    my $response = finish_request($late);
    like($response, qr/^HTTP\/1\.1 200 /, 'the late response completes');
    my ($headers, $body) = split /\r\n\r\n/, $response, 2;
    my ($length) = $headers =~ /^Content-Length: (\d+)/mi;
    is(length $body, $length, 'the client receives the whole body');
    stop_server($s);
};

# Holds the first deletion of one file and fails each one while "gate.fail"
# exists. The file is that of "/cache/undeletable", or its variant $variant.
# With $unbuilt the file is there from the start and the index build is held.
sub start_undeletable {
    my ($name, %extra) = @_;
    my ($variant, $unbuilt) = delete @extra{qw(variant unbuilt)};
    my %options = (index => '1m a=512k', reconcile => '1s', workers => 2, undeletable => 1,
                   gate => md5_hex($variant || '/cache/undeletable'), gate_call => 'unlinkat',
                   %extra);
    my $s = start_server($name, %options);
    my $prefix = warm($s);
    stop_server($s);
    my $gone = fixture($s, '/cache/gone', $prefix);
    name_variant(fixture($s, '/cache/undeletable', $prefix, hashed_directory($s, $variant)),
                 $variant) if $variant;
    fixture($s, '/cache/undeletable', $prefix) if $unbuilt;
    unlink "$s->{root}/error.log";
    POSIX::mkfifo("$s->{root}/gate", 0600) or die "mkfifo: $!";
    write_file("$s->{root}/gate.fail", '');
    $s = start_server($name, %options);
    return $s if $unbuilt;
    is(index_built($s, 'a'), $variant ? 3 : 2, 'the key index is built');
    unlink $gone or die $!;
    return $s;
}

sub index_drops {
    my ($s) = @_;
    return scalar(() = read_file("$s->{root}/error.log")
                       =~ /key index of cache "a" dropped \d+ entries/g);
}

# The first reconciliation pass runs once the cache loader has finished.
sub await_loaded {
    my ($s) = @_;
    await(sub { index_drops($s) }, 'the cache loader did not finish', 120);
}

# Holds a purge at the gated file until reconciliation has passed the key.
sub hold_undeletable {
    my ($s, $uri) = @_;
    my $drops = sub { index_drops($s) };
    await_loaded($s);
    store_undeletable($s, 'undeletable');
    my ($file) = grep { m{/\Q$s->{gate}\E\z} } keyed_files($s, '/cache/undeletable');
    my $purge = pending_request($s, $uri || '/cache/undeletable*', 'PURGE', undef,
                                { 'Accept-Encoding' => 'identity' });
    await(sub { -e "$s->{root}/gate.reached" }, 'the purge did not reach the gate');
    sleep 2.5;
    is($drops->(), 1, 'reconciliation keeps the entry of a file that is being deleted');
    return ($file, $drops, $purge);
}

sub check_undeletable {
    my ($s) = @_;
    my ($file, $drops, $purge) = hold_undeletable($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 202 /, 'purge accepted');
    release_gate($s);
    await(sub { (() = read_file("$s->{root}/error.log") =~ /unlinkat\(\) .* failed \(5: /g) == 3 },
          'the purge did not retry', 20);
    sleep 2.5;
    is($drops->(), 1, 'reconciliation keeps the entry of a file that could not be deleted');
    is(request($s, '/cache/undeletable')->{headers}{'x-cache'}, 'MISS',
       'a file that could not be deleted is not served');
    unlink "$s->{root}/gate.fail" or die $!;
    await(sub { !-e $file }, 'the last retry did not delete the file', 20);
    drain($s);
    stop_server($s);
}

sub check_killed_deletion {
    my ($s) = @_;
    my ($file, undef, $purge) = hold_undeletable($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 202 /, 'purge accepted');
    unlink "$s->{root}/gate.fail" or die $!;
    kill 'KILL', read_file("$s->{root}/gate.reached") or die $!;
    await(sub { !-e $file }, 'the next worker did not delete the file', 20);
    drain($s);
    stop_server($s);
}

# A second purge deletes the file while the first one is failing to.
sub check_overlapping_deletion {
    my ($s) = @_;
    my ($file, undef, $purge) = hold_undeletable($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 202 /, 'purge accepted');
    my $stored = read_file($file);
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, '/cache/undeletabl*', 'PURGE')->{status}, 202, 'second purge accepted');
    await(sub { !-e $file }, 'the second purge did not delete the file', 20);
    release_gate($s);
    drain($s);
    # NGINX opens the file again only if the cache node says that it exists.
    write_file($file, $stored);
    is(request($s, '/cache/undeletable')->{headers}{'x-cache'}, 'MISS',
       'the cache does not account for a file that the second purge deleted');
    await(sub { request($s, '/cache/undeletable')->{headers}{'x-cache'} eq 'HIT' },
          'the key was not stored again');
    my ($refilled) = keyed_files($s, '/cache/undeletable');
    is(request($s, '/cache/undeletabl*', 'PURGE')->{status}, 202, 'third purge accepted');
    await(sub { !-e $refilled }, 'the index lost the key of the file stored again', 20);
    drain($s);
    stop_server($s);
}

# An exact purge, or its Vary walk, fails to delete the file. A second purge
# deletes it.
sub check_failed_deletion {
    my ($mode, $s, $again, $status) = @_;
    my ($file, undef, $purge) = hold_undeletable($s, '/cache/undeletable');
    release_gate($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 500 .*delete_failed/s,
         "$mode: the purge reports the failed deletion");
    sleep 2.5;
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, $again, 'PURGE')->{status}, $status, "$mode: the second purge is answered");
    await(sub { !-e $file }, "$mode: the index lost the key of the file", 20);
    drain($s);
    stop_server($s);
}

# A purge deletes the file, which is then stored again. A second purge fails to
# delete that one before the first purge drops the key. With $reconciled the
# key is dropped and recorded again in between.
sub check_refilled_deletion {
    my ($s, $reconciled) = @_;
    my $uri = '/cache/undeletable';
    await_loaded($s) if $reconciled;
    unlink "$s->{root}/gate.fail" or die $!;
    store_undeletable($s, qw(undeletable undeletable2));
    is(request($s, "$uri*", 'PURGE')->{status}, 202, 'purge accepted');
    await(sub { -e "$s->{root}/gate.reached" }, 'the purge did not reach its second file');
    await(sub { index_drops($s) == 2 }, 'reconciliation did not drop the key', 20)
        if $reconciled;
    store_undeletable($s, 'undeletable');
    my ($file) = keyed_files($s, $uri);
    write_file("$s->{root}/gate.fail", '');
    is(request($s, $uri, 'PURGE')->{status}, 500, 'the second purge fails');
    release_gate($s);
    drain($s);
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, "$uri*", 'PURGE')->{status}, 202, 'wildcard purge accepted');
    await(sub { !-e $file }, 'the index lost the key of the stored file', 20);
    drain($s);
    stop_server($s);
}

sub store_undeletable {
    my ($s, @names) = @_;
    for my $name (@names) {
        write_file("$s->{root}/origin/$name", 'stored');
        await(sub { (request($s, "/cache/$name")->{headers}{'x-cache'} || '') eq 'HIT' },
              "$name was not stored");
    }
}

# A purge is held before it reaches a key. The file of that key is deleted, its
# entry is dropped, and the key is stored again. The purge then fails to delete
# the new file.
sub check_stalled_deletion {
    my ($s) = @_;
    my $uri = '/cache/undeletable';
    await_loaded($s);
    unlink "$s->{root}/gate.fail" or die $!;
    store_undeletable($s, qw(undeletabl0 undeletable));
    my $purge = pending_request($s, '/cache/undeletabl*', 'PURGE');
    await(sub { -e "$s->{root}/gate.reached" }, 'the purge did not reach its first file');
    is(request($s, $uri, 'PURGE')->{status}, 200, 'an exact purge deletes the file');
    await(sub { index_drops($s) == 2 }, 'reconciliation did not drop the key', 20);
    store_undeletable($s, 'undeletable');
    my ($file) = keyed_files($s, $uri);
    write_file("$s->{root}/gate.fail", '');
    release_gate($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 500 .*delete_failed/s,
         'the held purge fails to delete the file stored again');
    sleep 2.5;
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, "$uri*", 'PURGE')->{status}, 200, 'wildcard purged');
    ok(!-e $file, 'the index keeps the key of a file that a held purge failed to delete');
    stop_server($s);
}

# Reconciliation finds the file of a purged key gone. Before it drops the entry
# the key is stored again and a second purge fails to delete that file.
sub check_reconciled_deletion {
    my ($s) = @_;
    my $uri = '/cache/undeletable';
    await_loaded($s);
    unlink "$s->{root}/gate.fail" or die $!;
    store_undeletable($s, 'undeletable');
    is(request($s, $uri, 'PURGE')->{status}, 200, 'an exact purge deletes the file');
    await(sub { -e "$s->{root}/gate.reached" }, 'reconciliation did not look for the file', 20);
    store_undeletable($s, 'undeletable');
    my ($file) = keyed_files($s, $uri);
    write_file("$s->{root}/gate.fail", '');
    is(request($s, $uri, 'PURGE')->{status}, 500, 'the second purge fails');
    release_gate($s);
    sleep 2.5;
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, "$uri*", 'PURGE')->{status}, 202, 'wildcard purge accepted');
    await(sub { !-e $file }, 'reconciliation dropped the entry of a newer purge', 20);
    drain($s);
    stop_server($s);
}

# The index runs full and is rebuilt while a purge is held at a file that it
# then fails to delete.
sub check_rebuilt_deletion {
    my ($s) = @_;
    my ($file, undef, $purge) = hold_undeletable($s);
    like(finish_request($purge), qr/^HTTP\/1\.1 202 /, 'purge accepted');
    fill_index($s);
    await(sub { index_builds($s) >= 2 }, 'the index was not rebuilt', 60);
    sleep 2.5;
    release_gate($s);
    await(sub { read_file("$s->{root}/error.log") =~ /unlinkat\(\) .* failed \(5: / },
          'the held purge did not fail', 20);
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, '/cache/undeletable*', 'PURGE')->{status}, 202, 'wildcard purge accepted');
    await(sub { !-e $file }, 'the rebuilt index lost the key of the file', 20);
    drain($s);
    stop_server($s);
}

# A binary upgrade empties the index while a purge is held. The purge resumes
# without the entries of the files it had found.
sub check_emptied_deletion {
    my ($s) = @_;
    my $upgrade = "$s->{root}/nginx.pid.oldbin";
    await_loaded($s);
    unlink "$s->{root}/gate.fail" or die $!;
    store_undeletable($s, qw(undeletabl0 undeletable));
    my ($file) = keyed_files($s, '/cache/undeletable');
    is(request($s, '/cache/undeletabl*', 'PURGE')->{status}, 202, 'purge accepted');
    await(sub { -e "$s->{root}/gate.reached" }, 'the purge did not reach its first file');
    write_file($upgrade, "$s->{pid}\n");
    await(sub { read_file("$s->{root}/error.log") =~ /cache "a" is emptied/ },
          'the index was not emptied', 20);
    sleep 1;
    release_gate($s);
    await(sub { !-e $file }, 'a purge left a file it had found before the index was emptied', 20);
    unlink $upgrade or die $!;
    await(sub { index_builds($s) >= 2 }, 'the index was not rebuilt', 60);
    drain($s);
    stop_server($s);
}

# An exact purge fails to delete a file that the index build has not reached.
sub check_unbuilt_deletion {
    my ($s) = @_;
    my ($file) = keyed_files($s, '/cache/undeletable');
    await(sub { -e "$s->{root}/gate.reached" }, 'the build did not reach the file');
    await(sub { read_file("$s->{root}/error.log") =~ /http file cache: \Q$s->{cache}\E / },
          'the cache loader did not finish', 120);
    is(request($s, '/cache/undeletable', 'PURGE')->{status}, 500, 'the purge fails');
    release_gate($s);
    index_built($s, 'a');
    sleep 2.5;
    unlink "$s->{root}/gate.fail" or die $!;
    is(request($s, '/cache/undeletable*', 'PURGE')->{status}, 202, 'wildcard purge accepted');
    await(sub { !-e $file }, 'the index lost the key of the unbuilt file', 20);
    drain($s);
    stop_server($s);
}

# Turns a fixture into a Vary variant stored under the hash of $name.
sub name_variant {
    my ($path, $name) = @_;
    my $fields = cache_header_layout()->{fields};
    my $data = read_file($path);
    substr($data, $fields->{vary_len}[0], $fields->{vary_len}[1]) = "\1";
    substr($data, $fields->{variant}[0], $fields->{variant}[1]) = pack('H*', md5_hex($name));
    my $variant = dirname($path) . '/' . md5_hex($name);
    write_file($variant, $data);
    unlink $path or die $!;
    return $variant;
}

# Holds the cache manager in the deletion of a file it evicts.
sub start_evicting {
    my ($mode, %extra) = @_;
    my $uri = $mode eq 'variant' ? '/cache/variant-file' : '/cache/evicting';
    my %options = (inactive => '1s', background => 0, gate => md5_hex($uri),
                   gate_call => 'unlink', %extra);
    my $s = start_server("evicting-$mode", %options);
    my $prefix = warm($s);
    stop_server($s);
    my $file = fixture($s, $mode eq 'variant' ? '/cache/evicting' : $uri, $prefix,
                       hashed_directory($s, $uri));
    $file = name_variant($file, $uri) if $mode eq 'variant';
    unlink "$s->{root}/error.log";
    POSIX::mkfifo("$s->{root}/gate", 0600) or die "mkfifo: $!";
    return [start_server("evicting-$mode", %options), $file];
}

sub check_evicting {
    my ($mode, $s, $file) = @_;
    await(sub { -e "$s->{root}/gate.reached" }, "$mode: the manager did not evict the file", 120);
    my $uri = '/cache/evicting' . ($mode eq 'indexed' ? '*' : '');
    for my $attempt (1, 2) {
        my $status = request($s, $uri, 'PURGE')->{status};
        cmp_ok($status, '<', 500, "$mode: purge $attempt completes");
        ok(-e $file, "$mode: purge $attempt leaves the file to the cache manager");
    }
    release_gate($s);
    await(sub { !-e $file }, "$mode: the manager did not delete the file");
    if ($s->{index}) {
        await(sub { my $n = 0;
                    $n += $_ for read_file("$s->{root}/error.log") =~ /dropped (\d+) entries/g;
                    $n == 2 }, 'the entry of the evicted file was not dropped', 20);
    }
    stop_server($s);
}

subtest 'reconciliation drops the entries of evicted and unwritten files' => sub {
    my %evicting = $^O eq 'linux'
        ? ((map { $_ => start_evicting($_, index => '1m', reconcile => '1s') }
                qw(indexed indexed-exact)),
           map { $_ => start_evicting($_) } qw(exact variant)) : ();
    my ($undeletable, $killed, $overlapping) = $^O eq 'linux'
        ? (start_undeletable('index-undeletable'),
           start_undeletable('index-killed', worker_killed => 1),
           start_undeletable('index-overlapping')) : ();
    my $unbuilt = $^O eq 'linux'
        ? start_undeletable('index-unbuilt', gate_call => 'openat', unbuilt => 1) : undef;
    my %refilled = (gate_held => md5_hex('/cache/undeletable2'));
    my $reinserted = $^O eq 'linux' ? start_undeletable('index-reinserted', %refilled) : undef;
    my ($stalled, $reconciled, $rebuilt) = $^O eq 'linux'
        ? (start_undeletable('index-stalled', background => 0,
                             gate_held => md5_hex('/cache/undeletabl0')),
           start_undeletable('index-reconciled', gate_call => 'lstat'),
           start_undeletable('index-rebuilt', index => $small_index, index_full => 1)) : ();
    my $emptied = $^O eq 'linux'
        ? start_undeletable('index-discarded', gate_held => md5_hex('/cache/undeletabl0')) : undef;
    check_refilled_deletion(start_undeletable('index-refilled', %refilled)) if $^O eq 'linux';
    my @wildcard = ('/cache/undeletable*', 202);
    my %failed = $^O eq 'linux'
        ? (exact => [start_undeletable('index-failed-exact', gate_call => 'unlink'), @wildcard],
           variant => [start_undeletable('index-failed-variant',
                                         variant => '/cache/variant-file'), @wildcard],
           retried => [start_undeletable('index-failed-retried', gate_call => 'unlink',
                                         vary_aware => 0), '/cache/undeletable', 200]) : ();
    my %options = (index => '1m a=512k', reconcile => '1s', inactive => '1s',
                   controlled_origin => 1, workers => 1,
                   cache_settings => 'proxy_cache_bypass $http_x_bypass;');
    my $s = start_server('index-reconcile', %options);
    my $prefix = warm($s);
    stop_server($s);
    fixture($s, "/cache/evicted/$_", $prefix) for 1 .. 16;
    unlink "$s->{root}/error.log";
    $s = start_server('index-reconcile', %options);
    is(index_built($s, 'a'), 17, 'every file is indexed');
    my $get = sub {
        my ($encoding) = @_;
        my $response = finish_request(pending_request($s, '/cache/varied', 'GET', undef,
                                                      { 'Accept-Encoding' => $encoding }));
        like($response, qr/^HTTP\/1\.1 200 /, "$encoding: the response completes");
    };
    write_file("$s->{root}/vary", '');
    $get->('gzip');
    unlink "$s->{root}/vary" or die $!;
    # NGINX looks for a variant, then stores the response under the main name.
    $get->('br');
    my $fail = sub {
        my ($uri) = @_;
        write_file("$s->{root}/body-truncate", '');
        like(finish_request(pending_request($s, $uri, 'GET', undef, { 'X-Bypass' => 1 })),
             qr/^HTTP\/1\.1 200 .*\r\n\r\no\z/s, "$uri: the body fails after the headers");
        unlink "$s->{root}/body-truncate" or die $!;
    };
    # The first leaves the older file in place, the second leaves no file.
    $fail->('/cache/evicted/1');
    $fail->('/cache/failed');
    my $dropped = sub {
        my $entries = 0;
        $entries += $_ for read_file("$s->{root}/error.log")
            =~ /key index of cache "a" dropped (\d+) entries of evicted files/g;
        return $entries;
    };
    await(sub { $dropped->() >= 20 }, 'evicted entries were not dropped', 120);
    is($dropped->(), 20, 'evicted and unwritten files are dropped once the cache is loaded');
    check_undeletable($undeletable) if $undeletable;
    check_killed_deletion($killed) if $killed;
    check_overlapping_deletion($overlapping) if $overlapping;
    check_failed_deletion($_, @{ $failed{$_} }) for sort keys %failed;
    check_unbuilt_deletion($unbuilt) if $unbuilt;
    check_refilled_deletion($reinserted, 1) if $reinserted;
    check_stalled_deletion($stalled) if $stalled;
    check_reconciled_deletion($reconciled) if $reconciled;
    check_rebuilt_deletion($rebuilt) if $rebuilt;
    check_emptied_deletion($emptied) if $emptied;
    check_evicting($_, @{$evicting{$_}}) for sort keys %evicting;
    $fail->('/cache/failed-later');
    sleep 2;
    is($dropped->(), 20, 'a later response whose body fails does not stay recorded');
    my $index = status($s)->{cache}{index};
    is_deeply([ @{$index}{qw(entries dropped)} ], [ 0, 20 ],
              'status reports the dropped entries');

    # A worker paused across the reload runs one more tick before it handles the
    # quit signal. Once the interval has passed, that tick reconciles. The
    # replaced metadata is still cold, so no other worker can.
    my ($old) = live_workers($s);
    $s->{stopped} = [$old];
    kill 'STOP', $old or die $!;
    @$s{qw(keys_zone inactive)} = ('4m', '1h');
    reload_server($s);
    is(request($s, "/cache/replacement/$_")->{status}, 200, "replacement $_ is stored")
        for 1 .. 8;
    sleep 2;
    kill 'CONT', $old or die $!;
    $s->{stopped} = [];
    await(sub { index_builds($s) == 2 }, 'the index was not built again', 20);
    is($dropped->(), 20, 'a retiring worker drops no entries of the replacement cache');
    is((index_builds($s))[1], 8, 'the rebuilt index has the files of the replacement cache');
    stop_server($s);
};

subtest 'key index serves Vary-aware exact purges' => sub {
    my $s = start_server('index-vary', index => '1m');
    my $prefix = warm($s);
    stop_server($s);
    my @distinct = map { fixture($s, $_, $prefix) } ('/cache/ITEM', '/cache/itemExtra');
    my $stray = fixture($s, '/cache/item', $prefix, "$s->{cache}/stray");
    unlink "$s->{root}/error.log";
    $s = start_server('index-vary', index => '1m');
    index_built($s, 'a');
    for my $encoding (qw(identity gzip)) {
        await(sub {
            (request($s, '/cache/item', 'GET', { 'Accept-Encoding' => $encoding })
             ->{headers}{'x-cache'} || '') eq 'HIT';
        }, "Vary fixture did not warm: $encoding");
    }
    is(request($s, '/cache/item', 'PURGE')->{status}, 200, 'exact Vary purge');
    is_deeply([ grep { $_ ne $stray } keyed_files($s, '/cache/item') ], [],
              'every representation is deleted');
    ok(-e $stray, 'the representations are found through the index');
    ok(!grep({ !-e $_ } @distinct), 'case and key boundaries are preserved');
    for my $encoding (qw(identity gzip)) {
        is(request($s, '/cache/item', 'GET', { 'Accept-Encoding' => $encoding })
           ->{headers}{'x-cache'}, 'MISS', "Vary entry invalidated: $encoding");
    }
    stop_server($s);
};

subtest 'key index serves namespace generation sweeps' => sub {
    my $s = start_server('index-namespace', strict => 1, index => '1m',
                         logical_key => '$uri$is_args$args');
    is(index_built($s, 'a'), 0, 'the index starts empty');
    write_file("$s->{root}/origin/n$_", "n$_") for 1 .. 4;
    my @keys = ((map { "/cache/n$_" } 1 .. 4), '/cache/item?' . ('x' x 600));
    for my $uri (@keys) {
        await(sub { (request($s, $uri)->{headers}{'x-cache'} || '') eq 'HIT' },
              "$uri did not warm");
    }
    my %old = map {
        ($_->[1] =~ /^p4:objects:\d{10}:[0-9a-f]{16}:(.*)\z/s)[0] => $_->[0]
    } cached_entries($s);
    is_deeply([ sort keys %old ], [ sort @keys ], 'one file per logical key');
    my ($name) = $old{'/cache/n2'} =~ m{([0-9a-f]{32})\z};
    make_path("$s->{cache}/stray");
    my $stray = "$s->{cache}/stray/$name";
    write_file($stray, read_file($old{'/cache/n2'}));
    is(request($s, '/cache/n1', 'PURGE')->{status}, 200, 'exact invalidation');
    drain($s);
    ok(!-e $old{'/cache/n1'}, 'the sweep deletes the invalidated generation');
    ok(!grep({ !-e $old{$_} } grep { $_ ne '/cache/n1' } @keys),
       'the sweep keeps live generations');
    is(request($s, '/all', 'PURGE')->{status}, 200, 'namespace invalidation');
    drain($s);
    ok(!grep({ -e $old{$_} } @keys), 'the sweep deletes every earlier generation, '
       . 'including a key longer than the index stores');
    ok(-e $stray, 'the sweeps are served from the index');
    stop_server($s);
};

subtest 'path protection, concurrent walks and diagnostics' => sub {
    my $s = start_server('walks');
    is(status($s)->{cache}{pending}{total}, 0, 'empty initially');
    ok(!exists status($s)->{cache}{index}, 'no index object without cache_purge_index');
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
    my ($v, $c) = class_status($s);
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

done_testing();
