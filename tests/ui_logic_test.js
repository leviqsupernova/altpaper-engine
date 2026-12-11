// Pure page logic (src/ui/web/logic.js): labels, option conditions, colours,
// picture placement.
"use strict";
const assert = require("node:assert/strict");
const path = require("node:path");
const L = require(path.join(__dirname, "../src/ui/web/logic.js"));

// Labels become plain text.
assert.equal(L.plain('<h5><B>Cycle <font color="#FCD53F">09:00 / 18:00'), "Cycle 09:00 / 18:00");
assert.equal(L.plain("a<br>b &amp; c &lt;d&gt; &#39;e&#x27;&nbsp;f"), "a b & c <d> 'e' f");
assert.equal(L.plain("1 < 2 > 0"), "1 < 2 > 0");
assert.equal(L.plain('<img src=x onerror="a()">x'), "x");
assert.equal(L.plain(undefined), "");
assert.deepEqual(L.label('Cursor Ripple / <font color="#CD5C5C">Heavy effect!'),
                 { name: "Cursor Ripple", note: "Heavy effect!" });
assert.deepEqual(L.label("Alpha"), { name: "Alpha", note: "" });
assert.deepEqual(L.label("ui_browse_properties_scheme_color"), { name: "Scheme color", note: "" });

// A service error code in front of a message is not shown.
assert.equal(L.message("INVALID_WALLPAPER: This wallpaper is a 3D scene, which is not supported yet"),
             "This wallpaper is a 3D scene, which is not supported yet");
assert.equal(L.message("safe mode active"), "safe mode active");
assert.equal(L.message("Plasma activation failed: INVALID_WALLPAPER: x"), "Plasma activation failed: INVALID_WALLPAPER: x");
assert.equal(L.message("HTTP: 404"), "HTTP: 404");

// Conditions: name.value == 1, name.value, !, &&, ||, comparisons, brackets.
const values = { mode: "1", on: true, off: false, size: 2.5, name: "abc", zero: 0 };
const shown = (condition) => L.visible(condition, values);
assert.equal(shown("mode.value == 1"), true);
assert.equal(shown("mode.value == 2"), false);
assert.equal(shown("mode.value != 2"), true);
assert.equal(shown("mode.value >= 1"), true);
assert.equal(shown("size.value < 2"), false);
assert.equal(shown("on.value"), true);
assert.equal(shown("off.value"), false);
assert.equal(shown("!off.value"), true);
assert.equal(shown("on.value && off.value"), false);
assert.equal(shown("off.value || mode.value == 1"), true);
assert.equal(shown("on.value == true && (off.value == false || zero.value)"), true);
assert.equal(shown("mode.value == 2 || mode.value == 5"), false);
assert.equal(shown("name.value == 'abc'"), true);
assert.equal(shown('name.value === "abd"'), false);
assert.equal(shown("size.value > -1"), true);
assert.equal(shown("!(on.value && size.value <= 2.5)"), false);
// Anything it cannot parse or resolve shows the row.
for (const bad of ["", undefined, "mode.value ==", "alert(1)", "constructor.value",
                   "unknown.value == 1", "mode.value + 1", "off.value )", "off.value; x=1",
                   "(".repeat(5000)])
  assert.equal(shown(bad), true, String(bad).slice(0, 40));

// Wallpaper Engine colours are "r g b" in 0..1.
assert.equal(L.toHex("0 0.5 1"), "#0080ff");
assert.equal(L.toHex("junk"), "#000000");
assert.equal(L.fromHex("#0080ff"), "0 0.501961 1");

