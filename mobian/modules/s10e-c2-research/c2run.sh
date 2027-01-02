#!/bin/bash
# c2run.sh one|all|ab [N]|off|stat : the C2 experiment on the S10e (root). Nothing here survives a restart.
D=/home/dev/t/c2; set -u
st() { for c in 0 4 6; do p=/sys/devices/system/cpu/cpu$c/cpuidle; echo "cpu$c: $(for s in $p/state*; do echo -n "$(cat $s/name) use=$(cat $s/usage) ms=$(( $(cat $s/time)/1000 )) rej=$(cat $s/rejected) dis=$(cat $s/disable); "; done)"; done; cat /sys/module/s10e_c2*/parameters/count 2>/dev/null | grep c2 | tr '\n' ';'; echo; }
sw() { for f in /sys/devices/system/cpu/cpu*/cpuidle/state2/disable; do echo $1 > $f; done; }
case ${1:-stat} in
one)	# one little core only, with the memory check on it
	sync; lsmod | grep -q '^s10e_c2 ' && rmmod s10e_c2
	insmod $D/s10e_c2.ko cpus=0x8 || exit 1
	dmesg | tail -2; $D/c2mem 3 2000 5000; $D/c2mem 3 300 40000 1024; st; dmesg | grep -ciE 'BUG|Oops|rcu.*stall|lockup' ;;
all)	sync; if lsmod | grep -q '^s10e_c2 '; then insmod $D/s10e_c2b.ko cpus=0xf7 || exit 1; else insmod $D/s10e_c2.ko cpus=0xff || exit 1; fi
	dmesg | tail -1; for c in 0 1 2 3 4 5 6 7; do $D/c2mem $c 2000 5000 & done; wait
	for c in 0 4 6; do $D/c2mem $c 300 40000 1024 & done; wait; st; dmesg | grep -ciE 'BUG|Oops|rcu.*stall|lockup' ;;
mask)	# C2 on the CPUs of a bit mask, with the memory check on each
	m=${2:?mask}; sync; for k in s10e_c2b s10e_c2; do lsmod | grep -q "^$k " && rmmod $k; done
	echo "c2run mask $m $(date +%T)" > /dev/pmsg0; insmod $D/s10e_c2.ko cpus=$m || exit 1
	sleep 3; dmesg | grep s10e_c2 | tail -30
	for c in 0 1 2 3 4 5 6 7; do [ $(( m >> c & 1 )) = 1 ] && $D/c2mem $c ${3:-1500} 5000 & done; wait
	for c in 0 1 2 3 4 5 6 7; do [ $(( m >> c & 1 )) = 1 ] && $D/c2mem $c 150 40000 1024 & done; wait
	cat /sys/module/s10e_c2/parameters/count | grep c2 | tr '\n' ';'; echo; dmesg | tail -1 ;;
ab)	# power with C2 off and on by turns, 15 s each
	n=${2:-4}; for i in $(seq $n); do sw 1; sleep 2; python3 /home/dev/t/isys.py 15 "c2 off $i"; sw 0; sleep 2; python3 /home/dev/t/isys.py 15 "c2 on  $i"; done ;;
off)	lsmod | grep -q '^s10e_c2 ' && rmmod s10e_c2; cat /sys/devices/system/cpu/cpuidle/current_driver; ls /sys/devices/system/cpu/cpu0/cpuidle/ ;;
stat)	st ;;
esac
