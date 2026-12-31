#!/usr/bin/perl
# focos_slim.pl FILE: shrink a focOS module, an ELF relocatable object from
# "ld -r", in place.
#
# The loader (sdk/loader.c, sdk/elf64.c) needs the symbols only for two
# things: the names of the Exec calls a module imports and the section that
# a relocation points into. After "ld -r" every function and variable still
# has a symbol, with a name, and every relocation uses it. This tool
#   - rewrites each relocation that uses a defined symbol to the symbol of
#     its section, with the symbol's value added to the addend,
#   - drops all symbols but the section symbols and the imports,
#   - drops sections that are not allocated and not .focos.* (.comment ...),
#   - writes the sections again: allocated ones first, then the rest.
# The file stays a valid relocatable object (readelf, ld -r read it).
use strict;
use warnings;
no warnings "portable";

my $path = shift or die "usage: focos_slim.pl FILE\n";
open(my $in, '<:raw', $path) or die "$path: $!\n";
my $d = do { local $/; <$in> };
close $in;
my $orig = length $d;

my $is64 = ord(substr($d, 4, 1)) == 2;
my $le   = ord(substr($d, 5, 1)) == 1;
die "$path: not an ELF relocatable object\n" if substr($d, 0, 4) ne "\x7fELF";
my ($U16, $U32, $U64) = $le ? ('v', 'V', 'Q<') : ('n', 'N', 'Q>');
my ($SHENT, $SYMENT, $RELENT) = $is64 ? (64, 24, 24) : (40, 16, 12);

my ($shoff, $shnum, $shstrndx, $ehsize);
if ($is64) {
    $shoff = unpack($U64, substr($d, 40, 8));
    ($shnum, $shstrndx) = unpack("$U16 $U16", substr($d, 60, 4));
} else {
    $shoff = unpack($U32, substr($d, 32, 4));
    ($shnum, $shstrndx) = unpack("$U16 $U16", substr($d, 48, 4));
}
$ehsize = $is64 ? 64 : 52;
my $header = substr($d, 0, $ehsize);

sub sc { my ($v, $bits) = @_; $v -= 2**$bits if $v >= 2**($bits - 1); $v }

my @S;
for my $i (0 .. $shnum - 1) {
    my $b = substr($d, $shoff + $i * $SHENT, $SHENT);
    my %s;
    if ($is64) {
        @s{qw(name type flags addr off size link info align ent)} =
            unpack("$U32 $U32 $U64 $U64 $U64 $U64 $U32 $U32 $U64 $U64", $b);
    } else {
        @s{qw(name type flags addr off size link info align ent)} = unpack("$U32 " x 10, $b);
    }
    $s{data} = ($s{type} == 8 || !$s{size}) ? '' : substr($d, $s{off}, $s{size});
    push @S, \%s;
}
my $str = $S[$shstrndx]{data};
sub secname { my $s = shift; my $o = $s->{name}; (substr($str, $o) =~ /^([^\0]*)/)[0] }
$_->{sname} = secname($_) for @S;

my ($symi) = grep { $S[$_]{type} == 2 } 1 .. $#S;
die "$path: no symbol table\n" unless defined $symi;
my $symtab = $S[$symi];
my $strtab = $S[$symtab->{link}]{data};
my @sym;
for my $i (0 .. $symtab->{size} / $SYMENT - 1) {
    my $b = substr($symtab->{data}, $i * $SYMENT, $SYMENT);
    my %y;
    if ($is64) {
        my ($n, $info, $oth, $shn, $v, $sz) = unpack("$U32 C C $U16 $U64 $U64", $b);
        %y = (name => $n, info => $info, shn => $shn, value => $v, size => $sz);
    } else {
        my ($n, $v, $sz, $info, $oth, $shn) = unpack("$U32 $U32 $U32 C C $U16", $b);
        %y = (name => $n, info => $info, shn => $shn, value => $v, size => $sz);
    }
    $y{str} = (substr($strtab, $y{name}) =~ /^([^\0]*)/)[0];
    push @sym, \%y;
}

# Which sections to keep.
my @keep;
for my $i (0 .. $#S) {
    my $s = $S[$i];
    my $alloc = $s->{flags} & 2;
    $keep[$i] = $i == 0 || $i == $shstrndx || $i == $symi || $s->{type} == 3 ? 1
              : $s->{type} == 4 || $s->{type} == 9 ? 0   # decided below
              : ($alloc || $s->{sname} =~ /^\.focos\./) ? 1 : 0;
}
for my $i (1 .. $#S) {
    next unless $S[$i]{type} == 4 || $S[$i]{type} == 9;
    $keep[$i] = $keep[$S[$i]{info}] && ($S[$S[$i]{info}]{flags} & 2) ? 1 : 0;
}
$keep[$symtab->{link}] = 1;