// Rows: sorted by order, sections from group entries, notes from text entries.
const properties = {
  b: { type: "slider", text: "B", order: 3, min: 0, max: 1, step: 0.1, value: 0.5 },
  g: { type: "group", text: "<b>Gradient</b>", order: 2 },
  a: { type: "bool", text: "A", order: 1, value: true },
  n: { type: "text", text: "Read me", order: 4 },
  u: { text: "Untyped", order: 5 },
  s: { type: "usershortcut", text: "S", order: 6, value: "" },
  c: { type: "combo", text: "C", order: 7, value: "2",
       options: [{ label: "<i>One</i>", value: "1" }, { label: "Two", value: "2" }] },
  t: { type: "scenetexture", text: "T", order: 8, value: "" },
};
const sections = L.sections(properties, { a: false, b: 0.5, c: "2" });
assert.deepEqual(sections.map((s) => s.title), ["From the author", "Gradient"]);
assert.deepEqual(sections[0].rows.map((r) => r.key), ["a"]);
assert.deepEqual(sections[1].rows.map((r) => r.key), ["b", "n", "u", "c", "t"]);
assert.deepEqual(sections[1].rows.map((r) => r.type),
                 ["slider", "note", "note", "combo", "scenetexture"]);
assert.equal(sections[0].rows[0].changed, true);   // true against an author's false
assert.equal(sections[1].rows[0].changed, false);
assert.equal(sections[1].rows[3].options[0].label, "One");
assert.equal(L.same("0 0 0", "0.0 0 0"), true);
assert.equal(L.same(1, "1"), true);
assert.equal(L.same(true, false), false);

// Resolution tags and the picture rectangle on a screen.
assert.deepEqual(L.size("Ultrawide 3440 x 1440"), [3440, 1440]);
assert.equal(L.size("Dynamic resolution"), null);
const frame = { x: 0, y: 0, w: 100, h: 100 };
const fill = L.place(frame, [200, 100], { fit: "fill", ox: 1, oy: 0 }, 1);
assert.deepEqual([fill.w, fill.h, fill.x, fill.sx, fill.sy], [200, 100, -100, true, false]);
const fit = L.place(frame, [200, 100], { fit: "fit", ox: 0, oy: -1 }, 1);
assert.deepEqual([fit.w, fit.h, fit.y], [100, 50, 0]);
const centre = L.place(frame, [200, 100], { fit: "centre", ox: 0, oy: 0 }, 0.25);
assert.deepEqual([centre.w, centre.h], [50, 25]);
const stretch = L.place(frame, [200, 100], { fit: "stretch", ox: 0, oy: 0 }, 1);
assert.deepEqual([stretch.w, stretch.h, stretch.sx], [100, 100, false]);
// Zoom makes a picture that fits exactly movable; junk zoom is 1, over 4 is 4.
const zoomed = L.place(frame, [100, 100], { fit: "fill", ox: -1, oy: 0, zoom: 2 }, 1);
assert.deepEqual([zoomed.w, zoomed.x, zoomed.y, zoomed.sx, zoomed.sy], [200, 0, -50, true, true]);
assert.equal(L.place(frame, [100, 100], { fit: "fill", zoom: "x" }, 1).w, 100);
assert.equal(L.place(frame, [100, 100], { fit: "fill", zoom: 9 }, 1).w, 400);

// A web page has no size of its own: it is drawn at the largest frame it feeds,
// shrunk into 3840x2160, so placement moves it only where a frame differs.
assert.deepEqual(L.webPicture([[2560, 1440]]), { size: [2560, 1440], fixed: true });
assert.deepEqual(L.webPicture([[2560, 1440], [2560, 1440]]), { size: [2560, 1440], fixed: true });
assert.deepEqual(L.webPicture([[1080, 1920], [2560, 1440]]), { size: [2560, 1440], fixed: false });
assert.deepEqual(L.webPicture([[7680, 1440]]), { size: [3840, 720], fixed: false });
// A page of a fixed size can be placed unless it is exactly the screen.
assert.deepEqual(L.webPicture([[2560, 1440]], [1280, 720]), { size: [1280, 720], fixed: false });
assert.deepEqual(L.webPicture([[1280, 720]], [1280, 720]), { size: [1280, 720], fixed: true });

console.log("ui_logic_test: ok");

