"""AF helpers for zrui (A1): focus mode / AF-area via the i menu, AF point by multi-selector or touch,
and AF-frame detection on the LCD (difference of two LV frames, colour-agnostic).

Pure stdlib; talks to a running zrui over HTTP (same API the MCP server uses).
Known limit (FW C2.00 in zrui, 10. 12. 2026): the effective focus mode stays MF even when the
setting is AF-S/AF-C/AF-F, so the stock LV shows no AF frame yet. See docs/night/a1-af.md.
"""
import json
import time
import urllib.request

W, H = 1280, 800
# i menu grid (stock C2.00, 1280x800): 2 rows x 6 columns, cell centres
I_COLS = [213, 384, 555, 725, 896, 1068]
I_ROWS = [553, 656]
I_FOCUS = (0, 5)      # Focus mode cell
I_AREA = (0, 4)       # AF-area mode cell
FOCUS_ORDER = ["AF-S", "AF-C", "AF-F", "MF"]
# AF-area mode strip (left-most = single point); left from single point wraps
AREA_ORDER = ["single", "wide-s", "wide-l", "wide-c1", "wide-c2", "tracking", "auto"]
# Live-view image on the LCD in stock VIDEO (3:2 window incl. open gate); corners for touch
LV_RECT = (0, 0, 1120, 720)
# inset so the taps miss the stock OSD buttons (MENU top-left, REC bottom-right, …)
CORNERS = {"tl": (0.12, 0.14), "tr": (0.86, 0.14), "bl": (0.12, 0.86), "br": (0.86, 0.80),
           "center": (0.5, 0.5), "top": (0.5, 0.14), "bottom": (0.5, 0.86),
           "left": (0.12, 0.5), "right": (0.88, 0.5)}


class ZR:
    def __init__(self, url="http://127.0.0.1:8765"):
        self.url = url.rstrip("/")

    def post(self, path, body, timeout=120):
        r = urllib.request.Request(self.url + path, json.dumps(body).encode(),
                                   {"Content-Type": "application/json"})
        return json.loads(urllib.request.urlopen(r, timeout=timeout).read())

    def get(self, path, timeout=60):
        return urllib.request.urlopen(self.url + path, timeout=timeout).read()

    def press(self, key, hold=None):
        return self.post("/api/ai/press", {"key": key, "hold": hold})

    def touch(self, x, y):
        return self.post("/api/ai/touch", {"x": int(x), "y": int(y)})

    def rgb(self):
        """Current LCD as raw RGB (1280x800x3) decoded from /api/ai/screenshot.png."""
        return png_rgb(self.get("/api/ai/screenshot.png"))

    # ---- i menu ---------------------------------------------------------------------------
    def imenu_visible(self, rgb=None):
        """The i menu dims the LV inside its 12 cells (stock test bars ~100-120 instead of ~205-250)."""
        rgb = rgb or self.rgb()
        dim = 0
        for y in (530, 600):
            for x in I_COLS:
                if 40 <= max(px(rgb, x - 70, y)) <= 150:
                    dim += 1
        return dim >= 6

    def imenu_sel(self, rgb=None):
        rgb = rgb or self.rgb()
        if not self.imenu_visible(rgb):
            return None
        best = None
        for r, y in enumerate([515, 690]):
            for c, x in enumerate(I_COLS):
                pts = [px(rgb, x + dx, y) for dx in (-75, -40, 40, 75)]
                # selected cell: yellow fill (bright, or dimmed brown on a greyed item) at every sample
                if all(p[0] > 90 and p[1] > 70 and p[2] < 0.6 * p[1] and abs(p[0] - p[1]) < 60 for p in pts):
                    score = min(p[0] + p[1] for p in pts)
                    if best is None or score > best[0]:
                        best = (score, (r, c))
        return best[1] if best else None

    def imenu_open(self):
        for _ in range(3):
            if self.imenu_sel() is not None:
                break
            self.press("half")
            time.sleep(0.8)
            self.press("i")
            time.sleep(1.0)
        return self.imenu_sel()

    def imenu_goto(self, cell):
        for _ in range(14):
            s = self.imenu_sel()
            if s is None or s == cell:
                return s
            if s[0] != cell[0]:
                self.press("down" if s[0] < cell[0] else "up")
            else:
                self.press("right" if s[1] < cell[1] else "left")
        return self.imenu_sel()

    def _open_cell(self, cell, settle=0.8):
        if self.imenu_open() is None or self.imenu_goto(cell) != cell:
            raise RuntimeError("i menu not reachable")
        self.press("center")
        time.sleep(settle)

    def focus_panel_sel(self, rgb=None):
        """Index of the highlighted option in the Focus mode panel (AF-S, AF-C, AF-F, MF)."""
        rgb = rgb or self.rgb()
        for i, x in enumerate((385, 555, 725, 890)):
            p = px(rgb, x - 30, 615)
            if p[0] > 200 and p[1] > 170 and p[2] < 130:
                return i
        return None

    def set_focus_mode(self, mode):
        """Focus mode setting via i menu (stored setting; effective mode may still be MF)."""
        want = FOCUS_ORDER.index(mode)
        self._open_cell(I_FOCUS)
        for _ in range(8):
            cur = self.focus_panel_sel()
            if cur is None or cur == want:
                break
            self.press("right" if cur < want else "left")
        ok = self.focus_panel_sel() == want
        self.press("center")
        time.sleep(0.8)
        self.press("half")       # half-press leaves the i menu ('i' again would open MENU)
        time.sleep(1.0)
        return {"focus_mode": mode, "selected": ok}

    def step_af_area(self, steps):
        """AF-area mode strip: move by steps (negative = left), confirm. Strip order
        single, wide-s, wide-l, wide-c1, wide-c2, tracking, auto (wraps). Factory default is
        auto: steps=-6 gives single point."""
        self._open_cell(I_AREA)
        for _ in range(abs(int(steps))):
            self.press("left" if steps < 0 else "right")
        self.press("center")
        time.sleep(0.8)
        self.press("half")
        time.sleep(1.0)
        return {"af_area_steps": int(steps)}

    # ---- AF point ---------------------------------------------------------------------------
    def move_point(self, direction, steps=1):
        for _ in range(int(steps)):
            self.press(direction)
        return {"moved": direction, "steps": int(steps)}

    def touch_corner(self, corner, rect=LV_RECT):
        fx, fy = CORNERS[corner]
        x = rect[0] + fx * (rect[2] - rect[0])
        y = rect[1] + fy * (rect[3] - rect[1])
        self.touch(x, y)
        return {"touched": corner, "x": int(x), "y": int(y)}


