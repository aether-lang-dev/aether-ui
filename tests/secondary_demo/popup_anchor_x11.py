#!/usr/bin/env python3
"""popup_anchor_x11.py BIN PORT: popped menus on GTK, with a person's own mouse
and keyboard (XTEST), which the driver's /menu route goes round.

An item clicked, or taken with Return, runs: the popover was unparented as it
closed, before its item was activated, so it did nothing. And a menu whose
anchor is destroyed while it is up: the popover is the anchor's child, so it
went with it, and the next menu_clear crashed. Last, a menu whose item the
driver chose has closed, so the next real key is the window's.
Needs an X server of its own and no AETHER_UI_HEADLESS (which pops nothing).
Exit 0 pass, 1 fail, 77 skipped."""
import ctypes, json, os, subprocess, sys, time, urllib.parse, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
try:
    X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
except OSError:
    print("  SKIP no libXtst"); sys.exit(77)
UL, P = ctypes.c_ulong, ctypes.c_void_p
X.XOpenDisplay.restype = P
X.XDefaultRootWindow.restype = UL
d = P(X.XOpenDisplay(None))
if not d.value:
    print("  SKIP no X display"); sys.exit(77)

def key(sym):
    c = X.XKeysymToKeycode(d, UL(sym))
    for down in (1, 0):
        T.XTestFakeKeyEvent(d, c, down, UL(0)); X.XSync(d, 0); time.sleep(0.05)
    time.sleep(0.3)

def focus_app():
    """Keys go to the app's window: there is no window manager to say so."""
    r, p, n, kids = UL(), UL(), ctypes.c_uint(), ctypes.POINTER(UL)()
    X.XQueryTree(d, UL(X.XDefaultRootWindow(d)), ctypes.byref(r), ctypes.byref(p),
                 ctypes.byref(kids), ctypes.byref(n))
    best = (0, 0)
    for i in range(n.value):
        g = [ctypes.c_int(), ctypes.c_int()] + [ctypes.c_uint() for _ in range(4)]
        X.XGetGeometry(d, UL(kids[i]), ctypes.byref(r), *[ctypes.byref(v) for v in g])
        best = max(best, (g[2].value * g[3].value, kids[i]))
    X.XSetInputFocus(d, UL(best[1]), 1, UL(0)); X.XSync(d, 0); time.sleep(0.3)

def windows():
    """The X windows there are: {id: (x, y, w, h)}, on the root."""
    r, p, n, kids = UL(), UL(), ctypes.c_uint(), ctypes.POINTER(UL)()
    X.XQueryTree(d, UL(X.XDefaultRootWindow(d)), ctypes.byref(r), ctypes.byref(p),
                 ctypes.byref(kids), ctypes.byref(n))
    out = {}
    for i in range(n.value):
        g = [ctypes.c_int(), ctypes.c_int()] + [ctypes.c_uint() for _ in range(4)]
        X.XGetGeometry(d, UL(kids[i]), ctypes.byref(r), *[ctypes.byref(v) for v in g])
        out[kids[i]] = tuple(v.value for v in g[:4])
    return out

def ask(path, method="GET"):
    return url.urlopen(url.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=5).read().decode()

def widgets(): return [w for w in json.loads(ask("/widgets")) if w.get("text")]
def shows(t): return any(w["text"] == t for w in widgets())
def click(t):
    w = [w for w in widgets() if w["text"].startswith(t)][-1]
    ask(f"/widget/{w['id']}/click", "POST"); time.sleep(0.4)
def menu_of(label):
    for h in range(1, 12):
        try:
            if label in ask(f"/menu/{h}"): return h
        except OSError: pass
    return 2   # menu("row"), made after menu("context")
def choose(label):
    ask(f"/menu/{menu_of(label)}/activate?label=" + urllib.parse.quote(label), "POST"); time.sleep(0.4)

def by_driver():
    click("Row menu"); choose("Rebuild row")
    if not shows("row 1"): return "the item did not run"
    key(0x78)
    if not shows("key x"): return "the menu is still up: it took the next key"
    click("Row menu"); choose("Rebuild row")
    return "" if shows("row 2") else "the second menu did not work"
def mouse(x, y, button=1):
    T.XTestFakeMotionEvent(d, -1, x, y, UL(0)); X.XSync(d, 0); time.sleep(0.2)
    for down in (1, 0):
        T.XTestFakeButtonEvent(d, button, down, UL(0)); X.XSync(d, 0); time.sleep(0.05)
    time.sleep(0.4)
