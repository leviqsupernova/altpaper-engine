#!/usr/bin/env python3
"""Catalog contract for Workshop presets and developer-defined properties."""

import base64
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def require(condition, message):
    if not condition:
        raise AssertionError(message)


SCHEMA = {
    "folder": {"type": "directory", "value": "/usr"},
    "sec": {"type": "group", "text": "<h4>Colors</h4>", "order": 1},
    "note": {"type": "text", "text": "ui_browse_properties_scheme_color", "order": 2},
    "label": {"text": "label only"},
    "mode": {"type": "combo", "value": "1", "order": 3,
             "options": [{"label": "A", "value": "1"}, {"label": "B", "value": "2"}]},
    "size": {"type": "slider", "value": 5, "min": 0, "max": 10, "step": 1,
             "condition": "mode.value == 1"},
    "on": {"type": "bool", "value": False},
    "animate": {"type": "combo", "value": True,
                "options": [{"label": "Yes", "value": True}, {"label": "No", "value": False},
                            {"label": "Hide", "value": 2}]},
    # A combo an author left without options, and one listing a value twice.
    "free": {"type": "combo", "value": "a"},
    "dup": {"type": "combo", "value": "x",
            "options": [{"value": "x"}, {"value": "x"}, {"value": 1}, {"value": "1"}]},
    "image": {"type": "file", "value": ""},
    "missing": {"type": "file", "value": "keep"},
    "escape": {"type": "file", "value": "keep"},
    "texture": {"type": "scenetexture", "value": ""},
    "key": {"type": "usershortcut", "value": ""},
    "unset": {"type": "textinput", "value": "parent"},
    "tint": {"type": "color", "value": "1 0 0"},
    # An author must not be able to widen the web sandbox from the manifest.
    "pic": {"type": "file", "value": ""},
    "dir2": {"type": "directory", "value": ""},
    "forged": {"type": "file", "value": "/etc/passwd", "anispaperGrant": True},
}


PNG_1X1 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGA"
    "WjR9awAAAABJRU5ErkJggg==")


def project(content, workshop_id, body, files=()):
    directory = os.path.join(content, workshop_id)
    os.makedirs(directory)
    for name in files:
        os.makedirs(os.path.dirname(os.path.join(directory, name)), exist_ok=True)
        with open(os.path.join(directory, name), "wb") as handle:
            handle.write(PNG_1X1 if name.endswith(".png") else b"x")
    with open(os.path.join(directory, "project.json"), "w") as handle:
        json.dump(body, handle)
    return directory


class Rpc:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.connect(path)
        self.socket.settimeout(5)
        self.buffer = b""

    def call(self, method, params=None):
        request = {"jsonrpc": "2.0", "id": method, "method": method}
        if params is not None:
            request["params"] = params
        self.socket.sendall(json.dumps(request).encode() + b"\n")
        while b"\n" not in self.buffer:
            chunk = self.socket.recv(65536)
            require(chunk, "daemon closed the connection")
            self.buffer += chunk
        line, self.buffer = self.buffer.split(b"\n", 1)
        return json.loads(line)


def by_id(rpc):
    return {item["id"]: item for item in rpc.call("catalog.list")["result"]}


