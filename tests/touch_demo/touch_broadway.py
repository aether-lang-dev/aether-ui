#!/usr/bin/env python3
"""touch_broadway.py BIN PORT: fingers on touch_demo, through GDK itself.

Xvfb has no touch screen and XTEST no touch, so the app runs on GTK's
Broadway backend and this script is the browser: it speaks Broadway's input
protocol over the websocket and sends the touch events a tablet's browser
would. They reach the app as real GDK_TOUCH_BEGIN / _UPDATE / _END events,
which is what the canvas hooks and on_drag have to hear. Exit 0 pass, 1 fail,
77 skipped (no gtk4-broadwayd)."""
import base64, json, os, shutil, socket, struct, subprocess, sys, threading, time, urllib.request as url

BIN, PORT = sys.argv[1], sys.argv[2]
DEBUG = os.environ.get("TOUCH_DEBUG")
if not shutil.which("gtk4-broadwayd"):
    print("  SKIP no gtk4-broadwayd"); sys.exit(77)

def free_display():
    for n in range(60, 100):
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", 8080 + n)); s.close(); return n
        except OSError:
            s.close()
    return None

class Browser:
    """The part of broadway.js a finger needs: the socket and sendInput."""
    TOUCH = 5
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET /socket HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
                        f"Sec-WebSocket-Protocol: broadway\r\nOrigin: http://127.0.0.1:{port}\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            got = self.s.recv(4096)
            if not got: raise OSError("broadwayd closed the socket: " + head.decode(errors="replace"))
            head += got
        if b" 101 " not in head.split(b"\r\n")[0]: raise OSError(head.decode(errors="replace"))
        self.rest = head.split(b"\r\n\r\n", 1)[1]
        self.surface = None          # (id, x, y, w, h) of the first surface made
        self.serial = 0
        self.s.settimeout(None)
        threading.Thread(target=self.read, daemon=True).start()

    def take(self, n):
        while len(self.rest) < n:
            got = self.s.recv(65536)
            if not got: raise OSError("closed")
            self.rest += got
        out, self.rest = self.rest[:n], self.rest[n:]
        return out

    def read(self):
        """Drain what the server draws; keep the first surface it makes."""
        try:
            while True:
                b0, b1 = self.take(2)
                n = b1 & 0x7F
                if n == 126: n = struct.unpack(">H", self.take(2))[0]
                elif n == 127: n = struct.unpack(">Q", self.take(8))[0]
                data = self.take(n)
                at = 0
                while self.surface is None and at + 5 <= len(data):
                    op = data[at]
                    self.serial = struct.unpack("<I", data[at + 1:at + 5])[0]
                    if op == 13:        # BROADWAY_OP_UPLOAD_TEXTURE: id, size, bytes
                        at += 13 + struct.unpack("<I", data[at + 9:at + 13])[0]
                    elif op == 2:       # BROADWAY_OP_NEW_SURFACE: id x y w h
                        self.surface = struct.unpack("<HhhHH", data[at + 5:at + 15])
                    else:
                        break           # the rest is drawing
        except OSError:
            pass

    def send(self, op, *args):
        body = struct.pack(f">{3 + len(args)}i", op, self.serial, int(time.time() * 1000) & 0x7FFFFFFF, *args)
        mask = os.urandom(4)
        n = len(body)
        head = bytes([0x82, 0x80 | n]) if n < 126 else bytes([0x82, 0x80 | 126]) + struct.pack(">H", n)
        self.s.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(body)))

    def touch(self, kind, finger, first, x, y):
        """kind 0 down, 1 move, 2 up, at (x, y) of the window."""
        sid, sx, sy, _w, _h = self.surface
        self.send(self.TOUCH, kind, sid, finger, 1 if first else 0, int(sx + x), int(sy + y), int(x), int(y), 0)
        time.sleep(0.06)

def ask(path, method="GET"):
    return url.urlopen(url.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=5).read().decode()

def widgets():
    return json.loads(ask("/widgets"))

def label(starts):
    return next((w["text"] for w in widgets() if str(w.get("text")).startswith(starts)), None)

def wait_label(starts, want, secs=3.0):
    end = time.time() + secs
    got = None
    while time.time() < end:
        got = label(starts)
        if got == want or (want is None and got is not None): return got
        time.sleep(0.05)
    return got

n = free_display()
if n is None:
    print("  SKIP no free Broadway display"); sys.exit(77)
