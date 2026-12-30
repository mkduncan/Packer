import base64, hashlib, lzma, re, sys
run = re.compile(rb'(?:[A-Za-z0-9+/]{40,}={0,2}\r?\n)+(?:[A-Za-z0-9+/]+={0,2}\r?\n)?')
F = [{'id': lzma.FILTER_LZMA2, 'preset': 6, 'dict_size': 1 << 26}]
def x(b): return len(lzma.compress(b, lzma.FORMAT_RAW, filters=F))
for f in sys.argv[1:]:
    d = open(f, 'rb').read()
    print('==', f.split('/')[-1], len(d), 'whole xz', x(d))
    seen = {}; un = []; text = []; at = 0
    for m in run.finditer(d):
        text.append(d[at:m.start()]); at = m.end()
        t = re.sub(rb'[\r\n]', b'', m.group())
        t = t[:len(t) // 4 * 4]
        try: r = base64.b64decode(t)
        except Exception as e: print('bad', e); continue
        h = hashlib.sha256(r).hexdigest()[:8]
        lines = sorted({len(l) for l in m.group().split(b'\n')[:-2]})
        print(f'  at {m.start():9} {len(r):9} bytes {h} {"again" if h in seen else "     "} {r[:12]!r} lines {lines[:4]} last {t[-4:]!r}')
        if h not in seen: seen[h] = 1; un.append(r)
    text.append(d[at:])
    print('unique', len(un), 'raw', sum(map(len, un)), 'xz of each', sum(min(len(u), x(u)) for u in un), 'xz together', x(b''.join(un)), 'text', len(b''.join(text)), x(b''.join(text)))
