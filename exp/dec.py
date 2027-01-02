"""dec.py <corpus>: how two builds cut and pack a corpus at Balanced: each block with its lane, size, and method"""
import json, pathlib, subprocess, sys
d = pathlib.Path("/tmp/corpora") / sys.argv[1] / "data"
if not d.is_dir(): d = d.parent
names = sorted(p.name for p in d.iterdir() if p.name != "manifest.json")
for b in ("nogrow", "new"):
    p = subprocess.run([str(pathlib.Path("stage").resolve() / f"packer-{b}"), "create", f"/tmp/{b}.pkra", *names, "--profile", "Balanced", "--deterministic", "--no-security", "--json"], cwd=d, capture_output=True, text=True)
    try: j = json.loads(p.stdout)
    except Exception: print(b, p.returncode, p.stdout[-400:], p.stderr[-400:]); continue
    print("==", b, pathlib.Path(f"/tmp/{b}.pkra").stat().st_size, [k for k in j][:30])
    for x in j.get("decisions", j.get("blocks", [])) if isinstance(j.get("decisions", j.get("blocks", [])), list) else []:
        print(b, x.get("block"), x.get("lane"), x.get("raw_size"), x.get("stored_cost"), x.get("chosen"), "|", x.get("content"))
