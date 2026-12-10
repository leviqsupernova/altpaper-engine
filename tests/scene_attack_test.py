#!/usr/bin/env python3
"""Hostile made-up scene projects: the engine must neither crash nor hang.

Each case builds a tiny project (no Workshop content), runs the scene engine,
watches its frames for a few seconds, asks it to stop and checks:

  - it did not die from a signal, and a project it cannot load ends in a
    fatal event rather than a hang;
  - frames keep coming once a misbehaving script has been given up on;
  - memory and descriptors stay bounded;
  - it obeys stop.

Needs a display and a session bus. Exit code 77 means there is no display.

  tests/scene_attack_test.py /path/to/anis-paper-scene-engine [case ...]
"""

import json
import struct
import os
import pathlib
import select
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import scene_failures_smoke as smoke  # noqa: E402
from scene_failures_smoke import image, material, project  # noqa: E402


def rss_mib(pid):
    try:
        for line in pathlib.Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1]) // 1024
    except OSError:
        pass
    return 0


def cpu_seconds(pid):
    try:
        fields = pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    except OSError:
        return 0.0


def fd_count(pid):
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return 0


def run(binary, root, assets, watch=4.0, args=()):
    """Starts the engine on root and returns what was seen.

    {"ready", "fatal", "code", "frames" (after the first watch second),
     "gap" (longest wait between frames then), "cpu" (cores used then), "rss",
     "fds", "stop_s", "log"}
    """
    env = dict(os.environ, ANISPAPER_WE_ASSETS=str(assets), ANISPAPER_SCENE_NO_DMABUF="1")
    log_path = root.parent / (root.name + ".log")
    seen = {"ready": False, "fatal": None, "code": None, "frames": 0, "gap": 0.0, "cpu": 0.0,
            "rss": 0, "fds": 0, "stop_s": None}
    with open(log_path, "wb") as log:
        child = subprocess.Popen(
            [binary, "--file", str(root), "--width", "128", "--height", "128",
             "--fps", "10", "--volume", "0", *args],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, env=env)
        pending = b""

        def read(timeout):
            nonlocal pending
            events = []
            if select.select([child.stdout], [], [], timeout)[0]:
                chunk = os.read(child.stdout.fileno(), 65536)
                *lines, pending = (pending + chunk).split(b"\n")
                for line in lines:
                    if line.startswith(b"{"):
                        events.append(json.loads(line))
            return events

        try:
            deadline = time.monotonic() + 30
            while not seen["ready"] and seen["fatal"] is None and time.monotonic() < deadline:
                for e in read(0.2):
                    seen["ready"] |= e.get("event") == "ready"
                    if e.get("event") == "fatal":
                        seen["fatal"] = e.get("message")
                if child.poll() is not None:
                    break
            if seen["ready"]:
                start = time.monotonic()
                counting = start + 1.0  # a script is given up on within the first second
                last, cpu = None, None
                while time.monotonic() < start + watch and child.poll() is None:
                    for e in read(0.1):
                        now = time.monotonic()
                        if cpu is None and now >= counting:
                            cpu = (now, cpu_seconds(child.pid))
                        if e.get("event") == "frame" and now >= counting:
                            seen["frames"] += 1
                            if last is not None:
                                seen["gap"] = max(seen["gap"], now - last)
                            last = now
                if cpu is not None:
                    seen["cpu"] = (cpu_seconds(child.pid) - cpu[1]) / (time.monotonic() - cpu[0])
                seen["rss"], seen["fds"] = rss_mib(child.pid), fd_count(child.pid)
            if child.poll() is None:
                asked = time.monotonic()
                child.stdin.write(b'{"command":"stop"}\n')
                child.stdin.flush()
                try:
                    child.wait(3)
                    seen["stop_s"] = time.monotonic() - asked
                except subprocess.TimeoutExpired:
                    pass
            seen["code"] = child.poll()
        finally:
            if child.poll() is None:
                child.kill()  # the exact child this run started
                child.wait()
    seen["log"] = log_path.read_text(errors="replace")
    return seen


def write(root, name, data):
    path = root / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data if isinstance(data, bytes) else data.encode())


def scripted(root, update, extra=""):
    """One visible layer whose origin runs the given update body."""
    script = extra + "\nexport function update(value) {\n" + update + "\n}\n"
    project(root, objects=[image(1, origin={"script": script, "value": "128 128 0"})])


