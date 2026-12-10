#!/usr/bin/env python3
"""Attacks on what a web page hears: real sound from a private sound server
(tests/private_sound.py), never the session's own.

usage: web_audio_attack.py /path/to/anis-paperd [case ...]
"""

import contextlib
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import private_sound  # noqa: E402
from web_child import local_server, send, web_child  # noqa: E402

# Logs a summary of every call: peaks per channel, values out of 0..1.
PROBE = """<!doctype html><body style='background:#222'><script>
var n=0,loadT=0;addEventListener('load',function(){loadT=performance.now()});
function sum(a,f){var s=0;for(var j=f;j<f+64;j++)s+=a[j];return s}
function probe(a){
  n++;var bad=0,lp=0,rp=0;
  for(var i=0;i<a.length;i++){var v=a[i];if(typeof v!=='number'||!(v>=0&&v<=1))bad++;}
  for(i=0;i<64;i++){if(a[i]>a[lp])lp=i;if(a[64+i]>a[64+rp])rp=i;}
  console.log('A '+JSON.stringify({n:n,t:Math.round(performance.now()),len:a.length,bad:bad,
    lp:lp,lm:+a[lp].toFixed(3),rp:rp,rm:+a[64+rp].toFixed(3),
    ls:+sum(a,0).toFixed(2),rs:+sum(a,64).toFixed(2),href:location.search,lt:Math.round(loadT)}));
}
EXTRA
</script>"""
LISTEN = "window.wallpaperRegisterAudioListener(probe);"


class Child:
    """A web child with a page; reads its stdout so it never blocks."""

    def __init__(self, child, log, console):
        self.child, self.log, self.console = child, log, console
        self.events = []
        threading.Thread(target=self._drain, daemon=True).start()

    def _drain(self):
        for line in self.child.stdout:
            with contextlib.suppress(ValueError):
                self.events.append(json.loads(line).get("event"))

    def said(self):
        return [line.split(" ", 1)[1] for line in
                self.log.read_text(errors="replace").splitlines()
                if line.startswith("ANISPAPER_AUDIO ")]

    def calls(self):
        out = []
        if not os.path.exists(self.console):
            return out
        for line in open(self.console, errors="replace"):
            at = line.find("msg=A ")
            if at >= 0:
                with contextlib.suppress(ValueError):
                    out.append(json.loads(line[at + 6:]))
        return out

    def send(self, command):
        send(self.child, {"command": command})

    def wait_calls(self, count, seconds, since=0):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            calls = self.calls()[since:]
            if len(calls) >= count:
                return calls
            if self.child.poll() is not None:
                break
            time.sleep(0.1)
        return self.calls()[since:]

    def tree(self):
        """This child and every process below it."""
        pids, found = {self.child.pid}, True
        while found:
            found = False
            for entry in os.listdir("/proc"):
                if not entry.isdigit() or int(entry) in pids:
                    continue
                with contextlib.suppress(OSError, IndexError):
                    stat = open(f"/proc/{entry}/stat").read()
                    if int(stat.rsplit(")", 1)[1].split()[1]) in pids:
                        pids.add(int(entry))
                        found = True
        return pids

    def cpu_ticks(self):
        total = 0
        for pid in self.tree():
            with contextlib.suppress(OSError):
                fields = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
                total += int(fields[11]) + int(fields[12])
        return total

    def resources(self):
        pid = self.child.pid
        rss = next(int(line.split()[1]) for line in open(f"/proc/{pid}/status")
                   if line.startswith("VmRSS:"))
        return {"threads": len(os.listdir(f"/proc/{pid}/task")),
                "fds": len(os.listdir(f"/proc/{pid}/fd")), "rss_kib": rss}


