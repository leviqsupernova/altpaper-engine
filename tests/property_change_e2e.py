#!/usr/bin/env python3
"""wallpaper.setProperties without a blink, run by hand (needs a GPU, an X
display, kwin_wayland, ffmpeg): a disposable daemon and the proof viewer in a
private virtual KWin, which reports every change of what is on screen.

    python3 tests/property_change_e2e.py <log-dir> [scene-id property value]
    E2E_SHM=1   the shared-memory fallback

A page with a property listener must change without a restart; one without, a
video and a scene are restarted with the old picture left up.  No black and no
preview (magenta here) picture may be seen.  Applying another wallpaper at the
end is the control: the viewer must see that."""
import json, os, re, shutil, socket, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if "E2E_BUS" not in os.environ:
    with tempfile.TemporaryDirectory(prefix="anis-bus-") as d:
        with open(d + "/bus.conf", "w") as f:
            f.write('<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>'
                    '<policy context="default"><allow send_destination="*"/><allow eavesdrop="true"/>'
                    '<allow own="*"/></policy></busconfig>')
        env = {k: v for k, v in os.environ.items() if k not in ("DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY")}
        sys.exit(subprocess.run(["dbus-run-session", "--config-file=" + d + "/bus.conf", "--",
                                 sys.executable, os.path.abspath(__file__), *sys.argv[1:]],
                                env=dict(env, E2E_BUS="1"), timeout=900).returncode)
OUT = os.path.abspath(sys.argv[1]); os.makedirs(OUT, exist_ok=True)
SCENE = sys.argv[2:5]
SHM = os.environ.get("E2E_SHM") == "1"
rt = tempfile.mkdtemp(prefix="anis-prop-", dir="/tmp"); os.chmod(rt, 0o700)
cfg = rt + "/config"; os.makedirs(cfg + "/anispaper")
base = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=cfg)
base.pop("WAYLAND_DISPLAY", None)
denv = dict(base, ANISPAPER_TEST_OUTPUTS="PROP-A:1280x720+0+0", QT_QPA_PLATFORM="offscreen",
            ANISPAPER_SESSION_TYPE="x11")
if SHM: denv.update(ANISPAPER_SCENE_NO_DMABUF="1", ANISPAPER_NO_DMABUF="1")
venv = dict(base, WAYLAND_DISPLAY="wayland-e2e", QT_QPA_PLATFORM="wayland", ANISPAPER_VIEWER_SIZE="640x360",
            ANISPAPER_VIEWER_ALLOW_SHM="1", ANISPAPER_VIEWER_WATCH="1")

# The default of "tone" is "red"; the pages paint the one they are told.
PAINT = "function paint(p){if(p&&p.tone)document.body.style.background=p.tone.value}"
PAGES = {
    "listener": "<body><script>%s;window.wallpaperPropertyListener={applyUserProperties:paint}</script>" % PAINT,
    # No listener: only the test can see what it was started with.  Slow to load,
    # so that a restart has a gap to cover.
    "silent": "<body><script>%s;var t=Date.now();while(Date.now()-t<1500);"
              "setTimeout(function(){paint(window.__anispaperUserProperties)},0)</script>" % PAINT,
}
TONES = {"red": (255, 0, 0), "lime": (0, 255, 0), "blue": (0, 0, 255)}
PROPERTIES = {"general": {"properties": {"tone": {"type": "textinput", "text": "tone", "value": "red"}}}}

def wallpaper(name, kind, file, properties=PROPERTIES):
    with open(f"{rt}/walls/{name}/project.json", "w") as f:
        json.dump(dict(properties, type=kind, file=file, title=name, preview="preview.png"), f)
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=magenta:size=640x360", "-frames:v", "1",
                    f"{rt}/walls/{name}/preview.png"], check=True)

for name, html in PAGES.items():
    os.makedirs(f"{rt}/walls/{name}")
    with open(f"{rt}/walls/{name}/index.html", "w") as f: f.write(html)
    wallpaper(name, "web", "index.html")
os.makedirs(rt + "/walls/video")
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=cyan:size=640x360:rate=30:duration=4",
                "-pix_fmt", "yuv420p", rt + "/walls/video/clip.mp4"], check=True)
# A video keeps only the properties the player reads.
wallpaper("video", "video", "clip.mp4", {"general": {"properties": {"speed": {"type": "slider", "value": 1}}}})
with open(cfg + "/anispaper/settings.json", "w") as f:
    json.dump({"customFolders": [rt + "/walls"], "favorites": [], "fpsCap": 60, "defaultVolume": 0,
               "retryQuota": 3, "gamingMode": "off"}, f)

started, failed = [], []
def start(args, env, log):
    p = subprocess.Popen(args, env=env, stdout=open(f"{OUT}/{log}", "w"), stderr=subprocess.STDOUT)
    started.append(p); return p
