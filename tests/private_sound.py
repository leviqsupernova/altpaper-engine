#!/usr/bin/env python3
"""A sound server of the test's own: PipeWire, its PulseAudio server and a
WirePlumber that touches no hardware, all in a private runtime folder.

The session's own sound server is never addressed: every program here gets
its own XDG_RUNTIME_DIR, config, state and home, and no desktop bus.
"""

import contextlib
import math
import os
import shutil
import struct
import subprocess
import tempfile
import threading
import time

WIREPLUMBER = """wireplumber.profiles = {
  anispaper-test = {
    inherits = [ main, mixin.systemwide-session, mixin.stateless ]
    hardware.audio = disabled
    hardware.bluetooth = disabled
    hardware.video-capture = disabled
    support.dbus = disabled
    support.mpris = disabled
  }
}
"""


MAPS = {1: "mono", 2: "front-left,front-right",
        6: "front-left,front-right,front-center,lfe,rear-left,rear-right"}


def available():
    return all(shutil.which(name) for name in ("pipewire", "pipewire-pulse", "wireplumber",
                                               "pactl", "pacat"))


class Server:
    """A running private sound server; `env` reaches it, `pulse` is its address."""

    def __init__(self, root):
        self.root = root
        self.runtime = os.path.join(root, "runtime")
        self.pulse = "unix:" + os.path.join(self.runtime, "pulse", "native")
        self.processes = {}
        self.players = []
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("PIPEWIRE_", "PULSE_", "DBUS_"))}
        self.env.update(XDG_RUNTIME_DIR=self.runtime, HOME=root,
                        XDG_CONFIG_HOME=os.path.join(root, "config"),
                        XDG_STATE_HOME=os.path.join(root, "state"),
                        XDG_DATA_HOME=os.path.join(root, "data"),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent",
                        PULSE_SERVER=self.pulse)
        for name in ("runtime", "config/wireplumber/wireplumber.conf.d", "state", "data"):
            os.makedirs(os.path.join(root, name), mode=0o700, exist_ok=True)
        with open(os.path.join(root, "config/wireplumber/wireplumber.conf.d/test.conf"), "w") as f:
            f.write(WIREPLUMBER)

    def start(self):
        log = open(os.path.join(self.root, "server.log"), "ab")
        for name, command in (("pipewire", ["pipewire"]),
                              ("wireplumber", ["wireplumber", "-p", "anispaper-test"]),
                              ("pulse", ["pipewire-pulse"])):
            self.processes[name] = subprocess.Popen(command, env=self.env, stdout=log,
                                                    stderr=log, stdin=subprocess.DEVNULL)
            if name == "pipewire":
                self._wait(lambda: os.path.exists(os.path.join(self.runtime, "pipewire-0")))
        self._wait(lambda: self.pactl("info", check=False).returncode == 0)

    def stop(self):
        self.silence_players()
        for name in ("pulse", "wireplumber", "pipewire"):
            process = self.processes.pop(name, None)
            if process:
                process.terminate()
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    def _wait(self, ready, seconds=10):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if ready():
                return
            time.sleep(0.05)
        raise RuntimeError(f"private sound server did not start: {self.log()[-2000:]}")

    def log(self):
        with open(os.path.join(self.root, "server.log"), errors="replace") as f:
            return f.read()

    def pactl(self, *args, check=True):
        return subprocess.run(["pactl", *args], env=self.env, capture_output=True, text=True,
                              check=check, timeout=10)

    def add_sink(self, name, rate=48000, channels=2, default=True):
        module = self.pactl("load-module", "module-null-sink", f"sink_name={name}",
                            f"rate={rate}", f"channels={channels}",
                            f"channel_map={MAPS[channels]}").stdout.strip()
        self._wait(lambda: name in self.pactl("list", "short", "sinks").stdout)
        if default:
            self.set_default(name)
        return module

    def add_microphone(self, name):
        """A virtual source standing in for a microphone, made the default one."""
        module = self.pactl("load-module", "module-null-sink", f"sink_name={name}",
                            "media.class=Audio/Source/Virtual").stdout.strip()
        self._wait(lambda: name in self.pactl("list", "short", "sources").stdout)
        self.pactl("set-default-source", name)
        return module

    def set_default(self, name):
        self.pactl("set-default-sink", name)
        self._wait(lambda: self.pactl("get-default-sink").stdout.strip() == name)

    def capture_streams(self):
        """Record streams other than the monitor reads pactl itself makes."""
        return [line for line in self.pactl("list", "short", "source-outputs").stdout.splitlines()
                if line.strip()]

    def play(self, sink, tones, rate=48000, channels=2, amplitude=0.5):
        """Plays a tone per channel (Hz, 0 for silence; NaN samples if 'nan')
        into `sink` until stopped."""
        player = subprocess.Popen(["pacat", "--playback", f"--device={sink}", "--raw",
                                   "--format=float32le", f"--rate={rate}",
                                   f"--channels={channels}", f"--channel-map={MAPS[channels]}",
                                   "--latency-msec=50", "--property=node.dont-move=true"],
                                  env=self.env, stdin=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL)
        self.players.append(player)

        def feed():
            n = 0
            block = rate // 20
            try:
                while player.poll() is None:
                    samples = []
                    for i in range(n, n + block):
                        for hz in tones:
                            if hz == "nan":
                                samples.append(float("nan"))
                            else:
                                samples.append(amplitude * math.sin(2 * math.pi * hz * i / rate))
                    n += block
                    player.stdin.write(struct.pack(f"<{len(samples)}f", *samples))
                    player.stdin.flush()
            except (BrokenPipeError, ValueError, OSError):
                pass

        threading.Thread(target=feed, daemon=True).start()
        return player

    def silence_players(self):
        for player in self.players:
            player.kill()
            player.wait()
            with contextlib.suppress(OSError):
                player.stdin.close()
        self.players = []


@contextlib.contextmanager
def private_sound():
    root = tempfile.mkdtemp(prefix="anispaper-sound-")
    server = Server(root)
    try:
        server.start()
        yield server
    finally:
        server.stop()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    with private_sound() as server:
        server.add_sink("test_out")
        print(server.pactl("info").stdout)
        print(server.pactl("list", "short", "sinks").stdout)
