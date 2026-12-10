#!/usr/bin/env python3
"""A disposable daemon starts and stops scenes that play sound, many times over.
Every engine must leave by itself, with status 0, before the daemon's kill guard.

  tests/scene_audio_stop_test.py anis-paperd anis-paper-scene-engine [--cycles N]

Sound goes to SDL's dummy driver and no PulseAudio or PipeWire server can be
reached, so the session's is never touched. Needs a graphical session and
dbus-daemon (exit 77 without them).
"""
import collections, io, json, math, os, pathlib, random, struct, sys, tempfile, time, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pause_rules import Daemon, require, skip  # noqa: E402
from scene_daemon_attack import ids_of, on_private_bus  # noqa: E402
from scene_failures_smoke import image, project  # noqa: E402

OUTPUT = "SND-A"
GUARD = 0.8  # seconds the daemon waits for "stop" before it signals the engine

# Stands between the daemon and the engine to learn how each engine ended.
# The engine reads the daemon's commands from the same pipe.
WRAPPER = """#!/usr/bin/env python3
import ctypes, os, resource, signal, sys
engine, log = {engine!r}, {log!r}
signalled = []
child = os.fork()
if child == 0:
    ctypes.CDLL(None).prctl(1, signal.SIGKILL)  # never outlives the wrapper
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    os.dup2(os.open({errors!r}, os.O_WRONLY | os.O_APPEND), 2)
    os.execv(engine, [engine] + sys.argv[1:])
def forward(number, frame):
    signalled.append(number)
    os.kill(child, number)
signal.signal(signal.SIGTERM, forward)
status = os.waitpid(child, 0)[1]
with open(log, "a") as out:
    out.write(f"{{os.getpid()}} {{os.waitstatus_to_exitcode(status)}} {{len(signalled)}}\\n")
"""


def tone(seconds, channels=2):
    # 8 kHz gives packets shorter than what the audio callback asks for, as the
    # mp3 and ogg files of real wallpapers do
    out = io.BytesIO()
    with wave.open(out, "wb") as sound:
        sound.setnchannels(channels)
        sound.setsampwidth(2)
        sound.setframerate(8000)
        sound.writeframes(b"".join(struct.pack("<h", v) * channels for v in (
            int(8000 * math.sin(i / 4)) for i in range(int(8000 * seconds)))))
    return out.getvalue()


def audio_scene(root, title, sounds):
    """Sound objects first, so they are freed while the layers after them still are."""
    objects = [{"id": 2 + i, "name": f"sound{i}", "sound": [f"sounds/{i}.wav"], "playbackmode": mode}
               for i, (mode, *_) in enumerate(sounds)]
    project(root, objects=[image(1)] + objects + [image(i) for i in range(100, 160)],
            files={f"sounds/{i}.wav": tone(*shape) for i, (_, *shape) in enumerate(sounds)}
            | {"project.json": {"type": "scene", "file": "scene.json", "title": title,
                                "general": {"supportsaudioprocessing": True}}})


