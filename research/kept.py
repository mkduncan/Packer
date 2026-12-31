"""kept.py <program> <profile> <folder>: how often the guard keeps a file closed, with its two estimates, and what the blocks became"""
import json, pathlib, re, subprocess, sys, collections
d = pathlib.Path(sys.argv[3]); names = sorted(p.name for p in d.iterdir())
pathlib.Path("/tmp/why.pkra").unlink(missing_ok=True)
p = subprocess.run([str(pathlib.Path(sys.argv[1]).resolve()), "create", "/tmp/why.pkra", *names, "--profile", sys.argv[2], "--deterministic", "--no-security", "--no-verify", "--threads", "4", "--json", "--explain"], cwd=d, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
j = json.loads(p.stdout); no = {}; yes = set()
for t in j["transforms"]:
    m = re.search(r"not kept: its parts would take about (\d+) bytes, the stream as it is about (\d+)", t["note"])
    if m: no[t["item"]] = (int(m[1]), int(m[2]))
    elif t["applied"]: yes.add(t["item"])
print("ROW kept", sys.argv[1][-12:], sys.argv[2], d.name, j["archive_bytes"], "opened", len(yes), "closed by the guard", len(no), "estimates", sum(a for a, _ in no.values()), sum(b for _, b in no.values()))
for n, (a, b) in sorted(no.items(), key=lambda x: -x[1][1])[:6]: print("ROW kept   ", n[-40:], "parts", a, "as it is", b)
g = collections.defaultdict(lambda: [0, 0, 0])
for b in j["decisions"]:
    q = g[b["lane"], b["chosen"]]; q[0] += 1; q[1] += b["raw_size"]; q[2] += b["stored_cost"]
for (l, c), (n, r, s) in sorted(g.items()): print("ROW kept   ", l, c, n, "blocks", r, "->", s)
