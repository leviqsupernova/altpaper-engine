#!/usr/bin/env python3
"""Run the scene engine on tiny made-up projects that once broke it.

Needs a display and a session bus, not Wallpaper Engine's assets or any
Workshop content. Exit code 77 means there is no display (ctest skip).

  tests/scene_failures_smoke.py /path/to/anis-paper-scene-engine [case ...]
"""

import json
import os
import pathlib
import select
import struct
import subprocess
import sys
import tempfile
import time

VERT = """
uniform mat4 g_ModelViewProjectionMatrix;
in vec3 a_Position;
in vec2 a_TexCoord;
out vec2 v_TexCoord;
void main () {
    gl_Position = g_ModelViewProjectionMatrix * vec4 (a_Position, 1.0);
    v_TexCoord = a_TexCoord;
}
"""
FRAG = """
uniform sampler2D g_Texture0;
uniform vec3 g_Color;
in vec2 v_TexCoord;
void main () { out_FragColor = texture (g_Texture0, v_TexCoord) * vec4 (g_Color, 1.0); }
"""


def texture(size=256):  # an image is drawn at its texture's size
    """An uncompressed RGBA .tex file."""
    pixels = bytes((200, 40, 40, 255)) * (size * size)
    return (b"TEXV0005\0TEXI0001\0" + struct.pack("<6I", 0, 0, size, size, size, size)
            + b"\0" * 4 + b"TEXB0001\0" + struct.pack("<I", 1)
            + struct.pack("<IIII", 1, size, size, len(pixels)) + pixels)


def material(**extra):
    return {"passes": [{"shader": "flat", "textures": ["t"], "blending": "normal",
                        "cullmode": "nocull", "depthtest": "disabled",
                        "depthwrite": "disabled", **extra}]}


def image(ident, **extra):
    return {"id": ident, "name": f"image{ident}", "image": "models/i.json",
            "origin": "128 128 0", "size": "256 256", "scale": "1 1 1",
            "angles": "0 0 0", "visible": True, **extra}


def project(root, objects=None, projection=None, files=None):
    scene = {
        "camera": {"center": "0 0 0", "eye": "0 0 1", "up": "0 1 0"},
        "general": {"orthogonalprojection": projection or {"width": 256, "height": 256}},
        "objects": [image(1)] if objects is None else objects,
    }
    content = {
        "project.json": {"type": "scene", "file": "scene.json", "title": "made up"},
        "scene.json": scene,
        "models/i.json": {"material": "materials/i.json"},
        "materials/i.json": material(),
        "materials/t.tex": texture(),
        "shaders/flat.vert": VERT,
        "shaders/flat.frag": FRAG,
        **(files or {}),
    }
    for name, value in content.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(value, bytes):
            path.write_bytes(value)
        else:
            path.write_text(value if isinstance(value, str) else json.dumps(value))


def pack(root, rename):
    """Move everything but project.json into scene.pkg, renaming some entries."""
    def sized(text):
        data = text.encode()
        return struct.pack("<I", len(data)) + data

    files = sorted(p for p in root.rglob("*") if p.is_file() and p.name != "project.json")
    table, blob = b"", b""
    for path in files:
        name = path.relative_to(root).as_posix()
        data = path.read_bytes()
        table += sized(rename.get(name, name)) + struct.pack("<II", len(blob), len(data))
        blob += data
        path.unlink()
    (root / "scene.pkg").write_bytes(sized("PKGV0019") + struct.pack("<I", len(files)) + table + blob)


def corner_pixel(events):
    """RGB near a corner of the newest frame in the child's shared memory."""
    path = next(e["path"] for e in events if e.get("event") == "transport")
    data = pathlib.Path("/dev/shm", path.lstrip("/")).read_bytes()
    index, width, height, stride = struct.unpack_from("<4I", data, 24)
    offset = 64 + index * stride * height + 8 * stride + 8 * 4
    return tuple(data[offset:offset + 3])


