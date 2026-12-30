import sys, collections
rows=[l.rstrip("\n").split("\t") for l in open(sys.argv[1],encoding="utf-8")]
rows=[(k,n,int(i),int(o),float(t),float(w),float(c),th) for k,n,i,o,t,w,c,th in rows]
end=max(r[4]+r[5] for r in rows)
print(f"== {sys.argv[2]}: {len(rows)} steps, end at {end:.1f} s")
for kind in ("fwd","inv","rinv","enc","dec","guard","opt"):
    a=collections.defaultdict(lambda:[0,0,0,0.0,0.0,0.0])
    for r in rows:
        if r[0]==kind:
            x=a[r[1] if kind!="opt" else r[1].split("|")[0]]; x[0]+=1; x[1]+=r[2]; x[2]+=r[3]; x[3]+=r[5]; x[4]+=r[6]; x[5]=max(x[5],r[5])
    if not a: continue
    print(f"-- {kind}: wall {sum(v[3] for v in a.values()):.1f} s, thread cpu {sum(v[4] for v in a.values()):.1f} s")
    for n,v in sorted(a.items(),key=lambda x:-x[1][3])[:14]:
        print(f"   {n[:70]:70} n={v[0]:<6} in={v[1]/1e6:9.2f} MB out={v[2]/1e6:9.2f} MB wall={v[3]:8.2f} cpu={v[4]:8.2f} max={v[5]:7.2f}")
print("-- blocks over 2 MB or 1 s, in the order of their start")
for r in sorted((r for r in rows if r[0]=="opt" and (r[2]>2_000_000 or r[5]>1)),key=lambda r:r[4])[:90]:
    print(f"   {r[4]:8.2f} -> {r[4]+r[5]:8.2f} ({r[5]:7.2f} s) {r[2]/1e6:8.2f} MB thread {r[7]:5} {r[1][:90]}")
print("-- encodings over 3 s")
for r in sorted((r for r in rows if r[0]=="enc" and r[5]>3),key=lambda r:r[4])[:70]:
    print(f"   {r[4]:8.2f} -> {r[4]+r[5]:8.2f} ({r[5]:7.2f} s, cpu {r[6]:7.2f}) {r[2]/1e6:8.2f} -> {r[3]/1e6:8.3f} MB thread {r[7]:5} {r[1][:90]}")
print("-- guard results")
for r in sorted((r for r in rows if r[0]=="result"),key=lambda r:-abs(r[3]-r[2]))[:120]:
    print(f"   {r[2]:9} as it is, {r[3]:9} in parts {r[1][:900]}")
