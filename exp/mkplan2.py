import json, pathlib
pre = "54df035187179a449d77cb50dc5451633623d70f"
def duel(n, corpora, *v): return f"python3 exp/duel.py {n} {corpora} " + " ".join(f"'{x}'" for x in v)
def pair(profile): return f"pre=packer-pre|{profile}", f"new=packer-new|{profile}"
M = pair("Maximum")
J = [
 ("max", "mixed sources mail binaries silesia public-text logs wav-cc0 enwik8", [duel(9, "mixed,sources,mail,public-text", *M), duel(7, "binaries", *M), duel(5, "silesia,logs,wav-cc0,enwik8", *M)]),
 ("max2", "tables docs-office jar pdf sqlite tar-xz iso gif-docs office game-data base64-text", [duel(5, "tables,docs-office,jar,sqlite,tar-xz", *M), duel(3, "pdf,iso,gif-docs,office,game-data", *M), duel(2, "base64-text", *M)]),
 ("extreme", "public-text mixed wav-cc0", [duel(1, "public-text,mixed,wav-cc0", *pair("Extreme"))]),
]
plan = {"refs": ["pre=" + pre], "san": [], "jobs": [{"name": n, "corpora": c, "kinds": "", "run": "; ".join(r)} for n, c, r in J]}
pathlib.Path(__file__).with_name("plan.json").write_text(json.dumps(plan, indent=1) + "\n", encoding="utf-8", newline="\n")
