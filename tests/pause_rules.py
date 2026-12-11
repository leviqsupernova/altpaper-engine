#!/usr/bin/env python3
"""Pause rules on a disposable daemon: user, fullscreen, maximised, screen off,
session lock, mute.  A paused renderer must stop using the CPU, still answer
preview.frame, and resume without a restart.

Runs on a private session bus that cannot start services (activated ones would
outlive the test), with a fake DRM sysfs for the screen state.
--measure prints the CPU figures.
"""
import json, os, pathlib, shutil, signal, socket, subprocess, sys, tempfile, threading, time

OUTPUT = "PAUSE-1"
SECOND = "PAUSE-2"
HZ = os.sysconf("SC_CLK_TCK")


def skip(reason):
    print("pause_rules: SKIP", reason)
    sys.exit(77)


def require(ok, message):
    if not ok:
        raise AssertionError(message)


def cpu_ticks(root):
    """Ticks used by a process and its descendants."""
    parents, ticks = {}, {}
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            fields = pathlib.Path(f"/proc/{entry}/stat").read_text().rsplit(")", 1)[1].split()
        except OSError:
            continue
        parents.setdefault(int(fields[1]), []).append(int(entry))
        ticks[int(entry)] = int(fields[11]) + int(fields[12])
    total, todo = 0, [root]
    while todo:
        pid = todo.pop()
        total += ticks.get(pid, 0)
        todo += parents.get(pid, [])
    return total


def cpu_percent(pid, seconds=3.0):
    before = cpu_ticks(pid)
    time.sleep(seconds)
    return (cpu_ticks(pid) - before) * 100 / HZ / seconds


