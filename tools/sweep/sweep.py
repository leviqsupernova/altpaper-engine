#!/usr/bin/env python3
"""Run every installed Workshop wallpaper through one disposable daemon.

The daemon gets private XDG directories, no session bus and a made-up output, so
the live service, its socket and its bridges are never touched. Items run one at
a time with sound off. The Workshop library is only read.
"""

import argparse
import base64
import collections
import importlib.util
import io
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

from PIL import Image, ImageChops

REPO = pathlib.Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("f4", REPO / "tools/f4/real-check.py")
f4 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(f4)

OUTPUT = "SWEEP-1"  # not a real connector: its bridge cannot collide with DP-1
STEAM = pathlib.Path.home() / ".local/share/Steam/steamapps"
LIBRARY = STEAM / "workshop/content/431960"
KINDS = ("scene", "video", "web", "preset")
VERDICTS = ("ok", "blank", "static", "crashed", "timeout", "unsupported")
ERROR_LINE = re.compile(r"error|fail|fatal|exception|abort|segfault|assert|cannot|could not"
                        r"|not found|unsupported|terminate", re.IGNORECASE)
LAKE = "steam:1087876683"


def is_flat(image):
    return max(high - low for low, high in image.getextrema()) <= 8


def differs(first, second):
    histogram = ImageChops.difference(first, second).convert("L").histogram()
    return sum(histogram[9:]) >= 20


def verdict(record):
    if record.get("unsupported"):
        return "unsupported"
    if record.get("crashes") or record.get("daemonDied"):
        return "crashed"
    if not record.get("hasFrame"):
        return "timeout"
    if record.get("blank"):
        return "blank"
    return "ok" if record.get("moving") else "static"


def error_line(text):
    return next((line.strip()[:300] for line in text.splitlines() if ERROR_LINE.search(line)), "")


def table(records):
    counts = collections.Counter((r["kind"], r["verdict"]) for r in records)
    rows = ["| type | " + " | ".join(VERDICTS) + " | total |", "|---" * 8 + "|"]
    for kind in KINDS:
        values = [counts[kind, name] for name in VERDICTS]
        rows.append(f"| {kind} | " + " | ".join(map(str, values)) + f" | {sum(values)} |")
    return "\n".join(rows)


def self_test():
    black = Image.new("RGB", (64, 64))
    dot = black.copy()
    dot.paste((255, 255, 255), (0, 0, 8, 8))
    assert is_flat(black) and not is_flat(dot)
    assert differs(black, dot) and not differs(dot, dot.copy())
    assert verdict({"unsupported": "x", "crashes": 1}) == "unsupported"
    assert verdict({"crashes": 1, "hasFrame": True}) == "crashed"
    assert verdict({}) == "timeout"
    assert verdict({"hasFrame": True, "blank": True}) == "blank"
    assert verdict({"hasFrame": True}) == "static"
    assert verdict({"hasFrame": True, "moving": True}) == "ok"
    assert error_line("hello\n  GL error 5\nfatal") == "GL error 5"
    assert "| web | 1 | 0 | 0 | 0 | 0 | 0 | 1 |" in table([{"kind": "web", "verdict": "ok"}])
    print("sweep self-test: ok")


# A session bus with nothing on it and nothing it can start: the scene engine
# will not run without a bus, and must not reach the desktop's.
BUS_CONFIG = """<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen>
<policy context="default"><allow send_destination="*" eavesdrop="true"/>
<allow eavesdrop="true"/><allow own="*"/></policy></busconfig>"""


