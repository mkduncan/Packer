import gzip, hashlib, json, subprocess, sys, urllib.request
FIVE = "https://raw.githubusercontent.com/fivethirtyeight/data/4c1ff5e3aef1816ae04af63218015066e186c147/"
URLS = [FIVE + f for f in ("most-common-name/surnames.csv", "mlb-quasi-win-shares/quasi_winshares.csv", "nba-elo/nbaallelo.csv", "pollster-ratings/raw_polls.csv",
                           "reluctant-trump/february_2018_rawdata.csv", "urbanization-index/urbanization-census-tract.csv")]
URLS += ["https://raw.githubusercontent.com/datasets/world-cities/9e0e56d9ee26f21ff46684f87061b82ee9b2a68c/data/world-cities.csv",
         "https://raw.githubusercontent.com/apache/druid/24f2e8ba26a1577137a6a7ca42f11d3a1fbfd6a5/examples/quickstart/tutorial/wikiticker-2015-09-12-sampled.json.gz"]
files = []
for u in URLS:
    data = urllib.request.urlopen(u, timeout=120).read()
    name = u.rsplit("/", 1)[1]
    e = {"name": name.removesuffix(".gz"), "url": u, "sha256": hashlib.sha256(data).hexdigest()}
    size = len(data)
    if name.endswith(".gz"):
        size = len(gzip.decompress(data))
        e["gunzip"] = True
    print(name, len(data), size, flush=True)
    files.append(e)
print("FILES " + json.dumps(files), flush=True)
p = "scripts/bench-corpora.json"
d = json.load(open(p, encoding="utf-8"))
d["corpora"]["tables"] = {"optional": True, "description": "t", "license": "t", "source": "t", "kind": "files", "files": files, "expected_tree_sha256": "0" * 64}
json.dump(d, open(p, "w", encoding="utf-8"))
sys.exit(subprocess.call([sys.executable, "scripts/bench-corpus.py", "--out", "/tmp/corpora", "--only", "tables", "--print-hashes"]))
