# Temporary: prints the measured candidates of each block (0.9.0).
import json
import sys

report = json.load(open(sys.argv[1], encoding="utf-8"))


def blocks(x):
    if isinstance(x, dict):
        if "candidates" in x and "raw_size" in x:
            yield x
        else:
            for v in x.values():
                yield from blocks(v)
    elif isinstance(x, list):
        for v in x:
            yield from blocks(v)


for b in blocks(report):
    if b["raw_size"] < 2000000:
        continue
    print("BLOCK", b["raw_size"], b["lane"], b["content"], "->", b["chosen"])
    for c in b["candidates"]:
        if c.get("payload_bytes") and c.get("sample_bytes"):
            guess = b["raw_size"] * c["sample_compressed_bytes"] / c["sample_bytes"]
            print("  ", c["method"], c["sample_bytes"], c["sample_compressed_bytes"], c["payload_bytes"],
                  round(c["payload_bytes"] / guess, 3), c["score"])