def run(binary, root, assets, settle=1):
    """Returns (events, exit code or None when still running at ready, log)."""
    env = dict(os.environ, ANISPAPER_WE_ASSETS=str(assets), ANISPAPER_SCENE_NO_DMABUF="1")
    log_path = root.parent / (root.name + ".log")
    events = []
    with open(log_path, "wb") as log:
        child = subprocess.Popen(
            [binary, "--file", str(root), "--width", "128", "--height", "128",
             "--fps", "10", "--volume", "0"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, env=env)
        pending, deadline, code = b"", time.monotonic() + 30, None
        try:
            while time.monotonic() < deadline:
                if select.select([child.stdout], [], [], 0.2)[0]:
                    chunk = os.read(child.stdout.fileno(), 65536)
                    if chunk:
                        *lines, pending = (pending + chunk).split(b"\n")
                        events += [json.loads(line) for line in lines if line.startswith(b"{")]
                if any(e.get("event") == "ready" for e in events):
                    time.sleep(settle)  # render-time crashes show after the first frames
                    code = child.poll()
                    if code is None:
                        events.append({"pixel": corner_pixel(events)})
                    break
                if child.poll() is not None:
                    code = child.returncode
                    break
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
    return events, code, log_path.read_text(errors="replace")


def renders(events, code):
    """Still running and showing the red texture."""
    pixel = next((e["pixel"] for e in events if "pixel" in e), (0, 0, 0))
    return code is None and pixel[0] > 120 and pixel[1] < 90


def case_plain(root):
    project(root)


def case_missing_composite(root):
    # An effect reading the composite of a layer that has none (a text layer).
    effect = {"name": "e", "passes": [{"material": "materials/i.json",
                                       "bind": [{"name": "_rt_imageLayerComposite_99_a",
                                                 "index": 1}]}]}
    layer = image(1, effects=[{"file": "effects/e/effect.json", "id": 2, "visible": True}])
    project(root, objects=[layer], files={"effects/e/effect.json": effect})


def case_untextured_particle(root):
    particle = {"material": "materials/p.json", "maxcount": 4,
                "emitter": [{"name": "sphererandom", "rate": 4, "id": 1}],
                "initializer": [], "operator": [], "renderer": [{"name": "sprite", "id": 2}]}
    untextured = material()
    del untextured["passes"][0]["textures"]
    project(root, objects=[image(1), {"id": 2, "name": "p", "particle": "particles/p.json",
                                      "origin": "128 128 0", "visible": True}],
            files={"particles/p.json": particle, "materials/p.json": untextured})
    return lambda log: log.count("Skipping render pass") <= 1


def case_trailing_comma(root):
    effect = ('{"name": "e", "dependencies": ["materials/i.json",], '
              '"passes": [{"material": "materials/i.json",},],}')
    layer = image(1, effects=[{"file": "effects/e/effect.json", "id": 2, "visible": True}])
    project(root, objects=[layer], files={"effects/e/effect.json": effect})


def case_filename_case(root):
    project(root)
    pack(root, {"materials/i.json": "materials/I.json"})


def case_scripted_value(root):
    # A property script must not wipe the authored value when it yields nothing.
    script = "export function update(value) { return value; }"
    project(root, objects=[image(1, color={"script": script, "value": "1.0 1.0 1.0"})])


def case_property_scripts(root):
    # The authored position is off screen: only scripts that run, with their
    # declared default, bring the layer back. One that never returns must not
    # freeze the wallpaper: it says so once and is given up after three tries,
    # as is a timer callback.
    origin = """
import * as WEMath from 'WEMath';
export var scriptProperties = createScriptProperties()
    .addSlider({name: 'gain', value: 1}).addText({name: 'tag', value: ''})
    .addText({name: 'layer', value: ''}).finish();
let base;
export function init(value) {
    base = new Vec3(WEMath.mix(0, 256, 0.5), 128, 0);
    engine.setInterval(() => { console.log('timer-ran'); while (true) {} }, 0);
}
export function update(value) {
    // Text stays text, even when it looks like a list.
    if (scriptProperties.tag !== '0, 0, 0' || scriptProperties.layer !== 'My Layer') return value;
    return base.multiply(scriptProperties.gain);
}
"""
    stuck = "export function update(value) { console.log('update-ran'); while (true) {} }"
    texts = {"tag": "0, 0, 0", "layer": "My Layer"}
    project(root, objects=[image(1, origin={"script": origin, "value": "9000 9000 0",
                                            "scriptproperties": texts},
                                 scale={"script": stuck, "value": "1 1 1"})])
    return lambda log: (log.count("ScriptEngine [property script]") == 1
                        and log.count("update-ran") == 3 and log.count("timer-ran") == 3)


def case_sloppy_annotations(root):
    # Editor annotations as shipped on the Workshop: a missing quote and "01".
    # Dropping either one leaves its value unset and the picture black.
    frag = """
// [COMBO] {"material":"m","combo":"LIT","type":"options","default":1,"options":{On":1}}
uniform sampler2D g_Texture0;
uniform float u_gain; // {"material":"gain","default":1,"range":[0,01]}
in vec2 v_TexCoord;
void main () {
#if LIT
    out_FragColor = texture (g_Texture0, v_TexCoord) * u_gain;
#else
    out_FragColor = vec4 (0.0);
#endif
}
"""
    project(root, files={"shaders/flat.frag": frag})


def case_hidden_group(root):
    # A green layer, which turns the red texture black, inside a hidden group.
    group = {"id": 5, "name": "group", "visible": False}
    child = image(2, parent=5, color="0.0 1.0 0.0", origin="0 0 0")
    project(root, objects=[image(1), {**group, "origin": "128 128 0"}, child])


def case_broken_shader(root):
    # Falls back to the unlit texture and says so in one line, without the source.
    project(root, files={"shaders/flat.frag": "void main () { marker_undeclared = 1.0; }\n"})
    return lambda log: ("marker_undeclared = 1.0" not in log
                        and log.count("Shader flat (fragment) failed to compile:") == 1)


def case_empty_solid_layer(root):
    # A script holder: a solid layer sized "0 0" has no area, so it draws nothing.
    solid = {"passes": [{"shader": "solid", "textures": [], "blending": "normal",
                         "cullmode": "nocull", "depthtest": "disabled",
                         "depthwrite": "disabled"}]}
    holder = image(2, image="models/solid.json", size="0 0", color="0.0 1.0 0.0")
    project(root, objects=[image(1), holder],
            files={"models/solid.json": {"material": "materials/solid.json", "solidlayer": True},
                   "materials/solid.json": solid,
                   "shaders/solid.vert": VERT,
                   "shaders/solid.frag": "uniform vec3 g_Color;\n"
                                         "void main () { out_FragColor = vec4 (g_Color, 1.0); }\n"})


CASES = {"plain": case_plain, "missing-composite": case_missing_composite,
         "untextured-particle": case_untextured_particle,
         "trailing-comma": case_trailing_comma, "filename-case": case_filename_case,
         "scripted-value": case_scripted_value,
         "property-scripts": case_property_scripts,
         "sloppy-annotations": case_sloppy_annotations,
         "hidden-group": case_hidden_group,
         "broken-shader": case_broken_shader,
         "empty-solid-layer": case_empty_solid_layer}


def main():
    binary, names = sys.argv[1], sys.argv[2:] or list(CASES)
    if not os.environ.get("DISPLAY"):
        print("no display, skipped")
        return 77
    failed = 0
    with tempfile.TemporaryDirectory(prefix="ap-scene-") as work:
        assets = pathlib.Path(work, "assets")
        assets.mkdir()
        for name in names:
            root = pathlib.Path(work, name)
            log_check = CASES[name](root)  # only some cases look at the log
            # long enough for a script to run out of time more often than allowed
            settle = 3 if name == "property-scripts" else 1
            events, code, log = run(binary, root, assets, settle)
            ok = renders(events, code) and (log_check is None or log_check(log))
            print(f"{'ok' if ok else 'FAIL'} {name}")
            if not ok:
                failed += 1
                print(f"  exit={code} events={events}\n" + log[-2000:])
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
