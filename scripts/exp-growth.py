"""Temporary: times and sizes of ten updates with several rules. Never merged."""
import importlib.util, json, os, pathlib, random, shutil, subprocess, sys, time
spec = importlib.util.spec_from_file_location("cu", pathlib.Path(__file__).with_name("check-update.py"))
cu = importlib.util.module_from_spec(spec); sys.modules["cu"] = cu; spec.loader.exec_module(cu)
packer = sys.argv[1]; corpora = pathlib.Path(sys.argv[2])


def run(args, env=None):
    t = time.monotonic()
    r = subprocess.run([packer, *args, "--quiet", "--json"], capture_output=True, text=True, env={**os.environ, **(env or {})})
    assert r.returncode == 0, (args, r.stdout[-500:], r.stderr[-500:])
    return time.monotonic() - t, json.loads(r.stdout)


def growth(name, profile, seed, soft, changes, show):
    g = pathlib.Path("/tmp/growth"); shutil.rmtree(g, ignore_errors=True)
    tree = g / name; shutil.copytree(corpora / name / "data", tree)
    arc, fresh = g / "u.pkra", g / "f.pkra"
    base = ["--profile", profile]
    create = sorted(run(["create", str(fresh), str(tree), *base, "--overwrite"])[0] for _ in range(3))[1]
    run(["create", str(arc), str(tree), *base])
    files = sorted((p for p in tree.rglob("*") if p.is_file()), key=lambda p: p.relative_to(tree).as_posix())
    rng = random.Random(seed)
    env = {"PACKER_EXP": "1"}
    if soft: env["PACKER_EXP_SOFT"] = str(soft)
    out, worst, biggest = [], 0.0, 0.0
    for step in range(1, 11):
        for f in rng.sample(files, changes): cu.mutate_corpus_file(f, step, rng)
        t, r = run(["update", str(arc), str(tree), *base], env)
        fresh_s = 0
        worst = max(worst, t / create)
        run(["create", str(fresh), str(tree), *base, "--overwrite"])
        fresh_s = fresh.stat().st_size
        ratio = arc.stat().st_size / fresh_s; biggest = max(biggest, ratio)
        out.append(f"{t:.2f}s{'F' if r['rebuilt_fresh'] else ''}/{r['blocks_copied']}+{r['blocks_encoded']}/{100 * (ratio - 1):+.2f}%")
        if show:
            for n in r.get("notes", []):
                if "EXP" in n: print("     ", step, n)
    print(f"{name} {profile} seed {seed} soft {soft}: create {create:.2f} s, slowest update {worst:.2f}x, largest {100 * (biggest - 1):+.2f}% | " + " ".join(out), flush=True)


for soft in (0, 10, 15, 20, 25):
    for seed in (20260650, 1, 2):
        growth("sources", "Balanced", seed, soft, 10, seed == 20260650 and soft in (0, 20))
