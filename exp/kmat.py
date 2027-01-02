"""kmat.py <chain,chain,..> <file prefix>...: change in % against the level for each level."""
import sys, collections
t=collections.defaultdict(dict)
for l in open(__import__('os').environ.get('ROWS','kinds/rowsk/rows.txt')):
    p=l.split()
    if p[0]=='K' and p[3]!='FAIL':
        lv,ch=p[2].split(':'); t[p[1]][(int(lv),ch)]=int(p[3])
chains=sys.argv[1].split(',')
for f in sorted(t):
    if not f.startswith(tuple(sys.argv[2:])): continue
    for c in chains:
        r=[]
        for lv in range(1,8):
            g=t[f].get((lv,'level')); v=t[f].get((lv,c if c.endswith('BWT') else c+'+tail'))
            r.append(f"{100*(v/g-1):+7.2f}" if g and v else "      -")
        print(f"{f:14}{c:15}"+' '.join(r))
