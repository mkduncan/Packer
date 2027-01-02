import json, pathlib, sys
pre = sys.argv[1]
def duel(n, corpora, *v): return f"python3 exp/duel.py {n} {corpora} " + " ".join(f"'{x}'" for x in v)
def pair(profile): return f"pre=packer-pre|{profile}", f"new=packer-new|{profile}"
base = lambda profile: f"base=packer-0.9.0|{profile}"
nine = "logs,sources,tables,binaries,enwik8,silesia,mixed,docs-office,public-text"
J = [
 ("old", "enwik8 silesia public-text binaries logs mixed sources wav-cc0 tables gif-docs base64-text", "", [duel(5, "enwik8,silesia,public-text,binaries,logs,mixed,sources,wav-cc0,tables,gif-docs,base64-text", base("Balanced"), *pair("Balanced"))]),
 ("office", "office docs-office jar pdf mail sqlite tar-xz iso game-data", "", [duel(9, "docs-office,jar,tar-xz", *pair("Balanced")), duel(3, "office,pdf,mail,sqlite,iso,game-data", *pair("Balanced"))]),
 ("photo", "", "photo apk", [duel(5, "photo,apk", *pair("Balanced"))]),
 ("max", "enwik8 silesia public-text binaries logs mixed sources wav-cc0", "", [duel(3, "enwik8,silesia,public-text,binaries,logs,mixed,sources,wav-cc0", *pair("Maximum"))]),
 ("max2", "tables gif-docs base64-text docs-office jar pdf mail sqlite tar-xz iso game-data office", "", [duel(3, "tables,docs-office,jar,pdf,mail,sqlite,tar-xz,iso,gif-docs", *pair("Maximum")), duel(2, "base64-text,office,game-data", *pair("Maximum"))]),
 ("fast", nine.replace(",", " "), "", [duel(15, nine, base("Quick"), *pair("Quick")), duel(15, nine, base("Fast Extraction"), *pair("Fast Extraction"))]),
 ("extreme", "mixed sources tables wav-cc0", "", [duel(1, "mixed,sources,tables,wav-cc0", *pair("Extreme"))]),
]
plan = {"refs": ["pre=" + pre], "san": [{"preset": "linux-tsan", "test": "linux-tsan-full", "filter": "SearchAhead|Decompos|Engine|Codec|Optimizer|Rebuild|Similar|Extract|Update|Memory|Grown|Png|Wav|Jxl|Old|Lzma|Archive|Kanzi|Content"},
 {"preset": "linux-asan-ubsan", "test": "linux-asan-ubsan-full", "filter": "."}],
 "jobs": [{"name": n, "corpora": c, "kinds": k, "run": "; ".join(r)} for n, c, k, r in J]}
pathlib.Path(__file__).with_name("plan.json").write_text(json.dumps(plan, indent=1) + "\n", encoding="utf-8", newline="\n")
