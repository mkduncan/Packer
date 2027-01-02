"""mkplan4.py: the last run of the experiment branch: the same archive with any number of threads, the source ZIP files, the sanitizers."""
import json, pathlib
def duel(n, corpora, *v): return f"python3 exp/duel.py {n} {corpora} " + " ".join(f"'{x}'" for x in v)
def threads(profile, *t): return [f"t{n}=packer-new|{profile}||t{n}" for n in t]
old = "enwik8 silesia public-text binaries logs mixed sources wav-cc0 tables gif-docs docs-office"
new = "jar pdf mail sqlite tar-xz iso"
J = [
 ("same", old, [duel(1, old.replace(" ", ","), *threads("Balanced", 1, 2, 8)), duel(1, old.replace(" ", ","), *threads("Maximum", 1, 2, 8))]),
 ("same2", new + " game-data office base64-text", [duel(1, (new + " game-data office base64-text").replace(" ", ","), *threads("Balanced", 1, 2, 8)),
   duel(1, new.replace(" ", ","), *threads("Maximum", 1, 2, 8)), duel(1, "office,game-data,base64-text", *threads("Maximum", 2, 8))]),
 ("srczip", "", ["bash exp/srczip.sh", duel(3, "srczip", "base=packer-0.9.0|Balanced", "new=packer-new|Balanced"), duel(3, "srczip", "base=packer-0.9.0|Maximum", "new=packer-new|Maximum")]),
]
plan = {"refs": [], "san": [{"preset": "linux-tsan", "test": "linux-tsan-full", "filter": "SearchAhead|Decompos|Engine|Codec|Optimizer|Rebuild|Similar|Extract|Update|Memory|Grown|Png|Wav|Jxl|Old|Lzma|Archive|Kanzi|Content"},
 {"preset": "linux-asan-ubsan", "test": "linux-asan-ubsan-full", "filter": "."}],
 "jobs": [{"name": n, "corpora": c, "kinds": "", "run": "; ".join(r)} for n, c, r in J]}
pathlib.Path(__file__).with_name("plan.json").write_text(json.dumps(plan, indent=1) + "\n", encoding="utf-8", newline="\n")