# ---- image helpers -------------------------------------------------------------------------
def px(rgb, x, y):
    o = (y * W + x) * 3
    return rgb[o], rgb[o + 1], rgb[o + 2]


def png_rgb(data):
    import struct
    import zlib
    i, idat, w, h, ct = 8, b"", 0, 0, 2
    while i < len(data):
        n = struct.unpack(">I", data[i:i + 4])[0]
        t = data[i + 4:i + 8]
        c = data[i + 8:i + 8 + n]
        if t == b"IHDR":
            w, h, _bd, ct = struct.unpack(">IIBB", c[:10])
        elif t == b"IDAT":
            idat += c
        i += 12 + n
    raw = zlib.decompress(idat)
    bpp = 3 if ct == 2 else 4
    st = w * bpp
    out = bytearray()
    prev = bytearray(st)
    p = 0
    for _y in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + st])
        p += 1 + st
        for x in range(st):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            cc = prev[x - bpp] if x >= bpp else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                pp = a + b - cc
                pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - cc)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else cc)) & 255
        prev = line
        if bpp == 4:
            line = bytearray(v for k, v in enumerate(line) if k % 4 != 3)
        out += line
    return bytes(out)


def diff_bbox(a, b, rect=LV_RECT, thr=60, step=2):
    """Bounding box of pixels that differ between two LCD frames inside rect (None = no change)."""
    x0, y0, x1, y1 = rect
    bx0 = by0 = 1 << 30
    bx1 = by1 = -1
    n = 0
    for y in range(y0, y1, step):
        for x in range(x0, x1, step):
            o = (y * W + x) * 3
            if abs(a[o] - b[o]) + abs(a[o + 1] - b[o + 1]) + abs(a[o + 2] - b[o + 2]) > thr:
                n += 1
                bx0, by0, bx1, by1 = min(bx0, x), min(by0, y), max(bx1, x), max(by1, y)
    return None if n < 8 else (bx0, by0, bx1, by1, n)