def check(ok, message):
    print(("ok   " if ok else "FAIL ") + message, flush=True)
    if not ok: failed.append(message)
class Rpc:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(rt + "/anispaper.sock"); self.s.settimeout(30)
        self.b = b""; self.n = 0
    def call(self, method, params=None):
        self.n += 1
        self.s.sendall(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params or {}}).encode() + b"\n")
        while True:
            while b"\n" not in self.b: self.b += self.s.recv(1 << 20)
            line, self.b = self.b.split(b"\n", 1); m = json.loads(line)
            if m.get("id") == self.n:
                assert "result" in m, (method, m)
                return m["result"]
def row(r): return next(iter(r.call("status.get")["renderers"]), {})
def running(r, wall):
    for _ in range(200):
        now = row(r)
        if now.get("wallpaperId") == wall and now.get("hasFrame") and not now.get("fallback"): return now
        time.sleep(0.1)
    raise AssertionError(f"{wall} never ran: {row(r)}")

def seen(log):
    text = open(f"{OUT}/{log}").read()
    colours = [tuple(map(int, c)) for c in re.findall(r"colour=(\d+),(\d+),(\d+)", text)]
    return text.count("BLANK"), colours, re.search(r"grabs=(\d+)", text)
def near(a, b): return max(abs(x - y) for x, y in zip(a, b)) < 60

def watch(r, tag, wall, changes):
    """Runs the changes under the viewer's eye; returns the pids seen."""
    r.call("wallpaper.apply", {"id": wall, "output": "PROP-A"})
    running(r, wall); time.sleep(3)
    viewer = start([REPO + "/build/anispaper-dmabuf-proof-viewer", "PROP-A", str(7 + 5 * len(changes))], venv, tag + ".log")
    time.sleep(7)
    pids = [row(r)["pid"]]
    for change in changes:
        change()
        time.sleep(5)
        pids.append(row(r)["pid"])
    viewer.wait(60)
    return pids

try:
    start(["kwin_wayland", "--virtual", "--width", "1280", "--height", "720", "--socket", "wayland-e2e",
           "--no-lockscreen"], dict(base, QT_QPA_PLATFORM=""), "kwin.log")
    start([REPO + "/build/anis-paperd"], denv, "daemon.log")
    for _ in range(300):
        if os.path.exists(rt + "/anispaper.sock") and os.path.exists(rt + "/wayland-e2e"): break
        time.sleep(0.05)
    r = Rpc()
    ids = {}
    for _ in range(100):
        ids = {i["title"]: i["id"] for i in r.call("catalog.list")}
        if {"listener", "silent", "video"} <= ids.keys() and (not SCENE or SCENE[0] in ids.values()): break
        time.sleep(0.2)

    def tone(name, value):
        return lambda: r.call("wallpaper.setProperties", {"id": ids[name], "values": {"tone": value}})

    def speed(value):
        return lambda: r.call("wallpaper.setProperties", {"id": ids["video"], "values": {"speed": value}})

    for name in ("listener", "silent", "video"):
        changes = [speed(1.5), speed(2)] if name == "video" else [tone(name, "lime"), tone(name, "blue")]
        pids = watch(r, name, ids[name], changes)
        blank, colours, grabs = seen(name + ".log")
        want = [(0, 255, 255)] if name == "video" else [TONES[t] for t in ("red", "lime", "blue")]
        check(grabs and int(grabs[1]) > 100, f"{name}: the viewer watched ({grabs and grabs[1]} grabs)")
        check(blank == 0, f"{name}: no black picture ({blank})")
        check(len(colours) == len(want) and all(map(near, colours, want)), f"{name}: only the old and new pictures {colours}")
        if name == "listener": check(len(set(pids)) == 1, f"{name}: changed without a restart {pids}")
        else: check(len(set(pids)) == 3, f"{name}: restarted for each change {pids}")

    if SCENE:
        wall, key, value = SCENE
        pids = watch(r, "scene", wall, [lambda: r.call("wallpaper.setProperties", {"id": wall, "values": {key: json.loads(value)}})])
        blank, colours, grabs = seen("scene.log")
        check(len(set(pids)) == 2 and blank == 0, f"scene: restarted, no black picture ({blank}) {pids}")
        print("     scene mean colours:", colours)

    watch(r, "control", ids["listener"],
          [lambda: r.call("wallpaper.apply", {"id": ids["video"], "output": "PROP-A"})])
    blank, colours, _ = seen("control.log")
    check(len(colours) > 1, f"control: the viewer sees another wallpaper come up {colours}")
    print("FAILED: " + "; ".join(failed) if failed else "ALL CHECKS PASSED")
    assert not failed
finally:
    # Exact processes started here only; the daemon stops its own children.
    for p in reversed(started):
        if p.poll() is None:
            p.terminate()
            try: p.wait(10)
            except subprocess.TimeoutExpired: p.kill()
    shutil.rmtree(rt, ignore_errors=True)
