#!/usr/bin/env python3
"""Web child pages that must reach the screen with default GPU flags.

f2_renderer_child forces --disable-gpu, so it cannot see a GPU-process abort
(seen on radeonsi before GFX9: QtWebEngine's GBM buffer allocation fails).
"""

import base64
import contextlib
import http.server
import itertools
import json
import os
import pathlib
import select
import shutil
import socket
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
    # Stays black unless page dialogs return at once: nobody can answer one on
    # a wallpaper, and a modal one stops the page for good.
    "dialogs": "<!doctype html><body style='background:#000;margin:0'><script>"
               "setTimeout(function(){alert('a');if(!confirm('c')&&prompt('p')===null)"
               "document.body.style.background='#fff'},300)</script>",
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


@contextlib.contextmanager
def web_child(binary, page, env, size=(640, 360), properties=None, stderr=subprocess.DEVNULL,
              seconds=30):
    """A renderer child showing `page`, killed after `seconds` whatever happens."""
    command = [binary, "--renderer-child", "--type", "web", "--file", str(page),
               "--width", str(size[0]), "--height", str(size[1]), "--fps", "10", "--volume", "0",
               "--speed", "1", "--loop", "1", "--output", "TEST-NONE"]
    if properties:
        command += ["--properties-file", str(properties)]
    child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=stderr, env=env)
    watchdog = threading.Timer(seconds, child.kill)
    watchdog.start()
    try:
        yield child
    finally:
        watchdog.cancel()
        child.kill()
        child.wait()


def frames(child):
    """The child's messages that carry a picture of the page."""
    for line in child.stdout:
        message = json.loads(line)
        if message.get("event") == "frame" and not message.get("fallback"):
            yield message


def send(child, message):
    child.stdin.write(json.dumps(message).encode() + b"\n")
    child.stdin.flush()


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
        with web_child(binary, page, env, properties=properties) as child:
            # The abort comes with the first composited frames, so one frame
            # is not proof of survival.
            real_frames = sum(1 for _ in itertools.islice(frames(child), 20))
            code = child.poll()
        return real_frames, code


LISTENER = ("<!doctype html><body style='background:#000;margin:0'><div id=d style='width:100vw;height:100vh;background:#333'></div>"
            "<script>window.wallpaperPropertyListener={applyUserProperties:function(p){"
            "if(p.tone.value==='on')d.style.background='#fff'}}</script>")


def change_property(binary, html, while_loading=False):
    """Sends a running page a new property value: "repainted" or "restart-needed".
    `while_loading`: sent as soon as the child is up, before the page has loaded."""
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as temporary:
        page = pathlib.Path(temporary) / "index.html"
        page.write_text(html, encoding="utf-8")
        schema = {"tone": {"type": "textinput", "value": "off"}}
        properties = pathlib.Path(temporary) / "properties.json"
        properties.write_text(json.dumps(schema))
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0")
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        real = 0

        def send_change():
            schema["tone"]["value"] = "on"
            send(child, {"command": "properties", "properties": schema, "changed": ["tone"]})

        with web_child(binary, page, env, size=(1280, 720), properties=properties) as child:
            for line in child.stdout:
                message = json.loads(line)
                if message.get("event") == "ready" and while_loading:
                    send_change()
                if message.get("event") == "restart-needed":
                    return "restart-needed"
                if message.get("event") != "frame" or message.get("fallback"):
                    continue
                real += 1
                if real == 30 and not while_loading:  # loaded and still
                    send_change()
                if real > 30:
                    jpeg = base64.b64decode(message["jpeg"])
                    if brightness(jpeg) > 200:
                        return "repainted"
                    if real > 100:
                        return "unchanged"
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
# Hears, then reloads itself into a document that does not listen: white.
RELOAD = (AUDIO_HEAD +
          "if(!location.search)window.wallpaperRegisterAudioListener(function(){"
          "location.search='?quiet'});else d.style.background='#fff'</script>")


@contextlib.contextmanager
def local_server():
    """On 127.0.0.1: an HTTP port that notes request paths, and a TCP and UDP
    port that notes anything at all (preconnect and WebRTC send no path)."""
    paths, raw, done = [], [], threading.Event()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            paths.append(self.path)
            if self.path == "/unanswered":
                try:
                    if self.connection.recv(1) == b"":
                        paths.append("/unanswered-cut")
                except OSError:
                    paths.append("/unanswered-cut")
                return
            library = self.path == "/library"
            if library:
                time.sleep(2)  # the page is still loading meanwhile
            self.send_response(200)
            self.send_header("Content-Type", "text/javascript" if library else "image/gif")
            self.end_headers()
            self.wfile.write(b"window.library=1" if library else b"")

        def log_message(self, *args):
            pass

    web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    tcp = socket.socket()
    tcp.bind(("127.0.0.1", 0))
    tcp.listen()
    udp = socket.socket(type=socket.SOCK_DGRAM)
    udp.bind(tcp.getsockname())

    def note():
        while not done.is_set():
            for ready in select.select([tcp, udp], [], [], 0.1)[0]:
                if ready is udp:
                    udp.recvfrom(2000)
                    raw.append("udp")
                else:
                    tcp.accept()[0].close()
                    raw.append("tcp")

    threads = [threading.Thread(target=web.serve_forever), threading.Thread(target=note)]
    for thread in threads:
        thread.start()
    try:
        yield f"http://127.0.0.1:{web.server_port}", tcp.getsockname()[1], paths, raw
    finally:
        done.set()
        web.shutdown()
        for thread in threads:
            thread.join()
        web.server_close()
        tcp.close()
        udp.close()


