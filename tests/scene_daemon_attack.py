#!/usr/bin/env python3
"""Scene wallpapers against a disposable daemon with made-up screens: 3D scenes
are refused in every layout, an engine that hangs on start, on stop or on a
property change is killed rather than waited on, and many starts and stops leave
nothing behind.

  tests/scene_daemon_attack.py anis-paperd anis-paper-scene-engine [--cycles N]

Needs a graphical session and dbus-daemon (exit 77 without them). Runs on a
private session bus that cannot start services: activated ones would outlive
the test.
"""
import json, os, pathlib, shutil, signal, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pause_rules import Daemon, require, skip  # noqa: E402
from scene_failures_smoke import project  # noqa: E402

A, B = "SCN-A", "SCN-B"
THREE_D = "This wallpaper is a 3D scene, which is not supported yet"
failures = []
started = set()  # every engine pid seen, to check none is left behind


def check(label, ok, detail=""):
    print(f"scene_daemon_attack: {'ok  ' if ok else 'FAIL'} {label} {'' if ok else detail}",
          flush=True)
    if not ok:
        failures.append(label)


def alive(pid):
    try:
        return pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


def fds(pid):
    return len(os.listdir(f"/proc/{pid}/fd"))


def rss_kib(pid):
    for line in pathlib.Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    return 0


FAKE = """#!/usr/bin/env python3
import os, signal, sys, time
signal.signal(signal.SIGTERM, signal.SIG_IGN)
if sys.argv[1] == "stop":
    print('{"event":"ready","renderer":"scene"}', flush=True)
while True:
    time.sleep(1)
"""


def three_d(root, sloppy=False):
    """A perspective scene: no orthogonalprojection."""
    project(root)
    scene = json.loads((root / "scene.json").read_text())
    scene["general"] = {"clearcolor": "0 0 0", "fov": 50, "nearz": 0.01, "farz": 10000,
                        "orthogonalprojection": None}  # as the Workshop's 3D scenes have it
    text = json.dumps(scene, indent=1)
    if sloppy:  # what Wallpaper Engine accepts and Qt does not
        text = "// made with the editor\n" + text[:-1] + ", /* end */\n}"
    (root / "scene.json").write_text(text)


def scripted(root):
    """A scene whose user properties of every type feed layers a script also drives."""
    script = ("export function update(value) { "
              "return new Vec3(128 + Math.sin(engine.runtime) * 4, 128, 0); }")
    project(root, objects=[{
        "id": 1, "name": "image1", "image": "models/i.json", "size": "256 256",
        "scale": "1 1 1", "angles": "0 0 0",
        "origin": {"script": script, "value": "128 128 0"},
        "visible": {"user": "flag", "value": True},
        "color": {"user": "tint", "value": "1 1 1"},
        "alpha": {"user": "gain", "value": 1.0},
    }])


def catalog(root, folders):
    project_props = {
        "flag": {"type": "bool", "value": True, "text": "flag"},
        "tint": {"type": "color", "value": "1 1 1", "text": "tint"},
        "gain": {"type": "slider", "value": 1.0, "min": 0, "max": 1, "text": "gain"},
        "mode": {"type": "combo", "value": "a", "text": "mode",
                 "options": [{"label": "a", "value": "a"}, {"label": "b", "value": "b"}]},
        "label": {"type": "textinput", "value": "x", "text": "label"},
    }
    for name, build in folders.items():
        build(root / name)
        meta = json.loads((root / name / "project.json").read_text())
        meta["title"] = "attack " + name
        if name == "props":
            meta["general"] = {"properties": project_props}
        (root / name / "project.json").write_text(json.dumps(meta))