# New symbol table: null, one section symbol per kept allocated section,
# then the imports in order of first use.
my @new = ({ name => 0, info => 0, shn => 0, value => 0, size => 0, str => '' });
my %secsym;
for my $i (1 .. $#S) {
    next unless $keep[$i] && ($S[$i]{flags} & 2);
    $secsym{$i} = scalar @new;
    push @new, { name => 0, info => 3, shn => $i, value => 0, size => 0, str => '' };
}
my $firstglobal = scalar @new;
my %impsym;
my $nrel = 0;
for my $i (1 .. $#S) {
    my $s = $S[$i];
    next unless $keep[$i] && ($s->{type} == 4);
    my $out = '';
    for my $k (0 .. $s->{size} / $RELENT - 1) {
        my $b = substr($s->{data}, $k * $RELENT, $RELENT);
        my ($off, $info, $add, $sy, $ty);
        if ($is64) {
            ($off, $info, $add) = unpack("$U64 $U64 $U64", $b);
            ($sy, $ty) = ($info >> 32, $info & 0xffffffff);
            $add = sc($add, 64);
        } else {
            ($off, $info, $add) = unpack("$U32 $U32 $U32", $b);
            ($sy, $ty) = ($info >> 8, $info & 255);
            $add = sc($add, 32);
        }
        my $y = $sym[$sy];
        my $ns;
        if ($sy == 0) { $ns = 0 }
        elsif ($y->{shn} == 0) {
            $ns = $impsym{$sy};
            unless ($ns) {
                $ns = $impsym{$sy} = scalar @new;
                push @new, { %$y, name => 0 };
            }
        } elsif ($y->{shn} < 0xff00 && $secsym{$y->{shn}}) {
            $ns = $secsym{$y->{shn}};
            $add += ($y->{info} & 15) == 3 ? 0 : $y->{value};
        } else { die "$path: relocation against symbol '$y->{str}' in section $y->{shn}\n" }
        if ($is64) {
            $out .= pack("$U64 $U64 $U64", $off, ($ns << 32) | $ty, $add & 0xffffffffffffffff);
        } else {
            $out .= pack("$U32 $U32 $U32", $off, ($ns << 8) | $ty, $add & 0xffffffff);
        }
        $nrel++;
    }
    $s->{data} = $out;
}

# Names of the imports.
my $ns = "\0";
for my $y (@new) {
    next unless $y->{shn} == 0 && $y->{str} ne '';
    $y->{name} = length $ns;
    $ns .= $y->{str} . "\0";
}
my $nsyms = '';
for my $y (@new) {
    if ($is64) {
        $nsyms .= pack("$U32 C C $U16 $U64 $U64", $y->{name}, $y->{info}, 0, $y->{shn}, $y->{value}, $y->{size});
    } else {
        $nsyms .= pack("$U32 $U32 $U32 C C $U16", $y->{name}, $y->{value}, $y->{size}, $y->{info}, 0, $y->{shn});
    }
}
$symtab->{data} = $nsyms;
$symtab->{info} = $firstglobal;
$S[$symtab->{link}]{data} = $ns;

# Section names: keep the old table, it is small.
my $order = [ grep { $keep[$_] } 1 .. $#S ];
my @alloc = grep { ($S[$_]{flags} & 2) } @$order;
my @rest  = grep { !($S[$_]{flags} & 2) } @$order;

# Rebuild: kept sections only, so renumber.
my %renum = (0 => 0);
my $n = 1;
for my $i (1 .. $#S) { $renum{$i} = $n++ if $keep[$i] }
my $count = $n;
my $out = $header . ("\0" x 0);
my $pos = $ehsize;
for my $i (@alloc, @rest) {
    my $s = $S[$i];
    my $al = $s->{align} || 1;
    $al = 8 if $s->{type} == 4 || $s->{type} == 2;
    $al = 4 if !$is64 && ($s->{type} == 4 || $s->{type} == 2);
    $al = 8 if $is64 && $al < 8 && ($s->{type} == 4 || $s->{type} == 2);
    if ($s->{type} != 8) {
        my $pad = ($al - $pos % $al) % $al;
        $out .= "\0" x $pad; $pos += $pad;
        $s->{newoff} = $pos;
        $out .= $s->{data}; $pos += length $s->{data};
        $s->{newsize} = length $s->{data};
    } else {
        $s->{newoff} = $pos; $s->{newsize} = $s->{size};
    }
}
my $pad = (8 - $pos % 8) % 8;
$out .= "\0" x $pad; $pos += $pad;
my $newshoff = $pos;
for my $i (0 .. $#S) {
    next unless $keep[$i];
    my $s = $S[$i];
    my ($off, $size) = $i == 0 ? (0, 0) : ($s->{newoff}, $s->{newsize});
    my $link = $s->{link}; my $info = $s->{info};
    $link = $renum{$link} // 0;
    $info = $renum{$info} // 0 if $s->{type} == 4 || $s->{type} == 9;
    if ($is64) {
        $out .= pack("$U32 $U32 $U64 $U64 $U64 $U64 $U32 $U32 $U64 $U64",
            $s->{name}, $s->{type}, $s->{flags}, $s->{addr}, $off, $size, $link, $info, $s->{align}, $s->{ent});
    } else {
        $out .= pack("$U32 " x 10,
            $s->{name}, $s->{type}, $s->{flags}, $s->{addr}, $off, $size, $link, $info, $s->{align}, $s->{ent});
    }
}
if ($is64) {
    substr($out, 40, 8) = pack($U64, $newshoff);
    substr($out, 60, 4) = pack("$U16 $U16", $count, $renum{$shstrndx});
} else {
    substr($out, 32, 4) = pack($U32, $newshoff);
    substr($out, 48, 4) = pack("$U16 $U16", $count, $renum{$shstrndx});
}
open(my $o, '>:raw', "$path.slim") or die "$path.slim: $!\n";
print $o $out;
close $o or die;
rename("$path.slim", $path) or die "rename: $!\n";
printf STDERR "focos_slim: %s %d -> %d bytes, %d relocations, %d symbols\n", $path, $orig, length $out, $nrel, scalar @new;
