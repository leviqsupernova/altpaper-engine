# Vendored third-party components (Altpaper Engine)

## `linux-wallpaperengine`

Upstream: https://github.com/Almamu/linux-wallpaperengine
License: GPL-3.0 (see `linux-wallpaperengine/LICENSE`)

Used as the real rendering engine for Wallpaper Engine `type:"scene"`
wallpapers. It is **compiled as a static library (`wallpaperengine-core`)** and
linked only into `altpaper-scene-engine`, the isolated offscreen child
process — never into Plasma.

Vendoring differences vs upstream (see `linux-wallpaperengine/CMakeLists.txt.orig`
for the original build script):

- Library-only build; the upstream standalone binary/`main.cpp` is not built.
- CEF/web wallpaper support removed (`WebBrowserContext` is a stub that throws
  if a web project is ever constructed; `CWallpaper` refuses `Web` types with a
  clear error). Web wallpapers keep using Altpaper Engine's Qt WebEngine renderer.
- Wayland/layer-shell drivers, tests and Catch2 excluded; only X11/GLFW is
  built to keep the offscreen hidden-window path.
- `DPMS/GLFWOpenGLDriver` registers itself through
  `__attribute__((constructor))`; the child must link the library with
  `-Wl,--whole-archive` (see top-level `CMakeLists.txt`).

