"""lmat.py <rows> [prefix...]: for each file and filter the best settings against 3/0/2, and the ones named."""
import sys, collections
t=collections.defaultdict(dict)
for l in open(sys.argv[1]):
    p=l.split()
    if p and p[0]=='L' and len(p)==6: t[(p[1],p[2])][p[4]]=int(p[5])
N=['3/0/2','4/0/0','3/0/0','3/0/1','4/0/2','2/2/2','1/2/2','1/1/1','2/1/1','3/1/1','1/3/3','0/2/2','0/4/4']
print(f"{'':24}{'3/0/2':>9} "+' '.join(f"{n:>6}" for n in N[1:]),' best')
for k in sorted(t):
    if sys.argv[2:] and not k[0].startswith(tuple(sys.argv[2:])): continue
    d=t[k]; g=d.get('3/0/2')
    if not g: continue
    b=sorted(d.items(), key=lambda x:x[1])[:4]
    print(f"{k[0]+' '+k[1]:24}{g:9} "+' '.join(f"{100*(d[n]/g-1):+6.2f}" if n in d else '     -' for n in N[1:])+'  '+' '.join(f"{n}{100*(v/g-1):+.2f}" for n,v in b))
