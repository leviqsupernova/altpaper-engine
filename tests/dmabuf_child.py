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
    def __init__(self, binary, kind, source):
        env = dict(os.environ)
        env.pop("ANISPAPER_CHILD_SHM_TRANSPORT", None)
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        self.process = subprocess.Popen(
            [binary, "--renderer-child", "--type", kind, "--file", str(source),
             "--width", "640", "--height", "360", "--fps", "30", "--volume", "0",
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


def check(binary, kind, source, size):
    child = Child(binary, kind, source)
    try:
        transport = announced = False
        for event in child.events(20):
            require(event.get("event") != "fatal", f"{kind}: {event}")
            transport = transport or event.get("event") == "transport" and (
                event["width"], event["height"])
            announced = announced or event.get("event") == "dmabuf"
            if event.get("event") == "ready":
                break
        require(announced, f"{kind}: no dmabuf event before ready")
        require(transport == size, f"{kind}: transport {transport}, want the native {size}")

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

        drain(1.0)
        list(child.events(0.2))
        published = drain(1.5)
        cpu = [e for e in child.events(0.2) if e.get("event") == "frame"]
        require(published >= 10, f"{kind}: only {published} dmabuf frames in 1.5 s")
        require(len(cpu) <= 1, f"{kind}: {len(cpu)} CPU frames while no consumer reads them")

        signal(sock, SNAPSHOT, 0, generation)
        require(any(e.get("event") == "frame" for e in child.events(1.0)),
                f"{kind}: a snapshot request must read one frame back")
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
    return 0


if __name__ == "__main__":
    sys.exit(main())
