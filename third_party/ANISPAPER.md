# Vendored third-party components (AnisPaper)

## `linux-wallpaperengine`

Upstream: https://github.com/Almamu/linux-wallpaperengine
License: GPL-3.0 (see `linux-wallpaperengine/LICENSE`)

Used as the real rendering engine for Wallpaper Engine `type:"scene"`
wallpapers. It is **compiled as a static library (`wallpaperengine-core`)** and
linked only into `anis-paper-scene-engine`, the isolated offscreen child
process — never into Plasma.

Vendoring differences vs upstream (see `linux-wallpaperengine/CMakeLists.txt.orig`
for the original build script):

- Library-only build; the upstream standalone binary/`main.cpp` is not built.
- CEF/web wallpaper support removed (`WebBrowserContext` is a stub that throws
  if a web project is ever constructed; `CWallpaper` refuses `Web` types with a
  clear error). Web wallpapers keep using AnisPaper's Qt WebEngine renderer.
- Wayland/layer-shell drivers, tests and Catch2 excluded; only X11/GLFW is
  built to keep the offscreen hidden-window path.
- `DPMS/GLFWOpenGLDriver` registers itself through
  `__attribute__((constructor))`; the child must link the library with
  `-Wl,--whole-archive` (see top-level `CMakeLists.txt`).

AnisPaper patches applied on the vendored sources (all marked `AnisPaper:` in
code):

- `ApplicationContext.h`: added `settings.render.offscreen` flag.
- `GLFWWindowOutput.cpp`: skip `driver.showWindow()` when offscreen, so the
  GLFW window is created but never mapped (no floating window).
- `WallpaperApplication.{h,cpp}`: `getRenderContext()` and
  `setFrameCallback()` — invoked after every dispatched frame, used to read
  the wallpaper FBO and emit protocol frames.

- `GLFWOpenGLDriver.cpp`: the offscreen child asks GLFW for an EGL context
  (`GLFW_CONTEXT_CREATION_API`) so frames can be exported as dmabuf, retries
  with the native GLX context when that fails, and accepts GLEW's expected
  "no GLX display" result under EGL. `ANISPAPER_SCENE_NO_DMABUF=1` keeps GLX.
  The vendored `glfw` sources themselves are unchanged.

Fixes for Workshop scenes that failed (all marked `AnisPaper:` in code;
`tests/scene_failures_smoke.py` covers them with made-up projects). None had an
upstream fix as of upstream `a0ddce5` (2026-10-29):

- `CPass.cpp`: a texture that resolves to nothing (particle material without
  textures, bind to the composite of a layer that has none) no longer segfaults
  `setupTextureUniforms()`.
- `Data/JSON.{h,cpp}` `lenientJson()`, used by the scene, model, material,
  effect, particle and shader-annotation parsers: trailing commas, numbers with
  a leading zero (`[0,01]`) and keys missing their opening quote.
- `FileSystem/Adapters/Package.cpp`: package entries are found without regard
  to case; an exact match still wins.
- `ScriptEngine.cpp`: a property script that returns nothing keeps the authored
  value instead of writing null (black layers).
- `CObject.{h,cpp}`, `CScene.cpp`: a hidden group
  hides its children.
- `Object.h`, `ObjectParser.cpp`, `CImage.cpp`: a solid layer authored with
  `"size": "0 0"` draws nothing instead of filling the scene.
- `CPass.{h,cpp}`, `GLSLContext.cpp`, new `Shaders/ShaderLog.h`: one log line
  per failed shader; the full log and source only with `ANISPAPER_SCENE_DEBUG`.

Known gaps (not fixed):

- Property scripts (`color`, `origin`, `visible` and so on) never run:
  `queueScript()` looks for `update` on the promise `JS_Eval` returns for a
  module. Making them run also needs `createScriptProperties` registered as
  `JS_CFUNC_generic_magic`, a `JS_DupValue` of the borrowed `this_val` its
  `add*` methods return, global `Vec2`/`Vec3`/`Vec4` constructors and upstream
  `58a7f14`; further script errors remain after those. Scenes show the authored
  values instead (3265468347 is grey instead of its palette).
  A layer whose authored value is off screen stays there: 3440956853 (particle
  positions come from scripts) is black. The earlier null write happened to put
  such layers in a corner.
  For the same reason placeholders that scripts would move or hide show where
  the editor left them (2938612768 album art and bar).
- Perspective (3D) scenes are not supported; `wallpaper.apply` refuses them.
- Text: `CText.cpp` draws one glyph per byte, so non-ASCII text is garbled
  (3640636861, where most panel text is also missing).

## `glfw`

Upstream: https://github.com/glfw/glfw (3.4 branch), zlib.
Vendored because the host lacked the system glfw package and sudo-based AUR
installation was not available; it is built X11-only as a static library.
