// The KWin script packaging/kwin/anispaper-fullscreen on a fake workspace:
// what it reports, and that a restarted daemon learns the state again.
"use strict";
const fs = require("fs");
const path = require("path");
const vm = require("vm");
const assert = require("assert");

function signal() {
  const slots = [];
  return Object.assign((...args) => slots.forEach((slot) => slot(...args)), {
    connect: (slot) => slots.push(slot),
  });
}

function makeWindow(output, state = {}) {
  return Object.assign({
    normalWindow: true, minimized: false, skipTaskbar: false, opacity: 1,
    onAllDesktops: true, desktops: [], fullScreen: false, maximizeMode: 0,
    output: { name: output },
    fullScreenChanged: signal(), maximizedChanged: signal(), minimizedChanged: signal(),
    outputChanged: signal(), desktopsChanged: signal(), opacityChanged: signal(), closed: signal(),
  }, state);
}

const windows = [];
const workspace = {
  windowList: () => windows.slice(),
  currentDesktop: {},
  windowAdded: signal(), windowRemoved: signal(), windowActivated: signal(),
  screensChanged: signal(), currentDesktopChanged: signal(),
  cursorPos: { x: 0, y: 0 }, cursorPosChanged: signal(),
  // Two 120 % screens side by side, in KWin's logical pixels.
  screenAt: (p) => [{ name: "DP-1", geometry: { x: 0, y: 0, width: 2134, height: 1200 } },
                    { name: "DP-2", geometry: { x: 2134, y: 0, width: 2134, height: 1200 } }]
    .find((o) => p.x >= o.geometry.x && p.x < o.geometry.x + o.geometry.width),
};
const calls = [];
const covered = () => calls.filter((c) => c[3] === "setCoveredOutputs").map((c) => c[4].join(","));

const video = makeWindow("DP-1", { fullScreen: true });
windows.push(video, makeWindow("DP-2"));
const source = fs.readFileSync(
  path.join(__dirname, "../packaging/kwin/anispaper-fullscreen/contents/code/main.js"), "utf8");
vm.runInNewContext(source, {
  workspace, console: { info() {} }, Map,
  callDBus: (...args) => calls.push(args),
});
assert.deepStrictEqual(covered(), ["DP-1"], "reports at load");

// A fullscreen window that closes without leaving fullscreen first.
windows.splice(windows.indexOf(video), 1);
workspace.windowRemoved(video);
assert.deepStrictEqual(covered().at(-1), "", "a closed fullscreen window uncovers its output");

// The daemon restarts while a window is fullscreen: it starts with nothing
// covered and the script's state has not changed.  The next focus change
// must tell it again.
const game = makeWindow("DP-2", { fullScreen: true });
windows.push(game);
workspace.windowAdded(game);
assert.deepStrictEqual(covered().at(-1), "DP-2");
const before = calls.length;
workspace.windowActivated(game);
assert.ok(calls.length > before, "a focus change re-sends the state for a restarted daemon");
assert.deepStrictEqual(covered().at(-1), "DP-2");

// The cursor goes out as a share of the screen it is on.
workspace.cursorPos = { x: 2134 + 1067, y: 300 };
workspace.cursorPosChanged();
assert.deepStrictEqual(calls.at(-1).slice(3), ["pointerAt", "DP-2", 0.5, 0.25]);
const sent = calls.length;
workspace.cursorPosChanged();
assert.strictEqual(calls.length, sent, "at most ~60 cursor reports a second");

console.log("kwin_fullscreen: OK");
