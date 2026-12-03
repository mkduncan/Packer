#!/usr/bin/env python3
"""Compare two Windows build trees of one revision (Section 27, D-0054, L-031).

Reports, for every COFF object in BUILD_A with a counterpart in BUILD_B,
whether its code and data are identical. Debug sections (.debug$*) and their
checksum (.chks64) are ignored: they record each object's own path. LLVM
bitcode objects (ThinLTO builds, D-0070) are compared as whole files. Objects
of test programs are listed separately; they embed the source-tree path on
purpose (test data locations). Then compares the release executables and
checks that neither contains its build or source directory.

Exit status: 0 when the executables are identical, 1 when they differ.

    python scripts/compare-builds.py build/win-release <other-clone>/build/win-release
"""
import hashlib
import os
import struct
import sys

EXECUTABLES = ("src/packer.exe", "src/packer-gui.exe")


def sections(path):
    d = open(path, "rb").read()
    if d[:4] in (b"BC\xc0\xde", b"\xde\xc0\x17\x0b"):  # LLVM bitcode, raw or wrapped
        return [("bitcode", d, b"")]
    machine, count = struct.unpack_from("<HH", d, 0)
    if machine == 0 and count == 0xFFFF:  # /bigobj header
        count = struct.unpack_from("<I", d, 44)[0]
        table = 56
    else:
        table = 20 + struct.unpack_from("<H", d, 16)[0]
    out = []
    for i in range(count):
        name, _, _, size, raw, relocs, _, nrelocs, _, _ = struct.unpack_from("<8sIIIIIIHHI", d, table + 40 * i)
        name = name.rstrip(b"\0").decode("latin-1")
        if name.startswith(".debug") or name == ".chks64":
            continue
        out.append((name, d[raw:raw + size] if raw else b"", d[relocs:relocs + 10 * nrelocs] if nrelocs else b""))
    return out


def is_test_object(rel):
    parts = rel.replace("\\", "/").split("/")
    return parts[0] == "tests" or any(p.startswith("packer_gtest") for p in parts)


def main(a_root, b_root):
    same = {"shipped": 0, "test": 0}
    differ = {"shipped": [], "test": []}
    for root, _, files in os.walk(a_root):
        for f in files:
            if not f.endswith(".obj"):
                continue
            pa = os.path.join(root, f)
            rel = os.path.relpath(pa, a_root)
            if "CompilerId" in rel:
                continue
            pb = os.path.join(b_root, rel)
            if not os.path.exists(pb):
                continue
            kind = "test" if is_test_object(rel) else "shipped"
            sa, sb = sections(pa), sections(pb)
            if sa == sb:
                same[kind] += 1
                continue
            if len(sa) == len(sb):
                names = sorted({x[0] for x, y in zip(sa, sb) if x != y})
            else:
                names = ["section count %d / %d" % (len(sa), len(sb))]
            differ[kind].append((rel, names))
    for kind in ("shipped", "test"):
        total = same[kind] + len(differ[kind])
        print("%s objects: %d of %d identical" % (kind, same[kind], total))
        for rel, names in differ[kind]:
            print("  differs: %s (%s)" % (rel, ", ".join(names)))

    identical = True
    for exe in EXECUTABLES:
        pa, pb = os.path.join(a_root, exe), os.path.join(b_root, exe)
        if not (os.path.exists(pa) and os.path.exists(pb)):
            print("%s: missing in one tree" % exe)
            identical = False
            continue
        da, db = open(pa, "rb").read(), open(pb, "rb").read()
        ha, hb = hashlib.sha256(da).hexdigest(), hashlib.sha256(db).hexdigest()
        print("%s: %s %s" % (exe, ha[:16], "identical" if ha == hb else "differs from " + hb[:16]))
        identical = identical and ha == hb
        for data, root in ((da, a_root), (db, b_root)):
            for p in {os.path.abspath(root), os.path.dirname(os.path.dirname(os.path.abspath(root)))}:
                for form in (p, p.replace("\\", "/")):
                    for enc in ("utf-8", "utf-16-le"):
                        if form.encode(enc).lower() in data.lower():
                            print("  %s contains the path %s (%s)" % (exe, form, enc))
    return 0 if identical else 1


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
