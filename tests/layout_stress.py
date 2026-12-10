#!/usr/bin/env python3
"""Layout under stress, run by hand (needs a GPU, Pillow and a 1920x1080 scene
wallpaper): a disposable daemon with made-up screens that a test can unplug.

    python3 tests/layout_stress.py [wallpaper-id]
    ANISPAPER_SCENE_NO_DMABUF=1   the shared-memory fallback

Mode switches with a wallpaper running (leaked fds, /dev/shm objects, child
processes), a renderer crash in span, screens unplugged and plugged back, apply
and stop with "*" and a real name, a failed shared start, daemon restart."""
import base64, glob, hashlib, io, json, os, shutil, signal, socket, subprocess, sys, tempfile, time
from PIL import Image, ImageStat

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIVE = subprocess.run(["systemctl", "--user", "show", "anispaper.service", "-p", "MainPID", "--value"],
                      capture_output=True, text=True).stdout.strip()
if "STRESS_BUS" not in os.environ:
    # A private bus without service files, as in layout_e2e.py: the disposable
    # daemon must not meet the live one on the session bus.
    with tempfile.TemporaryDirectory(prefix="anis-bus-") as d:
        with open(d + "/bus.conf", "w") as f:
            f.write('<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>'
                    '<policy context="default"><allow send_destination="*"/><allow eavesdrop="true"/>'
                    '<allow own="*"/></policy></busconfig>')
        sys.exit(subprocess.run(["dbus-run-session", "--config-file=" + d + "/bus.conf", "--",
                                 sys.executable, os.path.abspath(__file__), *sys.argv[1:]],
                                env=dict(os.environ, STRESS_BUS="1", STRESS_LIVE=LIVE), timeout=1500).returncode)
LIVE = os.environ["STRESS_LIVE"]
WALL = sys.argv[1] if len(sys.argv) > 1 else "steam:1087876683"
rt = tempfile.mkdtemp(prefix="anis-stress-", dir="/tmp"); os.chmod(rt, 0o700)
cfg = rt + "/config"; os.makedirs(cfg)
# bridgeShmName(): a private runtime dir gets its own names in machine-wide /dev/shm.
BRIDGES = "anispaper-" + hashlib.md5(rt.encode()).hexdigest()[:8] + "-"
screens_file = rt + "/screens"
TWO = "STRESS-A:2560x1440+0+0,STRESS-B:1920x1080+2560+0"
env = dict(os.environ, XDG_RUNTIME_DIR=rt, XDG_CONFIG_HOME=cfg, QT_QPA_PLATFORM="offscreen",
           ANISPAPER_SESSION_TYPE="x11", ANISPAPER_TEST_OUTPUTS="@" + screens_file)
env.pop("WAYLAND_DISPLAY", None)
daemon = None
failed = []


def check(label, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + label + ("" if ok else f": {detail}"), flush=True)
    if not ok: failed.append(label)


def screens(spec):
    with open(screens_file, "w") as f: f.write(spec)


class Rpc:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(300):
            try: self.s.connect(rt + "/anispaper.sock"); break
            except OSError: time.sleep(.05)
        self.s.settimeout(60); self.b = b""; self.n = 0

    def call(self, method, params=None):
        self.n += 1
        self.s.sendall(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params or {}}).encode() + b"\n")
        while True:
            while b"\n" not in self.b: self.b += self.s.recv(1 << 20)
            line, self.b = self.b.split(b"\n", 1); m = json.loads(line)
            if m.get("id") == self.n: return m


def start():
    global daemon
    daemon = subprocess.Popen([REPO + "/build/anis-paperd"], env=env, stdout=open(rt + "/daemon.log", "a"),
                              stderr=subprocess.STDOUT)
    r = Rpc()
    for _ in range(150):
        if any(i["id"] == WALL for i in r.call("catalog.list")["result"]): break
        time.sleep(0.2)
    r.call("settings.set", {"gamingMode": "off"})
    return r


def stop_daemon():
    assert str(daemon.pid) != LIVE
    daemon.terminate(); daemon.wait(15)


def descendants(pid):
    kids = {}
    for stat in glob.glob("/proc/[0-9]*/stat"):
        try:
            fields = open(stat).read().rsplit(")", 1)[1].split()
        except OSError:
            continue
        kids.setdefault(int(fields[1]), []).append((int(stat.split("/")[2]), fields[0]))
    out, todo = [], [pid]
    while todo:
        for child, state in kids.get(todo.pop(), []):
            out.append((child, state)); todo.append(child)
    return out


