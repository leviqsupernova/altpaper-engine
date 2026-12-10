#!/usr/bin/env python3
"""Layout end to end, run by hand (needs a GPU, an X display, kwin_wayland, Pillow
and a scene wallpaper): a disposable daemon with two made-up screens and two
proof viewers in a private virtual KWin, checked pixel by pixel.

    python3 tests/layout_e2e.py <picture-dir> [wallpaper-id]
    E2E_SHM=1       the shared-memory fallback
    E2E_PORTRAIT=1  the second screen is 1080x1920

The wallpaper must be a 1920x1080 scene, or one of two web pages made here:
web-fixed (a 1200x900 page) and web-window (a page that sizes itself to the
window).  Pictures are left in <picture-dir>."""
import base64, hashlib, io, json, os, shutil, socket, subprocess, sys, tempfile, time
from PIL import Image, ImageChops, ImageStat

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if "E2E_BUS" not in os.environ:
    # A private bus without service files: nothing (portals!) gets auto-started
    # next to the real session.
    with tempfile.TemporaryDirectory(prefix="anis-bus-") as d:
        with open(d + "/bus.conf", "w") as f:
            f.write('<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>'
                    '<policy context="default"><allow send_destination="*"/><allow eavesdrop="true"/>'
                    '<allow own="*"/></policy></busconfig>')
        env = {k: v for k, v in os.environ.items() if k not in ("DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY")}
        sys.exit(subprocess.run(["dbus-run-session", "--config-file=" + d + "/bus.conf", "--",
                                 sys.executable, os.path.abspath(__file__), *sys.argv[1:]],
                                env=dict(env, E2E_BUS="1"), timeout=900).returncode)
OUT = os.path.abspath(sys.argv[1])
WALL = sys.argv[2] if len(sys.argv) > 2 else "steam:1087876683"
SHM = os.environ.get("E2E_SHM") == "1"
WEB = WALL if WALL.startswith("web-") else ""
FIXED = (1200, 900)
# Flat colours, so that a cropped, flipped or swapped picture is easy to see.
BACK, MARKS = (32, 64, 128), ((255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0))
PAGE = """<!doctype html><body style="background:#000"><canvas id=c></canvas><script>
function draw(w,h){c.width=w;c.height=h;var g=c.getContext('2d');g.fillStyle='rgb%s';g.fillRect(0,0,w,h);
var m=%s,s=100;[[0,0],[w-s,0],[0,h-s],[w-s,h-s]].forEach(function(p,i){g.fillStyle='rgb('+m[i]+')';g.fillRect(p[0],p[1],s,s)});
g.fillStyle='#fff';g.fillRect(w/2-200,h/2-20,400,40)}
%s</script>"""
PAGES = {"web-fixed": "draw(%d,%d)" % FIXED,
         "web-window": "c.style.display='block';document.body.style.margin=0;"
                       "function f(){draw(innerWidth,innerHeight)}onresize=f;f()"}
rt = tempfile.mkdtemp(prefix="anis-e2e-", dir="/tmp"); os.chmod(rt, 0o700)
cfg = rt + "/config"; os.makedirs(cfg)
os.makedirs(OUT, exist_ok=True)
base = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=cfg)
# bridgeShmName(): a private runtime dir gets its own names in machine-wide /dev/shm.
BRIDGE = "/dev/shm/anispaper-" + hashlib.md5(rt.encode()).hexdigest()[:8] + "-"
base.pop("WAYLAND_DISPLAY", None)
if WEB:
    os.makedirs(rt + "/walls/page"); os.makedirs(cfg + "/anispaper")
    with open(rt + "/walls/page/index.html", "w") as f: f.write(PAGE % (str(BACK), json.dumps(MARKS), PAGES[WEB]))
    with open(rt + "/walls/page/project.json", "w") as f: json.dump({"type": "web", "file": "index.html", "title": WEB}, f)
    with open(cfg + "/anispaper/settings.json", "w") as f: json.dump({"customFolders": [rt + "/walls"], "favorites": [], "fpsCap": 60, "defaultVolume": 0, "retryQuota": 3, "gamingMode": "off"}, f)
