#!/usr/bin/env python3
"""Renderer children hand frames to a consumer as dmabufs (src/bridge/dmabuf_channel.h).

The test is the consumer: it takes the buffers, then says it needs no CPU
frames and checks that the child stops reading them back.
"""

import json
import os
import pathlib
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

MESSAGE = struct.Struct("=10I2Q4I4I")  # anispaper::dmabuf::Message
MAGIC = 0x42444E41
BUFFER, FRAME, RELEASE, NEED_CPU, SNAPSHOT = 1, 2, 3, 6, 7


def require(ok, message):
    if not ok:
        raise AssertionError(message)


class Child:
    def __init__(self, binary, kind, source, size=(640, 360)):
        env = dict(os.environ)
        env.pop("ANISPAPER_CHILD_SHM_TRANSPORT", None)
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        self.process = subprocess.Popen(
            [binary, "--renderer-child", "--type", kind, "--file", str(source),
             "--width", str(size[0]), "--height", str(size[1]), "--fps", "30", "--volume", "0",
             "--speed", "1", "--loop", "1", "--output", "TEST-NONE"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
        os.set_blocking(self.process.stdout.fileno(), False)
        self.pending = b""

    def events(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if not select.select([self.process.stdout], [], [], 0.05)[0]:
                continue
            chunk = os.read(self.process.stdout.fileno(), 65536)
            if not chunk:
                return
            *lines, self.pending = (self.pending + chunk).split(b"\n")
            for line in lines:
                yield json.loads(line)

    def close(self):
        self.process.terminate()
        try:
            self.process.wait(5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def receive(sock, seconds):
    if not select.select([sock], [], [], seconds)[0]:
        return None
    data, fds, _, _ = socket.recv_fds(sock, MESSAGE.size, 4)
    require(len(data) == MESSAGE.size, f"short message: {len(data)}")
    fields = MESSAGE.unpack(data)
    require(fields[0] == MAGIC, "bad magic")
    for fd in fds:
        os.close(fd)
    names = ("magic type generation index count width height fourcc planes reserved "
             "modifier frame_no").split()
    return dict(zip(names, fields), fds=len(fds))


def signal(sock, kind, index=0, generation=0):
    sock.send(MESSAGE.pack(MAGIC, kind, generation, index, *([0] * 16)))


def pixel(shm, x, y):
    """RGB of the newest frame in a child's shared-memory transport."""
    shm.seek(0)
    data = shm.read()
    index, _, height, stride = struct.unpack_from("=4I", data, 24)
    offset = 64 + index * stride * height + y * stride + x * 4
    return tuple(data[offset:offset + 3])


def check(binary, kind, source, size, animated=True, expect=(), window=None):
    """`size` is the picture the child must publish; `window` what it is asked for."""
    child = Child(binary, kind, source, (640, 360) if kind == "video" else window or size)
    try:
        transport = announced = ready = False
        for event in child.events(20):
            require(event.get("event") != "fatal", f"{kind}: {event}")
            if event.get("event") == "transport":
                transport = (event["width"], event["height"])
                # Held open: a daemon starting elsewhere may unlink the name.
                shm = open("/dev/shm" + event["path"], "rb")
            announced = announced or event.get("event") == "dmabuf"
            ready = ready or event.get("event") == "ready"
            if ready and announced:
                break
        require(announced, f"{kind}: no dmabuf event")
        require(transport == size, f"{kind}: transport {transport}, want {size}")

        sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        sock.connect(f"{os.environ['XDG_RUNTIME_DIR']}/anispaper-frames-producer-"
                     f"{child.process.pid}.sock")
        buffers = []
        while len(buffers) < 3:
            message = receive(sock, 5)
            require(message and message["type"] == BUFFER, f"{kind}: expected buffers, got {message}")
            require((message["width"], message["height"]) == size and message["fds"] >= 1,
                    f"{kind}: buffer {message}")
            buffers.append(message)
        generation = buffers[0]["generation"]
        signal(sock, NEED_CPU, 0, generation)

        def drain(seconds):
            """Count frames, releasing all but the newest."""
            count, held = 0, None
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                message = receive(sock, 0.05)
                if not message or message["type"] != FRAME:
                    continue
                if held is not None and held != message["index"]:
                    signal(sock, RELEASE, held, generation)
                held = message["index"]
                count += 1
            return count

        # On radeonsi before GFX9 a page repaints for 2 s after loading.
        drain(1.0 if animated else 2.5)
        list(child.events(0.2))
        published = drain(1.5)
        cpu = [e for e in child.events(0.2) if e.get("event") == "frame"]
        if animated:
            require(published >= 10, f"{kind}: only {published} dmabuf frames in 1.5 s")
        else:
            require(published == 0, f"{kind}: {published} frames from a page that does not change")
        require(len(cpu) <= 1, f"{kind}: {len(cpu)} CPU frames while no consumer reads them")

        signal(sock, SNAPSHOT, 0, generation)
        require(any(e.get("event") == "frame" for e in child.events(1.0)),
                f"{kind}: a snapshot request must read one frame back")

        def expect_pixels(source):
            for x, y, want in expect:
                got = pixel(shm, x, y)
                require(all(abs(a - b) <= 6 for a, b in zip(got, want)),
                        f"{kind}: {source} pixel {x},{y} is {got}, want {want}")

        expect_pixels("snapshot")
        # A consumer starts reading CPU frames after buffers were shared.
        signal(sock, NEED_CPU, 1, generation)
        drain(1.0)
        require(any(e.get("event") == "frame" for e in child.events(1.0)),
                f"{kind}: no CPU frame for a new reader")
        expect_pixels("CPU frame")
        # A pause leaves the held picture in shared memory for a fallback.
        signal(sock, NEED_CPU, 0, generation)
        drain(0.5)
        list(child.events(0.2))
        child.process.stdin.write(b'{"command":"pause"}\n')
        child.process.stdin.flush()
        require(any(e.get("event") == "frame" for e in child.events(1.5)),
                f"{kind}: no CPU frame on pause")
        expect_pixels("paused frame")
        sock.close()
    finally:
        child.close()


def main():
    if len(sys.argv) != 2:
        print("usage: dmabuf_child.py /path/to/anis-paperd", file=sys.stderr)
        return 1
    if not os.environ.get("WAYLAND_DISPLAY") or not shutil.which("ffmpeg"):
        print("dmabuf_child: SKIP needs a Wayland session and ffmpeg")
        return 77
    with tempfile.TemporaryDirectory(prefix="anispaper-dmabuf-") as directory:
        video = pathlib.Path(directory) / "clip.mp4"
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "testsrc=size=320x240:rate=30:duration=2", "-pix_fmt", "yuv420p",
                        str(video)], check=True)
        check(sys.argv[1], "video", video, (320, 240))
        print("dmabuf_child: video ok")
        # Too wide for the transport, then too low: both limits must hold.
        strip = pathlib.Path(directory) / "strip.mp4"
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "testsrc2=size=4000x60:rate=30:duration=2", "-pix_fmt", "yuv420p",
                        str(strip)], check=True)
        check(sys.argv[1], "video", strip, (3840, 64))
        print("dmabuf_child: wide video ok")
        if not os.environ.get("DISPLAY"):
            print("dmabuf_child: web skipped, no X display")
            return 0
        page = pathlib.Path(directory) / "index.html"
        page.write_text("<body style='margin:0;background:#c00'><div id=d style='width:99px;"
                        "height:99px;background:#0f0'></div><script>let x=0;(function f(){"
                        "d.style.marginLeft=(x=(x+7)%500)+'px';requestAnimationFrame(f)})()</script>")
        check(sys.argv[1], "web", page, (640, 360))
        print("dmabuf_child: animated web ok")
        # A transparent canvas over a CSS background: Chromium leaves those
        # pixels for the host to paint.  The square checks the row order.
        page.write_text("<body style='margin:0;overflow:hidden;background:#6f85ff'>"
                        "<canvas id=c width=640 height=360></canvas><script>"
                        "const g=c.getContext('2d');g.fillStyle='#0f0';g.fillRect(0,0,50,50)</script>")
        check(sys.argv[1], "web", page, (640, 360), animated=False,
              expect=((320, 180, (111, 133, 255)), (20, 20, (0, 255, 0)),
                      (20, 340, (111, 133, 255))))
        print("dmabuf_child: static web ok")
        page.write_text("<body style='margin:0;overflow:hidden;background:#6f85ff'>"
                        "<canvas id=c width=2560 height=1440></canvas><script>"
                        "const g=c.getContext('2d');let x=0;(function f(){g.clearRect(0,0,2560,1440);"
                        "g.fillStyle='#0f0';g.fillRect(0,0,200,200);g.fillRect(x=(x+31)%2000,300,200,200);"
                        "requestAnimationFrame(f)})()</script>")
        check(sys.argv[1], "web", page, (2560, 1440),
              expect=((1280, 720, (111, 133, 255)), (80, 80, (0, 255, 0)),
                      (80, 1360, (111, 133, 255))))
        print("dmabuf_child: web background ok")
        # A page of its own size is published at that size, cut out of the view
        # (docs/layout.md): flat colours with a mark in each corner.
        # The default body margin puts it at 8,8: the cut must follow.
        page.write_text("<body style='background:#000'><canvas id=c style='display:block'>"
                        "</canvas><script>c.width=1200;c.height=900;const g=c.getContext('2d');"
                        "g.fillStyle='rgb(32,64,128)';g.fillRect(0,0,1200,900);"
                        "[['#f00',0,0],['#0f0',1100,0],['#00f',0,800],['#ff0',1100,800]].forEach("
                        "m=>{g.fillStyle=m[0];g.fillRect(m[1],m[2],100,100)})</script>")
        check(sys.argv[1], "web", page, (1200, 900), animated=False, window=(1280, 720),
              expect=((20, 20, (255, 0, 0)), (1180, 20, (0, 255, 0)), (20, 880, (0, 0, 255)),
                      (1180, 880, (255, 255, 0)), (600, 450, (32, 64, 128))))
        print("dmabuf_child: fixed-size web ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