def snapshot():
    kids = descendants(daemon.pid)
    shm = sorted(n for n in os.listdir("/dev/shm") if n.startswith(BRIDGES)
                 or any(n == f"anispaper-scene-{pid}" for pid, _ in kids))
    return {"children": len(kids), "zombies": sum(s == "Z" for _, s in kids),
            "fds": len(os.listdir(f"/proc/{daemon.pid}/fd")), "shm": shm}


def renderers(r):
    return {x["output"]: x for x in r.call("status.get")["result"]["renderers"]}


def brightness(r, output):
    p = r.call("preview.frame", {"output": output}).get("result")
    if not p: return -1
    img = Image.open(io.BytesIO(base64.b64decode(p["data"]))).convert("L")
    return ImageStat.Stat(img).mean[0]


def wait_frames(r, key, more=3, timeout=30):
    """True once renderer `key` has published `more` new frames."""
    end = time.time() + timeout; first = None
    while time.time() < end:
        x = renderers(r).get(key)
        if x and x["pid"]:
            n = x["bridge"]["frameNo"]
            if first is None: first = n
            elif n >= first + more: return True
        time.sleep(0.5)
    return False


try:
    screens(TWO)
    r = start()
    for name in ("STRESS-A", "STRESS-B"):
        check(f"apply {name}", "result" in r.call("wallpaper.apply", {"id": WALL, "output": name}))
    check("separate renderers draw", wait_frames(r, "STRESS-A") and wait_frames(r, "STRESS-B"))
    base = snapshot()
    print("     baseline separate:", base, flush=True)

    # ---- 50 switches with a wallpaper running ----
    dark = []
    modes = ["clone", "span", "separate"] * 17
    for i, mode in enumerate(modes[:50]):
        reply = r.call("layout.set", {"mode": mode})
        if reply.get("result", {}).get("mode") != mode:
            check(f"switch {i} to {mode}", False, reply); break
        want = ["*"] if mode != "separate" else ["STRESS-A", "STRESS-B"]
        got = sorted(renderers(r))
        if got != want:
            check(f"switch {i} to {mode}: renderers", False, got); break
        if i % 10 == 9:  # now and then let it draw, then look at both screens
            wait_frames(r, want[0], 2)
            for name in ("STRESS-A", "STRESS-B"):
                if brightness(r, name) < 2: dark.append((i, mode, name))
    check("no black screen between switches", not dark, dark)
    # Back to separate to compare with the baseline.
    r.call("layout.set", {"mode": "separate"})
    wait_frames(r, "STRESS-A"); wait_frames(r, "STRESS-B")
    time.sleep(2)
    after = snapshot()
    print("     after 51 switches:  ", after, flush=True)
    check("no extra child processes", after["children"] == base["children"] and not after["zombies"], after)
    check("no leaked fds", after["fds"] <= base["fds"] + 4, (base["fds"], after["fds"]))
    check("no leaked /dev/shm objects", len(after["shm"]) == len(base["shm"]), (base["shm"], after["shm"]))

    # ---- apply and stop with "*" and real names ----
    check("apply * in separate is refused", r.call("wallpaper.apply", {"id": WALL, "output": "*"}).get("error", {}).get("code") == -32602)
    r.call("layout.set", {"mode": "span"})
    reply = r.call("wallpaper.apply", {"id": WALL, "output": "STRESS-B"})
    check("apply with a real name in span feeds every screen",
          reply.get("result", {}).get("output") == "*" and sorted(renderers(r)) == ["*"], reply)
    reply = r.call("wallpaper.stop", {"output": "*"})
    check("stop * stops the shared renderer", reply.get("result", {}).get("stopped") is True and not renderers(r), reply)
    reply = r.call("wallpaper.apply", {"id": WALL, "output": "*"})
    check("apply * after stop *", "result" in reply and wait_frames(r, "*"), reply)

    # ---- the renderer crashes in span ----
    old = renderers(r)["*"]["pid"]
    kids = [pid for pid, _ in descendants(daemon.pid)]
    assert old in kids and str(old) != LIVE, (old, kids)
    os.kill(old, signal.SIGKILL)
    end = time.time() + 30
    while time.time() < end and renderers(r).get("*", {}).get("pid") in (old, 0, None): time.sleep(0.5)
    new = renderers(r).get("*", {}).get("pid")
    check("span renderer restarted after a crash", new not in (old, 0, None), renderers(r))
    check("it draws again", wait_frames(r, "*"))
    for name in ("STRESS-A", "STRESS-B"):
        check(f"{name} shows a picture after the crash", brightness(r, name) >= 2)
    time.sleep(1)
    check("no shm left by the dead renderer", not os.path.exists(f"/dev/shm/anispaper-scene-{old}"))

    # ---- screens unplugged and plugged back in span ----
    pid = renderers(r)["*"]["pid"]
    screens("STRESS-A:2560x1440+0+0")
    time.sleep(4)  # the layout follows screens every 3 s
    views = json.load(open(rt + "/anispaper-layout.json"))["outputs"]
    check("unplugged screen leaves the view file", sorted(views) == ["STRESS-A"] and views["STRESS-A"]["frame"] == [0, 0, 2560, 1440], views)
    check("span over one screen still draws", wait_frames(r, "*") and brightness(r, "STRESS-A") >= 2)
    screens(TWO)
    time.sleep(4)
    views = json.load(open(rt + "/anispaper-layout.json"))["outputs"]
    check("plugged back: both views, span frame", views.get("STRESS-B", {}).get("frame") == [-2560, 0, 4480, 1440], views)
    check("plugged back: draws on both", wait_frames(r, "*") and brightness(r, "STRESS-B") >= 2)
    screens("")
    time.sleep(4)
    check("no screens at all: daemon alive, layout kept",
          daemon.poll() is None and r.call("layout.get")["result"]["mode"] == "span" and "*" in renderers(r))
    screens(TWO)
    time.sleep(4)

    # ---- clone: unplug and replug ----
    r.call("layout.set", {"mode": "clone"})
    check("clone draws", wait_frames(r, "*"))
    screens("STRESS-B:1920x1080+2560+0")
    time.sleep(4)
    check("clone with A unplugged draws on B", wait_frames(r, "*") and brightness(r, "STRESS-B") >= 2)
    screens(TWO)
    time.sleep(4)
    check("clone with A back draws on A", wait_frames(r, "*") and brightness(r, "STRESS-A") >= 2)

    # ---- daemon restart restores mode, placement, wallpaper ----
    r.call("layout.set", {"mode": "span", "placement": {"span": {"fit": "fit", "ox": -0.5}}})
    stop_daemon()
    state = json.load(open(cfg + "/anispaper/wallpapers.json"))
    check("state file version 3", state["version"] == 3 and state["mode"] == "span" and state["outputs"].get("*") == WALL, state)
    r = start()
    time.sleep(3)
    got = r.call("layout.get")["result"]
    check("restart: mode and placement", got["mode"] == "span" and got["placement"]["span"] == {"fit": "fit", "ox": -0.5, "oy": 0}, got)
    check("restart: shared wallpaper runs", "*" in renderers(r) and wait_frames(r, "*"), renderers(r))
    r.call("layout.set", {"mode": "separate"})
    check("back to separate restores both screens", sorted(renderers(r)) == ["STRESS-A", "STRESS-B"], renderers(r))
    stop_daemon()

    # ---- a shared wallpaper that cannot start: the old mode stays ----
    static = None
    r = start()
    for item in r.call("catalog.list")["result"]:
        if item.get("type") not in ("scene", "video", "web"):
            static = item["id"]; break
    stop_daemon()
    if static:
        with open(cfg + "/anispaper/wallpapers.json", "w") as f:
            json.dump({"version": 3, "mode": "separate", "outputs": {"*": static}}, f)
        r = start()
        reply = r.call("layout.set", {"mode": "clone"})
        check("clone with a wallpaper that cannot start is refused", "error" in reply, reply)
        check("mode stays separate", r.call("layout.get")["result"]["mode"] == "separate")
        r.call("layout.set", {"mode": "separate"})
        r.call("wallpaper.apply", {"id": WALL, "output": "STRESS-A"})
        r.call("layout.set", {"mode": "clone"})
        reply = r.call("wallpaper.apply", {"id": static, "output": "*"})
        check("apply that fails in clone keeps the old picture",
              "error" in reply and renderers(r).get("*", {}).get("pid") and wait_frames(r, "*"), (reply, renderers(r)))
        stop_daemon()
    else:
        print("skip: no wallpaper in the catalog that cannot start", flush=True)

    print("FAILED: " + ", ".join(failed) if failed else "ALL CHECKS PASSED")
    sys.exit(1 if failed else 0)
finally:
    if daemon and daemon.poll() is None and str(daemon.pid) != LIVE:
        daemon.terminate()
        try: daemon.wait(15)
        except subprocess.TimeoutExpired: daemon.kill()
    if os.environ.get("STRESS_LOG") and os.path.exists(rt + "/daemon.log"): shutil.copy(rt + "/daemon.log", os.environ["STRESS_LOG"])
    shutil.rmtree(rt, ignore_errors=True)
