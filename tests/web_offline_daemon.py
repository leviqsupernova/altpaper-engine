#!/usr/bin/env python3
"""A listening web wallpaper in a disposable daemon: what it keeps and loses
once it hears (docs/known-issues.md, "A web wallpaper that listens goes offline").

Each run of the page fetches /start?<run> on load, listens after a while, and
from its first sound keeps asking the network (must fail), keeps loading a
file of its own (must work) and keeps animating (frames must keep coming).

usage: web_offline_daemon.py /path/to/anis-paperd
"""

import contextlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from web_child import local_server  # noqa: E402

PAGE = """<!doctype html><body style='margin:0;background:#123'>
<canvas id=c width=64 height=64 style='width:100vw;height:100vh;display:block'></canvas><script>
var run=Math.random().toString(36).slice(2),heard=0,ok=0,fail=0,local=0,localFail=0;
function log(o){o.run=run;console.log('S '+JSON.stringify(o))}
new Image().src='SERVER/start?'+run;
var g=c.getContext('2d'),f=0;
(function draw(){f++;g.fillStyle='hsl('+(f*7%360)+',80%,50%)';g.fillRect(0,0,64,64);
 requestAnimationFrame(draw)})();
setTimeout(function(){window.wallpaperRegisterAudioListener(function(a){
  if(heard++)return;
  log({first:1});
  setInterval(function(){
    fetch('SERVER/after?'+run).then(function(){ok++},function(){fail++});
    var i=new Image();i.onload=function(){local++};i.onerror=function(){localFail++};
    i.src='pic.svg?'+Math.random();
    log({heard:heard,ok:ok,fail:fail,local:local,localFail:localFail});
  },250);
})},2000);
</script>"""
SVG = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><rect width='8' height='8'/></svg>"
FMT = "<10IQQ4I4I"
KIND_FRAME, KIND_RELEASE, KIND_NEED_CPU = 2, 3, 6


class Rpc:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.s.settimeout(15)
        self.buf, self.n = b"", 0

    def call(self, method, params=None):
        self.n += 1
        self.s.sendall(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method,
                                   "params": params or {}}).encode() + b"\n")
        while True:
            while b"\n" not in self.buf:
                chunk = self.s.recv(1 << 20)
                if not chunk:
                    raise AssertionError("daemon closed the connection")
                self.buf += chunk
            line, self.buf = self.buf.split(b"\n", 1)
            reply = json.loads(line)
            if reply.get("id") == self.n:
                return reply


