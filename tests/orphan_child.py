#!/usr/bin/env python3
"""A renderer child must not outlive its daemon.

Nothing reattaches to an orphan, yet a web child (Chromium ignores SIGPIPE)
kept rendering for good after its daemon was killed.  The parent here is a
short-lived Python process standing in for the daemon.
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

PARENT = r"""
import subprocess, sys, time
child = subprocess.Popen(sys.argv[1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL)
for line in child.stdout:
    if b'"ready"' in line:
        break
print(child.pid, flush=True)
time.sleep(1)
"""  # then exits without stopping the child, like a killed daemon


def orphan_survives(binary, kind, source):
    command = [binary, "--renderer-child", "--type", kind, "--file", str(source),
               "--width", "320", "--height", "240", "--fps", "30", "--volume", "0",
               "--speed", "1", "--loop", "1", "--output", "TEST-NONE"]
    parent = subprocess.run([sys.executable, "-c", PARENT, *command], capture_output=True,
                            text=True, timeout=60)
    pid = int(parent.stdout.split()[0])
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as cmdline:
                alive = b"--renderer-child" in cmdline.read()
        except OSError:
            return False
        if not alive:
            return False
        time.sleep(0.1)
    os.kill(pid, 9)  # the child this test started, checked by its command line
    return True


def main():
    if len(sys.argv) != 2:
        print("usage: orphan_child.py /path/to/anis-paperd", file=sys.stderr)
        return 1
    if not (os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY")) or not shutil.which("ffmpeg"):
        print("orphan_child: SKIP needs a graphical session and ffmpeg")
        return 77
    failed = 0
    with tempfile.TemporaryDirectory(prefix="anispaper-orphan-") as directory:
        video = pathlib.Path(directory) / "clip.mp4"
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "testsrc=size=320x240:rate=30:duration=2", "-pix_fmt", "yuv420p",
                        str(video)], check=True)
        page = pathlib.Path(directory) / "index.html"
        page.write_text("<body style='background:#246'><script>(function f(){"
                        "document.body.style.opacity=Math.random()*.5+.5;requestAnimationFrame(f)})()"
                        "</script>")
        for kind, source in (("video", video), ("web", page)):
            if orphan_survives(sys.argv[1], kind, source):
                print(f"orphan_child: FAIL {kind} child still runs 5 s after its parent died",
                      file=sys.stderr)
                failed = 1
            else:
                print(f"orphan_child: {kind} child exited with its parent")
    return failed


if __name__ == "__main__":
    sys.exit(main())
