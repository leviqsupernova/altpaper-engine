#!/usr/bin/env python3
"""Attacks on the pause rules, on a disposable daemon (see pause_rules.py for
the setup): every pair of reasons in every order of ending, fast toggling,
bad D-Bus reports, a web page that never finishes loading, the held picture,
and mute across a restart.

--measure SECONDS also prints paused CPU and GPU time per wallpaper type
(video, web, and a Workshop scene when one is installed).
"""
import itertools, json, os, pathlib, shutil, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pause_rules import Daemon, cpu_ticks, require, skip, HZ  # noqa: E402

OUTPUT, SECOND = "PAUSE-1", "PAUSE-2"
SCENE = "steam:1716195580"  # small Workshop scene, read only; skipped when absent


def tree(root):
    children = {}
    for entry in os.listdir("/proc"):
        if entry.isdigit():
            try:
                ppid = int(pathlib.Path(f"/proc/{entry}/stat").read_text().rsplit(")", 1)[1].split()[1])
            except OSError:
                continue
            children.setdefault(ppid, []).append(int(entry))
    result, todo = [], [root]
    while todo:
        pid = todo.pop()
        result.append(pid)
        todo += children.get(pid, [])
    return result


def gpu_ns(root):
    """GPU time (drm-engine-* fdinfo) used so far by a process tree."""
    total, seen = 0, set()
    for pid in tree(root):
        try:
            fds = os.listdir(f"/proc/{pid}/fdinfo")
        except OSError:
            continue
        for fd in fds:
            try:
                text = pathlib.Path(f"/proc/{pid}/fdinfo/{fd}").read_text()
            except OSError:
                continue
            client = next((l.split()[1] for l in text.splitlines() if l.startswith("drm-client-id:")), None)
            if client is None or client in seen:
                continue
            seen.add(client)
            total += sum(int(l.split()[1]) for l in text.splitlines()
                         if l.startswith("drm-engine-") and l.split()[1].isdigit())
    return total


def usage(pid, seconds):
    cpu, gpu = cpu_ticks(pid), gpu_ns(pid)
    time.sleep(seconds)
    return ((cpu_ticks(pid) - cpu) * 100 / HZ / seconds, (gpu_ns(pid) - gpu) / 1e7 / seconds)


def main():
    measure = 0
    if "--measure" in sys.argv:
        measure = int(sys.argv[sys.argv.index("--measure") + 1])
    binary = sys.argv[1]
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("DISPLAY"):
        skip("no graphical session")
    if not all(map(shutil.which, ("ffmpeg", "dbus-daemon"))):
        skip("needs ffmpeg and dbus")
    try:
        import dbus, dbus.lowlevel, dbus.service  # noqa: F401
    except ImportError:
        skip("needs python-dbus")
    with tempfile.TemporaryDirectory(prefix="anis-bus-", dir="/tmp") as directory:
        config = pathlib.Path(directory) / "bus.conf"
        config.write_text(
            "<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><policy context='default'>"
            "<allow send_destination='*'/><allow receive_sender='*'/><allow own='*'/>"
            "</policy></busconfig>")
        private = subprocess.Popen(["dbus-daemon", "--config-file", str(config), "--nofork",
                                    "--print-address"], stdout=subprocess.PIPE, text=True)
        try:
            os.environ["DBUS_SESSION_BUS_ADDRESS"] = private.stdout.readline().strip()
            return attack(binary, measure, dbus)
        finally:
            private.terminate()
            private.wait()


