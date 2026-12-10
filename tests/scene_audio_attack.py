#!/usr/bin/env python3
"""Stop scene engines that play sound at every phase and in every audio setup.
Every engine must leave by itself, with status 0, before the daemon's kill guard.

  tests/scene_audio_attack.py anis-paperd anis-paper-scene-engine [--cycles N] [GROUP ...]

Groups (all by default): phases, flood, pair, daemon-kill, no-server, server-dies,
server-late. Sound goes to SDL's dummy driver or to a private PipeWire with only a
null sink, never to the session's server. Made-up sounds of every shape: mono,
5.1, 8 and 96 kHz, mp3/ogg/flac/wav, empty, truncated, not audio, 30 at once.
Needs a graphical session, dbus-daemon and ffmpeg (exit 77 without them).
ANISPAPER_ENGINE_ENV="K=V K=V" is passed to the engine only (sanitizer options).
"""
import collections, json, os, pathlib, random, shutil, signal, socket, struct, subprocess, sys
import tempfile, threading, time, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pause_rules import Daemon, require, skip  # noqa: E402
from scene_audio_stop_test import WRAPPER, plays  # noqa: E402
from scene_daemon_attack import ids_of, on_private_bus  # noqa: E402
from scene_failures_smoke import FRAG, VERT, image, material, project  # noqa: E402

A, B = "SND-A", "SND-B"
GUARD = 0.8  # seconds the daemon waits for "stop" before it signals the engine
GROUPS = ("phases", "flood", "pair", "daemon-kill", "early-stop", "no-server", "server-dies",
          "server-late")

GOOD = {  # name: rate, channels, seconds, encoder arguments
    "mono48.wav": (48000, 1, 0.7, []),
    "stereo44.mp3": (44100, 2, 0.9, ["-c:a", "libmp3lame"]),
    "surround51.wav": (48000, 6, 0.6, []),
    "surround51.ogg": (48000, 6, 0.8, ["-c:a", "libvorbis"]),
    "mono8k.wav": (8000, 1, 0.5, []),
    "mono8k.mp3": (8000, 1, 0.6, ["-c:a", "libmp3lame"]),
    "stereo96k.flac": (96000, 2, 0.7, ["-c:a", "flac"]),
    "stereo96k.wav": (96000, 2, 0.4, []),
    "stereo.ogg": (44100, 2, 1.1, ["-c:a", "libvorbis"]),
    "mono22k.flac": (22050, 1, 1.3, ["-c:a", "flac"]),
}
# One 8 kHz FLAC frame of 16384 samples resamples to more than the engine's
# per-stream buffer holds (288000 bytes at 48 kHz stereo float).
BIG_FRAME = ("bigframe8k.flac", (8000, 1, 6.0, ["-c:a", "flac", "-frame_size", "16384"]))