@contextlib.contextmanager
def page_child(binary, html, env_extra, temporary=None, seconds=30):
    with contextlib.ExitStack() as stack:
        if temporary is None:
            temporary = stack.enter_context(tempfile.TemporaryDirectory(prefix="anispaper-web-"))
        page = pathlib.Path(temporary) / "index.html"
        page.write_text(html, encoding="utf-8")
        log = pathlib.Path(temporary) / "stderr"
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0", ANISPAPER_WEB_CONSOLE="1",
                   **env_extra)
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        errors = stack.enter_context(open(log, "wb"))
        child = stack.enter_context(web_child(binary, page, env, stderr=errors, seconds=seconds))
        console = f"/tmp/anispaper-web-console-{child.pid}.log"
        try:
            yield Child(child, log, console)
        finally:
            with contextlib.suppress(OSError):
                os.unlink(console)


def probe(extra=LISTEN):
    return PROBE.replace("EXTRA", extra)


def settled(calls, skip=10):
    """Calls after the values have had time to move to the sound (0.3 a call)."""
    return calls[skip:]


# Each case returns a problem, or "" when the documented behaviour holds.

def case_band_order(binary, sound):
    problems = []
    for rate, channels in ((48000, 2), (44100, 2), (192000, 2), (48000, 6)):
        sink = f"out_{rate}_{channels}"
        sound.add_sink(sink, rate=rate, channels=channels)
        # 100 Hz left only, 5 kHz right only (rear and centre silent).
        tones = [100, 5000] + [0] * (channels - 2)
        sound.play(sink, tones, rate=rate, channels=channels)
        with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
            calls = settled(child.wait_calls(25, 30))
        sound.silence_players()
        if len(calls) < 10:
            problems.append(f"{rate}/{channels}ch: {len(calls)} calls, {child.said()}")
            continue
        last = calls[-5:]
        bad = [c for c in last if c["bad"] or c["len"] != 128 or not c["lp"] <= 1
               or not 55 <= c["rp"] <= 59 or c["lm"] < 0.3 or c["rm"] < 0.3]
        # Left only: the 5 kHz band of the left must be quiet, and so on.
        if bad:
            problems.append(f"{rate}/{channels}ch: {bad[:2]}")
    # Left only must not show on the right.
    sound.add_sink("left_only")
    sound.play("left_only", [440, 0])
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = settled(child.wait_calls(25, 30))
    sound.silence_players()
    if not calls or any(c["rs"] != 0 or c["lm"] < 0.3 for c in calls[-5:]):
        problems.append(f"left only: {calls[-2:]}")
    # Mono: both sides hear it.
    sound.add_sink("mono", channels=1)
    sound.play("mono", [440], channels=1)
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = settled(child.wait_calls(25, 30))
    sound.silence_players()
    if not calls or any(c["lp"] != c["rp"] or c["lm"] < 0.3 for c in calls[-5:]):
        problems.append(f"mono: {calls[-2:]}")
    return "; ".join(problems)


def case_levels(binary, sound):
    """Silence is 0, a full-scale tone and NaN samples stay in 0..1."""
    problems = []
    sound.add_sink("levels")
    for name, tones, amplitude in (("silence", None, 0), ("full scale", [100, 5000], 1.0),
                                   ("over full scale", [1000, 1000], 4.0),
                                   ("NaN", ["nan", "nan"], 1.0)):
        if tones:
            sound.play("levels", tones, amplitude=amplitude)
        with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
            calls = child.wait_calls(25, 30)
        sound.silence_players()
        if len(calls) < 20 or any(c["bad"] for c in calls):
            problems.append(f"{name}: {len(calls)} calls, bad {[c for c in calls if c['bad']][:1]}")
        elif name == "silence" and any(c["ls"] or c["rs"] for c in calls):
            problems.append(f"silence not 0: {calls[-1]}")
    return "; ".join(problems)


def case_rate(binary, sound):
    """About 30 calls a second, and only once a listener is there."""
    sound.add_sink("rate")
    sound.play("rate", [440, 440])
    with page_child(binary, probe(""), {"PULSE_SERVER": sound.pulse}) as child:
        time.sleep(8)
        streams = sound.capture_streams()
        if streams or child.said():
            return f"captured with no listener: {streams} {child.said()}"
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = child.wait_calls(90, 30)
    if len(calls) < 90:
        return f"{len(calls)} calls"
    span = (calls[-1]["t"] - calls[30]["t"]) / 1000
    per_second = (len(calls) - 31) / span
    return "" if 25 <= per_second <= 33 else f"{per_second:.1f} calls a second"