def attack(binary, measure, dbus):
    bus = dbus.SessionBus()
    screen_saver = dbus.service.BusName("org.freedesktop.ScreenSaver", bus)  # noqa: F841
    failures = []

    def check(label, ok, detail=""):
        print(f"pause_attack: {'ok  ' if ok else 'FAIL'} {label} {detail if not ok else ''}")
        if not ok:
            failures.append(label)

    def lock(state):
        signal = dbus.lowlevel.SignalMessage("/ScreenSaver", "org.freedesktop.ScreenSaver",
                                             "ActiveChanged")
        signal.append(state, signature="b")
        bus.send_message(signal)
        bus.flush()

    def gaming():
        return dbus.Interface(bus.get_object("org.anispaper.Daemon", "/Gaming"),
                              "org.anispaper.Gaming")

    with tempfile.TemporaryDirectory(prefix="anis-attack-", dir="/tmp") as temporary:
        root = pathlib.Path(temporary)
        for name in ("rt", "cfg/anispaper", "drm/card0-" + OUTPUT, "drm/card0-" + SECOND,
                     "walls/video", "walls/web", "walls/hang"):
            (root / name).mkdir(parents=True)
        (root / "rt").chmod(0o700)
        dpms = root / "drm" / ("card0-" + OUTPUT) / "dpms"
        dpms.write_text("On\n")
        (root / "drm" / ("card0-" + SECOND) / "dpms").write_text("On\n")
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "testsrc=size=1280x720:rate=30:duration=4", "-pix_fmt", "yuv420p",
                        str(root / "walls/video/clip.mp4")], check=True)
        (root / "walls/video/project.json").write_text(
            json.dumps({"type": "video", "file": "clip.mp4", "title": "attack video"}))
        busy = ("<script>let x=0;setInterval(()=>{for(let i=0;i<2e5;i++);},4);"
                "(function f(){d.style.marginLeft=(x=(x+7)%500)+'px';requestAnimationFrame(f)})()"
                "</script>")
        page = ("<body style='margin:0;background:#246'><div id=d style='width:99px;height:99px;"
                "background:#0f0'></div>" + busy)
        (root / "walls/web/index.html").write_text(page)
        (root / "walls/web/project.json").write_text(
            json.dumps({"type": "web", "file": "index.html", "title": "attack web"}))
        # An image that never arrives: the page animates but never finishes loading.
        os.mkfifo(root / "walls/hang/never.png")
        (root / "walls/hang/index.html").write_text(
            page.replace("</div>", "</div><img src='never.png'>"))
        (root / "walls/hang/project.json").write_text(
            json.dumps({"type": "web", "file": "index.html", "title": "attack hang"}))
        settings_path = root / "cfg/anispaper/settings.json"
        settings_path.write_text(json.dumps(
            {"customFolders": [str(root / "walls")], "favorites": [], "fpsCap": 60,
             "defaultVolume": 0.5, "retryQuota": 3, "gamingMode": "off"}))
        wayland = os.environ["WAYLAND_DISPLAY"]
        if not wayland.startswith("/"):
            wayland = os.environ["XDG_RUNTIME_DIR"] + "/" + wayland
        env = dict(os.environ, XDG_RUNTIME_DIR=str(root / "rt"), XDG_CONFIG_HOME=str(root / "cfg"),
                   WAYLAND_DISPLAY=wayland, ANISPAPER_DRM_DIR=str(root / "drm"),
                   ANISPAPER_TEST_OUTPUTS=f"{OUTPUT}:1280x720+0+0,{SECOND}:1280x720+1280+0")
        daemon = Daemon(binary, root, env)
        try:
            end = time.monotonic() + 15
            while True:
                items = daemon.call("catalog.list")["result"]
                items = items.get("items", items) if isinstance(items, dict) else items
                ids = {i["title"]: i["id"] for i in items}
                has_scene = any(i["id"] == SCENE for i in items)
                if {"attack video", "attack web", "attack hang"} <= ids.keys():
                    break
                require(time.monotonic() < end, f"fixtures not in the catalog: {list(ids)[:5]}")
                time.sleep(0.2)

            def apply(wallpaper_id, output=OUTPUT):
                require("result" in daemon.call("wallpaper.apply", {"id": wallpaper_id, "output": output}),
                        f"apply {wallpaper_id}")
                return daemon.wait(f"{wallpaper_id} running",
                                   lambda s: s.get("hasFrame") and not s.get("fallback")
                                   and s.get("wallpaperId") == wallpaper_id, 30, output)

            def frames(output=OUTPUT):
                return daemon.status(output)["bridge"]["frameNo"]

            def resumes_within(seconds, output=OUTPUT):
                start, first = time.monotonic(), frames(output)
                while time.monotonic() - start < seconds:
                    if frames(output) != first:
                        return time.monotonic() - start
                    time.sleep(0.02)
                return None

            # --- settings with wrong types: every new key, refused, nothing changes.
            before = daemon.call("settings.get")["result"]
            for key in ("paused", "pauseOnFullscreen", "pauseOnMaximized", "muted"):
                for bad in (1, 0, "true", None, [], {}, 1.5):
                    reply = daemon.call("settings.set", {key: bad})
                    check(f"settings.set {key}={bad!r} refused", "error" in reply, reply)
            for bad in ([""] * 3, ["a"], ["x" * 129], ["ok"] * 1 + [str(i) * 2 for i in range(1000)],
                        "steam", [1], None):
                reply = daemon.call("settings.set", {"gamingBlacklist": bad})
                ok = "error" in reply or (bad == [""] * 3 and reply["result"])
                check(f"gamingBlacklist {str(bad)[:30]} refused or harmless", ok, reply)
            reply = daemon.call("settings.set", {"gamingBlacklist": ["  Sober  ", "SOBER", "Wine Game"]})
            stored = daemon.call("settings.get")["result"]["gamingBlacklist"]
            check("blacklist trimmed, lowercased, deduplicated", stored == ["sober", "wine game"],
                  stored)
            daemon.set(gamingBlacklist=[])
            after = daemon.call("settings.get")["result"]
            check("refused patches change nothing",
                  all(after[k] == before[k] for k in ("paused", "pauseOnFullscreen",
                                                      "pauseOnMaximized", "muted")), after)

            # --- bad window reports: wrong D-Bus type, unknown names, many names.
            proxy = gaming()
            try:
                bus.call_blocking("org.anispaper.Daemon", "/Gaming", "org.anispaper.Gaming",
                                  "setCoveredOutputs", "s", ["PAUSE-1"])
                check("string instead of list refused", False, "accepted")
            except dbus.DBusException:
                check("string instead of list refused", True)
            apply(ids["attack video"])
            proxy.setCoveredOutputs(["NOPE", "", " ", "é", "PAUSE-10", "pause-1"],
                                    signature="as")
            time.sleep(0.5)
            check("unknown output names pause nothing", daemon.status()["pauseReason"] is None,
                  daemon.status())
            proxy.setCoveredOutputs([f"X-{i}" for i in range(20000)] + [OUTPUT], signature="as")
            daemon.paused_for("fullscreen")
            proxy.setCoveredOutputs([], signature="as")
            daemon.paused_for(None)
            proxy.setMaximizedOutputs([" " + OUTPUT + " "], signature="as")
            daemon.set(pauseOnMaximized=True)
            time.sleep(0.3)
            covered_trim = daemon.status()["pauseReason"]
            proxy.setMaximizedOutputs([], signature="as")
            daemon.set(pauseOnMaximized=False)
            daemon.paused_for(None)
            check("maximized and fullscreen names are read alike (trimmed)",
                  covered_trim == "maximized", covered_trim)

            # --- every pair of reasons, both orders of ending.
            def start_reason(reason):
                if reason == "user":
                    daemon.set(paused=True)
                elif reason == "fullscreen":
                    proxy.setCoveredOutputs([OUTPUT], signature="as")
                elif reason == "maximized":
                    proxy.setMaximizedOutputs([OUTPUT], signature="as")
                elif reason == "game":
                    daemon.set(gamingMode="on")
                elif reason == "screen-off":
                    dpms.write_text("Off\n")
                elif reason == "locked":
                    lock(True)

            def end_reason(reason):
                if reason == "user":
                    daemon.set(paused=False)
                elif reason == "fullscreen":
                    proxy.setCoveredOutputs([], signature="as")
                elif reason == "maximized":
                    proxy.setMaximizedOutputs([], signature="as")
                elif reason == "game":
                    daemon.set(gamingMode="off")
                elif reason == "screen-off":
                    dpms.write_text("On\n")
                elif reason == "locked":
                    lock(False)

            def settle(expected, label, seconds=3):
                end = time.monotonic() + seconds
                while True:
                    status = daemon.status()
                    if status.get("pauseReason") in expected and \
                            status.get("paused") == (None not in expected):
                        return True
                    if time.monotonic() > end:
                        check(label, False, f"want {expected}: {status.get('pauseReason')}")
                        return False
                    time.sleep(0.05)

            daemon.set(pauseOnMaximized=True)
            reasons = ("user", "fullscreen", "maximized", "game", "screen-off", "locked")
            bad_pairs = 0
            for a, b in itertools.permutations(reasons, 2):
                for first_end, second_end in ((a, b), (b, a)):
                    start_reason(a)
                    start_reason(b)
                    ok = settle({a, b}, f"{a}+{b} paused")
                    end_reason(first_end)
                    ok = settle({second_end}, f"{a}+{b} end {first_end}") and ok
                    end_reason(second_end)
                    ok = settle({None}, f"{a}+{b} end both") and ok
                    bad_pairs += not ok
            daemon.set(pauseOnMaximized=False)
            check("every pair of reasons, every order of ending", bad_pairs == 0, bad_pairs)
            check("renderer runs after the pairs", resumes_within(2) is not None)

            # --- 500 fast toggles each way, renderer kept, resumes within a second.
            pid = daemon.status()["pid"]
            for i in range(500):
                daemon.call("settings.set", {"paused": i % 2 == 0})
            settle({None}, "500 user toggles end running")
            took = resumes_within(1.0)
            check("frames within 1 s after 500 user toggles", took is not None, took)
            for i in range(500):
                proxy.setCoveredOutputs([OUTPUT] if i % 2 == 0 else [], signature="as")
            settle({None}, "500 fullscreen toggles end running")
            check("frames within 1 s after 500 fullscreen toggles", resumes_within(1.0) is not None)
            for i in range(501):
                proxy.setCoveredOutputs([OUTPUT] if i % 2 == 0 else [], signature="as")
            settle({"fullscreen"}, "toggles ending covered pause")
            held, end = -1, time.monotonic() + 20  # the child drains 501 queued commands
            while frames() != held and time.monotonic() < end:
                held = frames()
                time.sleep(1)
            time.sleep(1.5)
            check("toggles ending covered stop frames", frames() == held)
            check("toggling never restarted the renderer", daemon.status()["pid"] == pid)
            proxy.setCoveredOutputs([], signature="as")
            took = resumes_within(1.0)
            check("video resumes within 1 s", took is not None, took)

            # --- the held picture: preview twice while paused is the same picture.
            for kind in ("video", "web"):
                apply(ids[f"attack {kind}"])
                time.sleep(1)
                daemon.set(paused=True)
                daemon.paused_for("user")
                time.sleep(1)
                one = daemon.call("preview.frame", {"output": OUTPUT, "maxWidth": 320})
                time.sleep(1.5)
                two = daemon.call("preview.frame", {"output": OUTPUT, "maxWidth": 320})
                check(f"{kind}: preview.frame while paused is the held picture",
                      "result" in one and one["result"] == two.get("result"), str(one)[:120])
                daemon.set(paused=False)
                daemon.paused_for(None)

            # --- pause before the first frame, then resume: it must start.
            daemon.set(paused=True)
            daemon.call("wallpaper.apply", {"id": ids["attack video"], "output": OUTPUT})
            daemon.set(paused=False)
            status = daemon.wait("unpaused at start-up", lambda s: s.get("hasFrame")
                                 and not s.get("fallback") and s.get("pauseReason") is None, 20)
            check("pause/resume at start-up still runs", resumes_within(2) is not None)

            # --- pause during a layout switch: the shared renderer starts paused.
            daemon.set(paused=True)
            require("result" in daemon.call("layout.set", {"mode": "clone"}), "clone")
            daemon.call("wallpaper.apply", {"id": ids["attack video"], "output": "*"})
            daemon.wait("clone paused", lambda s: s.get("pauseReason") == "user", 20, "*")
            time.sleep(2)
            held = frames("*")
            time.sleep(1.5)
            check("clone started while paused stays still", frames("*") == held)
            daemon.set(paused=False)
            daemon.paused_for(None, "*")
            check("clone resumes within 1 s", resumes_within(1.0, "*") is not None)
            require("result" in daemon.call("layout.set", {"mode": "separate"}), "separate")

            # --- a page that never finishes loading must still stop when paused.
            daemon.call("wallpaper.apply", {"id": ids["attack hang"], "output": OUTPUT})
            status = daemon.wait("hang page has a pid", lambda s: s.get("pid")
                                 and s.get("wallpaperId") == ids["attack hang"], 20)
            time.sleep(5)
            running, _ = usage(status["pid"], 2)
            daemon.set(paused=True)
            daemon.paused_for("user")
            time.sleep(6)  # past the boot grace
            idle, _ = usage(status["pid"], 4)
            check("a page still loading stops when paused", idle < 3.0,
                  f"running {running:.1f}% paused {idle:.1f}%")
            daemon.set(paused=False)
            try:  # let the blocked reader go
                os.close(os.open(root / "walls/hang/never.png", os.O_WRONLY | os.O_NONBLOCK))
            except OSError:
                pass

            # --- a blacklisted game that crashes: the pause ends without it.
            token = f"Anis-Attack-Game-{os.getpid()}"
            daemon.set(gamingMode="auto", gamingBlacklist=[f"  {token.upper()}  "])
            time.sleep(1.5)
            if daemon.call("status.get")["result"]["gaming"]["active"]:
                print("pause_attack: a real game runs, crash check skipped")
            else:
                game = subprocess.Popen(["bash", "-c", f"exec -a /opt/{token}/game sleep 120"])
                try:
                    daemon.paused_for("game")
                    game.kill()  # a crash: no clean exit
                    game.wait()
                    daemon.paused_for(None)
                    check("a crashed game ends the pause", True)
                except AssertionError as error:
                    check("blacklisted game pauses and its crash resumes", False, error)
                finally:
                    if game.poll() is None:
                        game.kill()
                        game.wait()
            daemon.set(gamingMode="off", gamingBlacklist=[])

            # --- paused CPU and GPU per type.
            kinds = [("video", ids["attack video"]), ("web", ids["attack web"])]
            if has_scene:
                kinds.append(("scene", SCENE))
            for kind, wallpaper_id in kinds:
                try:
                    status = apply(wallpaper_id)
                except AssertionError as error:
                    check(f"{kind}: starts", False, error)
                    continue
                time.sleep(3)
                pid = status["pid"]
                running = usage(pid, 3)
                daemon.set(paused=True)
                daemon.paused_for("user")
                time.sleep(2)
                paused = usage(pid, measure or 5)
                daemon.set(paused=False)
                took = resumes_within(1.0)
                print(f"pause_attack: {kind} running cpu {running[0]:.1f}% gpu {running[1]:.2f}%,"
                      f" paused cpu {paused[0]:.2f}% gpu {paused[1]:.3f}%, resumed in {took}")
                check(f"{kind}: paused CPU under 1%", paused[0] < 1.0, paused)
                check(f"{kind}: paused GPU under 0.1%", paused[1] < 0.1, paused)
                check(f"{kind}: resumes within 1 s", took is not None)
                check(f"{kind}: same renderer after resume", daemon.status()["pid"] == pid)

            # --- mute survives a restart and a wallpaper change; volume changes keep it.
            daemon.set(muted=True)
            daemon.set(defaultVolume=0.8)
            check("volume change keeps muted", daemon.call("settings.get")["result"]["muted"] is True)
            proxy.setCoveredOutputs([OUTPUT], signature="as")  # the restart must not keep it
            daemon.paused_for("fullscreen")
        finally:
            daemon.close()
        daemon = Daemon(binary, root, env)
        try:
            settings = daemon.call("settings.get")["result"]
            check("muted and volume survive a restart",
                  settings["muted"] is True and settings["defaultVolume"] == 0.8, settings)
            end = time.monotonic() + 15
            while daemon.call("catalog.list")["result"] in ([], {"items": []}):
                require(time.monotonic() < end, "catalog after restart")
                time.sleep(0.2)
            daemon.call("wallpaper.apply", {"id": ids["attack web"], "output": OUTPUT})
            status = daemon.wait("wallpaper after restart", lambda s: s.get("pid")
                                 and s.get("wallpaperId") == ids["attack web"], 30)
            command = pathlib.Path(f"/proc/{status['pid']}/cmdline").read_bytes().split(b"\0")
            check("after a restart a wallpaper starts muted",
                  command[command.index(b"--volume") + 1] == b"0.000", command)
            check("no stale pause after a restart", status.get("pauseReason") is None, status)
        finally:
            daemon.close()
    print(f"pause_attack: {len(failures)} failed: {failures}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
