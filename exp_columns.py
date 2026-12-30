"""Prototype: what do columns give? Not for the release."""
import re, sys, json, subprocess, time, collections
from pathlib import Path

JSON_VALUE = re.compile(rb'"(?:[^"\\]|\\.)*"|-?\d[\d.eE+-]*|true|false|null|[{}\[\]:,]|[ \t]+', re.S)

def csv_columns(data):
    head = data[:65536]
    best = None
    for d in b',\t;|':
        rows, ok = split_rows(head[:head.rfind(b'\n') + 1], d)
        n = collections.Counter(len(r) for r in rows)
        if not n: continue
        k, c = n.most_common(1)[0]
        if k > 1 and c >= 0.9 * len(rows) and (best is None or k > best[1]): best = (d, k)
    if best is None: return None
    d, k = best
    rows, _ = split_rows(data, d)
    cols = [[] for _ in range(k)]
    odd = []
    for i, r in enumerate(rows):
        if len(r) == k:
            for c, v in zip(cols, r): c.append(v)
        else:
            odd.append(b'%d:' % i + bytes([d]).join(r))
    return b'\n'.join(odd), cols

def split_rows(data, d):
    rows, row, i, n = [], [], 0, len(data)
    plain = re.compile(b'[' + re.escape(bytes([d])) + b'\n]')
    while i < n:
        if data[i] == 34:
            j = i + 1
            while True:
                j = data.find(b'"', j)
                if j < 0: j = n; break
                if data[j + 1:j + 2] == b'"': j += 2; continue
                j += 1; break
            m = plain.search(data, j)
        else:
            m = plain.search(data, i)
        e = m.start() if m else n
        row.append(data[i:e])
        i = e + 1
        if not m or data[e] == 10:
            rows.append(row); row = []
    if row: rows.append(row)
    return rows, True

def json_columns(data):
    templates, ids, cols, order = {}, [], {}, []
    for line in data.split(b'\n'):
        out, path, key, expect_key, pos = [], [], b'', False, 0
        ok = line[:1] == b'{'
        values = []
        if ok:
            stack = []
            while pos < len(line):
                m = JSON_VALUE.match(line, pos)
                if not m: ok = False; break
                t = m.group(); pos = m.end()
                c = t[:1]
                if c in b' \t': out.append(t)
                elif c == b'{': stack.append((b'{', key)); expect_key = True; out.append(t)
                elif c == b'[': stack.append((b'[', key)); expect_key = False; out.append(t)
                elif c in b'}]':
                    if not stack: ok = False; break
                    _, key = stack.pop(); expect_key = False; out.append(t)
                elif c == b',': expect_key = bool(stack) and stack[-1][0] == b'{'; out.append(t)
                elif c == b':': expect_key = False; out.append(t)
                elif expect_key: key = b'/'.join([s[1] for s in stack if s[1]][-1:] + [t]); out.append(t)
                else: values.append((key, t)); out.append(b'\0')
        if not ok: out, values = [line], []
        tpl = b''.join(out)
        ids.append(templates.setdefault(tpl, len(templates)))
        for k, v in values: cols.setdefault(k, []).append(v)
    if len(templates) > 4096 and len(templates) > len(ids) // 8: return None
    head = b'\n'.join(templates) + b'\n' + (bytes(ids) if len(templates) < 256 else b''.join(i.to_bytes(2, 'little') for i in ids))
    return head, list(cols.values())

def number_columns(cols):
    """The columns, but whole numbers that rise or fall slowly as differences."""
    out = []
    for c in cols:
        body = c[1:]
        try:
            v = [int(x) for x in body]
            if any(str(a).encode() != b for a, b in zip(v, body)): raise ValueError
        except ValueError:
            out.append(c); continue
        diff = [v[0]] + [b - a for a, b in zip(v, v[1:])] if v else []
        a, b = sum(len(x) for x in body), sum(len(str(x)) for x in diff)
        out.append([c[0]] + [str(x).encode() for x in diff] if b < 0.7 * a else c)
    return out

def size(packer, folder, profile):
    t = time.time()
    subprocess.run([packer, 'create', '/tmp/x.pkra', folder, '--profile', profile, '--threads', '4', '--overwrite'], check=True, stdout=subprocess.DEVNULL)
    return Path('/tmp/x.pkra').stat().st_size, time.time() - t

def main():
    packer, root = sys.argv[1], Path(sys.argv[2])
    total = collections.Counter()
    for f in sorted(root.iterdir()):
        data = f.read_bytes()
        got = (json_columns if f.suffix in ('.json', '.jsonl', '.ndjson') else csv_columns)(data)
        if got is None: print(f'{f.name}: no table'); continue
        head, cols = got
        variants = {
            'as it is': {f.name: data},
            'columns': {'head': head, 'cols.txt': b''.join(b'\n'.join(c) + b'\n' for c in cols)},
            'differences': {'head': head, 'cols.txt': b''.join(b'\n'.join(c) + b'\n' for c in number_columns(cols))},
        }
        for name, files in variants.items():
            d = Path('/tmp/v'); subprocess.run(['rm', '-rf', str(d)]); d.mkdir()
            for n, b in files.items(): (d / n).write_bytes(b)
            for p in ('Balanced', 'Maximum'):
                s, t = size(packer, str(d), p)
                total[(p, name)] += s
                print(f'{f.name[:34]:34} {len(data):>10} {len(cols):>4} columns {p:8} {name:12} {s:>9} {t:6.1f} s', flush=True)
    for k, v in sorted(total.items()): print('ALL', *k, v)

main()