def sounds(directory):
    made = {}
    for name, (rate, channels, seconds, codec) in [*GOOD.items(), BIG_FRAME]:
        path = directory / name
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        f"sine=f=330:r={rate}:d={seconds}", "-ac", str(channels), *codec,
                        "-y", str(path)], check=True)
        made[name] = path.read_bytes()
    header = bytearray(made["mono48.wav"][:44])
    empty_wav = bytes(header[:40]) + struct.pack("<I", 0)
    claims_more = bytes(header[:40]) + struct.pack("<I", 10 ** 7) + made["mono48.wav"][44:2044]
    broken = {
        "empty.mp3": b"",
        "headeronly.wav": empty_wav,
        "truncated.wav": claims_more,
        "truncated.mp3": made["stereo44.mp3"][:len(made["stereo44.mp3"]) * 2 // 5 + 7],
        "truncated.ogg": made["stereo.ogg"][:len(made["stereo.ogg"]) // 2],
        "notaudio.ogg": b"this is not a sound\n" * 50,
        "noise.flac": bytes(random.Random(7).randrange(256) for _ in range(20000)),
    }
    return made, broken


def sound_scene(root, title, objects, files):
    """objects: list of (file list, playback mode)."""
    entries = [{"id": 2 + i, "name": f"sound{i}", "sound": [f"sounds/{f}" for f in names],
                "playbackmode": mode} for i, (names, mode) in enumerate(objects)]
    project(root, objects=[image(1)] + entries + [image(i) for i in range(100, 120)],
            files={f"sounds/{name}": data for name, data in files.items()}
            | {"project.json": {"type": "scene", "file": "scene.json", "title": title,
                                "general": {"supportsaudioprocessing": True, "properties": {
                                    "tone": {"type": "slider", "text": "tone", "value": 0.5,
                                             "min": 0, "max": 1}}}}})


def slow_scene(root, made, shaders=1200):
    """A scene with sound that takes a second or more to load: every layer has its
    own shader, and the engine runs without Mesa's shader cache."""
    sound_scene(root, "slow", [(["stereo44.mp3"], "loop")], made)
    scene = json.loads((root / "scene.json").read_text())
    for n in range(shaders):
        scene["objects"].append(image(1000 + n, image=f"models/s{n}.json"))
        files = {f"models/s{n}.json": {"material": f"materials/s{n}.json"},
                 f"materials/s{n}.json": {"passes": [dict(material()["passes"][0], shader=f"s{n}")]},
                 f"shaders/s{n}.vert": VERT + f"// {n}\n",
                 f"shaders/s{n}.frag": FRAG.replace("vec4 (g_Color, 1.0)",
                                                    f"vec4 (g_Color * {1 - n / 1000:.3f}, 1.0)")}
        for name, value in files.items():
            (root / name).write_text(value if isinstance(value, str) else json.dumps(value))
    (root / "scene.json").write_text(json.dumps(scene))


def early_stop(run, ids, report, rounds=12):
    """A stop while the scene still loads must not wait for the load."""
    rand = random.Random(8)
    for _ in range(rounds):
        run.apply("slow", ids)
        pid = run.pid()
        time.sleep(rand.uniform(0.05, 0.4))
        report.stopped("slow/while loading", run.stop(), run.ended(pid))


def fixtures(walls, made, broken):
    good = list(GOOD)
    modes = ("loop", "single")
    sound_scene(walls / "formats", "formats",
                [([name], modes[i % 2]) for i, name in enumerate(good)], made)
    sound_scene(walls / "broken", "broken",
                [([name], "loop") for name in broken] + [(["mono48.wav"], "loop")],
                broken | {"mono48.wav": made["mono48.wav"]})
    sound_scene(walls / "thirty", "thirty",
                [([good[i % len(good)]], modes[i % 3 == 0]) for i in range(30)], made)
    sound_scene(walls / "playlist", "playlist", [(good[:5], "loop")], made)
    sound_scene(walls / "bigframe", "bigframe", [([BIG_FRAME[0]], "loop")], made)
    slow_scene(walls / "slow", made)
    return ("formats", "broken", "thirty", "playlist", "bigframe")


class Run:
    """One disposable daemon with an engine wrapper that logs how each engine ended."""

    def __init__(self, root, daemon_bin, engine_bin, audio_env):
        self.root, self.daemon_bin = root, daemon_bin
        self.log = root / "exits"
        self.log.touch()
        self.errors = root / "engine.err"
        self.errors.touch()
        wrapper = root / "engine"
        engine_env = dict(item.split("=", 1) for item in
                          os.environ.get("ANISPAPER_ENGINE_ENV", "").split() if "=" in item)
        wrapper.write_text(WRAPPER.format(engine=os.path.abspath(engine_bin), log=str(self.log),
                                          errors=str(self.errors))
                           .replace("os.execv(engine,",
                                    f"os.environ.update({engine_env!r}); os.execv(engine,"))
        wrapper.chmod(0o755)
        wayland = os.environ["WAYLAND_DISPLAY"]
        if not wayland.startswith("/"):
            wayland = os.environ["XDG_RUNTIME_DIR"] + "/" + wayland
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("PIPEWIRE_", "PULSE_", "SDL_"))}
        env.update(XDG_RUNTIME_DIR=str(root / "rt"), XDG_CONFIG_HOME=str(root / "cfg"),
                   WAYLAND_DISPLAY=wayland, ANISPAPER_WE_ASSETS=str(root / "assets"),
                   ANISPAPER_SCENE_ENGINE_BIN=str(wrapper), ANISPAPER_SCENE_NO_DMABUF="1",
                   ANISPAPER_TEST_OUTPUTS=f"{A}:640x360+0+0,{B}:640x360+640+0",
                   PULSE_SERVER="unix:/nonexistent", PIPEWIRE_REMOTE="/nonexistent")
        env.update(audio_env)
        self.env = env
        self.daemon = self.start()

    def start(self):
        daemon = Daemon(self.daemon_bin, self.root, self.env)
        daemon.set(muted=False, paused=False, defaultVolume=0.5)
        return daemon

    def exits(self):
        return {int(l.split()[0]): l.split()[1:] for l in self.log.read_text().splitlines()}

    def ended(self, pid, seconds=3):
        """How the engine under wrapper pid ended: None when it is still running."""
        end = time.monotonic() + seconds
        while pid not in self.exits() and time.monotonic() < end:
            time.sleep(0.02)
        code, signals = self.exits().get(pid, (None, "0"))
        if code is None or int(signals):
            return "hang (signalled or killed by the guard)"
        return None if int(code) == 0 else f"ended with {code}"

    def apply(self, title, ids, output=A, daemon=None):
        reply = (daemon or self.daemon).call("wallpaper.apply", {"id": ids[title], "output": output})
        require("result" in reply, f"apply {title}: {reply}")

    def pid(self, output=A, seconds=30):
        status = self.daemon.wait(f"{output} runs", lambda s: s.get("pid"), seconds, output)
        return status["pid"]

    def stop(self, output=A, daemon=None):
        asked = time.monotonic()
        (daemon or self.daemon).call("wallpaper.stop", {"output": output})
        return time.monotonic() - asked