# --- Cases. Each returns a check on the run, or None for the default one:
# rendered, kept rendering, stopped on request.

def keeps_rendering(seen, frames=12, cpu=0.5):
    """Frames kept coming and nothing still burns a core (a script given up on)."""
    return (seen["ready"] and seen["frames"] >= frames and seen["gap"] < 1.0 and seen["cpu"] < cpu
            and seen["stop_s"] is not None and seen["code"] is not None and seen["code"] >= 0)


def refused(seen):
    """Could not load: said so and exited, without a signal."""
    return (not seen["ready"] and seen["fatal"] is not None
            and seen["code"] is not None and seen["code"] >= 0)


def case_truncated_scene(root):
    project(root)
    text = (root / "scene.json").read_text()
    write(root, "scene.json", text[: len(text) // 2])
    return refused


def case_truncated_project(root):
    project(root)
    write(root, "project.json", '{"type": "scene", "file": "sce')
    return refused


def case_scene_not_object(root):
    project(root)
    write(root, "scene.json", "[1, 2, 3]")
    return refused


def case_deep_json(root):
    # Ignored nesting inside an object: a recursive parser would overflow the stack.
    project(root)
    scene = json.loads((root / "scene.json").read_text())
    text = json.dumps(scene)
    write(root, "scene.json", text[:-1] + ', "junk": ' + "[" * 200000 + "]" * 200000 + "}")
    return refused


def case_many_objects(root):
    hidden = [image(i, visible=False) for i in range(2, 3000)]
    project(root, objects=[image(1)] + hidden)
    return lambda seen: keeps_rendering(seen, frames=6, cpu=1.0)


def case_bom_and_comments(root):
    project(root)
    text = (root / "scene.json").read_text()
    write(root, "scene.json", b"\xef\xbb\xbf" + ("// made up\n" + text[:-1]
                                                  + ", /* trailing */ }\n").encode())
    return None


def case_missing_texture(root):
    project(root)
    (root / "materials/t.tex").unlink()
    return lambda seen: seen["code"] is not None and seen["code"] >= 0 and (
        seen["ready"] or seen["fatal"] is not None)


def case_empty_texture(root):
    project(root)
    write(root, "materials/t.tex", b"")
    return lambda seen: seen["code"] is not None and seen["code"] >= 0 and (
        seen["ready"] or seen["fatal"] is not None)


def case_truncated_texture(root):
    project(root)
    data = (root / "materials/t.tex").read_bytes()
    write(root, "materials/t.tex", data[:60])
    return lambda seen: seen["code"] is not None and seen["code"] >= 0 and (
        seen["ready"] or seen["fatal"] is not None)


def case_throws_every_frame(root):
    scripted(root, "throw new Error('marker-thrown');")
    return lambda seen: keeps_rendering(seen) and seen["log"].count("marker-thrown") == 1


def case_recursion(root):
    scripted(root, "function f(n) { return f(n + 1) + 1; } return f(0);")
    return None


def case_allocates(root):
    # Keeps everything it allocates: memory must stay bounded.
    scripted(root, "for (let i = 0; i < 50; i++) kept.push(new Array(1 << 20).fill(i)); return value;",
             "const kept = [];")
    return lambda seen: seen["code"] is not None and seen["code"] >= 0 and seen["rss"] < 1024


def case_string_bomb(root):
    scripted(root, "while (true) s += s; return value;", "let s = 'x';")
    return lambda seen: keeps_rendering(seen) and seen["rss"] < 1024


def case_thousands_of_timers(root):
    # Every timer runs forever: one budget each would stall the scene for minutes.
    init = ("export function init() { for (let i = 0; i < 2000; i++) "
            "engine.setInterval(() => { while (true) {} }, 0); }")
    scripted(root, "return value;", init)
    return None


def case_timers_multiply(root):
    # Each interval starts another: their number doubles every frame.
    init = ("function grow() { engine.setInterval(grow, 0); }\n"
            "export function init() { engine.setInterval(grow, 0); }")
    scripted(root, "return value;", init)
    return lambda seen: keeps_rendering(seen) and seen["rss"] < 1024


def case_many_runaway_scripts(root):
    # Each script costs a whole budget: with one each, three tries would take minutes.
    loop = "export function update(value) { while (true) {} }"
    objects = [image(1)] + [image(i, origin={"script": loop, "value": "128 128 0"})
                            for i in range(2, 500)]
    project(root, objects=objects)
    return None


def case_runaway_beside_good(root):
    # "angles_1" runs before every "origin_N": the frame's budget is gone by then,
    # yet the good scripts must not be given up on with the runaway one.
    loop = "export function update(value) { while (true) {} }"
    good = "export function update(value) { console.log('good-ran'); return value; }"
    objects = [image(1, angles={"script": loop, "value": "0 0 0"})] + [
        image(i, origin={"script": good, "value": "128 128 0"}) for i in range(2, 12)]
    project(root, objects=objects)
    # the good ones still run in the last seconds, every frame
    return lambda seen: keeps_rendering(seen) and seen["log"].count("good-ran") >= 10 * 40


def case_new_runaway_timeout_each_frame(root):
    # A fresh timeout each frame, each one running forever: the script that sets
    # them is given up on, and only that one.
    bad = ("export function update(value) {\n"
           "engine.setTimeout(() => { while (true) {} }, 0); return value; }")
    good = ("let ticks = 0;\n"
            "export function init() { engine.setInterval(() => console.log('good-timer'), 0); }\n"
            "function work() { let n = 0; for (let i = 0; i < 30000; i++) n += i; "
            "console.log('good-work'); }\n"
            "export function update(value) { engine.setTimeout(work, 0); "
            "console.log('good-ran'); return value; }")
    objects = [image(1, angles={"script": bad, "value": "0 0 0"})] + [
        image(i, origin={"script": good, "value": "128 128 0"}) for i in range(2, 4)]
    project(root, objects=objects)
    return lambda seen: (keeps_rendering(seen) and seen["log"].count("good-ran") >= 2 * 40
                         and seen["log"].count("good-timer") >= 2 * 40
                         and seen["log"].count("good-work") >= 2 * 40)


def case_many_new_runaway_timeouts(root):
    # Many scripts doing it: dropped together, not one each three frames.
    loop = ("export function update(value) { engine.setTimeout(() => { while (true) {} }, 0); "
            "return value; }")
    objects = [image(1)] + [image(i, origin={"script": loop, "value": "128 128 0"})
                            for i in range(2, 300)]
    project(root, objects=objects)
    return None


def case_burst_of_runaway_timeouts(root):
    # Hundreds come due in one frame, after the watching starts: the frame stays
    # short and the rest wait.
    loop = ("export function update(value) { if (engine.runtime > 2) "
            "engine.setTimeout(() => { while (true) {} }, 0); return value; }")
    objects = [image(1)] + [image(i, origin={"script": loop, "value": "128 128 0"})
                            for i in range(2, 300)]
    project(root, objects=objects)
    return lambda seen: (seen["ready"] and 0.3 < seen["gap"] < 1.0
                         and seen["stop_s"] is not None and seen["code"] == 0)


def case_dropped_script_frees_its_timers(root):
    # Its timers that are not due yet go with it: they count toward the limit.
    hog = ("export function init() { for (let i = 0; i < 999; i++) "
           "engine.setTimeout(() => {}, 3600000); }\n"
           "export function update(value) { engine.setTimeout(() => { while (true) {} }, 0); "
           "return value; }")
    # caught: it is the limit that is under test, not a script that throws
    good = ("export function update(value) { try { engine.setTimeout(() => {}, 0); "
            "engine.setTimeout(() => console.log('good-timer'), 0); } catch (e) {} return value; }")
    project(root, objects=[image(1, angles={"script": hog, "value": "0 0 0"}),
                           image(2, origin={"script": good, "value": "128 128 0"})])
    return lambda seen: keeps_rendering(seen) and seen["log"].count("good-timer") >= 40


def case_timeout_that_reschedules(root):
    init = ("function again() { engine.setTimeout(again, 0); while (true) {} }\n"
            "export function init() { engine.setTimeout(again, 0); }")
    scripted(root, "return value;", init)
    return None


def case_timeout_of_a_script_that_failed_to_load(root):
    body = ("function again() { engine.setTimeout(again, 0); while (true) {} }\n"
            "engine.setTimeout(again, 0); throw new Error('load');")
    scripted(root, "return value;", body)
    return None


def case_runaway_getter(root):
    # The result itself runs forever when read.
    scripted(root, "return { get x() { while (true) {} }, y: 1, z: 0 };")
    return None


def case_wrong_types(root):
    cases = ["null", "undefined", "NaN", "Infinity", "'text'", "Symbol('s')", "10n",
             "[1, 2, 3]", "new Proxy({}, {get() { throw new Error('p'); }})",
             "{x: 'a', y: {}, z: []}", "() => 1", "new Vec2(1, 2)", "'x'.repeat(1 << 20)",
             "engine.setTimeout(5)", "engine.setInterval()", "new Vec3('a', {}, null)",
             "WEMath.mix()", "WEColor.rgb2hsv(null)"]
    pick = "const all = [" + ", ".join(f"() => ({c})" for c in cases) + "]; let n = 0;"
    scripted(root, "return all[n++ % all.length]();", pick)
    return None


def case_missing_layer(root):
    # undefined and one line that names the layer, however often it is asked for
    # a layer asked for before it is built is not reported as missing
    scripted(root, "const layer = thisScene.getLayer('no such layer');\n"
             "if (layer !== undefined) throw new Error('marker-defined');\n"
             "return value;", "thisScene.getLayer('image1');")
    return lambda seen: (keeps_rendering(seen) and seen["log"].count("no such layer") == 1
                         and "marker-defined" not in seen["log"]
                         and "no layer named 'image1'" not in seen["log"]
                         and "uninitialized" not in seen["log"])


def case_pending_jobs(root):
    # Promise reactions queued every frame and never run must not pile up.
    scripted(root, "for (let i = 0; i < 20000; i++) Promise.resolve(i).then(x => x); return value;")
    return lambda seen: keeps_rendering(seen) and seen["rss"] < 1024


def case_async_update(root):
    script = "export async function update(value) { await null; return value; }"
    project(root, objects=[image(1, origin={"script": script, "value": "128 128 0"})])
    return None


def case_bad_module(root):
    scripts = ["export function update( {",
               "import x from 'nope'; export function update(v) { return v; }",
               "while (true) {}",
               "throw { toString() { while (true) {} } };"]
    objects = [image(1)] + [image(i + 2, origin={"script": s, "value": "128 128 0"})
                            for i, s in enumerate(scripts)]
    project(root, objects=objects)
    return None


def case_name_case_collision(root):
    # Two package entries differing only in case: the exact name is loaded.
    green = struct.pack("<4B", 40, 200, 40, 255) * (256 * 256)
    project(root, files={"materials/green.json": material(textures=["g"]),
                         "materials/g.tex": smoke.texture()[:-len(green)] + green})
    green_first = {"materials/green.json": "materials/I.json"}
    files = sorted(p for p in root.rglob("*") if p.is_file() and p.name != "project.json")
    entries = [(green_first.get(n, n), (root / n).read_bytes())
               for n in (p.relative_to(root).as_posix() for p in files)]
    entries.sort(key=lambda e: e[0] != "materials/I.json")  # the wrong one first
    for p in files:
        p.unlink()
    sized = lambda t: struct.pack("<I", len(t.encode())) + t.encode()  # noqa: E731
    table, blob = b"", b""
    for name, data in entries:
        table += sized(name) + struct.pack("<II", len(blob), len(data))
        blob += data
    (root / "scene.pkg").write_bytes(sized("PKGV0019") + struct.pack("<I", len(entries))
                                     + table + blob)
    return "pixel"


CASES = {name[5:].replace("_", "-"): fn for name, fn in globals().items()
         if name.startswith("case_")}


def main():
    binary, names = sys.argv[1], sys.argv[2:] or list(CASES)
    if not os.environ.get("DISPLAY"):
        print("no display, skipped")
        return 77
    failed = 0
    with tempfile.TemporaryDirectory(prefix="ap-scene-attack-") as work:
        assets = pathlib.Path(work, "assets")
        assets.mkdir()
        for name in names:
            root = pathlib.Path(work, name)
            check = CASES[name](root) or keeps_rendering
            if check == "pixel":  # the picture itself must be the red texture
                events, code, log = smoke.run(binary, root, assets)
                seen = {"ok": smoke.renders(events, code), "log": log,
                        "pixel": next((e["pixel"] for e in events if "pixel" in e), None)}
                check = lambda seen: seen["ok"]  # noqa: E731
            else:
                seen = run(binary, root, assets)
            ok = check(seen)
            summary = {k: (round(v, 2) if isinstance(v, float) else v)
                       for k, v in seen.items() if k != "log"}
            print(f"{'ok' if ok else 'FAIL'} {name} {summary}", flush=True)
            if not ok:
                failed += 1
                print("  " + seen["log"][-1500:].replace("\n", "\n  "))
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