SCREENS = {"PROOF-A": (2560, 1440, 0, 0), "PROOF-B": (2560, 1440, 2560, 0)}
if os.environ.get("E2E_PORTRAIT"):
    SCREENS["PROOF-B"] = (1080, 1920, 2560, 0)
BW = max(x + w for w, h, x, y in SCREENS.values()); BH = max(y + h for w, h, x, y in SCREENS.values())
def half(n): return (SCREENS[n][0] // 2, SCREENS[n][1] // 2)
SPEC = ",".join(f"{n}:{w}x{h}+{x}+{y}" for n, (w, h, x, y) in SCREENS.items())
started = []
def start(args, env, log):
    p = subprocess.Popen(args, env=env, stdout=open(f"{OUT}/{log}", "w"), stderr=subprocess.STDOUT)
    started.append(p); return p
denv = dict(base, ANISPAPER_TEST_OUTPUTS=SPEC, QT_QPA_PLATFORM="offscreen", ANISPAPER_SESSION_TYPE="x11")
if SHM: denv.update(ANISPAPER_SCENE_NO_DMABUF="1", ANISPAPER_NO_DMABUF="1")
venv = dict(base, WAYLAND_DISPLAY="wayland-e2e", QT_QPA_PLATFORM="wayland",
            ANISPAPER_VIEWER_SIZE="1280x720", ANISPAPER_VIEWER_ALLOW_SHM="1")
class Rpc:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(rt + "/anispaper.sock"); self.s.settimeout(30); self.b = b""; self.n = 0
    def call(self, method, params=None, ok=True):
        self.n += 1
        self.s.sendall(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params or {}}).encode() + b"\n")
        while True:
            while b"\n" not in self.b: self.b += self.s.recv(1 << 20)
            line, self.b = self.b.split(b"\n", 1); m = json.loads(line)
            if m.get("id") == self.n:
                if ok: assert "result" in m, (method, m)
                return m.get("result", m)
def preview(r, output):
    p = r.call("preview.frame", {"output": output})
    return Image.open(io.BytesIO(base64.b64decode(p["data"]))).convert("RGB")
def renderers(r):
    return {x["output"]: x for x in r.call("status.get")["renderers"]}
def views(tag):
    """Both viewers at once; returns their window pictures."""
    ps = {n: start([REPO + "/build/anispaper-dmabuf-proof-viewer", n, "4", f"{OUT}/{tag}-{n}.png"], dict(venv, ANISPAPER_VIEWER_SIZE="%dx%d" % half(n)), f"{tag}-{n}.log") for n in SCREENS}
    for p in ps.values(): p.wait(30)
    if not SHM:
        for n in SCREENS:
            line = open(f"{OUT}/{tag}-{n}.log").read()
            if "active=1" not in line:
                failed.append(f"{tag} {n} zero-copy inactive"); print("FAIL", tag, n, "zero-copy inactive", {k: (v["pid"], v["zeroCopy"], v["gamingPaused"], v["bridge"]["width"], v["bridge"]["frameNo"]) for k, v in renderers(Rpc()).items()}, flush=True)
    return {n: Image.open(f"{OUT}/{tag}-{n}.png").convert("RGB").resize(half(n)) for n in SCREENS}
def native_size(mode):
    """The size the renderer should draw the picture at."""
    if WEB == "web-fixed": return FIXED
    if not WEB: return (1920, 1080)
    if mode == "span":
        k = min(1, 3840 / BW, 2160 / BH); return (round(BW * k), round(BH * k))
    names = ["PROOF-A"] if mode == "separate" else list(SCREENS)
    return max((SCREENS[n][:2] for n in names), key=lambda s: s[0] * s[1])
