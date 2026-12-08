
import sys, collections
for p in sys.argv[1:]:
    d = open(p,'rb').read(); parts = d.split(b'\n', 3)
    w, h = map(int, parts[1].split()); px = parts[3]
    print('==', p)
    bands = []
    for y0 in range(0, h, 6):
        c = collections.Counter(); n = 0
        for y in range(y0, min(h, y0+6)):
            row = px[y*w*3:(y+1)*w*3]
            for x in range(0, 72):
                k = row[x*3:x*3+3]
                if k[0]+k[1]+k[2] > 90: c[k] += 1; n += 1
        bands.append((y0, n, c.most_common(1)[0] if c else None))
    # merge consecutive non-empty bands into clusters
    cur = None
    for y0, n, top in bands:
        if n >= 3:
            if cur is None: cur = [y0, y0+6, collections.Counter()]
            cur[1] = y0+6
            if top: cur[2][top[0]] += top[1]
        else:
            if cur:
                print('  rail cluster y=%d..%d  top colors %s' % (cur[0], cur[1], [(k.hex(), v) for k, v in cur[2].most_common(3)]))
                cur = None
    if cur: print('  rail cluster y=%d..%d  top colors %s' % (cur[0], cur[1], [(k.hex(), v) for k, v in cur[2].most_common(3)]))