def main():
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("DISPLAY"):
        skip("no graphical session")
    daemon_bin, engine_bin = sys.argv[1], sys.argv[2]
    cycles = int(sys.argv[sys.argv.index("--cycles") + 1]) if "--cycles" in sys.argv else 20
    with tempfile.TemporaryDirectory(prefix="anis-scene-attack-", dir="/tmp") as temporary:
        root = pathlib.Path(temporary)
        for name in ("rt", "cfg/anispaper", "assets", "walls"):
            (root / name).mkdir(parents=True)
        (root / "rt").chmod(0o700)
        catalog(root / "walls", {"flat": project, "3d": three_d,
                                 "3d-sloppy": lambda r: three_d(r, True), "props": scripted})
        fake = root / "fake-engine"
        (root / "cfg/anispaper/settings.json").write_text(json.dumps(
            {"customFolders": [str(root / "walls")], "favorites": [], "fpsCap": 30,
             "defaultVolume": 0, "retryQuota": 3, "gamingMode": "off"}))
        wayland = os.environ["WAYLAND_DISPLAY"]
        if not wayland.startswith("/"):
            wayland = os.environ["XDG_RUNTIME_DIR"] + "/" + wayland
        env = dict(os.environ, XDG_RUNTIME_DIR=str(root / "rt"), XDG_CONFIG_HOME=str(root / "cfg"),
                   WAYLAND_DISPLAY=wayland, ANISPAPER_WE_ASSETS=str(root / "assets"),
                   ANISPAPER_SCENE_ENGINE_BIN=engine_bin, ANISPAPER_SCENE_NO_DMABUF="1",
                   ANISPAPER_TEST_OUTPUTS=f"{A}:640x360+0+0,{B}:640x360+640+0")
        try:
            real(Daemon(daemon_bin, root, env), cycles)
            for mode in ("start", "stop"):
                fake.write_text(FAKE)
                fake.chmod(0o755)
                hanging(Daemon(daemon_bin, root, dict(env, ANISPAPER_SCENE_ENGINE_BIN=str(fake))),
                        fake, mode)
        finally:
            left = [pid for pid in started if alive(pid)]
            check("no engine left running", not left, left)
            for pid in left:  # engines of this test's own daemons only
                os.kill(pid, signal.SIGKILL)
    print(f"scene_daemon_attack: {len(failures)} failure(s)")
    return 1 if failures else 0


def ids_of(daemon, titles=("attack flat", "attack 3d", "attack 3d-sloppy", "attack props")):
    end = time.monotonic() + 15
    while True:
        items = daemon.call("catalog.list")["result"]
        items = items.get("items", items) if isinstance(items, dict) else items
        ids = {i["title"]: i["id"] for i in items}
        if set(titles) <= ids.keys():
            return ids
        require(time.monotonic() < end, f"fixtures not in the catalog: {list(ids)[:5]}")
        time.sleep(0.2)


def running(daemon, output, wallpaper_id, seconds=30):
    status = daemon.wait(f"{wallpaper_id} runs on {output}",
                         lambda s: s.get("wallpaperId") == wallpaper_id and s.get("pid")
                         and s.get("hasFrame") and s.get("state") == "running"
                         and not s.get("fallback"), seconds, output)
    started.add(status["pid"])
    return status


def real(daemon, cycles):
    try:
        ids = ids_of(daemon)
        flat, props = ids["attack flat"], ids["attack props"]

        # --- 3D scenes are refused before anything on screen changes.
        def engines():
            """(output, wallpaper, pid) of every renderer, once none is starting."""
            end = time.monotonic() + 30
            while True:
                renderers = daemon.call("status.get")["result"]["renderers"]
                if all(r.get("state") == "running" and r.get("hasFrame") for r in renderers):
                    return sorted((r["output"], r["wallpaperId"], r["pid"]) for r in renderers)
                require(time.monotonic() < end, f"renderers did not settle: {renderers}")
                time.sleep(0.2)

        for mode, output in (("separate", A), ("clone", "*"), ("span", "*")):
            require("result" in daemon.call("layout.set", {"mode": mode}), f"layout {mode}")
            require("result" in daemon.call("wallpaper.apply", {"id": flat, "output": output}),
                    f"apply flat in {mode}")
            before = engines()
            for name in ("3d", "3d-sloppy"):
                reply = daemon.call("wallpaper.apply", {"id": ids["attack " + name], "output": output})
                message = reply.get("error", {}).get("message", "")
                check(f"{name} refused in {mode}", THREE_D in message, reply)
                time.sleep(0.5)
                check(f"{name} in {mode} leaves the running scene alone", engines() == before)
        daemon.call("layout.set", {"mode": "separate"})
        daemon.call("wallpaper.apply", {"id": flat, "output": A})
        running(daemon, A, flat)

        # --- user properties of every type, changed while a script runs.
        require("result" in daemon.call("wallpaper.apply", {"id": props, "output": A}), "apply props")
        running(daemon, A, props)
        odd = [{"flag": False}, {"flag": 1}, {"tint": "0 1 0"}, {"tint": "nonsense"},
               {"tint": "1 2"}, {"tint": ""}, {"gain": 1e308}, {"gain": -5}, {"gain": "0.5"},
               {"mode": "b"}, {"mode": "unknown"}, {"label": "é中" * 400},
               {"label": "\"; --set-property x"}, {"flag": None, "tint": None}]
        for values in odd:
            reply = daemon.call("wallpaper.setProperties", {"id": props, "values": values})
            if "error" in reply:
                continue  # refused at the door is fine
            status = running(daemon, A, props, 20)
            check(f"engine runs after {json.dumps(values)[:60]}",
                  alive(status["pid"]) and not status.get("safeMode"), status)

        # --- many starts and stops leave nothing behind.
        daemon.call("wallpaper.stop", {"output": A})
        time.sleep(1)
        base_fds, base_rss = fds(daemon.process.pid), rss_kib(daemon.process.pid)
        shm_before = set(os.listdir("/dev/shm"))
        for i in range(cycles):
            require("result" in daemon.call("wallpaper.apply", {"id": flat, "output": A}), "apply")
            running(daemon, A, flat)
            daemon.call("wallpaper.stop", {"output": A})
        time.sleep(2)
        grown_fds = fds(daemon.process.pid) - base_fds
        grown_rss = rss_kib(daemon.process.pid) - base_rss
        print(f"scene_daemon_attack: {cycles} cycles: daemon fds {grown_fds:+d}, "
              f"rss {grown_rss:+d} KiB")
        check(f"daemon fds flat over {cycles} cycles", grown_fds <= 2, grown_fds)
        check(f"daemon memory flat over {cycles} cycles", grown_rss < 4096 + 64 * cycles, grown_rss)
        # other programs share /dev/shm: only this daemon's screens and engines count
        leaked = {name for name in set(os.listdir("/dev/shm")) - shm_before
                  if "SCN-" in name or name.removeprefix("anispaper-scene-") in map(str, started)}
        check("no shared memory left after the cycles", not leaked, leaked)
    finally:
        daemon.close()


