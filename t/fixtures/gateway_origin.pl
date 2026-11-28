use strict;
use warnings;

# Minimal local origins for real NGINX cache-fill tests. The wire formats match
# ngx_http_{fastcgi,scgi,uwsgi}_module.c; these are fixtures, not app servers.
sub gateway_read {
    my ($socket, $size) = @_;
    my $data = '';
    while (length($data) < $size) {
        my $n = sysread($socket, my $part, $size - length($data));
        die 'short gateway request' unless $n;
        $data .= $part;
    }
    return $data;
}

sub gateway_record {
    my ($type, $id, $body) = @_;
    return pack('CCnnCC', 1, $type, $id, length($body), 0, 0) . $body;
}

sub gateway_fastcgi_params {
    my ($stream) = @_;
    my %params;
    while (length $stream) {
        my @size = map {
            my $long = ord($stream) & 0x80;
            my $raw = substr($stream, 0, $long ? 4 : 1, '');
            $long ? unpack('N', $raw) & 0x7fffffff : ord($raw);
        } 1, 2;
        my $name = substr($stream, 0, $size[0], '');
        $params{$name} = substr($stream, 0, $size[1], '');
    }
    return %params;
}

sub gateway_respond {
    my ($socket, $protocol, $s) = @_;
    my $id = 1;
    my %params;
    if ($protocol eq 'fastcgi') {
        my $stream = '';
        while (1) {
            my ($version, $type, $request, $length, $padding) =
                unpack('CCnnCC', gateway_read($socket, 8));
            die 'invalid FastCGI request' unless $version == 1 && $request;
            $id = $request;
            my $content = gateway_read($socket, $length + $padding);
            $stream .= substr($content, 0, $length) if $type == 4; # PARAMS
            last if $type == 5 && $length == 0; # end of STDIN
        }
        %params = gateway_fastcgi_params($stream);
    } elsif ($protocol eq 'scgi') {
        my $length = '';
        while (1) {
            my $c = gateway_read($socket, 1);
            last if $c eq ':';
            die 'invalid SCGI netstring' unless $c =~ /[0-9]/ && length($length) < 8;
            $length .= $c;
        }
        %params = split /\0/, gateway_read($socket, $length);
        die 'invalid SCGI parameters' unless $params{SCGI} eq '1'
            && $params{CONTENT_LENGTH} eq '0'
            && $params{REQUEST_METHOD} =~ /\A(?:GET|PURGE)\z/;
        die 'missing SCGI terminator' unless gateway_read($socket, 1) eq ',';
    } elsif ($protocol eq 'uwsgi') {
        my (undef, $length) = unpack('CvC', gateway_read($socket, 4));
        my $vars = gateway_read($socket, $length);
        while (length $vars) {
            my $name = substr($vars, 0, 2 + unpack('v', $vars), '');
            my $value = substr($vars, 0, 2 + unpack('v', $vars), '');
            $params{substr($name, 2)} = substr($value, 2);
        }
    } else {
        die "unknown gateway protocol: $protocol";
    }
    my $version = read_file("$s->{root}/version");
    write_file("$s->{root}/get-request-$$", $protocol) if $s->{track_gets};
    if (-f "$s->{root}/get-block"
        && (!-f "$s->{root}/get-block-version"
            || read_file("$s->{root}/get-block-version") eq $version)) {
        write_file("$s->{root}/get-started", $protocol);
        my $until = time + (-f "$s->{root}/get-block-version" ? 15 : 5);
        sleep 0.005 until -f "$s->{root}/get-release" || time >= $until;
        write_file("$s->{root}/get-unblocked-$version", '');
    }
    my $status = -f "$s->{root}/get-status" ? read_file("$s->{root}/get-status") : 200;
    my $cache_control = $status == 200 ? 'max-age=3600' : 'no-store';
    my $body = "$protocol origin content\n";
    $body .= "object version $version\n" if $s->{track_gets};
    my $method = $params{REQUEST_METHOD} || '';
    my $response = "Status: $status Test\r\nContent-Type: text/plain\r\n"
        . "X-Origin-Method: $method\r\n"
        . "ETag: \"gateway-v$version\"\r\nCache-Control: $cache_control\r\nContent-Length: " . length($body)
        . "\r\n\r\n$body";
    print {$socket} $protocol eq 'fastcgi'
        ? gateway_record(6, $id, $response) . gateway_record(6, $id, '')
          . gateway_record(3, $id, pack('NCxxx', 0, 0))
        : $response;
}

1;
