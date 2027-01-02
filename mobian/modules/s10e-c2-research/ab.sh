#!/bin/bash
# ab.sh N SECONDS: the phone's power at rest with C2 on cores 2-7 and with the kernel's WFI-only idle, by turns
D=/home/dev/t/c2; n=${1:-2}; s=${2:-20}
on() { insmod $D/s10e_c2.ko cpus=0xfc talk=0 start_off=1 guard_timer=0 guard_apm=0 gate_on=0 fix_hash=1 || exit 1; for c in 2 3 4 5 6 7; do echo 0 > /sys/devices/system/cpu/cpu$c/cpuidle/state2/disable; done; }
off() { lsmod | grep -q '^s10e_c2 ' && rmmod s10e_c2; }
for i in $(seq $n); do
	off; sleep 3; python3 /home/dev/t/isys.py $s "WFI only   $i"
	on; sleep 3; python3 /home/dev/t/isys.py $s "C2 cores 2-7 $i"; grep -E "wrong|another" /sys/module/s10e_c2/parameters/count | tr '\n' ';'; echo
done