def main():
    daemon = sys.argv[1]
    root = tempfile.mkdtemp(prefix="anispaper-preset-", dir="/tmp")
    process = None
    try:
        runtime, config = root + "/runtime", root + "/config"
        os.makedirs(runtime, mode=0o700)
        os.makedirs(config)
        library = root + "/library"
        content = library + "/steamapps/workshop/content/431960"
        os.makedirs(content)
        parent = project(content, "100", {
            "title": "Parent", "type": "Web", "file": "index.html",
            "general": {"properties": SCHEMA},
        }, ("index.html",))
        preset = project(content, "200", {
            "title": "Preset", "dependency": "100", "preview": "preview.png",
            "preset": {"size": 9, "on": True, "image": "files/a.jpg",
                       "missing": "files/none.jpg", "escape": "../100/index.html",
                       "texture": "files/a.jpg", "unset": None,
                       "alignment": 0, "pic": "files", "dir2": 5,
                       # Combos: an option spelled as a number, and two that are none.
                       "mode": 2, "animate": "nope", "dup": True},
        }, ("files/a.jpg", "preview.png"))
        project(content, "300", {"title": "Orphan", "dependency": "999",
                                 "preset": {"size": 1}})
        project(content, "400", {
            "title": "Movie", "type": "video", "file": "a.mp4",
            "general": {"properties": {
                "schemecolor": {"type": "color", "value": "0 0 0"},
                "speed": {"type": "slider", "value": 2, "min": 1, "max": 4},
            }},
        }, ("a.mp4",))
        vdf = root + "/libraryfolders.vdf"
        with open(vdf, "w") as handle:
            handle.write('"libraryfolders" { "0" { "path" "%s" } }' % library)
        env = dict(os.environ, XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=config,
                   ANISPAPER_STEAM_VDF=vdf)
        env.pop("DBUS_SESSION_BUS_ADDRESS", None)
        env.pop("WAYLAND_DISPLAY", None)
        env.pop("DISPLAY", None)
        process = subprocess.Popen([daemon], env=env, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
        path = runtime + "/anispaper.sock"
        deadline = time.monotonic() + 10
        rpc = None
        items = {}
        while time.monotonic() < deadline and len(items) < 4:
            if rpc is None and os.path.exists(path):
                rpc = Rpc(path)
            if rpc is not None:
                items = by_id(rpc)
            time.sleep(0.05)
        require(len(items) == 4, f"catalog did not fill: {list(items)}")
        require(list(items["steam:400"]["properties"]) == ["speed"],
                f"video keeps only what the player applies: {items['steam:400']}")

        original = items["steam:100"]["properties"]
        expected = {key: {k: v for k, v in value.items() if k != "anispaperGrant"}
                    for key, value in SCHEMA.items()}
        # Every moving wallpaper has a speed, declared by its author or not.
        expected["speed"] = {"type": "slider", "text": "Speed", "min": 0.1, "max": 4,
                             "step": 0.1, "value": 1, "builtin": True}
        require(original == expected, f"properties not passed through: {original}")
        require(items["steam:400"]["properties"]["speed"]["value"] == 2,
                "a declared speed is kept as the author wrote it")

        item = items["steam:200"]
        require(item["type"] == "web", f"preset type: {item['type']}")
        require(item["title"] == "Preset", "preset keeps its own title")
        require(item["preview"] == preset + "/preview.png", "preset keeps its preview")
        require(item["root"] == parent, "preset root must be the parent's")
        require(item["file"] == parent + "/index.html", "preset file must be the parent's")
        require(item["dependency"] == "100" and "missingDependency" not in item,
                "preset dependency")
        properties = item["properties"]
        require(properties["size"]["value"] == 9 and properties["on"]["value"] is True,
                "preset values must replace the defaults")
        require(properties["size"]["condition"] == "mode.value == 1",
                "preset keeps parent metadata")
        for key in ("image", "texture"):
            require(properties[key]["value"] == preset + "/files/a.jpg"
                    and properties[key]["anispaperGrant"] is True,
                    f"preset {key} must resolve inside the preset: {properties[key]}")
        for key in ("missing", "escape"):
            require(properties[key]["value"] == "keep", f"{key} must keep the default")
        require(properties["unset"]["value"] == "parent", "null means unset")
        require("alignment" not in properties, "unknown preset keys are dropped")
        # A preset's combo value is held to the options as setProperties is.
        for key, want in (("mode", "2"), ("animate", True), ("dup", "x")):
            got = properties[key]["value"]
            require(got == want and type(got) is type(want),
                    f"preset {key} must be the option {want!r}, got {got!r}")
        # A folder is not a file, and a number is not a path: neither is granted.
        for key in ("pic", "dir2"):
            require(properties[key]["value"] == "" and "anispaperGrant" not in properties[key],
                    f"preset {key} of the wrong kind must keep the default: {properties[key]}")

        rpc.call("wallpaper.setProperties", {"id": "steam:200", "values": {"size": 3}})
        properties = by_id(rpc)
        require(properties["steam:200"]["properties"]["size"]["value"] == 3,
                "user override must win over the preset")
        require(properties["steam:100"]["properties"]["size"]["value"] == 5,
                "preset override leaked into the parent")

        def set_values(values):
            return rpc.call("wallpaper.setProperties", {"id": "steam:200", "values": values})

        def shown():
            return by_id(rpc)["steam:200"]["properties"]

        picture = root + "/user picture.png"
        with open(picture, "wb") as handle:
            handle.write(PNG_1X1)
        for key, value in (("image", picture), ("texture", "file://" + picture),
                           ("missing", root)):
            reply = set_values({key: value})
            if key == "missing":
                require(reply.get("error", {}).get("code") == -32602,
                        f"a folder is not a file: {reply}")
                continue
            require("result" in reply, f"{key}: {reply}")
            require(shown()[key]["value"] == picture and shown()[key]["anispaperGrant"] is True,
                    f"user {key} must be granted: {shown()[key]}")
        require("anispaperGrant" not in by_id(rpc)["steam:100"]["properties"]["image"],
                "a pick for one wallpaper must not be granted to another")
        for bad in ("relative.png", root + "/nope.png"):
            require(set_values({"image": bad}).get("error", {}).get("code") == -32602,
                    f"path must be rejected: {bad}")
        require("result" in set_values({"image": ""}), "clearing a file must work")
        require(shown()["image"]["value"] == "" and "anispaperGrant" not in shown()["image"],
                f"cleared file keeps no grant: {shown()['image']}")
        # A field echoing the author's own path is not a pick by the user.
        require("result" in set_values({"folder": "/usr"}), "echo must be accepted")
        require("anispaperGrant" not in shown()["folder"],
                f"an echoed author default must not be granted: {shown()['folder']}")
        for echo in ("file:///usr", "/usr/", "//usr"):
            set_values({"folder": echo})
            require("anispaperGrant" not in shown()["folder"],
                    f"echo spelled {echo!r} must not be granted: {shown()['folder']}")
        # A manifest may declare "x " beside a hidden "x"; the keys stay distinct.
        set_values({"image ": picture, " image": picture})
        require(shown()["image"]["value"] == "" and "anispaperGrant" not in shown()["image"],
                f"a padded key must not reach another property: {shown()['image']}")
        require("result" in set_values({"image": None, "size": None}), "reset must work")
        require(shown()["size"]["value"] == 9
                and shown()["image"]["value"] == preset + "/files/a.jpg",
                "null must reset to the preset default")

        # Each control takes only its own JSON type; anything else is refused
        # and leaves the stored value alone.
        for key, bad in (("on", "yes"), ("on", 1), ("size", "big"), ("size", True),
                         ("tint", 5), ("tint", False), ("unset", 7), ("mode", True)):
            before = shown()[key]["value"]
            reply = set_values({key: bad})
            require(reply.get("error", {}).get("code") == -32602,
                    f"{key}={bad!r} must be refused: {reply}")
            require(shown()[key]["value"] == before, f"{key} changed by a refused value")
        for key, good in (("on", False), ("size", 2), ("tint", "0 1 0"),
                          ("unset", "text"), ("mode", "2"), ("mode", 2)):
            require("result" in set_values({key: good}), f"{key}={good!r} must be accepted")

        # A combo takes its declared options only; they can be booleans.
        for good, seen in ((False, False), ("2", 2), (True, True)):
            require("result" in set_values({"animate": good}), f"animate={good!r} must be accepted")
            value = shown()["animate"]["value"]
            require(value == seen and type(value) is type(seen),
                    f"animate={good!r} must be stored as the option {seen!r}, got {value!r}")
        for key, bad in (("animate", 3), ("animate", "false"), ("mode", "3"), ("mode", 1.5)):
            reply = set_values({key: bad})
            require(reply.get("error", {}).get("code") == -32602,
                    f"{key}={bad!r} matches no option: {reply}")

        # Spellings of an option, and values of the wrong shape.
        for key, good, seen in (("animate", 2.0, 2), ("mode", 1, "1"), ("mode", 1.0, "1"),
                                ("dup", 1, 1), ("dup", "1", "1"), ("dup", "x", "x"),
                                ("free", "any text", "any text"), ("free", 7, 7)):
            require("result" in set_values({key: good}), f"{key}={good!r} must be accepted")
            value = shown()[key]["value"]
            require(value == seen and type(value) is type(seen),
                    f"{key}={good!r} must be stored as {seen!r}, got {value!r}")
        for key, bad in (("animate", 1), ("animate", "1"), ("animate", "True"), ("animate", 0),
                         ("mode", "1.0"), ("mode", " 1"), ("dup", True), ("free", True),
                         ("mode", ["1"]), ("mode", {"value": "1"}), ("free", []),
                         ("free", {}), ("mode", "1" * 5000), ("free", "1" * 5000),
                         ("mode", "1" * 4000)):
            before = shown()[key]["value"]
            reply = set_values({key: bad})
            require(reply.get("error", {}).get("code") == -32602,
                    f"{key}={str(bad)[:40]!r} must be refused: {reply}")
            require(shown()[key]["value"] == before, f"{key} changed by a refused value")
        require("result" in set_values({"mode": None}) and shown()["mode"]["value"] == "2",
                "null must reset a combo to the preset's option")

        # A failed save must not leave the daemon disagreeing with the disk.
        folder = config + "/anispaper"
        saved = open(folder + "/wallpaper-properties.json").read()
        os.chmod(folder, 0o500)
        try:
            before = shown()["size"]["value"]
            reply = set_values({"size": 7})
            require(reply.get("error", {}).get("code") == -32603,
                    f"a failed save must be reported: {reply}")
            require(shown()["size"]["value"] == before,
                    f"a failed save must not change the value in memory: {shown()['size']}")
        finally:
            os.chmod(folder, 0o700)
        require(open(folder + "/wallpaper-properties.json").read() == saved, "file changed")

        orphan = items["steam:300"]
        require(orphan["type"] == "preset" and orphan["missingDependency"] is True
                and orphan["dependency"] == "999", f"orphan preset: {orphan}")
        reply = rpc.call("wallpaper.apply", {"id": "steam:300", "output": "TEST-1"})
        require("999" in reply.get("error", {}).get("message", ""),
                f"apply of an orphan preset must name the missing item: {reply}")
        # The built-in speed is set like any other option.
        reply = set_values({"speed": 2.5})
        require("result" in reply and shown()["speed"]["value"] == 2.5, f"speed: {reply}")
        require("error" in set_values({"speed": "fast"}), "speed takes a number")
        print("preset_catalog: presets and properties resolved")
        return 0
    finally:
        if process is not None:
            process.terminate()
            process.wait(5)
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"preset_catalog: FAIL {exc}", file=sys.stderr)
        sys.exit(1)
