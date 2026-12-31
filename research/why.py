"""why.py <program> <profile> <folder>: what the program says about each file's transforms"""
import json, pathlib, subprocess, sys
d = pathlib.Path(sys.argv[3]); names = sorted(p.name for p in d.iterdir())
p = subprocess.run([str(pathlib.Path(sys.argv[1]).resolve()), "create", "/tmp/why.pkra", *names, "--profile", sys.argv[2], "--deterministic", "--no-security", "--no-verify", "--threads", "4", "--json", "--explain"], cwd=d, stdout=subprocess.PIPE)
j = json.loads(p.stdout)
print("ROW why", sys.argv[1], sys.argv[2], j["archive_bytes"])
for t in j["transforms"][:60]:
    if t["depth"] <= 2: print("ROW why  ", t["depth"], t["item"][-24:], t["method"], t["applied"], t["note"][:330])
for b in j["decisions"]: print("ROW why   block", b["lane"], b["content"][:40], b["raw_size"], b["chosen"], b["stored_cost"])