def middle(t):
    w = [w for w in widgets() if w["text"].startswith(t)][-1]
    return w["x"] + w["w"] // 2, w["y"] + w["h"] // 2, w["h"]
def a_right_click():
    x, y, _ = middle("Right-click me")
    mouse(x, y, 3); key(0xFF0D)                            # Return: the first item
    if not shows("chose: Copy"): return "Return on an item did nothing"
    mouse(x, y, 3); key(0xFF54); key(0xFF0D)               # Down: the second
    return "" if shows("chose: Opened 2") else "Down and Return did not take the second item"
def by_mouse():
    x, y, h = middle("Row menu")
    mouse(x, y); mouse(x, y + h // 2 + 22)                 # the item under the button
    if not shows("row 1"): return "the item clicked did not run"
    click("Row menu"); choose("Rebuild row")
    return "" if shows("row 2") else "the second menu did not work"
def by_keyboard():
    click("Row menu"); key(0xFF0D)
    if not shows("row 1"): return "the item did not run"
    click("Row menu"); choose("Rebuild row")
    return "" if shows("row 2") else "the second menu did not work"
def by_something_else():
    click("Row menu"); click("Rebuild now"); click("Row menu")
    click("Rebuild now"); click("Row menu")
    return "" if shows("Row menu 9") else "the row was not rebuilt"

def at_the_click():
    """A menu for a right click opens at it, not under the middle of its
    anchor; one a button pops, after that, is under the button."""
    def opened(x, y, button, wait=0.0):
        before = windows(); mouse(x, y, button); time.sleep(wait)
        new = [g for i, g in windows().items() if i not in before and g[2] > 20 and g[3] > 20]
        return new[-1] if new else None
    def near(what, x, y, g):
        if not g: return what + ": no menu window"
        # Its shadow is part of the window, so a few pixels up and left.
        off = (g[0] - x, g[1] - y)
        return "" if -30 <= off[0] <= 12 and -30 <= off[1] <= 12 else f"{what}: opened {off} from the click"
    for what, text, dx, dy, wait in (("the panel's", "the panel's own", 60, 0, 0),
                                     ("one popped later", "Menu in a moment", 20, 0, 0.5),
                                     ("a shape's", "Right-click me", 10, 50, 0)):
        x, y, _ = middle(text)
        why = near(what, x + dx, y + dy, opened(x + dx, y + dy, 3, wait))
        if why: return why
        key(0xFF1B)
    w = [w for w in widgets() if w["text"].startswith("Row menu")][-1]
    g = opened(w["x"] + 3, w["y"] + 3, 1)
    if not g: return "the button's: no menu window"
    return "" if g[1] >= w["y"] + w["h"] - 30 and g[1] > w["y"] + 6 else f"the button's: at {g}, not under it"

def other_buttons():
    """The middle button on a widget and beside it, and the back (8) and
    forward (9) ones anywhere."""
    x, y, _ = middle("Right-click me")
    mouse(x, y, 2)
    if not any(w["text"].startswith("middle at ") for w in widgets()): return "a middle click on the text did nothing"
    x, y, _ = middle("the panel's own")
    mouse(x, y, 2)
    if not shows("middle of the panel"): return "a middle click on the panel did nothing"
    mouse(x, y, 8)
    if not shows("went -1"): return "the back button did nothing"
    mouse(x, y, 9)
    return "" if shows("went 1") else "the forward button did nothing"

fails = 0
for case in (other_buttons, at_the_click, a_right_click, by_mouse, by_keyboard, by_driver, by_something_else):
    env = {k: v for k, v in os.environ.items() if k != "AETHER_UI_HEADLESS"}
    env.update(AETHER_UI_TEST_PORT=PORT, GTK_A11Y="none")
    app = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        for _ in range(80):
            try: ask("/widgets"); break
            except OSError: time.sleep(0.25)
        time.sleep(0.5); focus_app()
        why = case()
    except (OSError, IndexError) as e:
        why = f"{type(e).__name__} {e}"
    time.sleep(0.3)
    rc = app.poll()
    if rc is not None: why = f"the app died ({rc}); " + why
    else: app.terminate()
    err = app.communicate()[1].decode(errors="replace")
    if "still has children" in err: why = why or "GTK: the anchor went with the menu still on it"
    print(f"  {'FAIL' if why else 'OK  '} popped menu, {case.__name__}" + (f": {why}" if why else ""))
    fails += bool(why)
sys.exit(1 if fails else 0)