server = subprocess.Popen(["gtk4-broadwayd", f":{n}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
app = None
bad = []
def expect(starts, want):
    got = wait_label(starts, want)
    if got != want: bad.append(f"want '{want}', got '{got}'")
try:
    time.sleep(0.5)
    env = dict(os.environ, GDK_BACKEND="broadway", BROADWAY_DISPLAY=f":{n}", AETHER_UI_TEST_PORT=PORT)
    env.pop("DISPLAY", None); env.pop("WAYLAND_DISPLAY", None)
    app = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL,
                           stderr=None if DEBUG else subprocess.DEVNULL)
    for _ in range(80):
        try: ask("/widgets"); break
        except OSError: time.sleep(0.25)
    b = Browser(8080 + n)
    for _ in range(60):
        if b.surface: break
        time.sleep(0.1)
    if not b.surface:
        print("  SKIP Broadway showed no surface"); sys.exit(77)
    time.sleep(0.3)
    cvs = [w for w in widgets() if w.get("type") == "canvas"]
    if DEBUG: print(b.surface, cvs)
    if len(cvs) != 4: bad.append(f"four canvases wanted, {len(cvs)} found")
    cx, cy = cvs[0]["x"], cvs[0]["y"]       # the canvas with the pointer hooks
    px, py = cvs[1]["x"], cvs[1]["y"]       # the drag pad
    bx, by = cvs[3]["x"], cvs[3]["y"]       # the box that moves as it is dragged

    # One finger down and up: a click and a release, where the finger was.
    # The surface is larger than the window by its shadow, so the first tap
    # also says how far the window is inside it, and every later point is
    # held to that.
    b.touch(0, 1, True, cx + 60, cy + 60)
    got = wait_label("presses 1 at", None, 1.0) or ""
    try:
        gx, gy = (int(v) for v in got.split(" at ")[1].split(","))
    except (IndexError, ValueError):
        bad.append(f"a finger down was not a click: '{label('presses')}'"); gx, gy = 60, 60
    cx, cy, px, py = cx + 60 - gx, cy + 60 - gy, px + 60 - gx, py + 60 - gy
    bx, by = bx + 60 - gx, by + 60 - gy
    b.touch(2, 1, True, cx + 40, cy + 30)
    expect("releases", "releases 1 at 40,30")
    time.sleep(0.6)                          # past the double-click time
    b.touch(0, 1, True, cx + 40, cy + 30)
    expect("presses", "presses 2 at 40,30")
    b.touch(2, 1, True, cx + 40, cy + 30)
    expect("releases", "releases 2 at 40,30")
    expect("doubles", "doubles 0")
    # Again at once, in the same place: a double tap.
    b.touch(0, 1, True, cx + 41, cy + 30)
    b.touch(2, 1, True, cx + 41, cy + 30)
    expect("presses", "presses 3 at 41,30")
    expect("doubles", "doubles 1")
    time.sleep(0.6)                          # past the double-click time
    # Down, along, up: the moves between are heard.
    b.touch(0, 1, True, cx + 10, cy + 10)
    b.touch(1, 1, True, cx + 30, cy + 20)
    b.touch(1, 1, True, cx + 60, cy + 40)
    expect("moves", "moves 2 at 60,40")
    # A second finger is not a click of its own.
    b.touch(0, 2, False, cx + 100, cy + 50)
    b.touch(2, 2, False, cx + 100, cy + 50)
    b.touch(2, 1, True, cx + 60, cy + 40)
    expect("presses", "presses 4 at 10,10")
    expect("releases", "releases 4 at 60,40")
    expect("doubles", "doubles 1")

    # on_drag by a finger, let go: ended, not called off.
    b.touch(0, 1, True, px + 20, py + 20)
    b.touch(1, 1, True, px + 60, py + 40)
    b.touch(2, 1, True, px + 60, py + 40)
    expect("drags", "drags began 1 ended 1 called off 0")
    # A second finger down while dragging: the drag is called off, once, and
    # the fingers going up afterwards end nothing more.
    b.touch(0, 1, True, px + 20, py + 20)
    b.touch(1, 1, True, px + 60, py + 40)
    b.touch(0, 2, False, px + 120, py + 60)
    expect("drags", "drags began 2 ended 2 called off 1")
    b.touch(2, 2, False, px + 120, py + 60)
    b.touch(2, 1, True, px + 60, py + 40)
    time.sleep(0.3)
    expect("drags", "drags began 2 ended 2 called off 1")

    # A box that moves under the pointer goes as far as the pointer. (GTK
    # gives the offset in the box's own coordinates, which move with it: it
    # went half as far, stuttering.) mouse_x11.py has the mouse.
    b.touch(0, 1, True, bx + 20, by + 20)
    for i in range(1, 11): b.touch(1, 1, True, bx + 20 + 10 * i, by + 20 + 3 * i)
    expect("box", "box moved 100,30")
    b.touch(2, 1, True, bx + 120, by + 50)
    expect("box", "box moved 100,30")
    bx, by = bx + 100, by + 30
    # Called off by a second finger: it ends where it had got to.
    b.touch(0, 1, True, bx + 20, by + 20)
    for i in range(1, 7): b.touch(1, 1, True, bx + 20 - 10 * i, by + 20)
    b.touch(0, 2, False, px + 10, py + 10)
    time.sleep(0.3)
    expect("box", "box moved -60,0")
    b.touch(2, 2, False, px + 10, py + 10)
    b.touch(2, 1, True, bx - 40, by + 20)
finally:
    if app: app.terminate(); app.wait()
    server.terminate(); server.wait()
for x in bad: print("  FAIL " + x)
if not bad: print("  OK   a finger is heard by the canvas hooks and on_drag; a second finger calls a drag off; a dragged box keeps up with the pointer")
sys.exit(1 if bad else 0)