class Daemon:
    def __init__(self, binary, root, library_vdf, server, extra):
        self.root = root
        self.pids = set()
        self.runtime = root + "/rt"
        os.makedirs(self.runtime, 0o700)
        os.makedirs(root + "/cfg", exist_ok=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith(("PULSE_", "PIPEWIRE_"))}
        env.update(XDG_RUNTIME_DIR=self.runtime, XDG_CONFIG_HOME=root + "/cfg", HOME=root,
                   XDG_DATA_HOME=root + "/data", XDG_CACHE_HOME=root + "/cache",
                   XAUTHORITY=os.environ.get("XAUTHORITY", os.path.expanduser("~/.Xauthority")),
                   DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent",
                   ANISPAPER_STEAM_VDF=library_vdf, ANISPAPER_FAKE_AUDIO="440,440",
                   ANISPAPER_WEB_CONSOLE="1", **extra)
        env.pop("WAYLAND_DISPLAY", None)
        self.log = root + "/daemon.log"
        self.process = subprocess.Popen([binary], env=env, stdout=open(self.log, "wb"),
                                        stderr=subprocess.STDOUT, start_new_session=True)
        deadline = time.monotonic() + 15
        while not os.path.exists(self.runtime + "/anispaper.sock"):
            if time.monotonic() > deadline or self.process.poll() is not None:
                raise AssertionError("daemon did not start")
            time.sleep(0.05)
        self.rpc = Rpc(self.runtime + "/anispaper.sock")
        self.server = server

    def stop(self):
        if self.process.poll() is None:
            os.kill(self.process.pid, signal.SIGTERM)
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                os.kill(self.process.pid, signal.SIGKILL)
                self.process.wait()

    def said(self):
        return [line.split(" ", 1)[1] for line in open(self.log, errors="replace").read().splitlines()
                if line.startswith("ANISPAPER_AUDIO ")]

    def renderer(self, output):
        for entry in self.rpc.call("status.get")["result"].get("renderers", []):
            if entry.get("output") == output:
                return entry
        return {}

    def page(self, pid):
        """What the page in child `pid` logged: its last state and its run."""
        self.pids.add(pid)
        out = []
        with contextlib.suppress(OSError):
            for line in open(f"/tmp/anispaper-web-console-{pid}.log", errors="replace"):
                at = line.find("msg=S ")
                if at >= 0:
                    with contextlib.suppress(ValueError):
                        out.append(json.loads(line[at + 6:]))
        return out

    def wait(self, what, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            result = what()
            if result:
                return result
            time.sleep(0.2)
        return what()


def tree_cpu(pid):
    """CPU ticks of `pid` and everything below it."""
    parents = {}
    for entry in os.listdir("/proc"):
        if entry.isdigit():
            with contextlib.suppress(OSError, IndexError):
                fields = open(f"/proc/{entry}/stat").read().rsplit(")", 1)[1].split()
                parents[int(entry)] = (int(fields[1]), int(fields[11]) + int(fields[12]))
    pids, grown = {pid}, True
    while grown:
        grown = False
        for child, (parent, _) in parents.items():
            if parent in pids and child not in pids:
                pids.add(child)
                grown = True
    return sum(parents[p][1] for p in pids if p in parents)


def frames_seen(daemon, output, seconds):
    """Zero-copy frames a view is sent in `seconds`."""
    view = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    view.connect(f"{daemon.runtime}/anispaper-frames-{output}.sock")
    import struct
    held, count = None, 0
    view.send(struct.pack(FMT, 0x42444E41, KIND_NEED_CPU, *([0] * 8), 0x00FFFFFFFFFFFFFF,
                          *([0] * 9)))
    end = time.monotonic() + seconds
    import select
    while time.monotonic() < end:
        if not select.select([view], [], [], 0.05)[0]:
            continue
        data, ancillary, _, _ = view.recvmsg(struct.calcsize(FMT), socket.CMSG_SPACE(16))
        for _, _, fds in ancillary:
            for i in range(0, len(fds) - len(fds) % 4, 4):
                os.close(int.from_bytes(fds[i:i + 4], "little"))
        fields = struct.unpack(FMT, data)
        if fields[1] != KIND_FRAME:
            continue
        frame = (fields[2], fields[3])
        if held and held != frame:
            view.send(struct.pack(FMT, 0x42444E41, KIND_RELEASE, frame[0], frame[1],
                                  *([0] * 6), 0x00FFFFFFFFFFFFFF, *([0] * 9)))
        held = frame
        count += 1
    view.close()
    return count


def previews_change(daemon, output, count=4):
    """Distinct pictures preview.frame gives over `count` half seconds."""
    seen = set()
    for _ in range(count):
        reply = daemon.rpc.call("preview.frame", {"output": output, "maxWidth": 160})
        if "result" in reply:
            seen.add(reply["result"].get("data") or json.dumps(reply["result"])[:4000])
        time.sleep(0.5)
    return len(seen)


def check_run(daemon, output, paths, zero_copy, label):
    """One run of the page, from start to well past its cutoff."""
    problems = []
    entry = daemon.wait(lambda: daemon.renderer(output).get("pid") and daemon.renderer(output), 20)
    pid = entry.get("pid")
    if not pid:
        return None, [f"{label}: no renderer: {entry}"]
    first = daemon.wait(lambda: [s for s in daemon.page(pid) if s.get("first")], 30)
    if not first:
        return pid, [f"{label}: page never heard: {daemon.said()[-3:]} {daemon.page(pid)[-1:]}"]
    run = first[0]["run"]
    if f"/start?{run}" not in paths:
        problems.append(f"{label}: no network before listening: {paths}")
    time.sleep(1)
    before = tree_cpu(pid)
    time.sleep(4)
    cpu = (tree_cpu(pid) - before) / os.sysconf("SC_CLK_TCK") / 4
    state = daemon.page(pid)[-1]
    if state.get("ok") or f"/after?{run}" in paths:
        problems.append(f"{label}: network after the first sound: {state}")
    if state.get("fail", 0) < 10:
        problems.append(f"{label}: requests did not fail promptly: {state}")
    if state.get("local", 0) < 10 or state.get("localFail"):
        problems.append(f"{label}: local files stopped loading: {state}")
    print(f"web_offline_daemon:   {label}: {cpu:.0%} CPU, page {state}", flush=True)
    if cpu > 1.0:
        problems.append(f"{label}: {cpu:.0%} CPU while requests fail")
    if zero_copy:
        now = daemon.renderer(output)
        if not now.get("zeroCopy"):
            problems.append(f"{label}: not on the zero-copy path: {now}")
        elif frames_seen(daemon, output, 2) < 10:
            problems.append(f"{label}: zero-copy frames stopped after the cutoff")
    elif previews_change(daemon, output) < 2:
        problems.append(f"{label}: the picture stopped after the cutoff")
    if daemon.renderer(output).get("pid") != pid:
        problems.append(f"{label}: the child changed during the run")
    return pid, problems


def library(root):
    content = root + "/lib/steamapps/workshop/content/431960"
    folder = content + "/500"
    os.makedirs(folder)
    with open(folder + "/pic.svg", "w") as f:
        f.write(SVG)
    with open(folder + "/project.json", "w") as f:
        json.dump({"title": "Listens", "type": "web", "file": "index.html",
                   "general": {"properties": {"tone": {"type": "textinput", "value": "a"}}}}, f)
    vdf = root + "/libraryfolders.vdf"
    with open(vdf, "w") as f:
        f.write('"libraryfolders" { "0" { "path" "%s" } }' % (root + "/lib"))
    return folder, vdf


def scenario(binary, name, extra, zero_copy, layout=None):
    root = tempfile.mkdtemp(prefix="anis-wo-", dir="/tmp")  # short: sun_path
    daemon = None
    problems = []
    try:
        folder, vdf = library(root)
        with local_server() as (web, _, paths, _):
            with open(folder + "/index.html", "w") as f:
                f.write(PAGE.replace("SERVER", web))
            daemon = Daemon(binary, root, vdf, web, extra)
            items = daemon.wait(lambda: daemon.rpc.call("catalog.list")["result"], 10)
            ident = next(i["id"] for i in items if i.get("title") == "Listens")
            output = "*" if layout else "WO-1"
            if layout:
                reply = daemon.rpc.call("layout.set", {"mode": layout})
                if "error" in reply:
                    return [f"layout.set: {reply}"]
            reply = daemon.rpc.call("wallpaper.apply", {"id": ident, "output": output})
            if "error" in reply:
                return [f"apply: {reply}"]
            pids = []
            pid, found = check_run(daemon, output, paths, zero_copy, "first run")
            problems += found
            pids.append(pid)
            if layout:
                children = [r for r in daemon.rpc.call("status.get")["result"]["renderers"]
                            if r.get("pid")]
                if len(children) != 1 or daemon.said().count("capture started") != 1:
                    problems.append(f"{layout}: {len(children)} renderers, {daemon.said()}")
                return problems
            # An option change restarts a page that has no property listener.
            daemon.rpc.call("wallpaper.setProperties", {"id": ident, "values": {"tone": "b"}})
            daemon.wait(lambda: daemon.renderer(output).get("pid") not in (None, 0, pid), 20)
            pid, found = check_run(daemon, output, paths, zero_copy, "after an option change")
            problems += found
            pids.append(pid)
            # Applied again: a new page, with its network until it listens.
            daemon.rpc.call("wallpaper.apply", {"id": ident, "output": output})
            daemon.wait(lambda: daemon.renderer(output).get("pid") not in (None, 0, pid), 20)
            pid, found = check_run(daemon, output, paths, zero_copy, "applied again")
            problems += found
            pids.append(pid)
            if len(set(pids)) != 3:
                problems.append(f"restarts did not give new children: {pids}")
            for old in pids[:-1]:
                if old and os.path.exists(f"/proc/{old}"):
                    problems.append(f"old child {old} still running")
            return problems
    except Exception as error:  # noqa: BLE001
        return problems + [f"{type(error).__name__}: {error}"]
    finally:
        if daemon:
            log = daemon.log
            daemon.stop()
            if problems and os.path.exists(log):
                print(f"--- {name} daemon log (tail)", open(log, errors="replace").read()[-3000:],
                      sep="\n")
        for pid in daemon.pids if daemon else ():
            with contextlib.suppress(OSError):
                os.unlink(f"/tmp/anispaper-web-console-{pid}.log")
        shutil.rmtree(root, ignore_errors=True)


def main():
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 1
    if not os.environ.get("DISPLAY"):
        print("web_offline_daemon: SKIP no X display")
        return 77
    failed = 0
    one = "WO-1:1280x720+0+0"
    two = "WO-1:1280x720+0+0,WO-2:1280x720+1280+0"
    for name, extra, zero_copy, layout in (
            ("zero-copy", {"ANISPAPER_TEST_OUTPUTS": one}, True, None),
            ("shared memory", {"ANISPAPER_TEST_OUTPUTS": one, "ANISPAPER_NO_DMABUF": "1",
                               "ANISPAPER_SCENE_NO_DMABUF": "1"}, False, None),
            ("clone", {"ANISPAPER_TEST_OUTPUTS": two}, False, "clone"),
            ("span", {"ANISPAPER_TEST_OUTPUTS": two}, False, "span")):
        problems = scenario(sys.argv[1], name, extra, zero_copy, layout)
        print(f"web_offline_daemon: {name}: {'FAIL ' + '; '.join(problems) if problems else 'ok'}",
              flush=True)
        failed |= bool(problems)
    return failed


if __name__ == "__main__":
    sys.exit(main())
