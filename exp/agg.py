"""agg.py: totals over the files of a kind, for LZMA (L), Kanzi chains (K) and Brotli (B)."""
import sys, collections, glob
K={"int4":("i32",),"int8":("i64",),"f32":("f32",),"f64":("f64",),"bmp24":("bmp24",),"bmp32":("bmp32",),"wav16":("wav16",),"wav24":("wav24",),
   "ttf":("ttf",),"otf":("otf",),"font":("ttf","otf"),"csv":("tab-n","tab-q","tab-r","tab-s","tab-u"),"xml":("text-xml",),"x86":("x86","elf-i386"),"x64":("x64","win-x64"),
   "arm":("elf-arm",),"thumb":("elf-thumb",),"ppc":("elf-ppc",),"sparc":("elf-sparc",),"riscv":("elf-riscv",),"ia64":("elf-ia64",),"dna":("dna",),"utf16":("utf16",),"c":("source-c",),"en":("text-en",),"html":("text-html",)}
L=collections.defaultdict(dict); C=collections.defaultdict(dict); B=collections.defaultdict(dict)
for f in glob.glob("rows*/rows.txt"):
    for l in open(f):
        p=l.split()
        if not p or "FAIL" in p: continue
        if p[0]=="L" and len(p)==6: L[(p[1],p[2],p[3])][p[4]]=int(p[5])
        elif p[0]=="K" and len(p)>=4 and p[3].isdigit():
            lv,ch=p[2].split(":"); C[(p[1],int(lv))][ch]=int(p[3])
        elif p[0]=="B" and p[-1].isdigit(): B[(p[1],p[2])][" ".join(p[3:-1])]=int(p[-1])
def best(D,keys,gen,n):
    ks=[k for k in D if keys(k)]
    if not ks: return None
    common=set.intersection(*(set(D[k]) for k in ks))
    if gen not in common: return None
    g=sum(D[k][gen] for k in ks)
    r=sorted((sum(D[k][c] for k in ks),c) for c in common)
    return len(ks),g,[(c,round(100*(v/g-1),2)) for v,c in r[:n]]
def isin(name,ps): return name.startswith(ps)
what=sys.argv[1]; kinds=sys.argv[2].split(",")
for k in kinds:
    ps=K[k]
    if what=="L":
        for pre in sorted({x[2] for x in L}):
            for fl in sorted({x[1] for x in L if isin(x[0],ps)}):
                print(k,fl,pre,best(L,lambda x:isin(x[0],ps) and x[2]==pre and x[1]==fl and "+" not in x[0],"3/0/2",7))
    if what=="K":
        for lv in range(1,8):
            print(k,lv,best(C,lambda x:isin(x[0],ps) and x[1]==lv and "+" not in x[0],"level",6))
    if what=="B":
        for q in sorted({x[1] for x in B}):
            r=best(B,lambda x:isin(x[0],ps) and x[1]==q,(sys.argv[3] if len(sys.argv)>3 else "0/0/0"),6); print(k,q,r)