def network_page(web, port, listens):
    """Fetches a library while loading and a picture after it; then tries to get
    out, from its first audio callback if it listens."""
    out = (f"fetch('{web}/after').catch(function(){{}});new Image().src='{web}/after-image';"
           f"['http://127.0.0.1:{port}','http://anispaper-probe.example'].forEach(function(u){{"
           "var l=document.createElement('link');l.rel='preconnect';l.href=u;"
           "document.head.appendChild(l)});"
           f"new WebSocket('ws://127.0.0.1:{port}/');"
           f"var p=new RTCPeerConnection({{iceServers:[{{urls:'stun:127.0.0.1:{port}'}}]}});"
           "p.createDataChannel('d');p.createOffer().then(function(o){p.setLocalDescription(o)});")
    # Red if the sound came before the page had loaded, or if the request that
    # was still waiting then has not failed a second later.
    heard = ("var n=0,early;window.wallpaperRegisterAudioListener(function(){"
             "if(n===0){early=!window.library||document.readyState!=='complete';" + out + "}"
             "if(n++===30)d.style.background=early||!window.gaveUp?'#f00':'#fff'});")
    quiet = ("window.addEventListener('load',function(){setTimeout(function(){"
             "d.style.background='#fff';" + out + "},500)});")
    # A request still waiting at the cut must fail, not hang; and requests that
    # follow one another after load are all waited for.
    loading = (f"window.addEventListener('load',function(){{new Image().src='{web}/before';"
               + (f"fetch('{web}/unanswered',{{mode:'no-cors'}}).catch(function(){{"
                  f"window.gaveUp=true}});"
                  f"setTimeout(function(){{new Image().src='{web}/second'}},2000);"
                  f"setTimeout(function(){{new Image().src='{web}/third'}},4000);" if listens else "")
               + "});")
    return (AUDIO_HEAD.replace("<script>", f"<script src='{web}/library'></script><script>")
            + loading + (heard if listens else quiet) + "</script>")


def navigating_page(web):
    """Listens, moves to a second document before it has been given sound, and
    listens there while that one is still loading."""
    return (AUDIO_HEAD +
            "var main=!!location.search,n=0;"
            "window.wallpaperRegisterAudioListener(function(){if(!main||n++)return;"
            "d.style.background=window.library?'#fff':'#f00'});"
            "if(!main)window.addEventListener('load',function(){"
            "setTimeout(function(){location.search='?main'},1500)})</script>"
            f"<script>if(location.search)document.write(\"<script src='{web}/library'><\\/script>\")</script>")


def check_network(binary):
    """What a page has heard cannot leave the machine."""
    failed = 0
    for listens in (False, True):
        with local_server() as (web, port, paths, raw):

            def steps(levels, send, said):
                if not any(level > 200 for level in levels):
                    return f"the page did not get there: {paths}, {said()}"
                list(itertools.islice(levels, 30))  # three seconds to get out
                refused = any("name lookup refused" in line for line in said())
                if refused != listens:
                    return f"name lookups refused: {refused}, want {listens}: {said()}"

            problem = audio_run(binary, network_page(web, port, listens),
                                {"ANISPAPER_FAKE_AUDIO": "0,0"}, steps)
            allowed = {"/library", "/before"} | (
                {"/unanswered", "/unanswered-cut", "/second", "/third"} if listens else set())
            before, after = set(paths) & allowed, sorted(set(paths) - allowed)
            if not problem and before != allowed:
                problem = f"requests before listening must work, and be cut: {paths}"
            if not problem and listens and (after or raw):
                problem = f"got out after hearing: {after} {sorted(set(raw))}"
            if not problem and not listens and (
                    after != ["/after", "/after-image"] or {"tcp", "udp"} - set(raw)):
                problem = f"the routes tried prove nothing: {after} {sorted(set(raw))}"
        name = "after hearing" if listens else "control, not listening"
        print(f"web_child: network, {name}: {'FAIL ' + problem if problem else 'ok'}")
        failed |= bool(problem)
    with local_server() as (web, _, paths, _):

        def steps(levels, send, said):
            for level in levels:
                if level > 200:
                    return
                if 60 < level < 90:
                    return f"cut while the next page was loading: {paths}"
            return f"no sound after navigating: {paths}, {said()}"

        problem = audio_run(binary, navigating_page(web), {"ANISPAPER_FAKE_AUDIO": "0,0"}, steps)
    print(f"web_child: network, navigating page: {'FAIL ' + problem if problem else 'ok'}")
    return failed | bool(problem)


