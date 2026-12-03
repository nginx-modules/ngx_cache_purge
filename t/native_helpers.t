use strict;
use warnings;
use Test::More;
use Cwd qw(abs_path);
use File::Basename qw(dirname);
use File::Temp qw(tempdir);
use POSIX ();
use Text::ParseWords qw(shellwords);

my $root = dirname(abs_path(__FILE__)) . '/..';
my $tmp = tempdir(CLEANUP => 1);
my @cc = (shellwords($ENV{CC} || 'cc'), '-std=gnu89', '-Wall', '-Wextra',
          '-Werror', '-Wdeclaration-after-statement', '-O1', '-g');
if ($ENV{TEST_NGINX_NO_LEAK_CHECK}) {
    die 'no-leak-check requires sanitizers' unless $ENV{TEST_NGINX_SANITIZE};
    $ENV{ASAN_OPTIONS} = ($ENV{ASAN_OPTIONS} || '') . ':detect_leaks=0';
}
my @asan = $ENV{TEST_NGINX_SANITIZE}
           ? ('-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-DNGX_HAVE_NONALIGNED=0') : ();

sub read_file {
    open my $fh, '<', $_[0] or die "$_[0]: $!";
    local $/;
    return <$fh>;
}

sub write_file {
    open my $fh, '>', $_[0] or die "$_[0]: $!";
    print {$fh} $_[1] or die $!;
    close $fh or die $!;
}

sub run {
    system @_;
    is($?, 0, join(' ', @_)) or BAIL_OUT('native check failed');
}

# A wall-clock limit for the fixtures that must not be able to hang, applied
# in Perl so that the bound also holds where no coreutils timeout binary
# exists, as on macOS.
sub run_bounded {
    my ($seconds, @command) = @_;
    my ($pid, $wait, $timed_out);

    $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        exec @command or POSIX::_exit(127);
    }

    $timed_out = 0;
    local $SIG{ALRM} = sub {
        return if defined $wait && $wait == $pid;
        $timed_out = 1;
        kill 'KILL', $pid;
    };
    alarm $seconds;
    do { $wait = waitpid($pid, 0); } while ($wait == -1 && $!{EINTR});
    # The alarm is useless from here on; ignore it before it is cancelled, so
    # that one arriving in between cannot fail a fixture that ended in time.
    $SIG{ALRM} = 'IGNORE';
    alarm 0;
    $wait == $pid or die "waitpid: $!";
    my $status = $?;

    is($timed_out, 0, "@command ended within $seconds seconds")
        or BAIL_OUT('native check failed');
    is($status, 0, "@command") or BAIL_OUT('native check failed');
}

sub capture {
    my ($log, @command) = @_;
    my $pid = fork();
    die "fork: $!" unless defined $pid;
    if (!$pid) {
        open STDOUT, '>', $log or die $!;
        open STDERR, '>&', \*STDOUT or die $!;
        exec @command;
        die "exec: $!";
    }
    waitpid($pid, 0) == $pid or die "waitpid: $!";
    my $result = $?;
    return ($result, read_file($log));
}

# GNU ld --wrap is the only handle the fault-injecting fixtures have. Where
# the linker does not provide it the fixture is skipped by name; it is never
# weakened to make do without it.
my %tool_ok;

sub skip_without_tools {
    my (%need) = map { $_ => 1 } @_;
    my @missing;

    if ($need{wrap} && !exists $tool_ok{wrap}) {
        write_file("$tmp/wrap-probe.c", <<"END");
#include <stdlib.h>
int __real_abs(int);
int __wrap_abs(int v) { return __real_abs(v); }
int main(void) { return abs(-1) == 1 ? 0 : 1; }
END
        my ($status) = capture("$tmp/wrap-probe.log", @cc,
                               "$tmp/wrap-probe.c", '-Wl,--wrap=abs',
                               '-o', "$tmp/wrap-probe");
        $tool_ok{wrap} = $status == 0;
    }
    push @missing, 'GNU ld --wrap' if $need{wrap} && !$tool_ok{wrap};
    plan skip_all => 'requires ' . join(' and ', @missing) if @missing;
}

my ($sources) = read_file("$root/config") =~ /CACHE_PURGE_SRCS="([^"]+)"/s;
die "missing module source list" unless defined $sources;
my $source = read_file("$root/ngx_cache_purge.h")
             . join "\n", map { read_file("$root/$_.c") }
               ($sources =~ /(ngx_cache_purge_\w+)\.c/g);
