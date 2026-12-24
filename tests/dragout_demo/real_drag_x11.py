#!/usr/bin/env python3
"""real_drag_x11.py BIN PORT: a row dragged out of dragout_demo's grid with a
real X11 pointer (XTEST), through the X server's own drag and drop, and let go
on the window, whose on_file_drop says what came. Then rows selected and one of
them dragged: all of them. Then a click, which must still be heard; and Ctrl
with the wheel over the canvas, a pinch. Run it under an X server of its own
(ci.sh: xvfb-run). Exit 0 pass, 1 fail, 77 skipped (no libXtst)."""
import ctypes, json, os, subprocess, sys, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
except OSError:
    print("  SKIP no libXtst"); sys.exit(77)
X.XOpenDisplay.restype = ctypes.c_void_p
X.XDefaultRootWindow.restype = ctypes.c_ulong
d = ctypes.c_void_p(X.XOpenDisplay(None))
if not d.value:
    print("  SKIP no X display"); sys.exit(77)
now = ctypes.c_ulong(0)
code = lambda sym: X.XKeysymToKeycode(d, ctypes.c_ulong(sym))
SHIFT, CTRL = code(0xFFE1), code(0xFFE3)

def move(x, y): T.XTestFakeMotionEvent(d, -1, int(x), int(y), now); X.XSync(d, 0); time.sleep(0.05)
def button(b, down): T.XTestFakeButtonEvent(d, b, down, now); X.XSync(d, 0); time.sleep(0.05)
def key(k, down): T.XTestFakeKeyEvent(d, k, down, now); X.XSync(d, 0); time.sleep(0.05)

def ask(path, method="GET"):
    return url.urlopen(url.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=5).read().decode()
def widgets(): return json.loads(ask("/widgets"))
def text(start): return next((w["text"] for w in widgets() if str(w.get("text")).startswith(start)), "")
def middle(what):
    w = next(w for w in widgets() if w.get("text") == what or w.get("type") == what)
    return OX + w["x"] + min(60, w["w"] / 2), OY + w["y"] + w["h"] / 2

def origin():
    """Where the app's window is on the screen: with no window manager, the
    root's one mapped child; its content starts inside GTK's own frame."""
    X.XQueryTree.argtypes = [ctypes.c_void_p, ctypes.c_ulong] + [ctypes.c_void_p] * 4
    root = X.XDefaultRootWindow(d)
    r, p, n = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_uint()
    kids = ctypes.POINTER(ctypes.c_ulong)()
    X.XQueryTree(d, root, ctypes.byref(r), ctypes.byref(p), ctypes.byref(kids), ctypes.byref(n))
    best = (0, 0, 0)
    for i in range(n.value):
        gx, gy = ctypes.c_int(), ctypes.c_int()
        w, h, b, dep = (ctypes.c_uint() for _ in range(4))
        X.XGetGeometry(d, ctypes.c_ulong(kids[i]), ctypes.byref(r), ctypes.byref(gx), ctypes.byref(gy),
                       ctypes.byref(w), ctypes.byref(h), ctypes.byref(b), ctypes.byref(dep))
        if w.value * h.value > best[2]: best = (gx.value, gy.value, w.value * h.value)
    return best[:2]

def drag(a, b):
    move(*a); button(1, 1)
    for i in range(1, 13): move(a[0] + (b[0] - a[0]) * i / 12, a[1] + (b[1] - a[1]) * i / 12)
    time.sleep(0.4); button(1, 0); time.sleep(0.6)

app = subprocess.Popen([BIN], env=dict(os.environ, AETHER_UI_TEST_PORT=PORT),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
bad = []
try:
    for _ in range(80):
        try: ask("/widgets"); break
        except OSError: time.sleep(0.25)
    time.sleep(1)
    OX, OY = origin()
    drag(middle("drag me 3.txt"), middle("canvas"))
    got = text("dropped:")
    if got != "dropped: 1, /tmp/drag me 3.txt": bad.append(f"row 3 dragged to the canvas: {got!r}")
    # A press and release is a click still: it selects, and the next drags all.
    move(*middle("drag me 0.txt")); button(1, 1); button(1, 0)
    key(SHIFT, 1); move(*middle("drag me 2.txt")); button(1, 1); button(1, 0); key(SHIFT, 0)
    time.sleep(0.4)
    drag(middle("drag me 1.txt"), middle("canvas"))
    got = text("dropped:")
    if got != "dropped: 3, /tmp/drag me 0.txt": bad.append(f"three selected, one of them dragged: {got!r}")
    move(*middle("canvas")); key(CTRL, 1); button(4, 1); button(4, 0); key(CTRL, 0); time.sleep(0.3)
    got = text("zoom:")
    if not got.startswith("zoom: 110%"): bad.append(f"Ctrl and a notch of the wheel: {got!r}")
    # The pointer's own motion is heard with the driver on; what GTK makes of
    # a pointer that stays put is not.
    if text("pointer:") != "pointer: seen": bad.append(f"the pointer moved over the canvas: {text('pointer:')!r}")
    if ask("/opened_urls") != "[]": bad.append("a real drag was only recorded")
finally:
    app.terminate(); app.wait()
for b in bad: print("  FAIL " + b)
if not bad: print("  OK   a real drag took one file, then three, and Ctrl with the wheel zoomed")
sys.exit(1 if bad else 0)
