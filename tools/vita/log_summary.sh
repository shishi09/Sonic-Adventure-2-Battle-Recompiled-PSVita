#!/usr/bin/env bash
# Summarise a Vita boot.log: fps per scene and load, the eventD (intro) timeline, the aggregated
# heavy-stage profile and the reverb batch share.
# Usage: bash tools/vita/log_summary.sh build/boot_waveN.log
set -euo pipefail
L="${1:?usage: $0 <boot.log>}"

echo "== Per scene (last linked module) and load (draws: heavy >= 700, med >= 350)"
grep "\[prof\]" "$L" | perl -ne '
  if (/ren=([\d.]+) fps.*\| prep=([\d.]+)ms \| ren=([\d.]+)ms \| draws=(\d+).*mods=\[([^\]]*)\]/) {
    my ($fps, $pr, $rn, $d, $m) = ($1, $2, $3, $4, $5);
    my @a = grep { !/\*$/ } split /, /, $m; my $k = ($a[-1] // "none"); $k =~ s/D\.rel//;
    my $b = $d >= 700 ? "heavy" : $d >= 350 ? "med" : "light"; $k = "$k/$b";
    $n{$k}++; $f{$k} += $fps; $p{$k} += $pr; $r{$k} += $rn; $ok{$k}++ if $fps >= 29;
  }
  END { for (sort keys %n) { printf "  %-22s n=%3d fps=%5.1f prep=%5.1f ren=%5.1f  >=29fps:%d\n",
        $_, $n{$_}, $f{$_}/$n{$_}, $p{$_}/$n{$_}, $r{$_}/$n{$_}, $ok{$_} // 0 } }'

echo "== eventD timeline (fps, draws, logic, Core 1, top 5)"
awk '/\[rel\] linked module 80 /{on=1} /\[rel\] unlinked module 80 /{on=0} on && /\[prof\]|\[top10\]|\[speed\]/' "$L" | perl -ne '
  if (/\[prof\]/) { /^(\S+).*ren=([\d.]+) fps.*draws=(\d+)/; $l = "$1 fps=$2 draws=$3" }
  if (/\[speed\]/) { /logic=(\d+)%.*core1=(\d+)%/; $l .= " logic=$1% c1=$2%" }
  if (/\[top10\]/) { s/^\S+ \[top10\] //; my @t = split / \| /; print "  $l | ", join("  ", @t[0..4]), "\n" }' | cut -c1-240

echo "== Heavy stage windows (stgNN, draws >= 700): averages and aggregated top 15"
grep "\[prof\]\|\[top10\]\|\[speed\]\|\[irqtop\]\|\[core2top\]" "$L" | perl -ne '
  if (/\[prof\]/) { /draws=(\d+).*mods=\[([^\]]*)\]/; my @a = grep { !/\*$/ } split /, /, $2;
                    $h = $1 >= 700 && (($a[-1] // "") =~ /^stg/) }
  next unless $h;
  if (/\[top10\]/) { while (/([0-9A-F]{8}(?:\([^)]*\))?|\w+D:\w+):([\d.]+)%/g) { $t{$1} += $2 } $n++ }
  if (/\[irqtop\] in-irq=([\d.]+)/) { $irq += $1; $ni++ }
  if (/\[core2top\] idle=(\d+)/) { $c2 += $1; $nc++ }
  if (/\[speed\].*per gx: logic~([\d.]+) disp=[\d.]+ \(([\d.]+) per drawn\) irq=([\d.]+)/) { $lg += $1; $dp += $2; $ir += $3; $ns++ }
  END { exit unless $n; printf "  windows=%d in-irq=%.1f%% core2 idle=%.0f%% logic/gx=%.1f ms drawn=%.1f ms irq/gx=%.1f ms\n",
        $n, $irq/($ni||1), $c2/($nc||1), $lg/($ns||1), $dp/($ns||1), $ir/($ns||1);
        for (sort { $t{$b} <=> $t{$a} } keys %t) { printf "    %-38s %.1f\n", $_, $t{$_}/$n; last if ++$k >= 15 } }'

echo "== Reverb batches"
grep "reverb:" "$L" | sed "s/^[^ ]* //" | sort | uniq -c | sort -rn | head -3
echo "== Errors / crashes"
grep -i "error\|fatal\|abort\|exception\|fallback" "$L" | head -10 || true