def main():
    if not os.environ.get("WAYLAND_DISPLAY") or not os.environ.get("DISPLAY"):
        skip("no graphical session")
    daemon_bin, engine_bin = sys.argv[1], sys.argv[2]
    cycles = int(sys.argv[sys.argv.index("--cycles") + 1]) if "--cycles" in sys.argv else 200
    with tempfile.TemporaryDirectory(prefix="anis-audio-stop-", dir="/tmp") as temporary:
        root = pathlib.Path(temporary)
        for name in ("rt", "cfg/anispaper", "assets", "walls"):
            (root / name).mkdir(parents=True)
        (root / "rt").chmod(0o700)
        audio_scene(root / "walls/loops", "loops", [("loop", 0.6)] * 12)
        # lengths at which the end of the sound falls inside a callback's request
        audio_scene(root / "walls/once", "once",
                    [("loop", 0.6, 1), ("single", 0.55), ("single", 0.8)])  # the first is mono
        log = root / "exits"
        log.touch()
        errors = root / "engine.err"
        errors.touch()
        wrapper = root / "engine"
        wrapper.write_text(WRAPPER.format(engine=os.path.abspath(engine_bin), log=str(log),
                                          errors=str(errors)))
        wrapper.chmod(0o755)
        (root / "cfg/anispaper/settings.json").write_text(json.dumps(
            {"customFolders": [str(root / "walls")], "favorites": [], "fpsCap": 30,
             "defaultVolume": 0, "retryQuota": 3, "gamingMode": "off"}))
        wayland = os.environ["WAYLAND_DISPLAY"]
        if not wayland.startswith("/"):
            wayland = os.environ["XDG_RUNTIME_DIR"] + "/" + wayland
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("PIPEWIRE_", "PULSE_"))}
        env.update(XDG_RUNTIME_DIR=str(root / "rt"), XDG_CONFIG_HOME=str(root / "cfg"),
                   WAYLAND_DISPLAY=wayland, ANISPAPER_WE_ASSETS=str(root / "assets"),
                   ANISPAPER_SCENE_ENGINE_BIN=str(wrapper), ANISPAPER_SCENE_NO_DMABUF="1",
                   ANISPAPER_TEST_OUTPUTS=f"{OUTPUT}:640x360+0+0", SDL_AUDIODRIVER="dummy",
                   PULSE_SERVER="unix:/nonexistent", PIPEWIRE_REMOTE="/nonexistent")
        daemon = Daemon(daemon_bin, root, env)
        try:
            failed = run(daemon, log, cycles)
        finally:
            daemon.close()
        # a run in which nothing played would prove nothing
        for line in errors.read_text(errors="replace").splitlines():
            if any(sign in line for sign in ("without audio support", "SDL_OpenAudioDevice",
                                             "skipping sound", "skipping object")):
                print(f"scene_audio_stop: FAIL {line}")
                return 1
    return 1 if failed else 0


def plays(wrapper_pid):
    """The engine under the wrapper has SDL's audio device thread."""
    try:
        engine = pathlib.Path(f"/proc/{wrapper_pid}/task/{wrapper_pid}/children").read_text().split()[0]
        return any("SDLAudio" in (task / "comm").read_text()
                   for task in pathlib.Path(f"/proc/{engine}/task").iterdir())
    except (OSError, IndexError):
        return False


def run(daemon, log, cycles):
    ids = ids_of(daemon, ("loops", "once"))
    random_ = random.Random(1)
    bad = collections.Counter()
    worst = 0.0
    for cycle in range(cycles):
        title = ("loops", "once")[cycle % 2]
        require("result" in daemon.call("wallpaper.apply", {"id": ids[title], "output": OUTPUT}),
                f"apply {title}")
        pid = daemon.wait(f"cycle {cycle}: {title} runs", lambda s: s.get("pid") and s.get("hasFrame")
                          and s.get("wallpaperId") == ids[title], 30, OUTPUT)["pid"]
        # the daemon can report a frame before the engine has opened its audio
        end = time.monotonic() + 15
        while not plays(pid):
            require(time.monotonic() < end, f"cycle {cycle}: {title} opened no audio device")
            time.sleep(0.02)
        # early stops meet a filling queue, late ones a sound that has ended
        time.sleep(random_.uniform(0.0, 1.2))
        asked = time.monotonic()
        daemon.call("wallpaper.stop", {"output": OUTPUT})
        took = time.monotonic() - asked
        worst = max(worst, took)
        end = time.monotonic() + 2
        while True:
            exits = {int(l.split()[0]): l.split()[1:] for l in log.read_text().splitlines()}
            if pid in exits or time.monotonic() > end:
                break
            time.sleep(0.02)
        code, signals = exits.get(pid, (None, "0"))
        if code is None or int(signals):
            kind = "hang (had to be signalled or killed)"
        elif int(code) != 0:
            kind = f"ended with {code}"
        elif took > GUARD:
            kind = "slow stop"
        else:
            continue
        bad[(title, kind)] += 1
        print(f"scene_audio_stop: cycle {cycle} {title}: {kind}, stop took {took:.2f} s", flush=True)
    for (title, kind), count in sorted(bad.items()):
        print(f"scene_audio_stop: {title}: {count} x {kind}")
    print(f"scene_audio_stop: {cycles} cycles, {sum(bad.values())} failed, "
          f"longest stop {worst:.2f} s")
    return sum(bad.values())


if __name__ == "__main__":
    try:
        raise SystemExit(on_private_bus(main))
    except AssertionError as error:
        print(f"scene_audio_stop: FAIL {error}")
        raise SystemExit(1)