sub function {
    my ($name, $text) = @_;
    $text = $source unless defined $text;
    $text =~ /((?:static\s+)?(?:ngx_inline\s+)?
                 (?:ngx_uint_t|ngx_int_t|ngx_fd_t|ngx_msec_t|uint64_t|uint32_t|size_t|ssize_t|void|u_char|u_char\s*\*|ngx_flag_t|
                    ngx_http_cache_purge_(?:path|stats)_t\s+\*|
                    ngx_http_cache_purge_persistence_t\s*\*)\n
                 \s*ngx_http_cache_purge_\Q$name\E\([^;]*?\n\{.*?\n})/sx
        or die "missing function: $name";
    return "$1\n\n";
}

sub platform_function {
    my ($name) = @_;
    return "#if (NGX_WIN32)\n"
           . function($name, read_file("$root/ngx_cache_purge_win32.h"))
           . "#else\n"
           . function($name, read_file("$root/ngx_cache_purge_posix.h"))
           . "#endif\n\n";
}

sub fixture { read_file("$root/t/fixtures/$_[0].c"); }

# The shim comes first and already forward-declares the type, so the product
# definition appended after it must not typedef the name a second time:
# clang rejects that before C11. The layout stays the product's.
sub plain_struct {
    my ($type, $name) = @_;
    $type =~ s/^typedef struct /struct /
        and $type =~ s/\}\s*\Q$name\E;/};/
        or die "not a typedef of $name";
    return $type;
}

subtest 'LeakSanitizer core exception keeps unrelated leaks fatal' => sub {
    plan skip_all => 'requires process-capable LeakSanitizer'
        unless $ENV{TEST_NGINX_SANITIZE} && !$ENV{TEST_NGINX_NO_LEAK_CHECK};
    run(@cc, @asan, "$root/t/fixtures/lsan_scope.c", '-o', "$tmp/lsan-raw");
    run(@cc, @asan, "$root/t/fixtures/lsan_scope.c",
        "$root/t/fixtures/nginx_lsan.c", '-o', "$tmp/lsan-scoped");
    for my $case (['lsan-raw', 37], ['lsan-scoped', 0], ['lsan-scoped', 17, 'module']) {
        my ($exe, $leak, @args) = @$case;
        my $log = "$tmp/$exe-$leak.log";
        my ($result, $report) = capture($log, "$tmp/$exe", @args);
        if ($leak) {
            isnt($result, 0, "$exe: deliberate $leak-byte leak fails");
            like($report, qr/LeakSanitizer: detected memory leaks/,
                 'failure is a leak report');
            like($report, qr/\b$leak byte\(s\) leaked in 1 allocation/,
                 'only the expected allocation is reported');
        } else {
            is($result, 0, 'known core allocation is excepted') or diag($report);
            unlike($report, qr/ERROR: (?:AddressSanitizer|LeakSanitizer)/,
                   'no unsuppressed sanitizer error');
        }
    }
};

subtest 'configuration cycle root does not hide module or runtime leaks' => sub {
    plan skip_all => 'requires Linux and process-capable LeakSanitizer'
        unless $^O eq 'linux' && $ENV{TEST_NGINX_SANITIZE}
               && !$ENV{TEST_NGINX_NO_LEAK_CHECK};
    my $nginx = abs_path($ENV{NGINX_SOURCE} || die 'NGINX_SOURCE is required');
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my @fixture = map { "$root/t/fixtures/$_.c" } qw(lsan_cycle_main lsan_cycle_stub);
    run(@cc, @asan, @inc, @fixture, '-o', "$tmp/cycle-raw");
    run(@cc, @asan, @inc, @fixture, "$root/t/fixtures/nginx_lsan_cycle.c",
        '-Wl,--wrap=ngx_init_cycle', '-o', "$tmp/cycle-rooted");
    for my $case (['cycle-raw', 'config', 'cycle'],
                  ['cycle-rooted', 'config', 0],
                  ['cycle-rooted', 'runtime', 'cycle'],
                  ['cycle-rooted', 'module', 17],
                  ['cycle-raw', 'failed', 1024],
                  ['cycle-rooted', 'failed', 0],
                  ['cycle-rooted', 'failed-module', 17],
                  ['cycle-rooted', 'failed-runtime', 1024]) {
        my ($exe, $mode, $leak) = @$case;
        my ($rc, $log) = capture("$tmp/$exe-$mode.log", "$tmp/$exe", $mode);
        if ($leak) {
            if ($leak eq 'cycle') {
                ($leak) = $log =~ /cycle bytes: (\d+)/;
                die "missing cycle size: $log" unless $leak;
            }
            isnt($rc, 0, "$exe $mode: lost allocation remains fatal") or diag($log);
            like($log, qr/LeakSanitizer: detected memory leaks/, 'leak is reported');
            like($log, qr/\b$leak byte\(s\) leaked in 1 allocation/,
                 'only the expected allocation is reported');
        } else {
            is($rc, 0, "$exe $mode: cycle result preserved") or diag($log);
            unlike($log, qr/AddressSanitizer|LeakSanitizer|runtime error:/,
                   'no sanitizer report');
        }
    }
};

