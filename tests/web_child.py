#!/usr/bin/env python3
"""Web child pages that must reach the screen with default GPU flags.

f2_renderer_child forces --disable-gpu, so it cannot see a GPU-process abort
(seen on radeonsi before GFX9: QtWebEngine's GBM buffer allocation fails).
"""

import base64
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import time

PAGES = {
    "plain": "<!doctype html><body style='background:#246;color:#fff;font:60px monospace'>web",
    # Mostly black, and draws only from the Wallpaper Engine audio callback.
    "dark-audio": "<!doctype html><body style='background:#000;margin:0'>"
                  "<div id=d style='width:24px;height:24px'></div><script>"
                  "var old=0,n=0;window.wallpaperRegisterAudioListener(function(){old++});"
                  # Registering again replaces the listener, as in Wallpaper Engine.
                  "window.wallpaperRegisterAudioListener(function(a){"
                  "if(a.length===128&&++n>3&&!old)d.style.background='#fff'});</script>",
    # Stays black unless the page may read the granted file outside its folder
    # and may not read its ungranted neighbour.
    "granted-file": "<!doctype html><body style='background:#000;margin:0'><script>"
                    "window.wallpaperPropertyListener={applyUserProperties:function(p){"
                    "if(window.started)return;window.started=1;"
                    "var ok=new Image();ok.onload=function(){var no=new Image();"
                    "no.onerror=function(){document.body.style.background='#fff'};"
                    "no.src='file:///'+p.other.value;};"
                    "ok.src='file:///'+p.image.value;}};</script>",
    # Stays black unless the WebGL buffer clears itself between frames, as in a
    # browser.  Pages that blend over a transparent canvas depend on that.
    "webgl-autoclear": "<!doctype html><body style='background:#000;margin:0'>"
                       "<canvas id=c width=8 height=8></canvas><script>"
                       "var g=c.getContext('webgl'),n=0,p=new Uint8Array(4);"
                       "(function f(){g.readPixels(0,0,1,1,g.RGBA,g.UNSIGNED_BYTE,p);"
                       "if(++n>5&&p[2]===0)document.body.style.background='#fff';"
                       "g.clearColor(0,0,0.02,1);g.clear(g.COLOR_BUFFER_BIT);"
                       "requestAnimationFrame(f)})();</script>",
    # Stays black unless both directory protocols deliver loadable files.
    "directory": "<!doctype html><body style='background:#000;margin:0'><script>"
                 "var seen=0;function load(p){var i=new Image();i.onload=function(){"
                 "if(++seen===3)document.body.style.background='#fff'};i.src='file:///'+p}"
                 "window.wallpaperPropertyListener={"
                 "userDirectoryFilesAddedOrChanged:function(n,f){load(f[0])},"
                 "applyUserProperties:function(){if(window.asked)return;window.asked=1;"
                 "window.wallpaperRequestRandomFileForProperty('folder',"
                 "function(n,f){load(f)});"
                 "window.wallpaperRequestRandomFileForProperty('nothing',"
                 "function(n,f){if(f===''&&++seen===3)document.body.style.background='#fff'})"
                 "}};</script>",
}

SVG = ("<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>"
       "<rect width='8' height='8' fill='red'/></svg>")


