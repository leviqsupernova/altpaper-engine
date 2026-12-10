#!/usr/bin/env python3
"""Zero-copy scene + preview.frame polling, against a disposable daemon.

A client that polls preview.frame must not starve the wallpaper: each call
used to block the daemon on a synchronous readback, so one poller halved the
zero-copy frame rate.  Needs a GPU session and a local Wallpaper Engine scene;
exits 77 when either is missing.
"""
import json, os, select, signal, socket, struct, subprocess, sys, tempfile, time

daemon = sys.argv[1]
FMT = "<10IQQ4I4I"
MAGIC = 0x42444E41
KIND_FRAME, KIND_RELEASE, KIND_NEED_CPU = 2, 3, 6


def skip(reason):
    print("SKIP:", reason)
    sys.exit(77)


def message(kind, generation=0, index=0):
    return struct.pack(FMT, MAGIC, kind, generation, index, 0, 0, 0, 0, 0, 0,
                       0x00FFFFFFFFFFFFFF, 0, 0, 0, 0, 0, 0, 0, 0, 0)


if not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
    skip("no graphical session")
root = tempfile.mkdtemp(prefix="anis-zc-", dir="/tmp")  # short: sun_path holds 107 bytes
runtime, config = root + "/rt", root + "/cfg"
os.makedirs(runtime, mode=0o700)
os.makedirs(config)
env = os.environ | {"XDG_RUNTIME_DIR": runtime, "XDG_CONFIG_HOME": config,
                    "ANISPAPER_TEST_OUTPUT_SIZE": "1280x720"}
log = open(root + "/daemon.log", "wb")
proc = subprocess.Popen([daemon], env=env, stdout=log, stderr=subprocess.STDOUT,
                        start_new_session=True)


class Rpc:
    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(runtime + "/anispaper.sock")
        self.s.settimeout(10)
        self.buf, self.n = b"", 0

    def call(self, method, params=None):
        self.n += 1
        body = {"jsonrpc": "2.0", "id": self.n, "method": method}
        if params is not None:
            body["params"] = params
        self.s.sendall(json.dumps(body).encode() + b"\n")
        while True:
            while b"\n" not in self.buf:
                self.buf += self.s.recv(1 << 20)
            line, self.buf = self.buf.split(b"\n", 1)
            reply = json.loads(line)
            if reply.get("id") == self.n:
                return reply


def renderer(rpc):
    for entry in rpc.call("status.get")["result"].get("renderers", []):
        if entry.get("output") == "ZC-1":
            return entry
    return {}


class View:
    """A view that samples the buffers and gives each one back once replaced."""

    def __init__(self):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.s.connect(runtime + "/anispaper-frames-ZC-1.sock")
        self.s.send(message(KIND_NEED_CPU, 0, 0))
        self.held, self.frames = None, 0

    def pump(self, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if not select.select([self.s], [], [], 0.01)[0]:
                continue
            data, ancillary, _, _ = self.s.recvmsg(struct.calcsize(FMT), socket.CMSG_SPACE(16))
            for _, _, fds in ancillary:
                for i in range(0, len(fds) - len(fds) % 4, 4):
                    os.close(int.from_bytes(fds[i:i + 4], "little"))
            fields = struct.unpack(FMT, data)
            if fields[1] != KIND_FRAME:
                continue
            frame = (fields[2], fields[3])
            if self.held and self.held != frame:
                self.s.send(message(KIND_RELEASE, *self.held))
            self.held = frame
            self.frames += 1


try:
    end = time.monotonic() + 10
    while not os.path.exists(runtime + "/anispaper.sock"):
        if time.monotonic() > end or proc.poll() is not None:
            raise AssertionError("daemon did not start")
        time.sleep(0.05)
    rpc = Rpc()
    time.sleep(1)
    items = rpc.call("catalog.list")["result"]
    items = items.get("items", items) if isinstance(items, dict) else items
    scenes = [i["id"] for i in items if str(i.get("type", "")).lower() == "scene"]
    started = None
    for wallpaper in scenes[:5]:
        if "error" in rpc.call("wallpaper.apply", {"id": wallpaper, "output": "ZC-1"}):
            continue
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            state = renderer(rpc)
            if state.get("zeroCopy") and state.get("hasFrame"):
                started = wallpaper
                break
            if state.get("fallback"):
                break
            time.sleep(0.1)
        if started:
            break
    if not started:
        skip("no local scene renders on the zero-copy path")

    view = View()
    view.pump(2)
    view.frames = 0
    view.pump(2)
    alone = view.frames / 2

    poller, slowest, calls = Rpc(), 0.0, 0
    view.frames = 0
    end = time.monotonic() + 3
    while time.monotonic() < end:
        sent = time.monotonic()
        reply = poller.call("preview.frame", {"output": "ZC-1", "maxWidth": 320})
        assert "result" in reply, reply
        slowest = max(slowest, time.monotonic() - sent)
        calls += 1
        view.pump(0.02)  # a UI polling as fast as it can still lets others in
    polled = view.frames / 3
    print(f"zero-copy fps alone={alone:.1f} while polling previews={polled:.1f}; "
          f"{calls} previews, slowest {slowest * 1000:.0f} ms")
    assert alone > 20, "producer too slow to measure"
    assert polled >= alone * 0.8, "preview.frame polling starves the zero-copy picture"
finally:
    if proc.poll() is None:
        os.kill(proc.pid, signal.SIGTERM)
        try:
            proc.wait(10)
        except subprocess.TimeoutExpired:
            os.kill(proc.pid, signal.SIGKILL)
            proc.wait()
print("zero_copy_preview: OK")
