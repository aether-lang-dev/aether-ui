#!/usr/bin/env python3
"""sharp_x11.py BIN PORT: a canvas is painted at the screen's own scale.

touch_demo's box has a white line half a unit wide. On a screen of scale 2
(GDK_SCALE) that is one whole pixel, white between blue; a canvas painted at
its size in units and blown up smears it. Read off the X display itself, under
each of GTK's renderers here (GSK_RENDERER). Run under an X server. Exit 0
pass, 1 fail, 77 skipped (no libX11)."""
import ctypes, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X = ctypes.CDLL("libX11.so.6")
except OSError:
    print("  SKIP no libX11"); sys.exit(77)

class XImage(ctypes.Structure):
    _fields_ = [(n, ctypes.c_int) for n in ("width", "height", "xoffset", "format")] + \
               [("data", ctypes.c_void_p)] + \
               [(n, ctypes.c_int) for n in ("byte_order", "unit", "bit_order", "pad", "depth",
                                            "bytes_per_line", "bits_per_pixel")]
X.XOpenDisplay.restype = ctypes.c_void_p
X.XDefaultRootWindow.restype = ctypes.c_ulong
X.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
for f in (X.XDefaultScreen, X.XDisplayWidth, X.XDisplayHeight): f.argtypes = [ctypes.c_void_p] + [ctypes.c_int] * (f is not X.XDefaultScreen)
X.XGetImage.restype = ctypes.POINTER(XImage)
X.XGetImage.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
                        ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_int]
d = X.XOpenDisplay(None)
if not d:
    print("  SKIP no X display"); sys.exit(77)

if X.XDisplayHeight(d, X.XDefaultScreen(d)) < 1010:
    print("  SKIP the display is too low for the box at scale 2"); sys.exit(77)

def lines():
    """Pixels that are white with blue on both sides."""
    s = X.XDefaultScreen(d)
    w, h = min(X.XDisplayWidth(d, s), 700), min(X.XDisplayHeight(d, s), 1200)
    im = X.XGetImage(d, X.XDefaultRootWindow(d), 0, 0, w, h, 0xFFFFFFFF, 2).contents
    if im.bits_per_pixel != 32: return None
    px = ctypes.string_at(im.data, im.bytes_per_line * h)
    blue = lambda i: px[i] > 200 and px[i + 2] < 90
    n = 0
    for y in range(0, h, 2):
        row = y * im.bytes_per_line
        for x in range(1, w - 1):
            i = row + x * 4
            if px[i] > 250 and px[i + 1] > 250 and px[i + 2] > 250 and blue(i - 4) and blue(i + 4): n += 1
    return n

bad = 0
for renderer in ("cairo", "ngl"):
    app = subprocess.Popen([BIN], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           env=dict(os.environ, GDK_BACKEND="x11", GDK_SCALE="2",
                                    GSK_RENDERER=renderer, AETHER_UI_TEST_PORT=PORT))
    try:
        for _ in range(80):
            try: url.urlopen(f"http://127.0.0.1:{PORT}/widgets", timeout=5).read(); break
            except OSError: time.sleep(0.25)
        end, n = time.time() + 5, 0
        while time.time() < end and not n:
            time.sleep(0.3); n = lines()
    finally:
        app.terminate(); app.wait()
    if n is None: print("  SKIP not a 32 bit display"); sys.exit(77)
    if n < 15: print(f"  FAIL {renderer}: the half unit line is not a clean pixel at scale 2 ({n} rows)"); bad = 1
if not bad: print("  OK   a canvas is sharp on a screen of scale 2")
sys.exit(bad)
