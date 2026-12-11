#!/usr/bin/env python3
"""layout.get/set and the state file, against a disposable daemon. No GPU needed."""
import json, os, shutil, socket, subprocess, sys, tempfile, time

# zoom, mirror and colour at rest: every placement carries them
REST = {"zoom": 1, "flip": False, "brightness": 0, "contrast": 0, "saturation": 0}


daemon = sys.argv[1]
root = tempfile.mkdtemp(prefix="anispaper-layout-", dir="/tmp")
runtime, config = root + "/runtime", root + "/config"
os.makedirs(runtime, 0o700); os.makedirs(config + "/anispaper")
state_path = config + "/anispaper/wallpapers.json"
env = os.environ | {
    "XDG_RUNTIME_DIR": runtime, "XDG_CONFIG_HOME": config, "HOME": root,
    "QT_QPA_PLATFORM": "offscreen", "DBUS_SESSION_BUS_ADDRESS": "unix:path=/nonexistent",
    "ANISPAPER_TEST_OUTPUTS": "LAYOUT-A:2560x1440+0+0,LAYOUT-B:1920x1080+2560+0",
}
process = None

def start():
    global process
    process = subprocess.Popen([daemon], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    client = socket.socket(socket.AF_UNIX)
    for _ in range(200):
        try:
            client.connect(runtime + "/anispaper.sock"); break
        except OSError:
            time.sleep(.05)
    client.settimeout(10)
    stream = client.makefile("rwb")
    def call(method, params=None):
        stream.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}).encode() + b"\n")
        stream.flush()
        return json.loads(stream.readline())
    return call

def stop():
    process.terminate(); process.wait(10)

def views():
    with open(runtime + "/anispaper-layout.json") as f:
        return json.load(f)["outputs"]

try:
    # A version 2 file still loads, and the old "cover" setting becomes "fill".
    with open(state_path, "w") as f:
        json.dump({"version": 2, "outputs": {"LAYOUT-A": "steam:1"}, "identities": {}}, f)
    call = start()
    layout = call("layout.get")["result"]
    assert layout["mode"] == "separate", layout
    assert layout["outputs"][1] == {"name": "LAYOUT-B", "x": 2560, "y": 0, "width": 1920, "height": 1080, "scale": 1}, layout
    assert layout["placement"]["LAYOUT-A"] == {"fit": "fill", "ox": 0, "oy": 0, **REST}, layout

    layout = call("layout.set", {"mode": "span", "placement": {"span": {"fit": "fit", "ox": -1}}})["result"]
    assert layout["mode"] == "span" and layout["placement"]["span"] == {"fit": "fit", "ox": -1, "oy": 0, **REST}, layout
    assert views()["LAYOUT-B"]["source"] == "*" and views()["LAYOUT-B"]["frame"] == [-2560, 0, 4480, 1440], views()
    for bad in ({"mode": "tile"}, {"placement": {"span": {"fit": "cover"}}}, {"placement": {"span": {"oy": 2}}}, {"speed": 1}):
        assert call("layout.set", bad)["error"]["code"] == -32602, bad
    assert call("layout.get")["result"] == layout

    assert call("settings.set", {"wallpaper.scaleMode": "stretch"})["result"]["wallpaper"]["scaleMode"] == "stretch"
    assert call("layout.get")["result"]["placement"]["span"]["fit"] == "stretch"
    assert call("wallpaper.stop", {"output": "*"})["result"]["output"] == "*"
    stop()  # a pending save is flushed on exit

    with open(state_path) as f:
        state = json.load(f)
    assert state["version"] == 3 and state["mode"] == "span" and state["placement"]["span"]["ox"] == -1, state
    # Stop in span leaves the per-screen wallpapers for separate mode.
    assert state["outputs"].get("LAYOUT-A") == "steam:1", state

    call = start()
    layout = call("layout.get")["result"]
    assert layout["mode"] == "span" and layout["placement"]["span"] == {"fit": "stretch", "ox": -1, "oy": 0, **REST}, layout
    stop()
    print("layout_rpc: ok")
finally:
    if process and process.poll() is None:
        process.kill()
    shutil.rmtree(root, ignore_errors=True)