// Library rail: counts per type, and only the resolutions and tags in the library.
const groups = [
  { category: "Type", tags: ["Scene", "Video", "Web"] },
  { category: "Genre", tags: ["Anime", "Nature", "Retro"] },
  { category: "Resolution", tags: ["1920 x 1080", "3840 x 2160"] },
  { category: "Category", tags: ["Wallpaper", "Preset"] },
];
const facets = L.facets([
  { type: "web", resolution: "3840 x 2160", tags: ["Web", "retro", "3840 x 2160", "Everyone", "Wallpaper"] },
  { type: "scene", resolution: "", tags: ["Anime", "zeta tag", "Mature"] },
  { type: "scene", resolution: "1920 x 1080", tags: ["Anime", "1920 x 1080", "Scene"] },
  { type: "video", resolution: "3840 x 2160", tags: [] },
], groups);
assert.deepEqual(facets.types, [["scene", 2], ["video", 1], ["web", 1]]);
// Largest group first, whatever Steam's own order says.
assert.deepEqual(facets.resolutions, ["3840 x 2160", "1920 x 1080"]);
assert.deepEqual(facets.tags, ["Anime", "retro", "zeta tag"]);
console.log("ui_logic_test: facets ok");

// Nothing from the daemon or Steam may reach the page as markup or code.
const fs = require("node:fs");
for (const file of ["bridge.js", "logic.js"]) {
  const source = fs.readFileSync(path.join(__dirname, "../src/ui/web", file), "utf8");
  assert.doesNotMatch(source, /innerHTML|outerHTML|insertAdjacentHTML|document\.write|\beval\(|new Function/, file);
}
console.log("ui_logic_test: no HTML sinks");

// A 150% screen on the left reports less logical room than its pixels take.
const scaled = L.apart([{ name: "B", x: 2560, y: 0, w: 1920, h: 1080 }, { name: "A", x: 0, y: 0, w: 3840, h: 2160 }]);
assert.deepEqual(scaled.map((s) => [s.name, s.x]), [["B", 3840], ["A", 0]]);
// Screens that do not cover each other stay where they are.
assert.equal(L.apart([{ x: 0, y: 0, w: 1920, h: 1080 }, { x: 0, y: 1080, w: 1920, h: 1080 }])[1].y, 1080);
console.log("ui_logic_test: apart ok");

// Break tests: what the page gets from real wallpapers and from a confused daemon.
// "!" binds tighter than a comparison, as in Wallpaper Engine's own JavaScript.
assert.equal(L.visible("!a.value == 1", { a: 2 }), false);  // (!2) == 1
assert.equal(L.visible("!a.value == 0", { a: 2 }), true);   // (!2) == 0
assert.equal(L.visible("!a.value", { a: 0 }), true);
// Real conditions from Workshop wallpapers.
const library = { colorful: false, more_colors: true, rgbaudiomode: false, clockenabled: "aest",
                  backgroundSource: "", slideshowUseTransitions: true, halocolormode: "rgb" };
for (const [condition, expected] of [
  ["more_colors.value && !colorful.value", true],
  ['rgbaudiomode.value == false && clockenabled.value!=="off"', true],
  ['clockenabled.value== "aest" || clockenabled.value== "greco"', true],
  ['halocolormode.value=="fixed"', false],
  ["( backgroundSource.value == '' || backgroundSource.value == 'slideshow' ) && slideshowUseTransitions.value", true],
  ["clockenabled.value == greco || aest", true],  // names that are not properties: shown
])
  assert.equal(L.visible(condition, library), expected, condition);
// A quoted ">" inside an attribute is not the end of the tag.
assert.equal(L.plain("<a href='>'>Link</a> text"), "Link text");
assert.equal(L.plain('<font color=">">Red'), "Red");
// Placement: offsets outside -1..1 are clamped, NaN is centred, empty sizes are unknown.
const out = L.place(frame, [200, 100], { fit: "fill", ox: 5, oy: -7 }, 1);
assert.equal(out.x, -100);
const nan = L.place(frame, [200, 100], { fit: "fill", ox: NaN, oy: "junk" }, 1);
assert.deepEqual([nan.x, nan.y], [-50, 0]);
assert.equal(L.size("0 x 1080"), null);
// Group titles get the same localisation-key clean-up as option names.
assert.deepEqual(L.sections({ g: { type: "group", text: "ui_browse_properties_scheme_color", order: 1 },
                              b: { type: "bool", value: true, order: 2 } }, {}).map((s) => s.title), ["Scheme color"]);
console.log("ui_logic_test: break tests ok");
