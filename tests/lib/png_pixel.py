# png_pixel.py FILE.png X Y [X Y ...]: print "r,g,b" for each pixel, in the
# PNG's own pixels. Plain zlib, so a spec needs no imaging library. 8- or
# 16-bit RGB/RGBA, not interlaced (what every driver's /screenshot writes).
# Also: png_pixel.py FILE.png width  -> the width in pixels (height: the height)
#       png_pixel.py FILE.png ink X Y W H  -> how many pixels of that rectangle
#       differ from its top-left one: the ink in a field, whatever it is made of
#       png_pixel.py FILE.png tones X Y W H  -> "ground ink": the luminance (0 to
#       255) of that rectangle's most common colour, and of what is furthest from it
#       png_pixel.py FILE.png like rrggbb X Y W H  -> how many pixels of that
#       rectangle are that colour, within 60 a channel
#       png_pixel.py FILE.png inkrows X Y W H  -> "first last": the rows of that
#       rectangle with ink on them (90 or more from the ground), from its top
#       png_pixel.py FILE.png inkbox X Y W H  -> "left top right bottom" of the ink in
#       that rectangle, from its corner (-1s: none)
import os, struct, sys, zlib

def load(path):
    d = open(path, 'rb').read()
    pos, idat = 8, b''
    while pos < len(d):
        n, t = struct.unpack('>I4s', d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + n]
        if t == b'IHDR':
            w, h, depth, ctype, _c, _f, inter = struct.unpack('>IIBBBBB', body)
        elif t == b'IDAT':
            idat += body
        pos += 12 + n
    assert depth in (8, 16) and inter == 0 and ctype in (2, 6), 'unsupported PNG'
    chans = 3 if ctype == 2 else 4
    bpp = chans * depth // 8
    raw = zlib.decompress(idat)
    stride, rows, prev = w * bpp, [], bytearray(w * bpp)
    for y in range(h):
        f = raw[y * (stride + 1)]
        cur = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = cur[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1: cur[i] = (cur[i] + a) & 255
            elif f == 2: cur[i] = (cur[i] + b) & 255
            elif f == 3: cur[i] = (cur[i] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                cur[i] = (cur[i] + pr) & 255
        rows.append(cur if depth == 8 else cur[::2])   # 16-bit: the high bytes
        prev = cur
    return w, h, chans, rows

if len(sys.argv) < 3 or not sys.argv[1] or not os.path.isfile(sys.argv[1]):
    sys.exit('png_pixel.py: no PNG at %r (usage: png_pixel.py FILE.png width | ink X Y W H | X Y ...); '
             'the screenshot was probably never written' % (sys.argv[1] if len(sys.argv) > 1 else ''))
w, h, bpp, rows = load(sys.argv[1])
if sys.argv[2] == 'width':
    print(w)
elif sys.argv[2] == 'height':
    print(h)
elif sys.argv[2] == 'ink':
    x0, y0, rw, rh = [int(v) for v in sys.argv[3:7]]
    bg = rows[y0][x0 * bpp:x0 * bpp + 3]
    n = 0
    for y in range(y0, min(y0 + rh, h)):
        row = rows[y]
        for x in range(x0, min(x0 + rw, w)):
            if row[x * bpp:x * bpp + 3] != bg: n += 1
    print(n)
elif sys.argv[2] == 'like':
    want = bytes.fromhex(sys.argv[3])
    x0, y0, rw, rh = [int(v) for v in sys.argv[4:8]]
    print(sum(1 for y in range(max(0, y0), min(y0 + rh, h)) for x in range(max(0, x0), min(x0 + rw, w))
              if all(abs(rows[y][x * bpp + k] - want[k]) <= 60 for k in range(3))))
elif sys.argv[2] == 'inkbox':
    x0, y0, rw, rh = [int(v) for v in sys.argv[3:7]]
    lum = lambda p: (p[0] * 299 + p[1] * 587 + p[2] * 114) // 1000
    ground = lum(rows[y0][x0 * bpp:x0 * bpp + 3])
    ink = [(x, y) for y in range(rh) for x in range(rw)
           if abs(lum(rows[y0 + y][(x0 + x) * bpp:(x0 + x) * bpp + 3]) - ground) >= 90]
    print(*((min(p[0] for p in ink), min(p[1] for p in ink), max(p[0] for p in ink), max(p[1] for p in ink)) if ink else (-1, -1, -1, -1)))
elif sys.argv[2] == 'inkrows':
    x0, y0, rw, rh = [int(v) for v in sys.argv[3:7]]
    lum = lambda p: (p[0] * 299 + p[1] * 587 + p[2] * 114) // 1000
    box = [[lum(rows[y][x * bpp:x * bpp + 3]) for x in range(x0, x0 + rw)] for y in range(y0, y0 + rh)]
    ground = box[0][0]
    ink = [i for i, r in enumerate(box) if any(abs(l - ground) >= 90 for l in r)]
    print(ink[0] if ink else -1, ink[-1] if ink else -1)
elif sys.argv[2] == 'tones':
    x0, y0, rw, rh = [int(v) for v in sys.argv[3:7]]
    n = {}
    for y in range(max(0, y0), min(y0 + rh, h)):
        for x in range(max(0, x0), min(x0 + rw, w)):
            p = rows[y][x * bpp:x * bpp + 3]
            l = (p[0] * 299 + p[1] * 587 + p[2] * 114) // 1000
            n[l] = n.get(l, 0) + 1
    ground = max(n, key=n.get)
    print(ground, max(n, key=lambda l: abs(l - ground)))
else:
    a = sys.argv[2:]
    for i in range(0, len(a), 2):
        x, y = int(a[i]), int(a[i + 1])
        p = rows[y][x * bpp:x * bpp + 3]
        print('%d,%d,%d' % (p[0], p[1], p[2]))
