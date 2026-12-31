"""exp-coverage.py <build folder> <rounds>: `verify` and `extract` with little memory, many times.

Every run has to end with exit code 5 at 12 MiB and above, and leave no temporary file.
"""
import collections
import pathlib
import shutil
import subprocess
import sys
import tempfile

build = pathlib.Path(sys.argv[1]).resolve()
rounds = int(sys.argv[2])
packer = next(build.rglob("packer.exe"))
tool = next(build.rglob("packer_testtool.exe"))
work = pathlib.Path(tempfile.mkdtemp())


def run(*args):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, errors="replace")


for args in ([tool, "corpus", work / "corpus", "--tier", "fast"],
             [packer, "create", work / "m.pkra", work / "corpus", "--profile", "Maximum", "--quiet"],
             [packer, "verify", work / "m.pkra", "--quiet"]):
    r = run(*args)
    if r.returncode != 0:
        sys.exit(f"{args}: {r.returncode}\n{r.stdout}{r.stderr}")
wrong = 0
for mib in (9, 10, 11, 12, 14, 25):
    for what in ("verify", "extract"):
        codes = collections.Counter()
        for n in range(rounds):
            out = work / "x"
            extra = ["--output", out, "--links", "restore"] if what == "extract" else []
            r = run(tool, "memcap", mib, packer, what, work / "m.pkra", *extra, "--quiet")
            codes[r.returncode] += 1
            if out.exists():
                left = list(out.rglob("*.packer-tmp*"))
                wrong += bool(left)
                shutil.rmtree(out, ignore_errors=True)
        print(f"{build.name}: {mib} MiB, {what}: exit codes {dict(codes)}", flush=True)
        if mib >= 12:
            wrong += rounds - codes[5]
shutil.rmtree(work, ignore_errors=True)
print(f"{build.name}: {wrong} wrong")
sys.exit(wrong != 0)
