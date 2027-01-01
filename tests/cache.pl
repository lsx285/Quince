use strict;
use warnings;
binmode STDOUT;
my ($cmd, @args) = @ARGV;
my $dir = 'root/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e';
my (@maps, %fh);
sub file_read { my ($f, $off, $n) = @_; seek $f, $off, 0; read $f, my $b, $n; $b }
sub add {
    my ($suffix) = @_;
    open my $f, '<:raw', "$dir$suffix" or die "$dir$suffix";
    my ($off, $n) = unpack 'VV', file_read($f, 0x138, 8);
    for my $i (0 .. $n - 1) {
        my ($va, $size, $fo) = unpack 'Q<3', file_read($f, $off + $i * 56, 24);
        push @maps, [$va, $va + $size, $f, $fo];
    }
    return $f;
}
my $main = add('');
my ($off, $n) = unpack 'VV', file_read($main, 0x188, 8);
for my $i (0 .. $n - 1) { add(unpack 'Z32', file_read($main, $off + $i * 56 + 24, 32)) }
@maps = sort { $a->[0] <=> $b->[0] } @maps;
sub vm_read {
    my ($va, $n) = @_;
    for (@maps) { return file_read($_->[2], $va - $_->[0] + $_->[3], $n) if $va >= $_->[0] && $va < $_->[1] }
    die sprintf "unmapped %x", $va;
}
if ($cmd eq 'bytes') {
    print vm_read(hex $args[0], hex $args[1]);
} elsif ($cmd eq 'symbols') {
    my ($io, $in) = unpack 'VV', file_read($main, 0x1C0, 8);
    my $images = file_read($main, $io, $in * 32);
    my %strings;
    for my $i (0 .. $in - 1) {
        my ($base, undef, undef, $po) = unpack 'Q<3V', substr $images, $i * 32, 32;
        my $path = unpack 'Z*', file_read($main, $po, 256);
        my ($ncmds, $size) = unpack 'x16VV', vm_read($base, 32);
        my $cmds = vm_read($base + 32, $size);
        my ($p, $link, $lo, @sym) = (0);
        for (1 .. $ncmds) {
            my ($c, $s) = unpack 'VV', substr $cmds, $p, 8;
            ($link, $lo) = unpack 'x24Q<xxxxxxxxQ<', substr $cmds, $p, $s if $c == 0x19 && substr($cmds, $p + 8, 10) eq '__LINKEDIT';
            @sym = unpack 'x8VVVV', substr $cmds, $p, $s if $c == 2;
            $p += $s;
        }
        next unless @sym;
        my $list = vm_read($link + $sym[0] - $lo, $sym[1] * 16);
        my $key = $link + $sym[2] - $lo;
        $strings{$key} //= vm_read($key, $sym[3]);
        for my $k (0 .. $sym[1] - 1) {
            my ($x, $type, $v) = unpack 'VCx3Q<', substr $list, $k * 16, 16;
            next if $type & 0xE0 || ($type & 0xE) != 0xE;
            my $name = substr $strings{$key}, $x, index($strings{$key}, "\0", $x) - $x;
            printf "%x %s %s\n", $v, $name, $path =~ s{.*/}{}r;
        }
    }
}