def case_listeners(binary, sound):
    """A listener that throws, one that is slow, one set before load ends."""
    problems = []
    sound.add_sink("listeners")
    sound.play("listeners", [440, 440])
    pages = {
        "throws": "window.wallpaperRegisterAudioListener(function(a){probe(a);throw new Error('x')});",
        "slow": "window.wallpaperRegisterAudioListener(function(a){probe(a);"
                "var t=performance.now();while(performance.now()-t<100);});",
        "twice": "window.wallpaperRegisterAudioListener(function(){console.log('A {\"old\":1}')});"
                 + LISTEN,
        # Registers at once; a script that takes 4 s keeps the page loading.
        "before load": LISTEN + "</script><script>var t=Date.now();while(Date.now()-t<4000);",
        "not a function": "window.wallpaperRegisterAudioListener(5);"
                          "window.wallpaperRegisterAudioListener(null);" + LISTEN,
    }
    for name, extra in pages.items():
        with page_child(binary, probe(extra), {"PULSE_SERVER": sound.pulse}) as child:
            calls = child.wait_calls(30, 30)
            said = child.said()
        if name == "slow":
            rate = len(calls)
            if not 5 <= rate or any(c.get("bad") for c in calls):
                problems.append(f"slow: {rate} calls")
        elif len(calls) < 30 or any(c.get("old") or c.get("bad") for c in calls):
            problems.append(f"{name}: {len(calls)} calls {calls[:1]} {said}")
        if said[:1] != ["capture started"]:
            problems.append(f"{name}: {said}")
    return "; ".join(problems)


def case_never_loads(binary, sound):
    """A page whose load never ends gets no sound, and stays quiet doing so."""
    import socket
    sound.add_sink("never")
    sound.play("never", [440, 440])
    hold = socket.socket()
    hold.bind(("127.0.0.1", 0))
    hold.listen()  # accepts, never answers
    port = hold.getsockname()[1]
    extra = LISTEN + f"</script><script src='http://127.0.0.1:{port}/never.js'>"
    try:
        with page_child(binary, probe(extra), {"PULSE_SERVER": sound.pulse}) as child:
            time.sleep(10)
            before = child.cpu_ticks()
            time.sleep(5)
            used = (child.cpu_ticks() - before) / os.sysconf("SC_CLK_TCK") / 5
            calls = child.calls()
    finally:
        hold.close()
    problems = []
    if calls:
        problems.append(f"sound before load: {calls[:1]}")
    if used > 0.25:
        problems.append(f"{used:.0%} CPU while waiting for the load")
    return "; ".join(problems)


def case_pause_cycles(binary, sound):
    """100 pauses: no capture stream, thread, fd or memory left behind; idle while paused."""
    sound.add_sink("cycles")
    sound.play("cycles", [440, 440])
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}, seconds=120) as child:
        if len(child.wait_calls(20, 30)) < 20:
            return f"no sound: {child.said()}"
        child.send("pause")
        time.sleep(2)
        first = child.resources()
        for _ in range(100):
            child.send("resume")
            time.sleep(0.15)
            child.send("pause")
            time.sleep(0.15)
        time.sleep(3)
        streams = sound.capture_streams()
        last = child.resources()
        before = child.cpu_ticks()
        calls_before = len(child.calls())
        time.sleep(5)
        used = (child.cpu_ticks() - before) / os.sysconf("SC_CLK_TCK") / 5
        heard_paused = len(child.calls()) - calls_before
        child.send("resume")
        resumed = len(child.wait_calls(20, 15, since=len(child.calls())))
        said = child.said()
    problems = []
    if streams:
        problems.append(f"capture streams while paused: {streams}")
    if last["threads"] > first["threads"] or last["fds"] > first["fds"] + 2 \
            or last["rss_kib"] > first["rss_kib"] + 30000:
        problems.append(f"grew: {first} -> {last}")
    if used > 0.02:
        problems.append(f"{used:.1%} CPU while paused")
    if heard_paused:
        problems.append(f"{heard_paused} calls while paused")
    if resumed < 20:
        problems.append(f"no sound after the last resume: {resumed}")
    if said.count("capture started") != 102 or said.count("capture stopped") != 101:
        problems.append(f"{said.count('capture started')} starts, "
                        f"{said.count('capture stopped')} stops")
    return "; ".join(problems)


