#!/bin/bash
# lpm.sh show|apply GROUP..|undo : Samsung's boot-time low-power settings (pmucal_lpm_init) that this kernel never makes.
# Groups: pmu (rail and oscillator waits, burn-in), qch (Q-channels of the CPU clusters' bus bridges),
# div (idle clock divider and short stop of the little and middle clusters), drcg (dynamic clock gating of the bus
# components of blocks that are powered). Only blocks that are on are touched. Old values go to /run/lpm.orig.
L=/home/dev/t/c2/lpm_init.txt; O=/run/lpm.orig
grp() { case $1 in BURNIN_CTRL|EXT_REGULATOR_*|TCXO_DURATION3) echo pmu;; QCH_CON_*) echo qch;; *CLKDIV2PH|*SHORTSTOP*) echo div;; *_HCHGEN_CLKMUX) echo hch;; SYSREG_*_DRCG_EN) echo drcg;; *) echo other;; esac; }
safe=" 1a24 1a03 1a02 1d02 1d00 1d03 1d12 1d10 1bc2 1bd2 1be2 1bf2 1002 1003 1582 1a22 15c2 1901 1302 13c1 1042 1082 1586 "
case ${1:-show} in
show)	while read t name addr mask val; do case "$safe" in *" ${addr:2:4} "*) ;; *) continue;; esac
		live=$(busybox devmem $addr 32) || continue
		[ $(( live & mask )) -ne $(( val )) ] && printf "%-5s %-40s %s live %s want %s mask %s\n" $(grp $name) $name $addr $live $val $mask
	done < $L ;;
apply)	shift; while read t name addr mask val; do case "$safe" in *" ${addr:2:4} "*) ;; *) continue;; esac
		g=$(grp $name); case " $* " in *" $g "*) ;; *) continue;; esac
		live=$(busybox devmem $addr 32) || continue
		new=$(( (live & ~mask & 0xffffffff) | val )); [ $new -eq $(( live )) ] && continue
		grep -q "^$addr " $O 2>/dev/null || echo "$addr $live $name" >> $O
		busybox devmem $addr 32 $new; printf "%-5s %-40s %s %s -> 0x%08x, reads %s\n" $g $name $addr $live $new $(busybox devmem $addr 32)
	done < $L ;;
undo)	[ -f $O ] || exit 0; while read addr live name; do busybox devmem $addr 32 $live; echo "$name $addr back to $(busybox devmem $addr 32)"; done < $O; rm -f $O ;;
esac
