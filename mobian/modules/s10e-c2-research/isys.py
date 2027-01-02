#!/usr/bin/python3
# isys.py SECONDS [LABEL]: what the whole phone draws (the charger chip's system current x system voltage), also on a charger
import sys,time,glob
h=[d for d in glob.glob('/sys/class/hwmon/hwmon*') if open(d+'/name').read().strip()=='max77705'][0]
r=lambda f:int(open(h+'/'+f).read())
def cpu():
    v=[int(x) for x in open('/proc/stat').readline().split()[1:9]]; return sum(v),v[3]+v[4]
T=float(sys.argv[1]); lab=sys.argv[2] if len(sys.argv)>2 else ''
t0=time.time(); c0=cpu(); P=[]; I=[]; seen=set()
while time.time()-t0<T:
    i=r('curr2_input'); v=r('in1_input'); P.append(i*v/1e3); I.append(i); seen.add(i); time.sleep(0.25)
c1=cpu(); busy=100*(1-(c1[1]-c0[1])/max(1,c1[0]-c0[0]))
P.sort(); n=len(P)
tz=max(int(open(z).read()) for z in glob.glob('/sys/class/thermal/thermal_zone[1-5]/temp'))/1000
print('%-22s %4.0f mW mean  %4.0f median  %4.0f..%4.0f  (%d samples, %d distinct)  %3.0f mA  cpu %4.1f%%  %2.0f C  online %s'%(lab,sum(P)/n,P[n//2],P[n//10],P[-1-n//10],n,len(seen),sum(I)/n,busy,tz,open('/sys/devices/system/cpu/online').read().strip()))