def case_server_missing(binary, sound):
    """No server at start: silence, one line; once it is up a resume hears it."""
    sound.stop()
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = child.wait_calls(15, 30)
        lines = [s for s in child.said() if "unavailable" in s]
        problems = []
        if len(calls) < 15 or any(c["ls"] or c["rs"] for c in calls) or len(lines) != 1:
            problems.append(f"no server: {len(calls)} calls, {child.said()}")
        sound.start()
        sound.add_sink("late")
        sound.play("late", [440, 440])
        time.sleep(1)
        child.send("pause")
        time.sleep(1)
        child.send("resume")
        calls = settled(child.wait_calls(25, 20, since=len(child.calls())))
        if not calls or calls[-1]["lm"] < 0.3:
            problems.append(f"no sound after the server came and a resume: {calls[-1:]}")
    return "; ".join(problems)


def case_server_dies(binary, sound):
    """The server dies while a page listens: silence, no crash, no spin; back
    after a resume once it returns."""
    sound.add_sink("dies")
    sound.play("dies", [440, 440])
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        problems = []
        if len(settled(child.wait_calls(20, 30))) < 10:
            return f"no sound at first: {child.said()}"
        sound.stop()
        time.sleep(1)
        start = len(child.calls())
        before = child.cpu_ticks()
        time.sleep(4)
        used = (child.cpu_ticks() - before) / os.sysconf("SC_CLK_TCK") / 4
        calls = child.calls()[start:]
        if child.child.poll() is not None:
            return f"child died: {child.child.returncode}"
        if len(calls) < 60 or any(c["ls"] or c["rs"] for c in calls[-30:]):
            problems.append(f"after the server died: {len(calls)} calls, last {calls[-1:]}")
        if used > 0.6:
            problems.append(f"{used:.0%} CPU with the server gone")
        sound.start()
        sound.add_sink("back")
        sound.play("back", [440, 440])
        time.sleep(1)
        child.send("pause")
        time.sleep(1)
        child.send("resume")
        calls = settled(child.wait_calls(25, 20, since=len(child.calls())))
        if not calls or calls[-1]["lm"] < 0.3:
            problems.append(f"no sound after the server returned and a resume: {calls[-1:]}")
    return "; ".join(problems)


def case_default_changes(binary, sound):
    """A new default output moves the capture; the old one is let go."""
    modules = [sound.add_sink("first"), sound.add_sink("second", default=False)]
    sound.play("first", [100, 100])
    sound.play("second", [5000, 5000])
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = settled(child.wait_calls(20, 30))
        problems = []
        if not calls or calls[-1]["lp"] > 1:
            return f"first output not heard: {calls[-1:]}"
        for name, low in (("second", False), ("first", True), ("second", False)):
            sound.set_default(name)
            time.sleep(2)
            last = child.calls()[-1]
            if (last["lp"] <= 1) != low:
                problems.append(f"default {name}: {last}")
        streams = sound.capture_streams()
        if len(streams) != 1:
            problems.append(f"capture streams: {streams}")
        # The outputs go away: the capture may follow the server's stand-in
        # output (auto_null), never a microphone.
        sound.add_microphone("mic")
        for module in modules:
            sound.pactl("unload-module", module)
        time.sleep(3)
        sources = dict(line.split()[:2] for line in
                       sound.pactl("list", "short", "sources").stdout.splitlines())
        default = sound.pactl("get-default-sink").stdout.strip() + ".monitor"
        wrong = [s for s in sound.capture_streams() if sources.get(s.split()[1]) != default]
        if child.child.poll() is not None:
            problems.append("child died when the outputs went away")
        elif wrong:
            problems.append(f"capture not on the default output's monitor: {wrong} {sources}")
    return "; ".join(problems)


