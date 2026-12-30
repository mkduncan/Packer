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


def growth(name, profile, seed, div, changes, threads=4, extra=None):
    g = pathlib.Path("/tmp/growth"); shutil.rmtree(g, ignore_errors=True)
    tree = g / name; shutil.copytree(corpora / name / "data", tree)
    arc, fresh = g / "u.pkra", g / "f.pkra"
    base = ["--profile", profile, "--threads", str(threads)]
    create = sorted(run(["create", str(fresh), str(tree), *base, "--overwrite"])[0] for _ in range(3))[1]
    run(["create", str(arc), str(tree), *base])
    files = sorted((p for p in tree.rglob("*") if p.is_file()), key=lambda p: p.relative_to(tree).as_posix())
    rng = random.Random(seed)
    out, worst, biggest, notes = [], 0.0, 0.0, []
    for step in range(1, 11):
        for f in rng.sample(files, changes): cu.mutate_corpus_file(f, step, rng)
        t, r = run(["update", str(arc), str(tree), *base], {"PACKER_EXP": "1", "PACKER_EXP_DIV": str(div), **(extra or {})})
        worst = max(worst, t / create)
        run(["create", str(fresh), str(tree), *base, "--overwrite"])
        ratio = arc.stat().st_size / fresh.stat().st_size; biggest = max(biggest, ratio)
        out.append(f"{t:.2f}s{'F' if r['rebuilt_fresh'] else ''}/{r['blocks_copied']}+{r['blocks_encoded']}/{100 * (ratio - 1):+.2f}%")
        if t / create > 0.25: notes += [f"      step {step}: {n}" for n in r.get("notes", []) if "EXP" in n]
    print(f"{name} {profile} seed {seed} div {div} threads {threads} {extra or str()}: create {create:.2f} s, slowest update {worst:.2f}x, largest {100 * (biggest - 1):+.2f}% | " + " ".join(out), flush=True)
    print(*notes, sep=chr(10), flush=True)


growth("sources", "Balanced", 20260650, 4, 10, 4, {"PACKER_EXP_DICT": "1"})
for div in (4, 6, 8):
    for seed in (20260650, 1, 2, 3, 4):
        growth("sources", "Balanced", seed, div, 10)
for seed in (5, 6, 7, 8, 9):
    growth("sources", "Balanced", seed, 4, 10)
    growth("sources", "Balanced", seed, 6, 10)
growth("sources", "Balanced", 20260650, 4, 10, 1)
growth("sources", "Balanced", 20260650, 4, 10, 2)
for seed in (1, 2):
    growth("mixed", "Balanced", seed, 4, 1)
growth("sources", "Maximum", 20260650, 4, 10)
