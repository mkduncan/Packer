"""kgrid.py PACKER CORPORA CACHE: totals of bench-kinds.py's files for many settings. One line each: G kind | method | settings | bytes."""
import importlib.util, itertools, pathlib, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
spec = importlib.util.spec_from_file_location("bench_kinds", "scripts/bench-kinds.py"); K = importlib.util.module_from_spec(spec); sys.modules["bench_kinds"] = K; spec.loader.exec_module(K)
packer, corpora, cache = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
src = K.Source(corpora, cache)
NUM = ["32-bit integers", "64-bit integers", "32-bit floating-point", "64-bit floating-point"]
LC = [f"lc={a},lp={b},pb={c}" for c in range(5) for a in range(5) for b in range(5 - a)]
jobs = []
with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(4) as pool:
    for k, (kind, (make, *_)) in enumerate(K.KINDS.items()):
        folder = pathlib.Path(tmp) / str(k); folder.mkdir(); files = []
        for name, data in make(src):
            files.append(folder / name); files[-1].write_bytes(data[:8 * K.MIB])
        print("F", kind, "|", " ".join(f"{f.name}:{f.stat().st_size}" for f in files), flush=True)
        todo = []
        for lv in range(1, 8):
            todo += [("kanzi", f"level={lv}", f"content={c}") for c in range(1, 7)]
        if kind in NUM + ["XML", "CSV tables"]:
            todo += [("lzma2", "preset=6", s) for s in LC]
        if kind in NUM + ["Bitmaps, 32 bits", "Bitmaps, 24 bits", "x86 code, 32 bits", "x86 code, 64 bits", "Sound, 16 bits"]:
            for q in (5, 9):
                todo += [("brotli", f"quality={q}", f"mode=0,npostfix={p},ndirect={d << p}") for p in range(4) for d in (0, 2, 4, 15)]
        for q in (10, 11):
            todo += [("brotli", f"quality={q}", f"mode={m}") for m in (0, 2)]
        for n, (codec, level, setting) in enumerate(todo):
            w = folder / f"w{n}"; w.mkdir()
            jobs.append((kind, codec, level, setting, pool.submit(K.pack, packer, files, codec, f"{level},{setting}", w)))
    for kind, codec, level, setting, r in jobs:
        print("G", kind, "|", codec, level, "|", setting, "|", r.result()[0], flush=True)