Altpaper Engine patches applied on the vendored sources (all marked `Altpaper Engine:` in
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
  "no GLX display" result under EGL. `ALTPAPER_SCENE_NO_DMABUF=1` keeps GLX.
  The vendored `glfw` sources themselves are unchanged.

Fixes for Workshop scenes that failed (all marked `Altpaper Engine:` in code;
`tests/scene_failures_smoke.py` covers them with made-up projects). None had an
upstream fix as of upstream `a0ddce5` (2026-10-29):

- `CPass.cpp`: a texture that resolves to nothing (particle material without
  textures, bind to the composite of a layer that has none) no longer segfaults
  `setupTextureUniforms()`.
- `Data/JSON.{h,cpp}` `lenientJson()`, used by the scene, model, material,
  effect, particle and shader-annotation parsers and, in
  `WallpaperApplication.cpp`, for `project.json`: trailing commas, numbers with
  a leading zero (`[0,01]`), keys missing their opening quote and comments.
  Nesting deeper than 512 levels is refused (nlohmann copies recursively and
  overflowed the stack).
- `FileSystem/Adapters/Package.cpp`: package entries are found without regard
  to case; an exact match still wins.
- `ScriptEngine.cpp`: a property script that returns nothing keeps the authored
  value instead of writing null (black layers).
- `CObject.{h,cpp}`, `CScene.cpp`: a hidden group
  hides its children.
- `Object.h`, `ObjectParser.cpp`, `CImage.cpp`: a solid layer authored with
  `"size": "0 0"` draws nothing instead of filling the scene.
- `CPass.{h,cpp}`, `GLSLContext.cpp`, new `Shaders/ShaderLog.h`: one log line
  per failed shader; the full log and source only with `ALTPAPER_SCENE_DEBUG`.
- `GLSLContext.cpp`: a fragment shader that fails is retried with `.xy` on bare
  `varying vec4` names, the cut HLSL makes by itself. A shader that compiles is
  never rewritten.
- `CText.cpp`: text is decoded as UTF-8.

Hidden layers and effects (no media player: wallpapers hide their player parts
and show a default cover):

- `CFBO.h`, `FBOProvider.cpp`, `CImage.{h,cpp}`: a hidden layer whose composite
  is sampled is drawn into it, alpha included, replacing the last frame, and its
  result ends in the `_a` composite; a hidden composition layer covers its own
  rectangle, not the frame's size.
- `CImage.{h,cpp}`: effects a script can show get their passes at load, and the
  chain is wired again when visibility changes.
- `CImage.{h,cpp}`, `CPass.cpp`: the layer's opacity is part of `g_Color4`, the
  only opacity solid layers read (a black mask at 0 was drawn solid). It counts
  once, in the pass of the layer's own material.

Property scripts (they never ran: `JS_Eval` returns a promise for a module, and
upstream still does the same):

- `Scripting/ScriptEngine.{h,cpp}`: scripts run from the module namespace,
  results are applied only when they fit the property's type, a 200 ms interrupt
  budget shared by a frame's scripts and timers (three overruns drop the script
  or timer; time spent in a result's getters counts), a 256 MiB memory limit,
  one log line per failing script, `engine.canvasSize`,
  `screenResolution` and `isScreensaver`.
- `Scripting/ScriptPropertiesObject.cpp`, `ScriptableObject.cpp`,
  `EngineObject.cpp`, `Adapters/`: `createScriptProperties`, vector
  constructors and methods, timers, and values owned by the script objects that
  hold them (no use-after-free at shutdown). `engineInstances` was never filled,
  so every `setTimeout` and `setInterval` call failed. At most 1000 timers. A timer's overrun counts
  against the script that set it, and a dropped script's timers go with it.
- `Scripting/SceneObject.cpp`: `getLayer` of a name it cannot give returns
  `undefined` and logs the name, instead of throwing nothing.
- `Scripting/Modules/`: `WEMath` and `WEColor` exports are set when the module
  initialises; before, every one was undefined.
- `CScene.cpp`: scripts on groups run. `CParticle.{h,cpp}`: a moved origin moves
  the emitter, and a scripted `colorn` override recolours new particles.
- `CImage.cpp`, `ScriptEngine.{h,cpp}`: scripts on effect visibility and effect
  constants run, with `thisObject`; scripts hear the media state once at start,
  player or not, and `MediaPlaybackEvent` exists.
- `ScriptableObject.{h,cpp}`, `Adapters/ScriptableObjectAdapter.cpp`:
  `thisLayer.visible` can be written.
- `Modules/ColorModule.cpp`: hues run from 0 to 1, as Wallpaper Engine's do.
- `DynamicValueParser.cpp`: only numbers make a vector, so `"0, 0, 0"` and names
  with spaces stay text.

What scripts can and cannot do: `docs/known-issues.md`.

Stopping a scene with video textures (`video-textures` in
`tests/scene_failures_smoke.py`): nothing draws once the loop ends, and mpv's
video thread waits 200 ms for each queued frame. Each player was torn down in
turn, so four videos took 0.8 s, over the daemon's kill guard.

- `WallpaperApplication.cpp`: `cleanup()` pauses every player first, so the
  waits run out together.
- `VideoPlayback/MPV/GLPlayer.cpp`: `stop()` drops the queued frame.

Sound at shutdown (`tests/scene_audio_stop_test.py`):

- `WallpaperApplication.cpp`: no `SDL_Quit()` before the scenes are freed. SDL is
  SDL3 underneath, where `SDL_WaitThread` returns at once after it, so a stream's
  reader thread outlived the stream and the engine segfaulted.
- `AudioStream.{h,cpp}`: the audio callback no longer waits for a packet. Nothing
  woke it after a sound's end or a stop, and closing the device hung. The
  destructor no longer waits on an unlocked mutex.
- `SDLAudioDriver.cpp`: `removeStream` takes the callback's lock.
- `AudioStream.cpp`: the reader no longer resets the decoder at a file's end while
  the callback decodes with it; a rejected packet is dropped.
- `AudioStream.cpp`: the resample buffer is sized for the device's channels. A
  mono sound overflowed the heap.
- `Render/Objects/CSound.cpp`: a file that fails to load is skipped, so the
  sound's other files are still removed at shutdown.

More of it (`tests/scene_audio_attack.py`):

- `AudioStream.cpp`: `resampleAudio` returns what it copied. It returned the whole
  frame's size, and the callback then read past its 288000-byte buffer: an 8 kHz
  FLAC with 16384-sample frames crashed (also 8 kHz on a 5.1 device). The rest of
  such a frame is dropped.
- `AudioStream.cpp`: packets still queued when a stream is freed are freed, and so
  are the queue's mutex and condition. A packet the queue could not take freed the
  reader's own packet instead of the clone.
- `src/scene_engine/main.cpp`: a stop, SIGTERM or the end of stdin before the first
  frame leaves at once (`_exit(0)`): loading never looks at `keepRunning`, and a
  large scene loads for longer than the daemon waits. The end of stdin also stops
  a running engine: an engine whose daemon was killed played on for good.
- `ApplicationState.h`, `AudioStream.h`: the stop flag, volume, sound on/off, the
  packet queue's counters and the repeat flag are atomic. Several threads use
  them (ThreadSanitizer).
- `src/scene_engine/main.cpp`: a changed frame rate reaches the engine's settings
  on the render thread, and a changed volume no longer rewrites them: muting while
  a scene loaded left its sounds unloaded for good.
- `WallpaperApplication.cpp`: `g_TimeScale` multiplies the scene clock (`g_Time`).
  `src/scene_engine/main.cpp` sets it from `--speed` (0.1 to 4). Sound is not scaled.

Known gaps (not fixed):

- Perspective (3D) scenes are not supported; `wallpaper.apply` refuses them.
- Most panel text of 3640636861 is missing (text-layer script sandbox).

## `glfw`

Upstream: https://github.com/glfw/glfw (3.4 branch), zlib.
Vendored because the host lacked the system glfw package and sudo-based AUR
installation was not available; it is built X11-only as a static library.