class Daemon:
    def __init__(self, binary, root, env):
        self.process = subprocess.Popen([binary], env=env, stdout=subprocess.DEVNULL,
                                        stderr=open(root / "daemon.log", "wb"))
        path = env["XDG_RUNTIME_DIR"] + "/anispaper.sock"
        end = time.monotonic() + 15
        while not os.path.exists(path):
            require(time.monotonic() < end and self.process.poll() is None, "daemon did not start")
            time.sleep(0.05)
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.sock.settimeout(30)
        self.buffer, self.serial = b"", 0

    def call(self, method, params=None):
        self.serial += 1
        body = {"jsonrpc": "2.0", "id": self.serial, "method": method, "params": params or {}}
        self.sock.sendall(json.dumps(body).encode() + b"\n")
        while True:
            while b"\n" not in self.buffer:
                self.buffer += self.sock.recv(1 << 20)
            line, self.buffer = self.buffer.split(b"\n", 1)
            reply = json.loads(line)
            if reply.get("id") == self.serial:
                return reply

    def set(self, **patch):
        reply = self.call("settings.set", patch)
        require("result" in reply, f"settings.set {patch}: {reply}")

    def status(self, output=OUTPUT):
        renderers = self.call("status.get")["result"]["renderers"]
        return next((r for r in renderers if r["output"] == output), {})

    def wait(self, label, ready, seconds=30, output=OUTPUT):
        end = time.monotonic() + seconds
        while not ready(self.status(output)):
            require(time.monotonic() < end, f"timeout: {label}: {self.status(output)}")
            time.sleep(0.1)
        return self.status(output)

    def paused_for(self, reason, output=OUTPUT):
        status = self.wait(f"pauseReason {reason}", lambda s: s.get("pauseReason") == reason, 5,
                           output)
        require(status["paused"] == (reason is not None), f"paused flag: {status}")

    def close(self):
        self.process.terminate()
        try:
            self.process.wait(10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def bus_call(method, *outputs):
    subprocess.run(["dbus-send", "--session", "--print-reply", "--dest=org.anispaper.Daemon",
                    "/Gaming", f"org.anispaper.Gaming.{method}",
                    "array:string:" + ",".join(outputs)], check=True, stdout=subprocess.DEVNULL)


def main():
    arguments = [a for a in sys.argv[1:] if a != "--measure"]
    measure = "--measure" in sys.argv
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("DISPLAY"):
        skip("no graphical session")
    if not all(map(shutil.which, ("ffmpeg", "dbus-daemon", "dbus-send"))):
        skip("needs ffmpeg and dbus")
    try:
        import dbus
        import dbus.lowlevel
        import dbus.service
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
            return check(arguments[0], measure, dbus)
        finally:
            private.terminate()
            private.wait()


def check(binary, measure, dbus):
    bus = dbus.SessionBus()
    screen_saver = dbus.service.BusName("org.freedesktop.ScreenSaver", bus)  # noqa: F841

    def lock(state):
        signal = dbus.lowlevel.SignalMessage("/ScreenSaver", "org.freedesktop.ScreenSaver",
                                             "ActiveChanged")
        signal.append(state, signature="b")
        bus.send_message(signal)
        bus.flush()

    with tempfile.TemporaryDirectory(prefix="anis-pause-", dir="/tmp") as temporary:
        root = pathlib.Path(temporary)
        for name in ("rt", "cfg/anispaper", "drm/card0-" + OUTPUT, "drm/card0-" + SECOND,
                     "walls/video", "walls/web", "data", "login"):
            (root / name).mkdir(parents=True)
        (root / "rt").chmod(0o700)
        dpms = root / "drm" / ("card0-" + OUTPUT) / "dpms"
        dpms.write_text("On\n")
        second_dpms = root / "drm" / ("card0-" + SECOND) / "dpms"
        second_dpms.write_text("On\n")
        unplugged = root / "drm" / ("card1-" + OUTPUT)
        unplugged.mkdir()
        (unplugged / "status").write_text("disconnected\n")
        (unplugged / "dpms").write_text("Off\n")
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "testsrc=size=1280x720:rate=30:duration=4", "-pix_fmt", "yuv420p",
                        str(root / "walls/video/clip.mp4")], check=True)
        (root / "walls/video/project.json").write_text(
            json.dumps({"type": "video", "file": "clip.mp4", "title": "pause video"}))
        (root / "walls/web/index.html").write_text(
            "<body style='margin:0;background:#246'><div id=d style='width:99px;height:99px;"
            "background:#0f0'></div><script>let x=0;setInterval(()=>{for(let i=0;i<2e5;i++);},4);"
            "(function f(){d.style.marginLeft=(x=(x+7)%500)+'px';requestAnimationFrame(f)})()"
            "</script>")
        (root / "walls/web/project.json").write_text(
            json.dumps({"type": "web", "file": "index.html", "title": "pause web"}))
        (root / "cfg/anispaper/settings.json").write_text(json.dumps(
            {"customFolders": [str(root / "walls")], "favorites": [], "fpsCap": 60,
             "defaultVolume": 0.5, "retryQuota": 3, "gamingMode": "off"}))
        wayland = os.environ["WAYLAND_DISPLAY"]
        if not wayland.startswith("/"):
            wayland = os.environ["XDG_RUNTIME_DIR"] + "/" + wayland
        env = dict(os.environ, XDG_RUNTIME_DIR=str(root / "rt"), XDG_CONFIG_HOME=str(root / "cfg"),
                   XDG_DATA_HOME=str(root / "data"), ANISPAPER_LOGIN_DIR=str(root / "login"),
                   WAYLAND_DISPLAY=wayland, ANISPAPER_DRM_DIR=str(root / "drm"),
                   ANISPAPER_TEST_OUTPUTS=f"{OUTPUT}:1280x720+0+0,{SECOND}:1280x720+1280+0")
        daemon = Daemon(binary, root, env)
        try:
            settings = daemon.call("settings.get")["result"]
            require((settings["paused"], settings["pauseOnFullscreen"], settings["pauseOnMaximized"],
                     settings["muted"]) == (False, True, False, False), f"defaults: {settings}")
            require("error" in daemon.call("settings.set", {"paused": 1}),
                    "a non-boolean pause setting must be refused")
            end = time.monotonic() + 15
            while True:
                items = daemon.call("catalog.list")["result"]
                items = items.get("items", items) if isinstance(items, dict) else items
                ids = {i["title"]: i["id"] for i in items}
                if {"pause video", "pause web"} <= ids.keys():
                    break
                require(time.monotonic() < end, f"fixtures not in the catalog: {list(ids)[:5]}")
                time.sleep(0.2)

            for kind in ("video", "web"):
                reply = daemon.call("wallpaper.apply", {"id": ids[f"pause {kind}"], "output": OUTPUT})
                require("result" in reply, f"{kind}: {reply}")
                status = daemon.wait(f"{kind} running",
                                     lambda s: s.get("hasFrame") and not s.get("fallback")
                                     and s.get("wallpaperId") == ids[f"pause {kind}"])
                time.sleep(3)
                status = daemon.status()
                pid = status["pid"]
                require(status["framePath"] in ("dmabuf", "shm") and status["pauseReason"] is None,
                        f"{kind}: {status}")
                running = cpu_percent(pid)
                # A busy machine: the child gets the pause late (worker-3's
                # flake under ctest -j).  Only our own daemon's child is stopped.
                require(int(pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1]
                            .split()[1]) == daemon.process.pid, f"{pid} is not our renderer")
                os.kill(pid, signal.SIGSTOP)
                daemon.set(paused=True)
                daemon.paused_for("user")
                threading.Timer(2.0, os.kill, (pid, signal.SIGCONT)).start()
                # Documented condition (VideoRenderer::pause, WebRenderer::pause):
                # status.paused is the daemon's decision, made before the child
                # reads the pause; once the child reads it, it publishes the held
                # picture once and then nothing.  A busy machine delays that read,
                # and a starved child looks still too, so no fixed wait proves it.
                # What the condition implies: within 20 s there is a 5 s window
                # with no frame (measured for CPU too), and at most 10 frames (in
                # flight plus the held one) arrive between status.paused and it.
                acknowledged = daemon.status()["bridge"]["frameNo"]
                end = time.monotonic() + 20
                while True:
                    frozen, window, ticks = (daemon.status()["bridge"]["frameNo"],
                                             time.monotonic(), cpu_ticks(pid))
                    while (time.monotonic() - window < 5
                           and daemon.status()["bridge"]["frameNo"] == frozen):
                        time.sleep(0.25)
                    if time.monotonic() - window >= 5:
                        break
                    require(time.monotonic() < end, f"{kind}: frames never stop after pause")
                idle = (cpu_ticks(pid) - ticks) * 100 / HZ / (time.monotonic() - window)
                require(frozen - acknowledged <= 10,
                        f"{kind}: {frozen - acknowledged} frames after pause, not just the held one")
                after = daemon.status()
                require(after["bridge"]["frameNo"] == frozen,
                        f"{kind}: frames still arrive while paused: {frozen} {pid} {after}")
                require("result" in daemon.call("preview.frame", {"output": OUTPUT}),
                        f"{kind}: no preview while paused")
                if measure:
                    print(f"pause_rules: {kind} CPU running {running:.1f}% paused {idle:.1f}%")
                require(idle < 1.0, f"{kind}: paused CPU {idle:.1f}% (was {running:.1f}%)")
                daemon.set(paused=False)
                daemon.paused_for(None)
                time.sleep(2)
                status = daemon.status()
                require(status["pid"] == pid, f"{kind}: resume restarted the renderer")
                resumed = cpu_percent(pid)
                require(resumed > idle + 1, f"{kind}: nothing runs after resume ({resumed:.1f}%)")
                print(f"pause_rules: {kind} pauses and resumes")

            # Each new wallpaper leaves a still for the lock screen fallback and
            # the login screen, in the user's data dir and the shared login dir.
            for still in (root / "data/anispaper/wallpaper-still.png",
                          root / "login/wallpaper-still.png"):
                end = time.monotonic() + 15
                while not still.exists():
                    require(time.monotonic() < end, f"no wallpaper still at {still}")
                    time.sleep(0.2)
                header = still.read_bytes()[:24]
                require(header[:8] == b"\x89PNG\r\n\x1a\n" and
                        (int.from_bytes(header[16:20], "big"),
                         int.from_bytes(header[20:24], "big")) == (1280, 720),
                        f"{still} is not a 1280x720 PNG")
                require(still.stat().st_mode & 0o044 == 0o044, f"{still} must be world-readable")
            print("pause_rules: wallpaper still written")

            # Applying while paused still gives a picture and no crash.
            daemon.set(paused=True)
            daemon.call("wallpaper.apply", {"id": ids["pause video"], "output": OUTPUT})
            daemon.wait("paused apply", lambda s: s.get("wallpaperId") == ids["pause video"]
                        and s.get("hasFrame") and s.get("pauseReason") == "user")
            time.sleep(2)
            require(cpu_percent(daemon.status()["pid"]) < 3, "applied while paused but still running")
            daemon.set(paused=False)

            # A web page applied while paused still gets its picture first.
            daemon.set(paused=True)
            daemon.call("wallpaper.apply", {"id": ids["pause web"], "output": OUTPUT})
            daemon.wait("paused web apply", lambda s: s.get("wallpaperId") == ids["pause web"]
                        and s.get("hasFrame") and not s.get("fallback"), 20)
            time.sleep(5)
            require(cpu_percent(daemon.status()["pid"]) < 1.0, "web applied while paused still runs")
            daemon.set(paused=False)

            bus_call("setCoveredOutputs", "SOME-OTHER")
            daemon.paused_for(None)
            bus_call("setCoveredOutputs", OUTPUT)
            daemon.paused_for("fullscreen")
            daemon.set(pauseOnFullscreen=False)
            daemon.paused_for(None)
            daemon.set(pauseOnFullscreen=True)
            bus_call("setCoveredOutputs")
            daemon.paused_for(None)
            bus_call("setMaximizedOutputs", OUTPUT)
            time.sleep(1.2)
            daemon.paused_for(None)
            daemon.set(pauseOnMaximized=True)
            daemon.paused_for("maximized")
            bus_call("setMaximizedOutputs")
            daemon.paused_for(None)

            # What KWin's callDBus really puts on the bus for a JavaScript array:
            # av, each name wrapped in a variant, and an empty av for none.
            def kwin_call(method, *values):
                bus.call_blocking("org.anispaper.Daemon", "/Gaming", "org.anispaper.Gaming",
                                  method, "av", [list(values)])

            for method, reason in (("setCoveredOutputs", "fullscreen"),
                                   ("setMaximizedOutputs", "maximized")):
                kwin_call(method, OUTPUT)
                daemon.paused_for(reason)
                kwin_call(method)
                daemon.paused_for(None)
                kwin_call(method, dbus.Int32(7), OUTPUT, dbus.Boolean(True))
                daemon.paused_for(reason)
                kwin_call(method, dbus.Int32(7))
                daemon.paused_for(None)
            dpms.write_text("Off\n")
            daemon.paused_for("screen-off")
            dpms.write_text("On\n")
            daemon.paused_for(None)
            lock(True)
            daemon.paused_for("locked")
            lock(False)
            daemon.paused_for(None)
            print("pause_rules: fullscreen, maximized, screen-off and locked ok")

            # A lock screen that shows the AnisPaper wallpaper keeps it running.
            # Windows under the lock do not cover it; a dark screen still pauses.
            lockrc = root / "cfg/kscreenlockerrc"
            lockrc.write_text("[Daemon]\nLockOnStart=true\n\n"
                              "[Greeter]\nWallpaperPlugin=org.anispaper.frame\n\n"
                              "[Greeter][Wallpaper][org.anispaper.frame][General]\nOutput=\n")
            bus_call("setCoveredOutputs", OUTPUT)
            daemon.paused_for("fullscreen")
            lock(True)
            daemon.paused_for(None)
            dpms.write_text("Off\n")
            daemon.paused_for("screen-off")
            dpms.write_text("On\n")
            daemon.paused_for(None)
            lock(False)
            daemon.paused_for("fullscreen")
            bus_call("setCoveredOutputs")
            daemon.paused_for(None)
            lockrc.unlink()
            print("pause_rules: a lock screen showing the wallpaper keeps it running")

            # One renderer for both screens pauses only when neither shows it.
            for mode in ("clone", "span"):
                require("result" in daemon.call("layout.set", {"mode": mode}), mode)
                require("result" in daemon.call("wallpaper.apply",
                                                {"id": ids["pause video"], "output": "*"}), mode)
                daemon.wait(f"{mode} running", lambda s: s.get("hasFrame") and not s.get("fallback"),
                            output="*")

                def stays_running(label):
                    time.sleep(1.5)  # longer than the screen-state poll
                    status = daemon.status("*")
                    require(status["paused"] is False and status["pauseReason"] is None,
                            f"{mode}: {label}: {status}")

                bus_call("setCoveredOutputs", OUTPUT)
                stays_running("one screen covered")
                dpms.write_text("Off\n")
                stays_running("one screen off")
                bus_call("setCoveredOutputs", SECOND)
                daemon.paused_for("fullscreen", "*")  # first off, second covered
                dpms.write_text("On\n")
                stays_running("first screen back")
                bus_call("setMaximizedOutputs", OUTPUT)
                daemon.paused_for("fullscreen", "*")  # one fullscreen, one maximised
                daemon.set(pauseOnFullscreen=False)
                daemon.paused_for(None, "*")
                daemon.set(pauseOnFullscreen=True)
                bus_call("setMaximizedOutputs")
                bus_call("setCoveredOutputs", OUTPUT, SECOND)
                daemon.paused_for("fullscreen", "*")
                bus_call("setCoveredOutputs")
                daemon.paused_for(None, "*")
                dpms.write_text("Off\n")
                second_dpms.write_text("Off\n")
                daemon.paused_for("screen-off", "*")
                dpms.write_text("On\n")
                second_dpms.write_text("On\n")
                daemon.paused_for(None, "*")
            require("result" in daemon.call("layout.set", {"mode": "separate"}), "separate")
            print("pause_rules: clone and span pause only with every screen hidden")

            daemon.set(muted=True)
            daemon.call("wallpaper.apply", {"id": ids["pause web"], "output": OUTPUT})
            status = daemon.wait("muted apply", lambda s: s.get("wallpaperId") == ids["pause web"]
                                 and s.get("pid"))
            command = pathlib.Path(f"/proc/{status['pid']}/cmdline").read_bytes().split(b"\0")
            require(command[command.index(b"--volume") + 1] == b"0.000", f"not muted: {command}")
            require(daemon.call("settings.get")["result"]["defaultVolume"] == 0.5,
                    "muting must keep the volume")
            print("pause_rules: OK")
        finally:
            daemon.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