class Report:
    def __init__(self):
        self.bad = collections.Counter()
        self.worst = 0.0
        self.cycles = 0

    def stopped(self, label, took, kind, queued=False):
        """queued: the daemon stops one engine at a time, so the time includes the other's."""
        self.cycles += 1
        self.worst = max(self.worst, took)
        if kind is None and took > GUARD and not queued:
            kind = "slow stop"
        if kind:
            self.bad[(label, kind)] += 1
            print(f"scene_audio_attack: {label}: {kind}, stop took {took:.2f} s", flush=True)

    def fail(self, label, kind):
        self.bad[(label, kind)] += 1
        print(f"scene_audio_attack: FAIL {label}: {kind}", flush=True)


def phases(run, ids, titles, report, cycles):
    """Stop at a random time 0-2 s after apply, with a mute, pause, volume, property or
    layout change on the way."""
    rand = random.Random(2)
    actions = ("none", "pause", "mute", "unmute", "volume", "property", "layout")
    daemon = run.daemon
    for cycle in range(cycles):
        title, action = rand.choice(titles), actions[cycle % len(actions)]
        delay = rand.uniform(0.0, 2.0)
        run.apply(title, ids)
        start = time.monotonic()
        pid = run.pid()
        time.sleep(max(0.0, rand.uniform(0.0, delay) - (time.monotonic() - start)))
        if action == "pause":
            daemon.set(paused=True)
        elif action in ("mute", "unmute"):
            daemon.set(muted=True)
        elif action == "volume":
            daemon.set(defaultVolume=rand.choice((0.0, 0.01, 0.7, 1.0)))
        elif action == "property":
            daemon.call("wallpaper.setProperties", {"id": ids[title], "values": {"tone": rand.random()}})
        elif action == "layout":
            daemon.call("layout.set", {"mode": "clone"})
        time.sleep(max(0.0, delay - (time.monotonic() - start)))
        if action == "unmute":
            daemon.set(muted=False)
        status = daemon.status(A)
        pids = {pid, status.get("pid")} - {None}
        took = run.stop()
        if action == "layout":  # the clone stopped A; stop its shared engine too
            took = max(took, run.stop("*")) if daemon.status("*").get("pid") else took
            daemon.call("layout.set", {"mode": "separate"})
        for engine in pids:
            report.stopped(f"{title}/{action}", took, run.ended(engine))
        daemon.set(paused=False, muted=False, defaultVolume=0.5)
        if cycle % 50 == 49:
            print(f"scene_audio_attack: phases {cycle + 1}/{cycles}, longest stop "
                  f"{report.worst:.2f} s, {sum(report.bad.values())} failed", flush=True)