subtest 'IPv4-mapped IPv6 access lists' => sub {
    write_file("$tmp/access.c", fixture('access_control_shim')
               . function('access') . fixture('access_control_main')
               . ($ENV{TEST_NGINX_NO_LEAK_CHECK} ? fixture('no_leak_check') : ''));
    run(@cc, @asan, "$tmp/access.c", '-o', "$tmp/access");
    run("$tmp/access");
};

subtest 'batch accounting across timers and thread completions' => sub {
    write_file("$tmp/batch.c", fixture('batch_scheduler_shim')
               . function('background_handler') . fixture('batch_scheduler_main'));
    run(@cc, "$tmp/batch.c", '-o', "$tmp/batch");
    run("$tmp/batch");
};

subtest 'shutdown leaves unfinished thread state intact' => sub {
    write_file("$tmp/exit.c", fixture('worker_shutdown_shim')
               . function('exit_worker') . fixture('worker_shutdown_main'));
    run(@cc, "$tmp/exit.c", '-o', "$tmp/exit");
    run("$tmp/exit");
};

subtest 'daemonized master does not start the early shutdown watchdog' => sub {
    write_file("$tmp/daemon-watchdog.c", fixture('daemon_watchdog_shim')
               . function('init_module') . function('atfork_prepare')
    . function('atfork_parent')
    . function('atfork_child')
    . fixture('daemon_watchdog_main'));
    run(@cc, "$tmp/daemon-watchdog.c", '-o', "$tmp/daemon-watchdog");
    run("$tmp/daemon-watchdog");
};

