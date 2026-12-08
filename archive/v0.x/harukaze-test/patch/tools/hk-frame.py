
import sys, collections
p = sys.argv[1]
d = open(p,'rb').read()
# parse P6 header
parts = d.split(b'\n', 3)
assert parts[0] == b'P6', parts[0]
w, h = map(int, parts[1].split()); maxv = int(parts[2]); px = parts[3]
print(p, w, h, 'bytes', len(px))
c = collections.Counter(px[i:i+3] for i in range(0, len(px), 3))
print('unique colors', len(c), 'top', [(k.hex(), v) for k, v in c.most_common(6)])
def bbox(pred):
    xs=[]; ys=[]
    for y in range(h):
        row = px[y*w*3:(y+1)*w*3]
        for x in range(w):
            r,g,b = row[x*3], row[x*3+1], row[x*3+2]
            if pred(r,g,b): xs.append(x); ys.append(y)
    return (len(xs), (min(xs),min(ys),max(xs),max(ys)) if xs else None)
print('pink(ea809e +-24)', bbox(lambda r,g,b: abs(r-0xea)<=24 and abs(g-0x80)<=24 and abs(b-0x9e)<=24))
print('pure white', bbox(lambda r,g,b: r>=250 and g>=250 and b>=250))
# left rail column profile: for x<70, per-10px-row count of non-dark pixels
print('left-rail rows (y, non-dark count for x<70):')
for y0 in range(0, h, 10):
    n=0; pk=0
    for y in range(y0, min(h,y0+10)):
        row = px[y*w*3:(y+1)*w*3]
        for x in range(70):
            r,g,b = row[x*3], row[x*3+1], row[x*3+2]
            if r+g+b > 120: n+=1
            if abs(r-0xea)<=24 and abs(g-0x80)<=24 and abs(b-0x9e)<=24: pk+=1
    if n: print('  y=%3d n=%4d pink=%3d' % (y0, n, pk))