def flood(run, ids, titles, report, rounds=10):
    """Mute and volume changes at 50 per second while sound plays, then a stop."""
    rand = random.Random(3)
    for n in range(rounds):
        title = titles[n % len(titles)]
        run.apply(title, ids)
        pid = run.pid()
        end = time.monotonic() + 3
        while time.monotonic() < end:
            tick = time.monotonic()
            if rand.random() < 0.5:
                run.daemon.set(muted=rand.random() < 0.5)
            else:
                run.daemon.set(defaultVolume=round(rand.random(), 2))
            time.sleep(max(0.0, 0.02 - (time.monotonic() - tick)))
        report.stopped(f"{title}/flood", run.stop(), run.ended(pid))
        run.daemon.set(muted=False, defaultVolume=0.5)


def pair(run, ids, titles, report, rounds=20):
    """Two outputs stop at the same time, from two clients."""
    other = Daemon.__new__(Daemon)
    other.sock = socket.socket(socket.AF_UNIX)
    other.sock.connect(run.env["XDG_RUNTIME_DIR"] + "/anispaper.sock")
    other.sock.settimeout(30)
    other.buffer, other.serial = b"", 0
    rand = random.Random(4)
    for n in range(rounds):
        run.apply(titles[n % len(titles)], ids, A)
        run.apply(titles[(n + 1) % len(titles)], ids, B)
        pids = run.pid(A), run.pid(B)
        time.sleep(rand.uniform(0, 1.5))
        took = {}
        side = threading.Thread(target=lambda: took.__setitem__(B, run.stop(B, other)))
        side.start()
        took[A] = run.stop(A)
        side.join()
        for output, pid in zip((A, B), pids):
            report.stopped(f"pair/{output}", took[output], run.ended(pid), queued=True)
    other.sock.close()


def engine_pid(wrapper):
    try:
        return int(pathlib.Path(f"/proc/{wrapper}/task/{wrapper}/children").read_text().split()[0])
    except (OSError, IndexError, ValueError):
        return None


def alive(pid):
    try:
        return pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


def suppress(error, call):
    try:
        call()
    except error:
        pass


def daemon_kill(run, ids, titles, report, rounds=10):
    """The daemon is killed while it stops an engine, or while one plays: no engine
    may play on without it."""
    rand = random.Random(5)
    for n in range(rounds):
        title = titles[n % len(titles)]
        run.apply(title, ids)
        wrapper = run.pid()
        engine = None
        end = time.monotonic() + 15
        while not engine and time.monotonic() < end:
            engine = engine_pid(wrapper)
            time.sleep(0.02)
        time.sleep(rand.uniform(0.2, 1.5))
        during_stop = n % 2 == 0
        if during_stop:
            threading.Thread(target=lambda: suppress(OSError, run.stop), daemon=True).start()
            time.sleep(rand.uniform(0.0, 0.3))
        victim = run.daemon.process
        require(victim.poll() is None, "own daemon already gone")
        live = subprocess.run(["systemctl", "--user", "show", "anispaper.service", "-p", "MainPID"],
                              capture_output=True, text=True).stdout.strip().split("=")[-1]
        require(str(victim.pid) != live, "refusing to kill the live daemon")
        os.kill(victim.pid, signal.SIGKILL)
        victim.wait()
        run.daemon.sock.close()
        label = f"{title}/daemon killed {'during stop' if during_stop else 'while playing'}"
        end = time.monotonic() + 5
        while any(alive(p) for p in (wrapper, engine) if p) and time.monotonic() < end:
            time.sleep(0.05)
        left = [p for p in (wrapper, engine) if p and alive(p)]
        if left:
            report.fail(label, f"engine outlived its daemon by 5 s: pids {left}")
            for p in left:  # our own wrapper and engine only
                if pathlib.Path(f"/proc/{p}/cmdline").read_bytes().split(b"\0")[0].endswith(
                        (b"engine", b"python3", b"python3.14", b"anis-paper-scene-engine")):
                    os.kill(p, signal.SIGKILL)
        else:
            report.cycles += 1
        pathlib.Path(run.env["XDG_RUNTIME_DIR"], "anispaper.sock").unlink(missing_ok=True)
        run.daemon = run.start()
        ids.update(ids_of(run.daemon, titles))


