"""Temporary: times and sizes of ten updates, 0.8.0 against the branch. Never merged.

exp-quick.py <old program> <new program> <corpora> <corpus> <profile> <changes> <fresh every> <seeds>
"""
import importlib.util, json, os, pathlib, random, shutil, subprocess, sys, time
spec = importlib.util.spec_from_file_location("cu", pathlib.Path(__file__).with_name("check-update.py"))
cu = importlib.util.module_from_spec(spec); sys.modules["cu"] = cu; spec.loader.exec_module(cu)
old, new, corpora, name, profile = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3]), sys.argv[4], sys.argv[5]
changes, every = int(sys.argv[6]), int(sys.argv[7])
seeds = [int(s) for s in sys.argv[8].split(",")]


def run(packer, args, env=None):
    t = time.monotonic()
    r = subprocess.run([packer, *args, "--quiet", "--json"], capture_output=True, text=True, env={**os.environ, **(env or {})})
    assert r.returncode == 0, (args, r.stdout[-500:], r.stderr[-500:])
    return time.monotonic() - t, json.loads(r.stdout)


base = ["--profile", profile, "--threads", "4"]
for seed in seeds:
    g = pathlib.Path("/tmp/quick"); shutil.rmtree(g, ignore_errors=True)
    tree = g / name; shutil.copytree(corpora / name / "data", tree)
    fresh = g / "fresh.pkra"
    creates = sorted(run(new, ["create", str(fresh), str(tree), *base, "--overwrite"])[0] for _ in range(1 if profile != "Balanced" and name != "samba" else 3))
    create = creates[len(creates) // 2]
    chains = {"0.8.0": (old, {}), "branch": (new, {})}
    for c in chains:
        shutil.copy2(fresh, g / f"{c}.pkra")
    files = sorted((p for p in tree.rglob("*") if p.is_file()), key=lambda p: p.relative_to(tree).as_posix())
    rng = random.Random(seed)
    slowest = dict.fromkeys(chains, 0.0); growth = dict.fromkeys(chains, 0.0); against = dict.fromkeys(chains, -1.0); rows = {c: [] for c in chains}
    for step in range(1, 11):
        touched = rng.sample(files, changes)
        for f in touched: cu.mutate_corpus_file(f, step, rng)
        size = {}; report = {}
        for c, (packer, env) in chains.items():
            arc = g / f"{c}.pkra"
            t, r = run(packer, ["update", str(arc), str(tree), *base], env)
            size[c] = arc.stat().st_size; report[c] = (t, r)
            slowest[c] = max(slowest[c], t / create)
            against[c] = max(against[c], size[c] / size["0.8.0"] - 1)
            rows[c].append(f"{t:.2f}s{'F' if r['rebuilt_fresh'] else ''}/{r['blocks_copied']}+{r['blocks_encoded']}")
        t, r = report["branch"]
        if t > 0.3 * create or size["branch"] > 1.003 * size["0.8.0"]:
            print(f"-- seed {seed} step {step}: {t:.2f} s, {size['branch']} against {size['0.8.0']} bytes, dead {r['dead_bytes_kept']} of {r['raw_bytes_kept']}")
            for f in touched: print("     changed", f.relative_to(tree).as_posix(), f.stat().st_size)
            for d in r["decisions"]: print("     block", d["lane"], d["raw_size"], d.get("stored_cost"), d["chosen"], "|", d["reason"][:160], "|", len(d.get("candidates", [])), "candidates")
            for x in r["transforms"]: print("     transform", x["item"], x["method"], x["applied"], x["note"][:120])
        if step % every == 0:
            run(new, ["create", str(fresh), str(tree), *base, "--overwrite"])
            for c in chains:
                ratio = size[c] / fresh.stat().st_size - 1
                growth[c] = max(growth[c], ratio); rows[c][-1] += f"/{100 * ratio:+.2f}%"
    print(f"== {name} {profile} seed {seed}: create {create:.2f} s, {fresh.stat().st_size} bytes at the end", flush=True)
    for c in chains:
        print(f"{c:>9}: slowest {slowest[c]:.2f}x, largest {100 * growth[c]:+.2f}% against new, {100 * against[c]:+.2f}% against 0.8.0 | " + " ".join(rows[c]), flush=True)
    for c in chains:
        run(new, ["verify", str(g / f"{c}.pkra")])
        out = g / "x"; shutil.rmtree(out, ignore_errors=True)
        run(new, ["extract", str(g / f"{c}.pkra"), "--output", str(out)])
        assert subprocess.run(["diff", "-r", str(tree), str(out / name)]).returncode == 0, c
    # 0.8.0 reads what the branch wrote, and updates it.
    arc = g / "branch.pkra"
    run(old, ["verify", str(arc)])
    for f in rng.sample(files, changes): cu.mutate_corpus_file(f, 11, rng)
    run(old, ["update", str(arc), str(tree), *base])
    out = g / "x"; shutil.rmtree(out, ignore_errors=True)
    run(old, ["extract", str(arc), "--output", str(out)])
    assert subprocess.run(["diff", "-r", str(tree), str(out / name)]).returncode == 0, "0.8.0"
    print("0.8.0 verified, updated and extracted the branch's archive", flush=True)
