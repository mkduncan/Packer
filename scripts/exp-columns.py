"""Temporary: which files of `silesia` grow through column-split at Maximum. Never merged.

exp-columns.py <program> <corpora>
"""
import json, pathlib, subprocess, sys
packer, data = sys.argv[1], pathlib.Path(sys.argv[2]) / "silesia" / "data"


def create(source, *options):
    out = pathlib.Path("/tmp/c.pkra")
    r = subprocess.run([packer, "create", str(out), str(source), "--profile", "Maximum", "--threads", "4", "--overwrite", "--quiet", "--json", *options],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-500:]
    return out.stat().st_size, json.loads(r.stdout)


OFF = ["--set", "transforms.column-split=false"]
for f in sorted(p for p in data.rglob("*") if p.is_file()):
    on, rep = create(f)
    used = [t for t in rep["transforms"] if t["method"] in ("column-split", "container-split")]
    line = f"{f.name}: {f.stat().st_size} -> {on}"
    if used:
        off, rep_off = create(f, *OFF)
        line += f", without column-split {off} ({on - off:+d})"
    print(line, flush=True)
    for t in used:
        print("   ", json.dumps(t), flush=True)
    if used:
        for name, x in (("with", rep), ("without", rep_off)):
            for d in x["block_decisions"] if "block_decisions" in x else x.get("decisions", []):
                print("   ", name, d.get("raw_size"), d.get("stored_cost"), d.get("lane"), d.get("chosen"), flush=True)
on, _ = create(data)
off, _ = create(data, *OFF)
print(f"all: {on}, without column-split {off} ({on - off:+d})", flush=True)