class Daemon:
    def __init__(self, build, root):
        (root / "bus.conf").write_text(BUS_CONFIG)
        self.bus = subprocess.Popen(
            ["dbus-daemon", f"--config-file={root / 'bus.conf'}", "--nofork", "--print-address"],
            stdout=subprocess.PIPE, text=True)
        self.log_path = root / "daemon.log"
        env = {key: os.environ[key] for key in ("HOME", "PATH", "LANG", "DISPLAY", "XAUTHORITY",
                                                "USER") if key in os.environ}
        for name in ("RUNTIME_DIR", "CONFIG_HOME", "CACHE_HOME", "DATA_HOME"):
            path = root / name.split("_")[0].lower()
            path.mkdir(mode=0o700, exist_ok=True)
            env["XDG_" + name] = str(path)
        # An absolute socket path: the hidden video and web children use the real
        # compositor while the daemon's runtime directory stays private (which
        # also leaves them without PipeWire, so nothing is audible).
        wayland = os.environ.get("WAYLAND_DISPLAY", "wayland-0")
        env["WAYLAND_DISPLAY"] = str(pathlib.Path(os.environ["XDG_RUNTIME_DIR"]) / wayland)
        env.update({"DBUS_SESSION_BUS_ADDRESS": self.bus.stdout.readline().strip(),
                    "XDG_SESSION_TYPE": "wayland",
                    "ANISPAPER_TEST_OUTPUT_SIZE": "1920x1080",
                    "ANISPAPER_STEAM_VDF": str(STEAM / "libraryfolders.vdf"),
                    "ANISPAPER_WE_ASSETS": str(STEAM / "common/wallpaper_engine/assets")})
        socket_path = pathlib.Path(env["XDG_RUNTIME_DIR"]) / "anispaper.sock"
        socket_path.unlink(missing_ok=True)
        with open(self.log_path, "ab") as log:
            self.process = subprocess.Popen([str(build / "anis-paperd")], env=env,
                                            stdout=log, stderr=log)
        deadline = time.monotonic() + 10
        while not socket_path.exists():
            if self.process.poll() is not None or time.monotonic() > deadline:
                raise SystemExit(f"daemon did not start, see {self.log_path}")
            time.sleep(0.05)
        self.rpc = f4.Rpc(socket_path)
        while self.rpc.call("status.get")["catalog"]["scanning"]:
            time.sleep(0.2)
        self.rpc.call("settings.set", {"defaultVolume": 0, "gamingMode": "off"})

    def stop(self):
        self.process.terminate()
        try:
            self.process.wait(10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.bus.terminate()
        self.bus.wait()

    def row(self):
        rows = self.rpc.call("status.get")["renderers"]
        return next((row for row in rows if row["output"] == OUTPUT), None)

    def grab(self):
        try:
            data = self.rpc.call("preview.frame", {"output": OUTPUT, "maxWidth": 480})["data"]
        except RuntimeError:
            return None
        return Image.open(io.BytesIO(base64.b64decode(data))).convert("RGB")


def core_signals(pids, since):
    """Signals of our own dead children, from the core dump journal."""
    if not pids or not shutil.which("coredumpctl"):
        return []
    done = subprocess.run(["coredumpctl", "list", "--json=short", f"--since=@{int(since)}"],
                          capture_output=True, text=True, check=False)
    try:
        return [entry.get("sig") for entry in json.loads(done.stdout) if entry.get("pid") in pids]
    except json.JSONDecodeError:
        return []


def watch(daemon, record, pids):
    """Apply the wallpaper and fill the record from what its renderer does."""
    try:
        daemon.rpc.call("wallpaper.apply", {"id": record["id"], "output": OUTPUT})
    except RuntimeError as error:
        record["unsupported"] = record["error"] = str(error)[:300]
        return
    start = time.monotonic()
    first = image = None
    while time.monotonic() - start < 20:
        row = daemon.row() or {}
        if row.get("pid"):
            pids.add(row["pid"])
        record["crashes"] = max(record.get("crashes", 0), row.get("crashes", 0))
        record["error"] = record.get("error") or row.get("error", "")
        if row.get("renderer") == "scene-static":
            record["unsupported"] = "scene engine rejected the project (static fallback)"
            return
        if row.get("safeMode"):
            break
        # fps, not hasFrame: the bridge may already hold a fallback picture.
        if row.get("fps", 0) > 0 and row.get("state") == "running":
            first = first or time.monotonic()
            # Give a fade-in two seconds before judging the picture.
            if time.monotonic() - first >= 2:
                image = daemon.grab()
                if image and not is_flat(image):
                    break
        time.sleep(0.25)
    record["firstFrameSeconds"] = round(first - start, 1) if first else None
    record["hasFrame"] = image is not None
    if image is None:
        return
    record["blank"] = is_flat(image)
    for pause in (2, 3):  # a second chance for slow animation
        time.sleep(pause)
        later = daemon.grab()
        record["moving"] = bool(later) and differs(image, later)
        if later and record["blank"]:
            record["blank"] = is_flat(later)
        if record["moving"]:
            break
    row = daemon.row() or {}
    record.update(fps=round(row.get("fps", 0), 1), zeroCopy=row.get("zeroCopy"),
                  crashes=max(record.get("crashes", 0), row.get("crashes", 0)))
    if row.get("pid"):
        try:
            argv = pathlib.Path(f"/proc/{row['pid']}/cmdline").read_bytes().split(b"\0")
            record["setProperties"] = [a.decode() for before, a in zip(argv, argv[1:])
                                       if before == b"--set-property"]
        except OSError:
            pass


def sweep_item(daemon, item, logs):
    record = {"id": item["id"], "title": item.get("title", ""),
              "kind": "preset" if item.get("dependency") else item.get("type", "")}
    offset = daemon.log_path.stat().st_size
    since, pids = time.time(), set()
    try:
        watch(daemon, record, pids)
        daemon.rpc.call("wallpaper.stop", {"output": OUTPUT})
    except (OSError, RuntimeError) as error:
        record["daemonDied"] = True
        record["error"] = str(error)[:300]
    record["verdict"] = verdict(record)
    if record["verdict"] != "ok":
        with open(daemon.log_path, "rb") as log:
            log.seek(offset)
            text = log.read().decode(errors="replace")
        (logs / (record["id"].replace(":", "-") + ".log")).write_text(text)
        record["firstErrorLine"] = error_line(text) or error_line(record.get("error", ""))
    record["signals"] = core_signals(pids, since) if record.get("crashes") else []
    return record


def non_default(color):
    return "0.1 0.8 0.1" if color.startswith("0.8 ") else "0.8 0.1 0.1"


def property_pass(daemon, items, records, logs):
    good = {r["id"] for r in records if r["verdict"] == "ok"}
    scenes = [i for i in items if i.get("type") == "scene" and not i.get("dependency")
              and "schemecolor" in i.get("properties", {})]
    chosen = ([i for i in scenes if i["id"] == LAKE]
              + [i for i in scenes if i["id"] != LAKE and i["id"] in good])[:5]
    results = []
    for item in chosen:
        value = non_default(str(item["properties"]["schemecolor"].get("value", "")))
        daemon.rpc.call("wallpaper.setProperties", {"id": item["id"], "values": {"schemecolor": value}})
        result = sweep_item(daemon, item, logs)
        result["schemecolor"] = value
        results.append(result)
        daemon.rpc.call("wallpaper.setProperties", {"id": item["id"], "values": {"schemecolor": None}})
        print(f"property {item['id']}: {result['verdict']} {result.get('setProperties')}", flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=pathlib.Path, default=REPO / "build")
    parser.add_argument("--out", type=pathlib.Path, default=REPO / "tools/sweep/artifacts")
    parser.add_argument("--ids", help="comma separated Workshop ids instead of the whole library")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return

    logs = args.out / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    # Short on purpose: unix socket paths are limited to 107 bytes.
    root = pathlib.Path(tempfile.mkdtemp(prefix="ap-sweep-"))
    daemon = Daemon(args.build, root)
    records, properties = [], []

    def save():
        (args.out / "results.json").write_text(json.dumps(
            {"items": records, "properties": properties}, indent=1, ensure_ascii=False))
        (args.out / "table.md").write_text(table(records) + "\n")

    try:
        items = [i for i in daemon.rpc.call("catalog.list")
                 if str(i.get("root", "")).startswith(str(LIBRARY))]
        if args.ids:
            wanted = {"steam:" + i for i in args.ids.split(",")}
            items = [i for i in items if i["id"] in wanted]
        items.sort(key=lambda i: i["id"])
        for number, item in enumerate(items, 1):
            record = sweep_item(daemon, item, logs)
            records.append(record)
            save()
            print(f"{number}/{len(items)} {record['kind']} {record['id']} {record['verdict']} "
                  f"fps={record.get('fps')} zeroCopy={record.get('zeroCopy')} "
                  f"{record.get('firstErrorLine', '')[:120]}", flush=True)
            if record.get("daemonDied"):
                daemon.stop()
                daemon = Daemon(args.build, root)
        properties.extend(property_pass(daemon, items, records, logs))
        save()
    finally:
        daemon.stop()
        shutil.copy(daemon.log_path, args.out / "daemon.log")
        shutil.rmtree(root, ignore_errors=True)
    print(table(records))


if __name__ == "__main__":
    main()