WIREPLUMBER = """
wireplumber.profiles = { main = {
  monitor.alsa = disabled  monitor.alsa-midi = disabled  monitor.bluez = disabled
  monitor.bluez-midi = disabled  monitor.bluez.seat-monitoring = disabled
  monitor.v4l2 = disabled  monitor.libcamera = disabled  support.dbus = disabled
  support.reserve-device = disabled  support.portal-permissionstore = disabled
  support.logind = disabled } }
"""


def private_pipewire(root):
    """A PipeWire with one null sink, and a WirePlumber to link streams to it. Neither
    can load a device plugin (alsa, bluez, v4l2), so no sound card is ever touched."""
    home = root / "pw"
    plugins = home / "spa"
    plugins.mkdir(parents=True, exist_ok=True)
    for name in ("support", "audioconvert", "audiomixer"):
        if not (plugins / name).exists():
            (plugins / name).symlink_to(pathlib.Path("/usr/lib/spa-0.2") / name)
    (home / "cfg/wireplumber/wireplumber.conf.d").mkdir(parents=True, exist_ok=True)
    (home / "cfg/wireplumber/wireplumber.conf.d/no-devices.conf").write_text(WIREPLUMBER)
    (home / "pipewire.conf").write_text("""
context.properties = { core.daemon = true core.name = pipewire-0 default.clock.rate = 48000 }
context.spa-libs = { audio.convert.* = audioconvert/libspa-audioconvert
                     support.* = support/libspa-support }
context.modules = [
  { name = libpipewire-module-protocol-native }
  { name = libpipewire-module-access }
  { name = libpipewire-module-client-node }
  { name = libpipewire-module-adapter }
  { name = libpipewire-module-metadata }
  { name = libpipewire-module-link-factory }
]
context.objects = [
  { factory = adapter args = { factory.name = support.null-audio-sink node.name = attack-sink
      node.description = "attack sink" media.class = Audio/Sink audio.position = [ FL FR ]
      priority.session = 1000 priority.driver = 1000 } }
]
""")
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("PIPEWIRE_", "PULSE_", "DBUS_", "XDG_", "SPA_"))}
    env.update(HOME=str(home), XDG_RUNTIME_DIR=str(root / "rt"), PIPEWIRE_RUNTIME_DIR=str(root / "rt"),
               SPA_PLUGIN_DIR=str(plugins), XDG_CONFIG_HOME=str(home / "cfg"),
               XDG_STATE_HOME=str(home / "state"))
    log = open(home / "server.log", "ab")
    server = subprocess.Popen(["pipewire", "-c", str(home / "pipewire.conf")], env=env,
                              stdout=subprocess.DEVNULL, stderr=log)
    end = time.monotonic() + 10
    while not (root / "rt/pipewire-0").exists():
        require(time.monotonic() < end and server.poll() is None, "private PipeWire did not start")
        time.sleep(0.05)
    server.manager = subprocess.Popen(["wireplumber"], env=env, stdout=subprocess.DEVNULL, stderr=log)
    return server


def end_pipewire(server):
    for process in (server.manager, server):  # our own Popens
        if process.poll() is None:
            process.kill()
            process.wait()
    pathlib.Path(server.args[2]).parent.parent.joinpath("rt/pipewire-0").unlink(missing_ok=True)


def servers(root, daemon_bin, engine_bin, report, mode, rounds=8):
    """Sound through PipeWire: none at all, one that dies while the engine plays,
    one that appears after the engine started."""
    pipewire = private_pipewire(root) if mode == "server-dies" else None
    run = Run(root, daemon_bin, engine_bin, {"SDL_AUDIO_DRIVER": "pipewire,pulseaudio",
                                              "PIPEWIRE_REMOTE": str(root / "rt/pipewire-0")})
    ids = ids_of(run.daemon, ("formats", "playlist"))
    rand = random.Random(6)
    try:
        for n in range(rounds):
            title = ("formats", "playlist")[n % 2]
            if mode == "server-dies" and (pipewire is None or pipewire.poll() is not None):
                pipewire = private_pipewire(root)
            run.apply(title, ids)
            wrapper = run.pid()
            end = time.monotonic() + 15
            if mode == "server-dies":
                while not plays(wrapper):
                    require(time.monotonic() < end, f"{title} opened no audio device on PipeWire")
                    time.sleep(0.02)
                time.sleep(rand.uniform(0.1, 1.0))
                end_pipewire(pipewire)
                pipewire = None
            elif mode == "server-late":
                time.sleep(rand.uniform(0.0, 1.0))
                pipewire = private_pipewire(root)
            time.sleep(rand.uniform(0.0, 1.0))
            report.stopped(f"{title}/{mode}", run.stop(), run.ended(wrapper))
            if mode == "server-late":
                end_pipewire(pipewire)
                pipewire = None
    finally:
        if pipewire:
            end_pipewire(pipewire)
        run.daemon.close()