def real_frames_for(binary, html):
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as temporary:
        directory = pathlib.Path(temporary) / "page"
        directory.mkdir()
        page = directory / "index.html"
        page.write_text(html, encoding="utf-8")
        outside = pathlib.Path(temporary) / "outside"
        outside.mkdir()
        (outside / "ok.svg").write_text(SVG)
        (outside / "no.svg").write_text(SVG)
        (outside / "folder").mkdir()
        (outside / "folder" / "pick me #1.svg").write_text(SVG)
        properties = directory / "properties.json"
        properties.write_text(json.dumps({
            "image": {"type": "file", "value": str(outside / "ok.svg"),
                      "anispaperGrant": True},
            "other": {"type": "file", "value": str(outside / "no.svg")},
            "folder": {"type": "directory", "value": str(outside / "folder"),
                       "anispaperGrant": True},
        }))
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0")
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        env.pop("QTWEBENGINE_FORCE_USE_GBM", None)
        env["ANISPAPER_FAKE_AUDIO"] = "0,0"
        child = subprocess.Popen(
            [binary, "--renderer-child", "--type", "web", "--file", str(page),
             "--width", "640", "--height", "360", "--fps", "10", "--volume", "0",
             "--speed", "1", "--loop", "1", "--output", "TEST-NONE",
             "--properties-file", str(properties)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            env=env,
        )
        watchdog = threading.Timer(30, child.kill)
        watchdog.start()
        real_frames = 0
        try:
            for line in child.stdout:
                message = json.loads(line)
                if message.get("event") == "frame" and not message.get("fallback"):
                    real_frames += 1
                    # The abort comes with the first composited frames, so
                    # one frame is not proof of survival.
                    if real_frames == 20:
                        break
        finally:
            watchdog.cancel()
            code = child.poll()
            child.kill()
            child.wait()
        return real_frames, code


LISTENER = ("<!doctype html><body style='background:#000;margin:0'><div id=d style='width:100vw;height:100vh;background:#333'></div>"
            "<script>window.wallpaperPropertyListener={applyUserProperties:function(p){"
            "if(p.tone.value==='on')d.style.background='#fff'}}</script>")


def change_property(binary, html):
    """Sends a running page a new property value: "repainted" or "restart-needed"."""
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as temporary:
        page = pathlib.Path(temporary) / "index.html"
        page.write_text(html, encoding="utf-8")
        schema = {"tone": {"type": "textinput", "value": "off"}}
        properties = pathlib.Path(temporary) / "properties.json"
        properties.write_text(json.dumps(schema))
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0")
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        child = subprocess.Popen(
            [binary, "--renderer-child", "--type", "web", "--file", str(page),
             "--width", "1280", "--height", "720", "--fps", "10", "--volume", "0",
             "--speed", "1", "--loop", "1", "--output", "TEST-NONE",
             "--properties-file", str(properties)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
        watchdog = threading.Timer(30, child.kill)
        watchdog.start()
        real = 0
        try:
            for line in child.stdout:
                message = json.loads(line)
                if message.get("event") == "restart-needed":
                    return "restart-needed"
                if message.get("event") != "frame" or message.get("fallback"):
                    continue
                real += 1
                if real == 30:  # loaded and still
                    schema["tone"]["value"] = "on"
                    child.stdin.write(json.dumps({"command": "properties", "properties": schema,
                                                  "changed": ["tone"]}).encode() + b"\n")
                    child.stdin.flush()
                if real > 30:
                    jpeg = base64.b64decode(message["jpeg"])
                    if brightness(jpeg) > 200:
                        return "repainted"
                    if real > 100:
                        return "unchanged"
        finally:
            watchdog.cancel()
            child.kill()
            child.wait()
        return "no frames"


def brightness(jpeg):
    """Mean grey level, through ffmpeg."""
    pixels = subprocess.run(["ffmpeg", "-v", "error", "-i", "-", "-vf", "scale=8:8", "-f", "rawvideo",
                             "-pix_fmt", "gray", "-"], input=jpeg, capture_output=True, check=True).stdout
    return sum(pixels) / len(pixels)


# Dark pages that turn only on what the audio listener is given.  Not black: a
# black page gives only placeholder frames, which the test skips.
AUDIO_HEAD = ("<!doctype html><body style='background:#222;margin:0'>"
              "<div id=d style='width:100vw;height:100vh'></div><script>")
# Grey once a 440 Hz left / 1981 Hz right tone lands in bands 4 and 64+22;
# white if, after a pause, calls resume with no backlog (red if they pile up).
TONES = (AUDIO_HEAD +
         "var last=0,resumed=0,after=0;"
         "function peak(a,f){var m=f;for(var i=f;i<f+64;i++)if(a[i]>a[m])m=i;return m-f}"
         "window.wallpaperRegisterAudioListener(function(a){"
         "if(!(a.length===128&&a.every(function(v){return v>=0&&v<=1})&&a[4]>0.2&&a[86]>0.4"
         "&&peak(a,0)===4&&peak(a,64)===22&&a[22]===0&&a[68]===0))return;"
         "var t=performance.now();if(last&&t-last>1000)resumed=t;last=t;"
         "if(resumed&&t-resumed<200)after++;"
         "d.style.background=!resumed||t-resumed<200?'#666':after<=12?'#fff':'#f00'});</script>")
SILENCE = (AUDIO_HEAD +
           "var n=0;window.wallpaperRegisterAudioListener(function(a){"
           "if(a.length===128&&a.every(function(v){return v===0})&&++n>10)"
           "d.style.background='#fff'});</script>")
# Listens, then reloads itself into a document that does not.
RELOAD = (AUDIO_HEAD +
          "if(!location.search){window.wallpaperRegisterAudioListener(function(){});"
          "setTimeout(function(){location.search='?quiet'},1000)}</script>")


def audio_run(binary, html, audio, steps):
    """Runs a page and hands `steps` its (frame brightness, send, log) iterator."""
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as temporary:
        page = pathlib.Path(temporary) / "index.html"
        page.write_text(html, encoding="utf-8")
        log = pathlib.Path(temporary) / "stderr"
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0", **audio)
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        with open(log, "wb") as errors:
            child = subprocess.Popen(
                [binary, "--renderer-child", "--type", "web", "--file", str(page),
                 "--width", "640", "--height", "360", "--fps", "10", "--volume", "0",
                 "--speed", "1", "--loop", "1", "--output", "TEST-NONE"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, env=env)
        watchdog = threading.Timer(30, child.kill)
        watchdog.start()

        def levels():
            real = 0
            for line in child.stdout:
                message = json.loads(line)
                if message.get("event") == "frame" and not message.get("fallback"):
                    real += 1
                    if real > 200:
                        return
                    yield brightness(base64.b64decode(message["jpeg"]))

        def send(command):
            child.stdin.write(json.dumps({"command": command}).encode() + b"\n")
            child.stdin.flush()

        def said():
            return [line.split(" ", 1)[1] for line in log.read_text(errors="replace").splitlines()
                    if line.startswith("ANISPAPER_AUDIO ")]

        try:
            return steps(levels(), send, said)
        finally:
            watchdog.cancel()
            child.kill()
            child.wait()


def check_audio(binary):
    fake = {"ANISPAPER_FAKE_AUDIO": "440,1981"}

    def tones(levels, send, said):
        if not any(80 < level < 130 for level in levels):
            return f"tone not in bands 4 and 64+22: {said()}"
        send("pause")
        time.sleep(1.5)
        if said() != ["capture started", "capture stopped"]:
            return f"pause must stop the capture: {said()}"
        send("resume")
        if not any(level > 200 for level in levels):
            return f"no clean resume after pause: {said()}"
        if said() != ["capture started", "capture stopped", "capture started"]:
            return f"resume must capture again: {said()}"

    def silence(levels, send, said):
        if not any(level > 200 for level in levels):
            return f"no silence delivered: {said()}"
        if sum("PulseAudio unavailable" in line for line in said()) != 1:
            return f"want one unavailable line: {said()}"

    def quiet(levels, send, said):
        frames = sum(1 for _, _ in zip(range(30), levels))
        if frames < 30 or said():
            return f"a page without a listener must not capture: {frames} frames, {said()}"

    def reload(levels, send, said):
        if not any(said() == ["capture started", "capture stopped"] for _ in levels):
            return f"a reload without a listener must stop the capture: {said()}"

    cases = (("tones and pause", TONES, fake, tones),
             ("no PulseAudio", SILENCE, {"PULSE_SERVER": "unix:/nonexistent"}, silence),
             ("no listener", PAGES["plain"], fake, quiet),
             ("reload", RELOAD, fake, reload))
    failed = 0
    for name, html, audio, steps in cases:
        problem = audio_run(binary, html, audio, steps)
        print(f"web_child: audio, {name}: {'FAIL ' + problem if problem else 'ok'}")
        failed |= bool(problem)
    return failed


def main():
    if len(sys.argv) != 2:
        print("usage: web_child.py /path/to/anis-paperd", file=sys.stderr)
        return 1
    # These pages cover the xcb child; the Wayland platform's grab is partial.
    if not os.environ.get("DISPLAY"):
        print("web_child: SKIP no X display")
        return 77
    failed = 0
    for name, html in PAGES.items():
        frames, code = real_frames_for(sys.argv[1], html)
        if frames < 20:
            print(f"web_child: FAIL {name}: {frames} page frames, exit={code}",
                  file=sys.stderr)
            failed = 1
        else:
            print(f"web_child: {name} rendered")
    if shutil.which("ffmpeg"):
        for name, html, want in (("listener", LISTENER, "repainted"),
                                 ("no listener", PAGES["plain"], "restart-needed")):
            got = change_property(binary=sys.argv[1], html=html)
            print(f"web_child: property change, {name}: {got}")
            if got != want:
                print(f"web_child: FAIL property change, {name}: want {want}", file=sys.stderr)
                failed = 1
        failed |= check_audio(sys.argv[1])
    return failed


if __name__ == "__main__":
    sys.exit(main())
