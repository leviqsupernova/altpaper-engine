#!/usr/bin/env python3
"""Web child pages that must reach the screen with default GPU flags.

f2_renderer_child forces --disable-gpu, so it cannot see a GPU-process abort
(seen on radeonsi before GFX9: QtWebEngine's GBM buffer allocation fails).
"""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading

PAGES = {
    "plain": "<!doctype html><body style='background:#246;color:#fff;font:60px monospace'>web",
    # Mostly black, and draws only from the Wallpaper Engine audio callback.
    "dark-audio": "<!doctype html><body style='background:#000;margin:0'>"
                  "<div id=d style='width:24px;height:24px'></div><script>"
                  "window.wallpaperRegisterAudioListener(function(a){"
                  "if(a.length===128)d.style.background='#fff'});</script>",
}


def real_frames_for(binary, html):
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as directory:
        page = pathlib.Path(directory) / "index.html"
        page.write_text(html, encoding="utf-8")
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0")
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        env.pop("QTWEBENGINE_FORCE_USE_GBM", None)
        child = subprocess.Popen(
            [binary, "--renderer-child", "--type", "web", "--file", str(page),
             "--width", "640", "--height", "360", "--fps", "10", "--volume", "0",
             "--speed", "1", "--loop", "1", "--output", "TEST-NONE"],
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


def main():
    if len(sys.argv) != 2:
        print("usage: web_child.py /path/to/anis-paperd", file=sys.stderr)
        return 1
    if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        print("web_child: SKIP no graphical session")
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
    return failed


if __name__ == "__main__":
    sys.exit(main())
