
import sys, collections
p = sys.argv[1]
d = open(p,'rb').read(); parts = d.split(b'\n', 3)
w, h = map(int, parts[1].split()); px = parts[3]
bands = []
cur = None
for y in range(h):
    row = px[y*w*3:(y+1)*w*3]
    xs = [x for x in range(w) if row[x*3]+row[x*3+1]+row[x*3+2] > 60]
    if len(xs) >= 2:
        if cur is None: cur = [y, y, min(xs), max(xs), collections.Counter()]
        cur[1] = y; cur[2] = min(cur[2], min(xs)); cur[3] = max(cur[3], max(xs))
        for x in xs[::7]: cur[4][row[x*3:x*3+3]] += 1
    else:
        if cur is not None and y - cur[1] > 3:
            print('  y=%d..%d x=%d..%d  top=%s' % (cur[0], cur[1], cur[2], cur[3], [(k.hex(), v) for k, v in cur[4].most_common(2)])); cur = None
if cur: print('  y=%d..%d x=%d..%d  top=%s' % (cur[0], cur[1], cur[2], cur[3], [(k.hex(), v) for k, v in cur[4].most_common(2)]))