# Reports what it finds stored, stores, and looks again after a reload.
STORES = """<!doctype html><body style='background:#222'><script>
var open=indexedDB.open('db'),fresh=0;
open.onupgradeneeded=function(){fresh=1;open.result.createObjectStore('s')};
open.onsuccess=function(){
 var image=new Image();
 image.onload=image.onerror=function(){if(!location.search)location.search='?again'};
 var found='local='+(localStorage.getItem('k')?1:0)+'&indexed='+(1-fresh);
 localStorage.setItem('k','1');document.cookie='k=1;max-age=999';
 image.src='SERVER/'+(location.search?'again':'start')+'?'+found;
};</script>"""


def check_storage(binary):
    """Nothing a page stores is there at its next start, to be sent then."""
    with local_server() as (web, _, paths, _), tempfile.TemporaryDirectory() as home:
        same_home = {name: f"{home}/{name}" for name in
                     ("HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME")}
        same_home["XAUTHORITY"] = os.environ.get("XAUTHORITY", os.path.expanduser("~/.Xauthority"))

        for start in (1, 2):
            def steps(levels, send, said):
                for _ in itertools.islice(levels, 30):
                    if len(paths) >= 2 * start:  # both reports are in
                        return

            audio_run(binary, STORES.replace("SERVER", web), same_home, steps)
    want = ["/start?local=0&indexed=0", "/again?local=1&indexed=1"] * 2
    problem = "" if paths == want else f"stored data after a restart: {paths}"
    print(f"web_child: network, storage across starts: {'FAIL ' + problem if problem else 'ok'}")
    return bool(problem)


def audio_run(binary, html, audio, steps):
    """Runs a page and hands `steps` its (frame brightness, send, log) iterator."""
    with tempfile.TemporaryDirectory(prefix="anispaper-web-") as temporary:
        page = pathlib.Path(temporary) / "index.html"
        page.write_text(html, encoding="utf-8")
        log = pathlib.Path(temporary) / "stderr"
        env = dict(os.environ, ANISPAPER_CHILD_SHM_TRANSPORT="0", **audio)
        env.pop("QTWEBENGINE_CHROMIUM_FLAGS", None)
        def said():
            return [line.split(" ", 1)[1] for line in log.read_text(errors="replace").splitlines()
                    if line.startswith("ANISPAPER_AUDIO ")]

        with open(log, "wb") as errors, web_child(binary, page, env, stderr=errors) as child:
            levels = (brightness(base64.b64decode(message["jpeg"]))
                      for message in itertools.islice(frames(child), 200))
            return steps(levels, lambda command: send(child, {"command": command}), said)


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
        seen = len(list(itertools.islice(levels, 30)))
        if seen < 30 or said():
            return f"a page without a listener must not capture: {seen} frames, {said()}"

    def reload(levels, send, said):
        # Also shows that a page can still reload once the network is cut off.
        if not any(level > 200 and said() == ["capture started", "capture stopped"]
                   for level in levels):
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
        seen, code = real_frames_for(sys.argv[1], html)
        if seen < 20:
            print(f"web_child: FAIL {name}: {seen} page frames, exit={code}",
                  file=sys.stderr)
            failed = 1
        else:
            print(f"web_child: {name} rendered")
    if shutil.which("ffmpeg"):
        # Still loading, the page has read the old values (and one that never
        # loads must not swallow every change): it is restarted.
        # It has a listener, so only "not loaded yet" can ask for the restart.
        loading = LISTENER.replace("<script>", "<script>var t=Date.now();while(Date.now()-t<3000);", 1)
        for name, html, want, early in (("listener", LISTENER, "repainted", False),
                                        ("no listener", PAGES["plain"], "restart-needed", False),
                                        ("still loading", loading, "restart-needed", True)):
            got = change_property(binary=sys.argv[1], html=html, while_loading=early)
            print(f"web_child: property change, {name}: {got}")
            if got != want:
                print(f"web_child: FAIL property change, {name}: want {want}", file=sys.stderr)
                failed = 1
        failed |= check_audio(sys.argv[1])
        failed |= check_network(sys.argv[1])
        failed |= check_storage(sys.argv[1])
    return failed


if __name__ == "__main__":
    sys.exit(main())
