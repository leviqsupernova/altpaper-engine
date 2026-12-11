#!/usr/bin/env python3
"""Bad input, floods and odd state files for layout.get/set, against a
disposable daemon with made-up screens.  No GPU and no wallpaper needed."""
import json, os, shutil, socket, stat, subprocess, sys, tempfile, time

# zoom, mirror and colour at rest: every placement carries them
REST = {"zoom": 1, "flip": False, "brightness": 0, "contrast": 0, "saturation": 0}


daemon = sys.argv[1]
root = tempfile.mkdtemp(prefix="anispaper-layout-attack-", dir="/tmp")
runtime, config = root + "/runtime", root + "/config"
os.makedirs(runtime, 0o700)
state_dir = config + "/anispaper"
state_path = state_dir + "/wallpapers.json"
SCREENS = "ATK-A:2560x1440+0+0,ATK-B:1920x1080+2560+0"
env = os.environ | {
    "XDG_RUNTIME_DIR": runtime, "XDG_CONFIG_HOME": config, "HOME": root,
    "QT_QPA_PLATFORM": "offscreen", "DBUS_SESSION_BUS_ADDRESS": "unix:path=/nonexistent",
    "ANISPAPER_TEST_OUTPUTS": SCREENS,
}
process = None
failed = []


def check(label, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + label + ("" if ok else f": {detail}"), flush=True)
    if not ok:
        failed.append(label)


class Rpc:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(200):
            try:
                self.s.connect(runtime + "/anispaper.sock"); break
            except OSError:
                time.sleep(.05)
        self.s.settimeout(10)
        self.f = self.s.makefile("rwb")
        self.n = 0

    def raw(self, line):
        self.f.write(line + b"\n"); self.f.flush()
        return json.loads(self.f.readline())

    def call(self, method, params=...):
        self.n += 1
        return self.raw(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method,
                                    "params": {} if params is ... else params}).encode())