subtest 'real-thread watchdog lifecycle: a failed mask restore never joins under the mutex' => sub {
    skip_without_tools('wrap');
    my $module = read_file("$root/ngx_cache_purge_module.c");
    my ($watchdog_types) = $module
        =~ /(#if !\(NGX_WIN32\)\nstatic pthread_t\s+ngx_cache_purge_shutdown_thread;.*?#define NGX_CACHE_PURGE_EARLY_SNAPSHOT_ATTEMPTS\s+\d+\n)/s
        or die 'missing watchdog lifecycle state';
    my ($watchdog_protos) = $module
        =~ /(static ngx_int_t ngx_http_cache_purge_shutdown_watchdog_start\(\n    ngx_cycle_t \*cycle\);\nstatic ngx_int_t ngx_http_cache_purge_shutdown_watchdog_start_for_cycle\(\n    ngx_cycle_t \*cycle, ngx_flag_t daemon\);\nstatic void ngx_http_cache_purge_shutdown_watchdog_stop\(ngx_cycle_t \*cycle\);\n)/
        or die 'missing watchdog prototypes';
    my ($watchdog_thread) = $module
        =~ /(static void \*\nngx_http_cache_purge_shutdown_watchdog\(void \*arg\)\n\{.*?\n\}\n)/s
        or die 'missing watchdog thread function';
    write_file("$tmp/watchdog-real.c",
               fixture('watchdog_real_shim')
               . $watchdog_types . "\n"               . "#if !(NGX_WIN32)\n"
               . "static void ngx_http_cache_purge_watchdog_probe(const char *which, const void *ptr);\n"
               . "#endif\n"
               . $watchdog_protos . "\n"

               . join("\n", map { function($_, $module) }
                      qw(atfork_prepare atfork_parent atfork_child))
               . "\n" . $watchdog_thread . "\n"
               . join("\n", map { function($_, $module) }
                      qw(shutdown_watchdog_start_locked
                         shutdown_watchdog_start
                         shutdown_watchdog_start_for_cycle
                         shutdown_watchdog_stop))
               . "\n#endif\n\n"
               . fixture('watchdog_real_main'));
    run(@cc, "$tmp/watchdog-real.c", '-o', "$tmp/watchdog-real",
        # The fixture's no-op ngx_log_error discards the only use of the
        # stop helper's cycle parameter.
        '-Wno-error=unused-parameter',
        '-Wl,--wrap=pthread_sigmask', '-Wl,--wrap=pthread_create',
        '-Wl,--wrap=pthread_atfork', '-lpthread');
    # The hard timeout proves the restore-failure paths cannot hang: on the
    # reviewed tip the mutex-held join deadlocked the master here.
    run_bounded(20, "$tmp/watchdog-real");
};

subtest 'generation mutation evidence gate' => sub {
    my $invalidation = read_file("$root/ngx_cache_purge_invalidation.c");
    $invalidation =~ /(typedef struct ngx_http_cache_purge_rule_s.*?ngx_http_cache_purge_boot_plan_t;)/s
        or die 'missing generation state types';
    write_file("$tmp/mutation-evidence.c",
               fixture('mutation_evidence_shim')
               . "$1\n\n"
               . function('generation_evidence_refused')
               . fixture('mutation_evidence_main'));
    run(@cc, "$tmp/mutation-evidence.c", '-o', "$tmp/mutation-evidence");
    run("$tmp/mutation-evidence");
};

subtest 'master persistence registry identity, phases, close-only abandon and staged rollback' => sub {
    # The registry is driven through real open-file-description locks,
    # the only lock backend the module accepts, and it exists on Linux alone.
    plan skip_all => 'requires the Linux open-file-description lock backend'
        unless $^O eq 'linux';
    my $header = read_file("$root/ngx_cache_purge_persistence.h");
    $header =~ /(typedef enum \{.*?\}\s*ngx_http_cache_purge_persistence_phase_t;)/s
        or die 'missing persistence phase enum';
    my $phases = $1;
    $header =~ /(struct ngx_http_cache_purge_persistence_s \{.*?\};)/s
        or die 'missing persistence registry struct';
    my $registry = $1;
    my $invalidation = read_file("$root/ngx_cache_purge_invalidation.c");
    $invalidation =~ /(typedef struct ngx_http_cache_purge_rule_s.*?ngx_http_cache_purge_boot_plan_t;)/s
        or die 'missing generation state types';
    my $gen_types = $1;
    my $inv_header = read_file("$root/ngx_cache_purge_invalidation.h");
    my $defines = '';
    my %seen_define;
    for my $src ($inv_header, $invalidation) {
        while ($src =~ /^(#define NGX_CACHE_PURGE_(\w+)[^\n]*)/mg) {
            $defines .= "$1\n" unless $seen_define{$2}++;
        }
    }
    write_file("$tmp/persistence-registry.c",
               fixture('persistence_registry_shim')
               . "$phases\n\n$registry\n\n$gen_types\n$defines\n"
               . function('persistence_acquire')
               . function('persistence_abandon')
               . function('persistence_transition')
               . function('lineage_name_at')
               . function('state_open_at')
               . function('state_unlink')
               . function('state_rename')
               . function('sync_state_dir')
               . function('state_unlock')
               . function('running_remove')
               . function('running_create')
               . function('boot_plan_free')
               . function('generation_rollback')
               . fixture('persistence_registry_main'));
    run(@cc, @asan, "-DNGX_HAVE_OPENAT=1", "-DNGX_CACHE_PURGE_HAVE_AT=1",
        "$tmp/persistence-registry.c", '-o', "$tmp/persistence-registry");
    run("$tmp/persistence-registry", $tmp);
};

subtest 'bounded traversal and allocation-error cleanup' => sub {
    $source =~ /(typedef\s+struct\s+ngx_http_cache_purge_dir_s.*?
                 }\s+ngx_http_cache_purge_cursor_t;)/sx or die 'missing cursor types';
    write_file("$tmp/walk.c", fixture('directory_walk_shim') . "$1\n\n"
               . platform_function('de_info')
               . platform_function('file_info')
               . platform_function('open_dir')
               . join("\n", map { function($_) }
                      qw(walk_name walk_open walk_close walk_step walk))
               . fixture('directory_walk_main')
               . ($ENV{TEST_NGINX_NO_LEAK_CHECK} ? fixture('no_leak_check') : ''));
    for my $relative (0, 1) {
        run(@cc, @asan, "-DNGX_CACHE_PURGE_HAVE_AT=$relative",
            "$tmp/walk.c", '-o', "$tmp/walk");
        run("$tmp/walk");
    }
};

subtest 'path bounds and 32-bit clock rollover' => sub {
    my $code = fixture('path_bounds_shim')
               . join("\n", map { platform_function($_) }
                      qw(path_separator path_char path_min_length))
               . join("\n", map { function($_) }
                      qw(path_equal path_length path_contains
                         is_protected_path is_cache_file age))
               . fixture('path_bounds_harness');
    write_file("$tmp/path.c", $code);
    for my $model ([0, 0], [1, 1], [0, 1]) {
        my ($windows, $caseless) = @$model;
        run(@cc, @asan, "-DNGX_WIN32=$windows",
            "-DNGX_HAVE_CASELESS_FILESYSTEM=$caseless",
            "$tmp/path.c", '-o', "$tmp/path");
        run("$tmp/path");
    }
};

subtest 'file-error diagnostics' => sub {
    write_file("$tmp/log.c", fixture('file_diagnostics_shim')
               . "typedef int ngx_dir_t;\n"
               . platform_function('delete_entry')
               . function('unlink') . function('open_failed')
               . fixture('file_diagnostics_main'));
    run(@cc, "$tmp/log.c", '-o', "$tmp/log");
    run("$tmp/log");
};

subtest 'pending/running deduplication, admission, metrics and recovery' => sub {
    my $nginx = $ENV{NGINX_SOURCE};
    BAIL_OUT('NGINX_SOURCE must name a configured source tree') unless $nginx;
    $nginx = abs_path($nginx);
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my ($types) = $source =~ /(typedef\s+struct\s+ngx_http_cache_purge_queue_item_s
                              .*?}\s+ngx_http_cache_purge_queue_stat_t;)/sx;
    die 'missing queue types' unless defined $types;
    my $code = "#include <ngx_config.h>\n#include <ngx_core.h>\n"
               . "#include <ngx_http.h>\n#include <assert.h>\n"
               . "#include \"$root/ngx_cache_purge_invalidation.h\"\n";
    $code .= "$1\n" while $source =~ /^(#define NGX_CACHE_PURGE_\w+[^\n]*)/mg;
    $code .= $types . "\n" . fixture('queue_state_shim');
    my $strings = read_file("$nginx/src/core/ngx_string.c");
    for my $name (qw(insert_value lookup)) {
        $strings =~ /((?:void|ngx_str_node_t\s+\*)\n
                      ngx_str_rbtree_\Q$name\E\([^;]*?\n\{.*?\n})/sx
            or die "missing core rbtree $name";
        $code .= "$1\n\n";
    }
    $code .= join("\n", map { platform_function($_) }
                  qw(path_separator path_char path_min_length));
    $code .= join("\n", map { function($_) }
                  qw(path_equal path_length path_get age stats stat_add
                     recover enqueue process_queue queue_status_snapshot probe_credit));
    $code .= fixture('queue_state_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/queue.c", $code);
    run(@cc, @asan, @inc, "$tmp/queue.c", "$nginx/src/core/ngx_rbtree.c",
        '-o', "$tmp/queue");
    run("$tmp/queue");
};

subtest 'traffic class names bind to stable shared-zone slots' => sub {
    my $nginx = $ENV{NGINX_SOURCE};
    BAIL_OUT('NGINX_SOURCE must name a configured source tree') unless $nginx;
    $nginx = abs_path($nginx);
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my ($types) = $source =~ /(typedef\s+struct\s+ngx_http_cache_purge_queue_item_s
                              .*?}\s+ngx_http_cache_purge_queue_stat_t;)/sx;
    die 'missing queue types' unless defined $types;
    my $code = "#include <ngx_config.h>\n#include <ngx_core.h>\n"
               . "#include <ngx_http.h>\n#include <assert.h>\n"
               . "#include \"$root/ngx_cache_purge_invalidation.h\"\n";
    $code .= "$1\n" while $source =~ /^(#define NGX_CACHE_PURGE_\w+[^\n]*)/mg;
    $code .= $types . "\n" . fixture('traffic_class_bind_shim');
    $code .= function('traffic_class_bind');
    $code .= fixture('traffic_class_bind_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/class.c", $code);
    run(@cc, @asan, @inc, "$tmp/class.c", '-o', "$tmp/class");
    run("$tmp/class");
};

subtest 'shared zone layout is tied to its version and another version is refused' => sub {
    my $nginx = $ENV{NGINX_SOURCE};
    BAIL_OUT('NGINX_SOURCE must name a configured source tree') unless $nginx;
    $nginx = abs_path($nginx);
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my ($types) = $source =~ /(typedef\s+struct\s+ngx_http_cache_purge_queue_item_s
                              .*?}\s+ngx_http_cache_purge_queue_stat_t;)/sx;
    die 'missing queue types' unless defined $types;
    my $code = "#include <ngx_config.h>\n#include <ngx_core.h>\n"
               . "#include <ngx_http.h>\n#include <assert.h>\n"
               . "#include <stddef.h>\n"
               . "#include \"$root/ngx_cache_purge_invalidation.h\"\n";
    $code .= "$1\n" while $source =~ /^(#define NGX_CACHE_PURGE_\w+[^\n]*)/mg;
    $code .= $types . "\n" . fixture('shm_zone_guard_shim');
    $code .= function('traffic_class_bind') . function('traffic_class_commit');
    $code .= function('init_shm_zone');
    $code .= fixture('shm_zone_guard_main');
    write_file("$tmp/zone.c", $code);
    run(@cc, @asan, @inc, "$tmp/zone.c", '-o', "$tmp/zone");
    run("$tmp/zone");
};

subtest 'native manager callback units and callback/data preservation' => sub {
    my $nginx = abs_path($ENV{NGINX_SOURCE} || die 'NGINX_SOURCE is required');
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    run(@cc, @inc, "$root/t/fixtures/manager_callback_main.c", '-o', "$tmp/manager");
    run("$tmp/manager");
};

subtest 'generation rules and conditional invalidation' => sub {
    my $nginx = abs_path($ENV{NGINX_SOURCE} || die 'NGINX_SOURCE is required');
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my $generation = read_file("$root/ngx_cache_purge_invalidation.c");
    $generation =~ /(typedef struct ngx_http_cache_purge_rule_s.*?)(?=typedef struct ngx_http_cache_purge_snapshot_s)/s
        or die 'missing generation state';
    my $generation_types = $1;
    my ($hook_state) = $generation
        =~ /(static ngx_uint_t  ngx_http_cache_purge_mutation_hook_state;.*?static size_t      ngx_http_cache_purge_mutation_hook_dir_len;)/s
        or die 'missing mutation hook state';
    $generation_types .= "\n" . $hook_state . "\n";
    my $persistence_header = read_file("$root/ngx_cache_purge_persistence.h");
    $persistence_header =~ /(typedef enum \{.*?\}\s*ngx_http_cache_purge_persistence_phase_t;)/s
        or die 'missing persistence phase enum';
    my $persistence_types = $1;
    $persistence_header =~ /(struct ngx_http_cache_purge_persistence_s \{.*?\};)/s
        or die 'missing persistence registry struct';
    $persistence_types .= "\n\n" . $1;
    my $code = "#include <ngx_config.h>\n#include <assert.h>\n#include <stdio.h>\n"
               . "#include <ngx_sha1.h>\n"
               . "#include \"$root/ngx_cache_purge_invalidation.h\"\n"
               . $generation_types
               . "\n\n" . $persistence_types . "\n";
    $code .= "$1\n" while $generation =~ /^(#define NGX_CACHE_PURGE_\w+[^\n]*)/mg;
    $code .= fixture('generation_shim') . fixture('generation_snapshot_shim');
    my $strings = read_file("$nginx/src/core/ngx_string.c");
    $strings =~ /(ngx_int_t\nngx_hextoi\(.*?\n})/s or die 'missing hextoi';
    $code .= "$1\n";
    my $sha1 = read_file("$nginx/src/core/ngx_sha1.c");
    $sha1 =~ /(static const u_char \*ngx_sha1_body\(.*)\z/s
        or die 'missing ngx_sha1_body';
    $code .= "$1\n";
    $code .= join("\n", map { function($_, $generation) }
                   qw(generation_lookup generation_reset generation_decode
                      put32 put64 rule_walk rule_write
                      state_tmp_name state_tmp_create state_tmp_commit
                      state_tmp_install generation_evidence_refused
                      generation_persist_locked
                      mutation_hook mutation_complete
                      generation_invalidate generation_stale generation_current));
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/generation.c", $code . fixture('generation_main'));
    run(@cc, @asan, '-Wno-unused-parameter', @inc, "$tmp/generation.c", '-o', "$tmp/generation");
    # The hard timeout proves that a cycle planted in a rule trie cannot
    # spin the snapshot walk forever: before the walk bound it never returned.
    run_bounded(20, "$tmp/generation", $tmp);
};

# The snapshot validator with everything it needs: the shim, the types, the
# defines and the extracted production bodies. The caller appends a main.
sub snapshot_validator_code {
    my $generation = read_file("$root/ngx_cache_purge_invalidation.c");
    $generation =~ /(typedef struct ngx_http_cache_purge_rule_s.*?)(?=typedef struct ngx_http_cache_purge_snapshot_s)/s
        or die 'missing generation state';
    my $generation_types = $1;
    my ($entry_and_model) = $generation
        =~ /(typedef struct \{\n    u_char      kind;.*?\}\s*ngx_http_cache_purge_snapshot_model_t;)/s
        or die 'missing snapshot entry/model types';
    my $inv_header = read_file("$root/ngx_cache_purge_invalidation.h");
    my ($namespace) = $inv_header
        =~ /(typedef struct ngx_http_cache_purge_namespace_s \{.*?\}\s*ngx_http_cache_purge_namespace_t;)/s
        or die 'missing namespace struct';
    $namespace = plain_struct($namespace, 'ngx_http_cache_purge_namespace_t');
    my $defines = '';
    my %seen_define;
    for my $src ($inv_header, $generation) {
        while ($src =~ /^(#define NGX_CACHE_PURGE_(\w+)[^\n]*)/mg) {
            $defines .= "$1\n" unless $seen_define{$2}++;
        }
    }
    my ($cmp) = $generation
        =~ /(static int\nngx_http_cache_purge_snapshot_entry_cmp\(.*?\n\})/s
        or die 'missing snapshot entry comparator';
    return fixture('snapshot_validate_shim')
           . "\n$namespace\n\n$generation_types\n\n$entry_and_model\n\n"
           . "$defines\n$cmp\n"
           . join("\n", map { function($_, $generation) }
                  qw(get32 get64 put32 put64 insert_rule
                     generation_lookup snapshot_model_free
                     snapshot_validate_model snapshot_validate
                     snapshot_commit))
           . "\n" . fixture('snapshot_image');
}

subtest 'restorable snapshot validation through a temporary model' => sub {
    my $code = snapshot_validator_code() . fixture('snapshot_validate_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/snapshot-validate.c", $code);
    run(@cc, @asan, "$tmp/snapshot-validate.c", '-o', "$tmp/snapshot-validate");
    run("$tmp/snapshot-validate");
};

subtest 'snapshot validator under a seeded mutation fuzz' => sub {
    my $code = snapshot_validator_code() . fixture('snapshot_fuzz_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/snapshot-fuzz.c", $code);
    run(@cc, @asan, "$tmp/snapshot-fuzz.c", '-o', "$tmp/snapshot-fuzz");
    # The hard timeout bounds a validator that ever stops making progress.
    run_bounded(120, "$tmp/snapshot-fuzz");
};

subtest 'snapshot publication windows under syscall fault injection' => sub {
    skip_without_tools('wrap');
    my $generation = read_file("$root/ngx_cache_purge_invalidation.c");
    my $persistence_header = read_file("$root/ngx_cache_purge_persistence.h");
    $persistence_header =~ /(typedef enum \{.*?\}\s*ngx_http_cache_purge_persistence_phase_t;)/s
        or die 'missing persistence phase enum';
    my $persistence_types = $1;
    $persistence_header =~ /(struct ngx_http_cache_purge_persistence_s \{.*?\};)/s
        or die 'missing persistence registry struct';
    $persistence_types .= "\n\n" . $1;
    my $inv_header = read_file("$root/ngx_cache_purge_invalidation.h");
    my ($namespace) = $inv_header
        =~ /(typedef struct ngx_http_cache_purge_namespace_s \{.*?\}\s*ngx_http_cache_purge_namespace_t;)/s
        or die 'missing namespace struct';
    $namespace = plain_struct($namespace, 'ngx_http_cache_purge_namespace_t');
    my $defines = '';
    my %seen_define;
    for my $src ($inv_header, $generation) {
        while ($src =~ /^(#define NGX_CACHE_PURGE_(\w+)[^\n]*)/mg) {
            $defines .= "$1\n" unless $seen_define{$2}++;
        }
    }
    my $code = fixture('state_publish_shim')
               . "\n$namespace\n\n$persistence_types\n\n$defines\n"
               . join("\n", map { function($_, $generation) }
                      qw(get32 get64 state_token state_name state_open_at
                         state_unlink state_rename sync_state_dir entropy
                         tmp_random state_tmp_name state_tmp_create
                         state_tmp_commit state_tmp_install))
               . "\n"
               . fixture('state_publish_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/state-publish.c", $code);
    run(@cc, @asan, '-DNGX_HAVE_OPENAT=1', '-DNGX_CACHE_PURGE_HAVE_AT=1',
        "$tmp/state-publish.c",
        '-Wl,--wrap=openat', '-Wl,--wrap=write', '-Wl,--wrap=read',
        '-Wl,--wrap=fsync', '-Wl,--wrap=close', '-Wl,--wrap=renameat',
        '-Wl,--wrap=unlinkat', '-o', "$tmp/state-publish");
    run("$tmp/state-publish", $tmp);
};

subtest 'snapshot load under fstat and read faults' => sub {
    skip_without_tools('wrap');
    my $generation = read_file("$root/ngx_cache_purge_invalidation.c");
    my $persistence_header = read_file("$root/ngx_cache_purge_persistence.h");
    $persistence_header =~ /(typedef enum \{.*?\}\s*ngx_http_cache_purge_persistence_phase_t;)/s
        or die 'missing persistence phase enum';
    my $persistence_types = $1;
    $persistence_header =~ /(struct ngx_http_cache_purge_persistence_s \{.*?\};)/s
        or die 'missing persistence registry struct';
    $persistence_types .= "\n\n" . $1;
    my $inv_header = read_file("$root/ngx_cache_purge_invalidation.h");
    my ($namespace) = $inv_header
        =~ /(typedef struct ngx_http_cache_purge_namespace_s \{.*?\}\s*ngx_http_cache_purge_namespace_t;)/s
        or die 'missing namespace struct';
    $namespace = plain_struct($namespace, 'ngx_http_cache_purge_namespace_t');
    my $defines = '';
    my %seen_define;
    for my $src ($inv_header, $generation) {
        while ($src =~ /^(#define NGX_CACHE_PURGE_(\w+)[^\n]*)/mg) {
            $defines .= "$1\n" unless $seen_define{$2}++;
        }
    }
    my $code = fixture('state_publish_shim')
               . "\n$namespace\n\n$persistence_types\n\n$defines\n"
               . join("\n", map { function($_, $generation) }
                      qw(state_token state_path state_name state_open_at
                         open_refused_link snapshot_load))
               . "\n"
               . fixture('snapshot_load_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/snapshot-load.c", $code);
    # Ubuntu's default fortify level redirects read/fstat to checked
    # aliases that --wrap cannot intercept; disable it for this driver.
    # glibc before 2.33 calls fstat through __fxstat, so both are wrapped.
    run(@cc, @asan, '-U_FORTIFY_SOURCE', '-DNGX_HAVE_OPENAT=1',
        '-DNGX_CACHE_PURGE_HAVE_AT=1',
        "$tmp/snapshot-load.c",
        '-Wl,--wrap=openat', '-Wl,--wrap=read', '-Wl,--wrap=fstat',
        '-Wl,--wrap=fstat64', '-Wl,--wrap=__fxstat', '-Wl,--wrap=__fxstat64',
        '-Wl,--wrap=close', '-o', "$tmp/snapshot-load");
    run("$tmp/snapshot-load", $tmp);
};

subtest 'bounded native cache-header reader' => sub {
    my $nginx = abs_path($ENV{NGINX_SOURCE} || die 'NGINX_SOURCE is required');
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my $strings = read_file("$nginx/src/core/ngx_string.c");
    my $code = fixture('cache_entry_shim');
    for my $name (qw(hex_dump strncasecmp)) {
        $strings =~ /((?:u_char \*|ngx_int_t)\nngx_\Q$name\E\([^;]*?\n\{.*?\n})/s
            or die "missing $name";
        $code .= "$1\n";
    }
    $code .= function('read_key') . fixture('cache_entry_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/entry.c", $code);
    run(@cc, @asan, @inc, '-DNGX_HAVE_MD5=0', "$tmp/entry.c",
        "$nginx/src/core/ngx_md5.c", '-o', "$tmp/entry");
    run("$tmp/entry");
};

subtest 'native protocol and cache metadata layout' => sub {
    my $nginx = $ENV{NGINX_SOURCE};
    BAIL_OUT('NGINX_SOURCE must name a configured source tree') unless $nginx;
    $nginx = abs_path($nginx);
    my @inc = map { "-I$nginx/$_" }
              qw(src/core src/event src/event/modules src/os/unix objs
                 src/http src/http/modules src/http/v2 src/http/v3);
    unshift @inc, "-I$ENV{NGINX_BUILD_DIR}" if $ENV{NGINX_BUILD_DIR};
    my $layout = qq{#include "$root/ngx_cache_purge_module.c"\n};
    for my $protocol (qw(proxy fastcgi scgi uwsgi)) {
        my $native = read_file("$nginx/src/http/modules/ngx_http_${protocol}_module.c");
        my $header = "$nginx/src/http/modules/ngx_http_${protocol}_module.h";
        $native .= read_file($header) if -f $header;
        my (@names, @decl);
        while ($native =~ /(typedef\s+struct\s+\{\n.*?\n\}
                            \s+(ngx_http_\Q$protocol\E_[a-z_]+_t);)/sgx) {
            my ($decl, $name) = ($1, $2);
            next unless $name =~ /_(?:main_conf|loc_conf|params|headers|vars)_t$/;
            push @names, $name;
            push @decl, $decl;
        }
        die "missing $protocol layout" unless grep { /_loc_conf_t$/ } @names;
        my $text = join "\n", @decl;
        $text =~ s/\b\Q$_\E\b/upstream_$_/g for @names;
        $layout .= "$text\n";
        for my $field ('upstream', 'cache_key', "${protocol}_lengths") {
            my $type = "ngx_http_${protocol}_loc_conf_t";
            $layout .= '#if (NGX_HTTP_' . uc($protocol) . ")\n"
                       . "typedef char check_${protocol}_${field}[(offsetof($type, $field)\n"
                       . " == offsetof(upstream_$type, $field)) ? 1 : -1];\n#endif\n";
        }
    }
    write_file("$tmp/layout.c", $layout);
    run(@cc, @inc, '-c', "$tmp/layout.c", '-o', "$tmp/layout.o");
    my ($hex) = read_file("$nginx/src/core/ngx_string.c")
                =~ /(ngx_int_t\nngx_hextoi\(.*?\n})/s;
    die 'missing core hexadecimal parser' unless defined $hex;
    write_file("$tmp/metadata.c", fixture('cache_layout_metadata_check')
               . $hex . "\n" . function('invalidate_node')
               . fixture('cache_layout_metadata_main'));
    run(@cc, @inc, "$tmp/metadata.c", '-o', "$tmp/metadata");
    run("$tmp/metadata");
};

subtest 'REFRESH terminal outcomes and error isolation' => sub {
    $source =~ /(enum \{\n    NGX_REFRESH_PENDING.*?\n};)/s
        or die 'missing REFRESH result enum';
    my $code = fixture('refresh_completion_shim') . "$1\n";
    $source =~ /(static ngx_int_t\nngx_http_cache_refresh_done\([^;]*?\n\{.*?\n})/s
        or die 'missing REFRESH completion callback';
    $code .= "$1\n" . fixture('refresh_completion_main');
    $code .= fixture('no_leak_check') if $ENV{TEST_NGINX_NO_LEAK_CHECK};
    write_file("$tmp/refresh.c", $code);
    run(@cc, @asan, "$tmp/refresh.c", '-o', "$tmp/refresh");
    run("$tmp/refresh");
};

done_testing();