def check_marks(tag, picture):
    """The whole page and nothing else: its corner marks sit in the corners."""
    w, h = picture.size
    got = [picture.getpixel(p) for p in ((3, 3), (w - 4, 3), (3, h - 4), (w - 4, h - 4), (w // 2 - 195, h // 2), (3, h // 2))]
    for want, have in zip(MARKS + ((255, 255, 255), BACK), got):
        if max(abs(a - b) for a, b in zip(want, have)) > 12:
            failed.append(f"{tag} marks"); print("FAIL", tag, "page picture", got, flush=True); return
def side(tag, shots):
    c = Image.new("RGB", (BW // 2, BH // 2), (90, 0, 90))
    for n in SCREENS: c.paste(shots[n], (SCREENS[n][2] // 2, SCREENS[n][3] // 2))
    c.save(f"{OUT}/{tag}-side.png"); return c
def place(frame, pic, fit, ox, oy):
    fx, fy, fw, fh = frame; pw, ph = pic
    if fit == "stretch": w, h = fw, fh
    elif fit == "centre": w, h = pw, ph
    else:
        s = (max if fit == "fill" else min)(fw / pw, fh / ph); w, h = pw * s, ph * s
    return (fx + (fw - w) * (0.5 + ox / 2), fy + (fh - h) * (0.5 + oy / 2), w, h)
def expected(picture, mode, name, fit, ox, oy, native):
    """What the screen should show at half size, from the mockup's formula."""
    sw, sh, sx, sy = SCREENS[name]
    frame = (-sx, -sy, BW, BH) if mode == "span" else (0, 0, sw, sh)
    x, y, w, h = place(frame, native, fit, ox, oy)
    k = 0.5
    # Inverse mapping: output pixel -> picture pixel; outside the picture is black.
    a, e = picture.width / (w * k), picture.height / (h * k)
    return picture.transform(half(name), Image.AFFINE, (a, 0, -x * k * a, 0, e, -y * k * e), Image.BILINEAR)
def diff(a, b):
    return sum(ImageStat.Stat(ImageChops.difference(a, b)).mean) / 3

failed = []
def check(label, value, limit):
    ok = value <= limit
    print(f"{'ok  ' if ok else 'FAIL'} {label}: {value:.2f} (limit {limit})", flush=True)
    if not ok: failed.append(label)
try:
    start(["kwin_wayland", "--virtual", "--width", "2560", "--height", "1440", "--socket", "wayland-e2e", "--no-lockscreen"], dict(base, QT_QPA_PLATFORM=""), "kwin.log")
    daemon = start([REPO + "/build/anis-paperd"], denv, "daemon.log")
    for _ in range(300):
        if os.path.exists(rt + "/anispaper.sock") and os.path.exists(rt + "/wayland-e2e"): break
        time.sleep(0.05)
    r = Rpc()
    for _ in range(100):
        found = [i for i in r.call("catalog.list") if WALL in (i["id"], WEB and i.get("title"))]
        if found: WALL = found[0]["id"]; break
        time.sleep(0.2)
    r.call("settings.set", {"gamingMode": "off"})
    got = r.call("layout.get")
    assert got["mode"] == "separate" and [o["x"] for o in got["outputs"]] == [0, 2560], got
    assert "error" in r.call("wallpaper.apply", {"id": WALL, "output": "*"}, ok=False)

    def freeze(on):
        r.call("settings.set", {"gamingMode": "on" if on else "off"}); time.sleep(0.5)
    def run_case(mode, cases, wait=7):
        time.sleep(wait); freeze(True)
        key = "*" if mode != "separate" else "PROOF-A"
        pid = renderers(r)[key]["pid"]
        for fit, ox, oy in cases:
            pkey = "PROOF-A" if mode == "separate" else mode
            plc = {pkey: {"fit": fit, "ox": ox, "oy": oy}}
            if mode == "separate": plc["PROOF-B"] = plc[pkey]
            r.call("layout.set", {"placement": plc})
            if renderers(r)[key]["pid"] != pid:   # only a change into or out of centre may do this
                freeze(False); time.sleep(7); freeze(True); pid = renderers(r)[key]["pid"]
            tag = f"{mode}-{fit}-{ox}-{oy}"
            shots = views(tag); side(tag, shots)
            for name in SCREENS:
                source = name if mode == "separate" else "*"
                # The whole picture, as the renderer drew it.
                status = renderers(r)[source]["bridge"]
                size = native_size(mode)
                if (status["width"], status["height"]) != size or status["frameNo"] < 2:
                    failed.append(f"{tag} {name} placeholder"); print("FAIL", tag, name, "no picture of", size, status["width"], status["height"], status["frameNo"], flush=True)
                if WEB and renderers(r)[source].get("pageSize") != (list(FIXED) if WEB == "web-fixed" else None):
                    failed.append(f"{tag} pageSize"); print("FAIL", tag, "pageSize", renderers(r)[source].get("pageSize"), flush=True)
                shm = open(BRIDGE + ("_" if source == "*" else source), "rb").read()
                w, h = status["width"], status["height"]
                preview(r, name)  # forces a CPU readback of the frozen frame
                shm = open(BRIDGE + ("_" if source == "*" else source), "rb").read()
                picture = Image.frombytes("RGBA", (w, h), shm[32:32 + w * h * 4]).convert("RGB")
                native = (w, h)
                if WEB: check_marks(f"{tag} {name}", picture)
                want = expected(picture, mode, name, fit, ox, oy, native)
                check(f"{tag} {name} view vs maths (picture {w}x{h})", diff(shots[name], want), 4.0)
                snap = preview(r, name).resize(half(name), Image.BILINEAR)
                check(f"{tag} {name} daemon snapshot vs view", diff(shots[name], snap), 6.0)
            if mode == "span":
                # The two columns at the seam are neighbours in one picture.
                whole = expected(picture, mode, "PROOF-A", fit, ox, oy, native)
                right = expected(picture, mode, "PROOF-B", fit, ox, oy, native)
                joined = Image.new("RGB", (8, 720)); joined.paste(shots["PROOF-A"].crop((1276, 0, 1280, 720)), (0, 0)); joined.paste(shots["PROOF-B"].crop((0, 0, 4, 720)), (4, 0))
                ref = Image.new("RGB", (8, 720)); ref.paste(whole.crop((1276, 0, 1280, 720)), (0, 0)); ref.paste(right.crop((0, 0, 4, 720)), (4, 0))
                check(f"{tag} seam", diff(joined, ref), 5.0)
        print(f"     {mode}: renderer {key} zeroCopy={renderers(r)[key]['zeroCopy']}", flush=True)
        freeze(False)

    r.call("wallpaper.apply", {"id": WALL, "output": "PROOF-A"})
    r.call("wallpaper.apply", {"id": WALL, "output": "PROOF-B"})
    run_case("separate", [("fill", 0, 0), ("fit", 0, 1), ("fit", 1, 0), ("stretch", 0, 0), ("centre", 0, 0), ("centre", 1, -1)])
    r.call("layout.set", {"mode": "span"})
    assert list(renderers(r)) == ["*"], renderers(r)
    anchors = [(f, ox, oy) for f in ("fill",) for ox in (-1, 0, 1) for oy in (-1, 0, 1)]
    run_case("span", anchors + [("fit", -1, 0), ("fit", 1, 0), ("stretch", 0, 0), ("centre", 0, 0), ("centre", 1, 1)])
    r.call("layout.set", {"mode": "clone"})
    run_case("clone", [("fit", 0, 0), ("centre", -1, -1), ("fill", 1, 0)])
    # Drag: many offsets, same renderer process.
    pid = renderers(r)["*"]["pid"]; t = time.time()
    for i in range(200): r.call("layout.set", {"placement": {"clone": {"ox": (i % 100) / 50 - 1}}})
    print(f"     200 layout.set in {time.time() - t:.2f}s")
    assert renderers(r)["*"]["pid"] == pid
    time.sleep(1)
    state = json.load(open(cfg + "/anispaper/wallpapers.json"))
    assert state["version"] == 3 and state["mode"] == "clone" and "*" in state["outputs"] and "PROOF-A" in state["outputs"], state
    r.call("layout.set", {"mode": "separate"})
    assert sorted(renderers(r)) == ["PROOF-A", "PROOF-B"], renderers(r)
    assert r.call("wallpaper.stop", {"output": "*"})["stopped"] and not renderers(r)
    print("FAILED: " + ", ".join(failed) if failed else "ALL CHECKS PASSED")
    assert not failed
finally:
    # Exact processes started here only; the daemon stops its own children.
    for p in reversed(started):
        if p.poll() is None:
            p.terminate()
            try: p.wait(10)
            except subprocess.TimeoutExpired: p.kill()
    shutil.copy(rt + "/anispaper-layout.json", OUT) if os.path.exists(rt + "/anispaper-layout.json") else None
    shutil.rmtree(rt, ignore_errors=True)