def main():
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("DISPLAY"):
        skip("no graphical session")
    if not shutil.which("ffmpeg"):
        skip("needs ffmpeg")
    daemon_bin, engine_bin = sys.argv[1], sys.argv[2]
    rest = sys.argv[3:]
    cycles = 500
    if "--cycles" in rest:
        cycles = int(rest.pop(rest.index("--cycles") + 1))
        rest.remove("--cycles")
    groups = rest or GROUPS
    report = Report()
    with tempfile.TemporaryDirectory(prefix="anis-audio-attack-", dir="/tmp") as temporary:
        root = pathlib.Path(temporary)
        for name in ("rt", "cfg/anispaper", "assets", "walls", "sounds"):
            (root / name).mkdir(parents=True)
        (root / "rt").chmod(0o700)
        made, broken = sounds(root / "sounds")
        titles = fixtures(root / "walls", made, broken)
        (root / "cfg/anispaper/settings.json").write_text(json.dumps(
            {"customFolders": [str(root / "walls")], "favorites": [], "fpsCap": 30,
             "defaultVolume": 0.5, "retryQuota": 3, "gamingMode": "off"}))
        dummy = [g for g in groups if g in ("phases", "flood", "pair", "daemon-kill", "early-stop")]
        if dummy:
            run = Run(root, daemon_bin, engine_bin, {"SDL_AUDIODRIVER": "dummy",
                                                      "SDL_AUDIO_DRIVER": "dummy",
                                                      "MESA_SHADER_CACHE_DISABLE": "true"})
            try:
                ids = ids_of(run.daemon, titles + ("slow",))
                daemon_rss = None
                for group in dummy:
                    if group == "phases":
                        phases(run, ids, titles, report, cycles)
                    elif group == "flood":
                        flood(run, ids, titles, report)
                    elif group == "pair":
                        pair(run, ids, titles, report)
                    elif group == "daemon-kill":
                        daemon_kill(run, ids, titles, report)
                    elif group == "early-stop":
                        early_stop(run, ids, report)
                    print(f"scene_audio_attack: {group} done", flush=True)
            finally:
                run.daemon.close()
            for line in run.errors.read_text(errors="replace").splitlines():
                if "SDL_OpenAudioDevice" in line or "without audio support" in line:
                    report.fail("dummy audio", line)
                    break
        for group in groups:
            if group in ("server-dies", "server-late") and not (
                    shutil.which("pipewire") and shutil.which("wireplumber")
                    and pathlib.Path("/usr/lib/spa-0.2/support").is_dir()):
                print(f"scene_audio_attack: {group} skipped: needs pipewire and wireplumber")
            elif group in ("no-server", "server-dies", "server-late"):
                servers(root, daemon_bin, engine_bin, report, group)
                print(f"scene_audio_attack: {group} done", flush=True)
        if os.environ.get("ANISPAPER_KEEP_ENGINE_LOG"):
            shutil.copy(root / "engine.err", os.environ["ANISPAPER_KEEP_ENGINE_LOG"])
    for (label, kind), count in sorted(report.bad.items()):
        print(f"scene_audio_attack: {label}: {count} x {kind}")
    print(f"scene_audio_attack: {report.cycles} stops, {sum(report.bad.values())} failed, "
          f"longest stop {report.worst:.2f} s")
    return 1 if report.bad else 0


if __name__ == "__main__":
    try:
        raise SystemExit(on_private_bus(main))
    except AssertionError as error:
        print(f"scene_audio_attack: FAIL {error}")
        raise SystemExit(1)
