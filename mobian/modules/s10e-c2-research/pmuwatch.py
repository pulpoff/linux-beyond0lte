#!/usr/bin/python3
# pmuwatch.py SECONDS: every 50 ms the power unit's view of each core, to /dev/pmsg0 (kept across a reset) when it changes
# or a core has been "off" for more than 2 s. Pinned to CPU0.
import mmap,os,struct,sys,time
os.sched_setaffinity(0,{0})
f=os.open("/dev/mem",os.O_RDONLY|os.O_SYNC)
m=mmap.mmap(f,0x4000,mmap.MAP_SHARED,mmap.PROT_READ,offset=0x15860000)
g=mmap.mmap(f,0x1000,mmap.MAP_SHARED,mmap.PROT_READ,offset=0x15870000)
rd=lambda mm,o:struct.unpack("<I",mm[o:o+4])[0]
base=[0x1000,0x1080,0x1100,0x1180,0x1300,0x1380,0x1500,0x1580]
out=os.open("/dev/pmsg0",os.O_WRONLY)
def say(s): os.write(out,("pmuwatch %.2f %s\n"%(time.monotonic(),s)).encode())
say("start")
off=[0.0]*8; told=[0.0]*8; t0=time.monotonic()
while time.monotonic()-t0<float(sys.argv[1]):
    now=time.monotonic()
    for c in range(8):
        st=rd(m,base[c]+4)&1
        if st: off[c]=0.0; continue
        if not off[c]: off[c]=now
        if now-off[c]>2 and now-told[c]>1:
            told[c]=now
            say("cpu%d off %.1fs: STATES %x INT_IN %x INT_EN %x INFORM %x GRP1 en %08x pend %08x GRP2 en %08x pend %08x cl0non %x cl2non %x"%(c,now-off[c],rd(m,base[c]+8),rd(m,base[c]+0x40),rd(m,base[c]+0x44),rd(m,0x860+4*c),rd(g,0x100),rd(g,0x108),rd(g,0x200),rd(g,0x208),rd(m,0x1204),rd(m,0x1604)))
    time.sleep(0.05)
say("end")
