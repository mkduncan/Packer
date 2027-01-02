"""kagg.py <rows> <chain,...> <prefix,prefix>...: for each group of files the change of the sum and how many files get better/worse."""
import sys, collections
t=collections.defaultdict(dict)
for l in open(sys.argv[1]):
    p=l.split()
    if p[0]=='K' and p[3]!='FAIL':
        lv,ch=p[2].split(':'); t[p[1]][(int(lv),ch)]=int(p[3])
for g in sys.argv[3:]:
    fs=[f for f in sorted(t) if f.startswith(tuple(g.split(',')))]
    print(g,len(fs),'files')
    for c in sys.argv[2].split(','):
        r=[]
        for lv in range(1,8):
            k=c if c.endswith('BWT') else c+'+tail'
            a=[(t[f][(lv,'level')],t[f][(lv,k)]) for f in fs if (lv,k) in t[f] and (lv,'level') in t[f]]
            if not a: r.append('      -      '); continue
            s=100*(sum(x[1] for x in a)/sum(x[0] for x in a)-1)
            r.append(f"{s:+7.2f} {sum(x[1]<x[0]*.999 for x in a)}/{sum(x[1]>x[0]*1.001 for x in a)}")
        print(f"  {c:18}"+'  '.join(r))