def start(files=None):
    global process
    shutil.rmtree(config, ignore_errors=True)
    os.makedirs(state_dir)
    if files is not None:
        with open(state_path, "w") as f:
            f.write(files if isinstance(files, str) else json.dumps(files))
    process = subprocess.Popen([daemon], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return Rpc()


def stop():
    process.terminate(); process.wait(10)


def saved():
    with open(state_path) as f:
        return json.load(f)


try:
    # ---- the reply matches the UI contract, field by field ----
    r = start()
    got = r.call("layout.get")["result"]
    check("layout.get has exactly mode, outputs, placement", sorted(got) == ["mode", "outputs", "placement"], got)
    check("outputs are name,x,y,width,height,scale",
          all(sorted(o) == ["height", "name", "scale", "width", "x", "y"] for o in got["outputs"]), got)
    check("every placement has fit, position, zoom, mirror and colour",
          all(sorted(p) == sorted(["fit", "ox", "oy", *REST]) for p in got["placement"].values()), got)
    check("separate keys are output names", {"ATK-A", "ATK-B"} <= set(got["placement"]), got)
    check("layout.get with params [] is refused", "error" in r.call("layout.get", []))

    # ---- bad layout.set: refused with -32602 and nothing changes ----
    before = r.call("layout.get")["result"]
    bad = [
        {"mode": "tile"}, {"mode": "Span"}, {"mode": "SPAN"}, {"mode": 1}, {"mode": None},
        {"mode": ["span"]}, {"mode": ""},
        {"placement": {"ATK-A": {"fit": "Fill"}}}, {"placement": {"ATK-A": {"fit": "FIT"}}},
        {"placement": {"ATK-A": {"fit": "cover"}}}, {"placement": {"ATK-A": {"fit": "center"}}},
        {"placement": {"ATK-A": {"fit": None}}}, {"placement": {"ATK-A": {"fit": 1}}},
        {"placement": {"ATK-A": {"ox": 1.0001}}}, {"placement": {"ATK-A": {"oy": -1.5}}},
        {"placement": {"ATK-A": {"ox": None}}}, {"placement": {"ATK-A": {"ox": "0.5"}}},
        {"placement": {"ATK-A": {"ox": True}}}, {"placement": {"ATK-A": {"ox": 1e308}}},
        {"placement": {"ATK-A": {"ox": [0]}}}, {"placement": {"ATK-A": {"zoom": 0.5}}},
        {"placement": {"ATK-A": {"zoom": 4.5}}}, {"placement": {"ATK-A": {"flip": 1}}},
        {"placement": {"ATK-A": {"brightness": 1.5}}}, {"placement": {"ATK-A": {"saturation": "1"}}},
        {"placement": {"ATK-A": None}}, {"placement": {"ATK-A": []}}, {"placement": {"ATK-A": "fill"}},
        {"placement": {"": {"fit": "fit"}}}, {"placement": {"x" * 257: {"fit": "fit"}}},
        {"placement": []}, {"placement": None}, {"placement": "fill"},
        {"mode": "span", "placement": {"span": {"ox": 2}}},  # all or nothing
        {"mode": "span", "speed": 1},
    ]
    for params in bad:
        reply = r.call("layout.set", params)
        check(f"refused {json.dumps(params)[:70]}", reply.get("error", {}).get("code") == -32602, reply)
    for params in ([], None, "span", 1):
        reply = r.call("layout.set", params)
        check(f"refused params {json.dumps(params)}", reply.get("error", {}).get("code") == -32602, reply)
    # NaN and Infinity are not JSON: a parse error, and the daemon lives on.
    for literal in (b"NaN", b"Infinity", b"-Infinity"):
        reply = r.raw(b'{"jsonrpc":"2.0","id":7,"method":"layout.set","params":{"placement":{"ATK-A":{"ox":'
                      + literal + b'}}}}')
        check(f"ox {literal.decode()} is refused", "error" in reply, reply)
    check("bad calls changed nothing", r.call("layout.get")["result"] == before, r.call("layout.get"))

    # ---- odd but valid ----
    check("empty object is a no-op", r.call("layout.set", {})["result"] == before)
    check("empty placement is a no-op", r.call("layout.set", {"placement": {}})["result"] == before)
    got = r.call("layout.set", {"placement": {"ATK-A": {"ox": 1, "oy": -1}}})["result"]
    check("integer edges -1 and 1 are accepted", got["placement"]["ATK-A"] == {"fit": "fill", "ox": 1, "oy": -1, **REST}, got)
    got = r.call("layout.set", {"placement": {"ATK-B": {"ox": -0.0}}})["result"]
    check("-0 is accepted", got["placement"]["ATK-B"]["ox"] == 0, got)
    got = r.call("layout.set", {"mode": "span", "placement": {"span": {"fit": "centre"}}})["result"]
    check("mode and placement in one call", got["mode"] == "span" and got["placement"]["span"]["fit"] == "centre", got)
    check("apply * with an unknown id fails cleanly",
          "error" in r.call("wallpaper.apply", {"id": "steam:0", "output": "*"}))
    r.call("layout.set", {"mode": "separate"})
    check("apply * in separate mode is refused",
          r.call("wallpaper.apply", {"id": "steam:0", "output": "*"}).get("error", {}).get("code") == -32602)
    check("stop * with nothing running", r.call("wallpaper.stop", {"output": "*"}).get("result", {}).get("stopped") is False)

    # A placement for a screen that is not there must not lock out real screens:
    # the UI may keep sending keys for unplugged screens.
    for i in range(70):
        r.call("layout.set", {"placement": {f"GONE-{i}": {"fit": "fit"}}})
    reply = r.call("layout.set", {"placement": {"ATK-B": {"fit": "stretch"}}})
    check("real screen still settable after 70 unknown keys",
          reply.get("result", {}).get("placement", {}).get("ATK-B", {}).get("fit") == "stretch", reply)
    reply = r.call("layout.set", {"placement": {"clone": {"fit": "fit"}}})
    check("clone key still settable after 70 unknown keys",
          reply.get("result", {}).get("placement", {}).get("clone", {}).get("fit") == "fit", reply)

    # ---- a dragged slider: 1000 calls, one renderer-free daemon stays responsive ----
    r.call("layout.set", {"mode": "clone"})
    t = time.time()
    for i in range(1000):
        reply = r.call("layout.set", {"placement": {"clone": {"ox": (i % 201) / 100 - 1, "oy": 0.25}}})
        if "result" not in reply:
            break
    elapsed = time.time() - t
    check(f"1000 layout.set answered ({elapsed:.2f}s)", "result" in reply and elapsed < 10, reply)
    check("the last one wins", r.call("layout.get")["result"]["placement"]["clone"]["ox"] == (999 % 201) / 100 - 1)
    time.sleep(0.6)
    check("saved after the drag stops", saved().get("placement", {}).get("clone", {}).get("ox") == (999 % 201) / 100 - 1,
          saved())

    # ---- 50 mode switches, no wallpaper ----
    for i in range(50):
        mode = ("separate", "clone", "span")[i % 3]
        got = r.call("layout.set", {"mode": mode})["result"]
        if got["mode"] != mode:
            break
    check("50 mode switches", got["mode"] == mode, got)
    views = json.load(open(runtime + "/anispaper-layout.json"))["outputs"]
    want_source = "*" if mode != "separate" else "ATK-A"
    check("view file follows the last switch", views["ATK-A"]["source"] == want_source, views)
    stop()

    # ---- state files ----
    r = start({"version": 1, "outputs": {"ATK-A": "steam:1"}})
    got = r.call("layout.get")["result"]
    check("version 1 loads as separate", got["mode"] == "separate", got)
    r.call("layout.set", {"placement": {"ATK-A": {"oy": 1}}})
    stop()
    s = saved()
    check("version 1 is rewritten as 3 keeping its wallpaper",
          s["version"] == 3 and s["outputs"] == {"ATK-A": "steam:1"} and s["placement"]["ATK-A"]["oy"] == 1, s)

    r = start({"version": 2, "outputs": {"ATK-B": "steam:2"}, "identities": {"ATK-B": "edid:x"}})
    r.call("layout.set", {"mode": "clone"})
    stop()
    s = saved()
    check("version 2 keeps outputs and identities",
          s["outputs"].get("ATK-B") == "steam:2" and s["identities"].get("ATK-B") == "edid:x", s)

    weird = {"version": 3, "mode": "tile", "outputs": {},
             "placement": {"ATK-A": {"fit": "cover", "ox": 5, "oy": "x"}, "ATK-B": "fit",
                           "span": {"fit": "fit", "ox": -7}, "": {"fit": "fit"}}}
    r = start(weird)
    got = r.call("layout.get")["result"]
    check("bad mode in the file falls back to separate", got["mode"] == "separate", got)
    check("bad values in the file are clamped or defaulted",
          got["placement"]["ATK-A"] == {"fit": "fill", "ox": 1, "oy": 0, **REST}
          and got["placement"]["span"] == {"fit": "fit", "ox": -1, "oy": 0, **REST}
          and got["placement"]["ATK-B"]["fit"] == "fill" and "" not in got["placement"], got)
    stop()

    for label, content in (("corrupt", '{"version": 3, "mode": "span", "outp'), ("not an object", "[1,2]"),
                           ("version 4", json.dumps({"version": 4, "mode": "span", "outputs": {}})),
                           ("empty", "")):
        r = start(content)
        reply = r.call("layout.get")
        check(f"{label} file: daemon answers, separate",
              reply.get("result", {}).get("mode") == "separate", reply)
        stop()

    # A read-only config dir: layout still works, nothing is written.
    r = start({"version": 3, "mode": "span", "placement": {"span": {"fit": "fit"}}, "outputs": {}})
    os.chmod(state_dir, stat.S_IRUSR | stat.S_IXUSR)
    try:
        reply = r.call("layout.set", {"mode": "clone", "placement": {"clone": {"ox": 0.5}}})
        check("read-only config: layout.set still answers", reply.get("result", {}).get("mode") == "clone", reply)
        time.sleep(0.6)
        check("read-only config: daemon alive", process.poll() is None)
        stop()
        check("read-only config: file left as it was", saved()["mode"] == "span", saved())
    finally:
        os.chmod(state_dir, 0o700)

    r = start({"version": 3, "mode": "span", "placement": {"span": {"fit": "centre", "ox": 0.5, "oy": -0.25}},
               "outputs": {"*": "steam:9", "ATK-A": "steam:1"}})
    got = r.call("layout.get")["result"]
    check("version 3 restores mode and placement",
          got["mode"] == "span" and got["placement"]["span"] == {"fit": "centre", "ox": 0.5, "oy": -0.25, **REST}, got)
    stop()
    s = saved()
    check("an unknown wallpaper id is kept for later", s["outputs"].get("*") == "steam:9", s)

    print("FAILED: " + ", ".join(failed) if failed else "layout_attack: ok")
    sys.exit(1 if failed else 0)
finally:
    if process and process.poll() is None:
        process.kill()
    shutil.rmtree(root, ignore_errors=True)
