"""sum.py <rows>: for each file and method the general setting, the best ones, and how the named candidates do"""
import collections, sys
L, B, K = (collections.defaultdict(dict) for _ in range(3))
for l in open(sys.argv[1]):
    p = l.split()
    if not p: continue
    if p[0] == "L" and int(p[5]): L[p[1], p[2], p[3]][p[4]] = int(p[5])
    if p[0] == "B" and int(p[4]): B[p[1], p[2]][p[3]] = int(p[4])
    if p[0] == "K" and p[3] != "FAIL": lv, c = p[2].split(":"); K[p[1], lv][c] = int(p[3])
def show(tag, d, gen, named=()):
    for k in sorted(d):
        v = d[k]; g = v.get(gen)
        if not g: print(tag, *k, "no general"); continue
        pc = lambda s: f"{100.0 * (v[s] - g) / g:+.2f}%"
        best = sorted(v, key=v.get)[:5]
        print(tag, *k, g, "| best", " ".join(f"{s} {pc(s)}" for s in best), "| named", " ".join(f"{s} {pc(s)}" for s in named if s in v))
show("L", L, "3/0/2", ("3/0/0", "4/0/0", "3/0/1", "3/1/1", "2/2/2", "0/4/2", "0/2/2", "1/2/2", "0/3/3", "1/3/3", "3/0/3"))
show("B", B, "mode0", ("mode1", "mode2", "1/2", "1/24", "2/0", "2/4", "3/0"))
show("K", K, "level", ("TEXT+tail","EXE+tail","MM+tail","DNA+tail","PACK+tail","RLT+tail","none+tail"))
