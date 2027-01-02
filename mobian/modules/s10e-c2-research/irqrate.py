#!/usr/bin/python3
# irqrate.py SECONDS: which interrupts wake the phone at rest, per second, with the CPU that takes them
import sys,time
def rd():
    d={}
    for l in open('/proc/interrupts').read().splitlines()[1:]:
        p=l.split()
        n=[]
        for x in p[1:9]:
            if x.isdigit(): n.append(int(x))
            else: break
        d[p[0]+' '+' '.join(p[len(n)+1:])[-44:]]=n
    return d
T=float(sys.argv[1]); a=rd(); time.sleep(T); b=rd()
rows=[]
for k in b:
    da=[y-x for x,y in zip(a.get(k,[0]*len(b[k])),b[k])]
    if sum(da)>0: rows.append((sum(da)/T,k,da))
rows.sort(reverse=True)
print('total %.0f/s; cpu0 %.0f/s'%(sum(r[0] for r in rows),sum(r[2][0] for r in rows if r[2])/T))
for r,k,da in rows[:16]: print('%7.1f/s  %-50s %s'%(r,k,' '.join('%d'%x for x in da)))