def case_late_fetch(binary, sound):
    """A page that never listens keeps its network: a file 31 s after load."""
    with local_server() as (web, _, paths, _):
        extra = (f"window.addEventListener('load',function(){{setTimeout(function(){{"
                 f"new Image().src='{web}/late'}},31000)}});")
        with page_child(binary, probe(extra), {"PULSE_SERVER": sound.pulse},
                        seconds=60) as child:
            deadline = time.monotonic() + 45
            while "/late" not in paths and time.monotonic() < deadline:
                time.sleep(0.5)
            said = child.said()
    if "/late" not in paths or said:
        return f"late request: {paths} {said}"
    return ""


def case_cutoff_refused(binary, sound):
    """Where the cutoff cannot be applied the page gets no sound and keeps its
    network."""
    wrapper = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no_seccomp.py")
    sound.add_sink("refused")
    sound.play("refused", [440, 440])
    with local_server() as (web, _, paths, _):
        extra = LISTEN + (f"setInterval(function(){{new Image().src='{web}/still?'+Math.random()}},500);")
        # It never stops asking, so the cutoff is tried 20 s after load.
        with page_child(wrapper, probe(extra), {"PULSE_SERVER": sound.pulse,
                                                 "ANISPAPER_REAL_BINARY": binary},
                        seconds=60) as child:
            time.sleep(30)
            start = len([p for p in paths if p.startswith("/still?")])
            time.sleep(5)
            calls, said = child.calls(), child.said()
            alive = child.child.poll() is None
    late = len([p for p in paths if p.startswith("/still?")]) - start
    if not alive or calls or "the network cannot be cut off: the page gets no sound" not in said:
        return f"cutoff refused: alive {alive}, {len(calls)} calls, {said}"
    if start < 40 or late < 6:
        return f"network gone though not cut off: {start} requests, then {late}"
    return ""


def case_grace(binary, sound):
    """Sound starts 3 s after load, and 20 s after it for a page that keeps asking."""
    sound.add_sink("grace")
    sound.play("grace", [440, 440])
    problems = []
    with page_child(binary, probe(), {"PULSE_SERVER": sound.pulse}) as child:
        calls = child.wait_calls(1, 20)
    if not calls or not 3000 <= calls[0]["t"] - calls[0]["lt"] <= 5000:
        problems.append(f"quiet page: first sound {calls[:1]}")
    with local_server() as (web, _, paths, _):
        extra = LISTEN + (f"setInterval(function(){{if(!n)new Image().src='{web}/poll?'"
                          f"+Math.random()}},500);")
        with page_child(binary, probe(extra), {"PULSE_SERVER": sound.pulse},
                        seconds=45) as child:
            calls = child.wait_calls(1, 35)
    if not calls or not 20000 <= calls[0]["t"] - calls[0]["lt"] <= 22500:
        problems.append(f"polling page: first sound {calls[:1]}")
    return "; ".join(problems)


CASES = {name[5:]: function for name, function in globals().items() if name.startswith("case_")}


def main():
    if len(sys.argv) < 2:
        print(__doc__, file=sys.stderr)
        return 1
    if not os.environ.get("DISPLAY"):
        print("web_audio_attack: SKIP no X display")
        return 77
    if not private_sound.available():
        print("web_audio_attack: SKIP no pipewire, pipewire-pulse, wireplumber or pactl")
        return 77
    failed = 0
    for name in sys.argv[2:] or CASES:
        with private_sound.private_sound() as sound:
            try:
                problem = CASES[name](sys.argv[1], sound)
            except Exception as error:  # noqa: BLE001 - a crash is a failure of this case
                problem = f"{type(error).__name__}: {error}"
        print(f"web_audio_attack: {name}: {'FAIL ' + problem if problem else 'ok'}", flush=True)
        failed |= bool(problem)
    return failed


if __name__ == "__main__":
    sys.exit(main())