def hanging(daemon, fake, mode):
    """The engine ignores stop and SIGTERM: the daemon must kill it, not wait."""
    try:
        ids = ids_of(daemon)
        flat = ids["attack flat"]
        daemon.call("wallpaper.apply", {"id": flat, "output": A})
        status = daemon.wait("fake engine has a pid", lambda s: s.get("pid"), 20, A)
        pid = status["pid"]
        started.add(pid)
        time.sleep(2)
        asked = time.monotonic()
        reply = daemon.call("wallpaper.stop", {"output": A})
        took = time.monotonic() - asked
        check(f"stop answers within 3 s when the engine hangs on {mode}", took < 3.0,
              f"{took:.1f} s {reply}")
        end = time.monotonic() + 3
        while alive(pid) and time.monotonic() < end:
            time.sleep(0.1)
        check(f"an engine hanging on {mode} is killed", not alive(pid), pid)
        if mode == "stop":
            # a property change restarts the engine: the same stop, then a start
            daemon.call("wallpaper.apply", {"id": ids["attack props"], "output": A})
            first = daemon.wait("fake engine has a pid", lambda s: s.get("pid"), 20, A)["pid"]
            started.add(first)
            asked = time.monotonic()
            daemon.call("wallpaper.setProperties", {"id": ids["attack props"], "values": {"gain": 0.5}})
            took = time.monotonic() - asked
            check("a property change answers within 3 s when the engine hangs", took < 3.0,
                  f"{took:.1f} s")
            end = time.monotonic() + 3
            while alive(first) and time.monotonic() < end:
                time.sleep(0.1)
            check("the hanging engine is gone after a property change", not alive(first), first)
            started.add(daemon.status(A).get("pid") or 0)
            check("daemon still answers", "result" in daemon.call("status.get"))
    finally:
        daemon.close()


def on_private_bus(main=main):
    if not shutil.which("dbus-daemon"):
        skip("needs dbus-daemon")
    with tempfile.TemporaryDirectory(prefix="anis-bus-", dir="/tmp") as directory:
        config = pathlib.Path(directory) / "bus.conf"
        config.write_text(
            "<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><policy context='default'>"
            "<allow send_destination='*'/><allow receive_sender='*'/><allow own='*'/>"
            "</policy></busconfig>")
        bus = subprocess.Popen(["dbus-daemon", "--config-file", str(config), "--nofork",
                                "--print-address"], stdout=subprocess.PIPE, text=True)
        try:
            os.environ["DBUS_SESSION_BUS_ADDRESS"] = bus.stdout.readline().strip()
            return main()
        finally:
            bus.terminate()
            bus.wait()


if __name__ == "__main__":
    try:
        raise SystemExit(on_private_bus())
    except AssertionError as error:
        print(f"scene_daemon_attack: FAIL {error}")
        raise SystemExit(1)
