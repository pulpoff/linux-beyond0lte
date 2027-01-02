#!/usr/bin/python3
# apmwatch.py SECONDS: when the power controller stays inside one sequence for over 300 ms, copy its whole memory
# (with its own activity log) to /home/dev/t/c2/apm-stall.bin and sync, so it is there after the reset. Pinned to CPU0.
import mmap,os,struct,sys,time
os.sched_setaffinity(0,{0})
f=os.open("/dev/mem",os.O_RDONLY|os.O_SYNC)
m=mmap.mmap(f,0x2d000,mmap.MAP_SHARED,mmap.PROT_READ,offset=0x0203c000)
rd=lambda o:struct.unpack("<I",m[o:o+4])[0]
D=0xfc00                      # flexpmu-dbg inside the mapping (0x204bc00 - 0x203c000)
out=os.open("/dev/pmsg0",os.O_WRONLY)
busy=0; t0=time.monotonic(); n=0
while time.monotonic()-t0<float(sys.argv[1]):
    seq=rd(D+0x38); step=rd(D+0x3c)
    if seq and step!=0x21444e45: busy+=1
    else: busy=0
    if busy>=15:
        snap=m[:]
        p="/home/dev/t/c2/apm-stall%d.bin"%n
        fd=os.open(p,os.O_WRONLY|os.O_CREAT|os.O_TRUNC,0o644); os.write(fd,snap); os.fsync(fd); os.close(fd)
        os.write(out,("apmwatch: stall, seq %x step %x, saved %s\n"%(seq,step,p)).encode())
        n+=1; busy=-100
        if n>=2: break
    time.sleep(0.02)
