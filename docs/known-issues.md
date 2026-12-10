# Known issues (user-facing)

Updated 2026-12-10. This is the honest list — check here before filing a bug.

- **Supported types: Scene, Video and Web.** Web wallpapers run on the desktop,
  through shared GPU buffers where XWayland is available
  ([zero-copy.md](zero-copy.md)). Without an X display they take the slower
  shared-memory path, from a canvas readback that can miss parts of the page.
  Application wallpapers are not supported.
- **Web placement.** Fill, Fit, Stretch, Centre and position act only on pages of
  a fixed size, and telling those apart needs XWayland
  ([layout.md](layout.md)).
- **Still web pages on older AMD GPUs** (radeonsi before GFX9): a page that
  repaints itself without animation, such as a clock, can show the old picture
  ([zero-copy.md](zero-copy.md)).
- **Web audio limits.** A web wallpaper that listens gets the default output's
  sound (never a microphone) as 64 bands per channel from 43 Hz to 5.5 kHz, as
  scene wallpapers do; higher notes are not shown. Muting the wallpaper does
  not stop it listening, pausing does. After the sound server restarts, pause
  and resume the wallpaper. Without PulseAudio it hears silence.
- **A web wallpaper that listens goes offline.** So that what it hears cannot
  leave the machine, its process loses the network from the first sound until
  the wallpaper is stopped or restarted: no new internet connection, open ones
  are cut and no host name is looked up. The sound starts once the page has
  loaded and has asked the network for nothing new for 3 seconds (20 seconds
  after load at the latest), so it can fetch its libraries first; anything it asks the
  network for later (weather, a clock service, a file loaded on demand) fails.
  Pages keep nothing across restarts. A web wallpaper has no desktop bus, so
  it does not appear in the media controls. All this relies on QtWebEngine
  doing its networking inside the web process (the web child test checks it;
  run it after a Qt upgrade). What this does not cover: what the page draws and
  plays is seen and heard like anything on screen, and local services reached
  over Unix sockets (the sound server, the display) stay connected; a web page
  has no way to address them itself. Sound is only delivered on x86_64
  and aarch64. While it listens the audio output does not go to sleep, even
  in silence. A page whose load never finishes (a remote file that does not
  answer) gets no sound, and a sound server or X display reached over TCP
  rather than a local socket is cut off with the rest.
- **One wallpaper per output, shared across Activities.** Two Activities using
  AnisPaper Frame on the same screen show the same stream. Per-Activity
  wallpapers are tracked as issue #4.
- **Pause rules.** A screen pauses under a fullscreen window
  (`pauseOnFullscreen`, on by default) or a maximised one (`pauseOnMaximized`,
  off by default); both need Wayland and the `anispaper-fullscreen` KWin script
  enabled (System Settings → Window Management → KWin Scripts). A screen that is
  off and a locked session always pause.
- **Gaming Mode pauses every screen.** In `auto` it looks for Steam, Proton and
  blacklisted processes, so it cannot tell which screen the game is on.
- **Video memory growth (open, not rechecked).** Long video sessions grow ~tens of MiB/h in
  the isolated child (points at libmpv/OpenGL retention, not the SHM bridge).
  No periodic-restart workaround: it would flicker. Details in the dev notes
  below (P1).
- **Some Workshop wallpapers don't work.** See the sweep list below.

## Workshop sweep, 2026-12-10 (AMD RX 570, 1920×1080)

The 128 scene and preset items, run with `tools/sweep/sweep.py`:

| Build | ok | static | blank | crashed | unsupported |
|---|---|---|---|---|---|
| before the scene fixes | 109 | 8 | 1 | 9 | 1 |
| after them | 117 | 7 | 1 | 0 | 3 |

The sweep only tells moving from still, so each item's frame was also compared
with one from the build before the fixes. When a wallpaper does not start, its
card and the side panel show the service's error; Stop it on the screen row or
pick another.

### Still not right

| Item | What happens |
|---|---|
| 2816616905, 3589454154, 3662790108 | 3D (perspective) scenes are not supported; `wallpaper.apply` refuses them. Before, the engine crashed and the still preview showed. |
| 3031554287 | No longer crashes, but looks worse than the still preview it used to fall back to. |
| 3640636861 | Most panel text is missing: text-layer scripts run in a sandbox without `engine.registerAudioBuffers`. |
| 3649523845 | A faint box and handle line sit bottom right. The author set the box to show; Wallpaper Engine would fade the handle until the mouse is near (`getParent` is missing). |
| 2916644233 | The colours cycle, as authored (`shift_hue`, about 20 s a turn); before the fixes the effect's annotation did not parse and it stayed purple. The preview's cat shows in neither build. |
| 2848892756, 2911866381 | The clouds are faint: their authors set 21% and 10% opacity, which earlier builds ignored and drew at full strength. |
| 3332748776 | A tiny black day label, drawn as before, hardly shows on the now dark lower half. |
| 2640587477 | Web preset, still in the sweep with or without the scene fixes. |

### Property scripts

Work: `init` and `update` returning a number, boolean, text or vector;
`createScriptProperties` (declared defaults and per-layer overrides);
`Vec2`, `Vec3`, `Vec4` and their methods; `WEMath`, `WEColor`; `engine`
`frametime`, `runtime`, `timeOfDay`, `canvasSize`, `screenResolution`,
`isScreensaver`, `setTimeout`, `setInterval`, `AUDIO_RESOLUTION_*`;
`thisScene.getLayer`; `shared`; `input.cursorWorldPosition`; writing
`thisLayer.visible` and `thisObject.visible`; scripts on effect visibility,
effect constants and a particle's `colorn` override; media events (without a
player they report "stopped, no artwork" once). A call that runs
over 200 ms is interrupted; after three such calls the script or timer is not
run again, and a timer's overrun also counts against the script that set it.
A timer left without any of the frame's time still gets 5 ms, so a healthy one
is not blamed for the others; after 200 ms more, the rest wait for the next
frame. `thisScene.getLayer` returns `undefined` for a
name it cannot give (no such layer, a sound, or a layer not built yet when a
module body asks) and logs the name once (the first 16 names). Wallpaper Engine
does not document the missing case. All scripts and timers of a frame share those 200 ms, so many runaway
ones are given up on within three frames. Scripts get 256 MiB of memory and at
most 1000 timers. A failing script logs one line.
`tests/scene_attack_test.py` and `tests/scene_daemon_attack.py` try to break this
with made-up projects.

Missing:

- `engine.registerAudioBuffers`.
- Setting any `thisLayer` or `thisObject` property but `visible`, `getParent`
  and most other layer methods.
- Cursor and `applyUserProperties` events.
- Scripts on particle instance overrides other than `colorn`.
- A layer's scripted colour and alpha reach the GPU only in shaders that read
  `g_Color4` (solid layers); `CPass.cpp` copies the others once at setup.
- Text-layer scripts only get `engine.frametime` and `time`, and no imports.

### Still on purpose (false alarms)

- 1748506393 and its presets 1750806675, 1785721930 (web fluid): move only on
  sound or mouse; `idle_random_splats` is false.
- 3037758745 (iPod): media player, waits for a playing track.
- 3175288461 (Windows 98 desktop): still background, windows open on click.
- 3725344451: the dot effect draws nothing without the mouse
  (`Default Circle Size` -1, `Map Influence` 0).

Also `static`, not counted above: 2640587477 (preset of the web audio visualiser
793573691) turns the idle animation off, so it is still while nothing plays.
Since the sweep, web pages hear the system's sound, so it moves with music, and
"Animate when Silent" can be switched on in its options.

### Also seen

Placement was checked on two virtual screens. Video wallpapers obey Fill, Fit,
Stretch, Centre and position, and so do web pages of a fixed size
([layout.md](layout.md)). Other web pages are drawn at the screen's size, so those
have nothing to change and the Screens sheet disables them, except in "Same on
all" across screens of different sizes.

For a paused video, `preview.frame` can return a frame a moment older or newer
than the one the desktop shows. The placement is the same. Cause not looked into.

The scene engine can segfault or deadlock while stopping, in the SDL audio
thread (`Audio/AudioStream.cpp:11`). Rare: the segfault turned up twice in about
300 starts. The daemon kills an engine
that has not exited about 1.6 s after being asked to; if the daemon itself dies
at that moment, the stuck engine is left behind. A second segfault, once in
about 400 stops, is a stop signal arriving while the engine already exits
(`WallpaperApplication::signal` writes to the log after it is gone).

---

## Dev notes (chronological, Spanish/English mixed)

## 2026-09-30 — escena estática tras login temprano (corregido)

Al volver de SMITE 2, Gaming Mode ya estaba desactivado pero HDMI-A-1 seguía
en fallback estático con tres fallos: `scene renderer requires the current
session DISPLAY`. El journal mostraba que el wrapper había ejecutado el daemon
durante el login sin `DISPLAY`, y el proceso conservó ese entorno incompleto.
Importar el entorno gráfico y reiniciar el servicio recuperó las dos salidas,
con los mismos wallpapers, 1920×1080 y cero crashes.

El wrapper ahora espera brevemente la importación de variables de la misma
sesión. El adaptador Scene también consulta el entorno actualizado por D-Bus
para importaciones posteriores, sin reemplazar un display explícito ni aceptar
otra sesión. La ausencia de `DISPLAY` se reintenta como `waiting-session`, sin
convertirse en safe mode. Los crashes reales conservan su cuota 1/3/9 s.
Boot restore deja pendiente una salida sin tamaño físico anunciado. Esto no
detecta un modo temporal válido, como 640×480, que cambie después del arranque.

Regresión: bus privado con manager ficticio, demora de más de 20 s, rechazo de
otra sesión, display distinto de `:0`, cookie con espacios, recuperación y tres
crashes reales; wrapper probado con importación tardía, Wayland sin XWayland,
X11 con un socket Wayland viejo y sockets ambiguos. El reinicio completo de la
PC debe comprobarse en el próximo login normal.

## F4 — 2026-08-09 (resuelto en F8)

- **Issue**: `libwallpaperengine` no está instalada en esta sesión (`pkg-config
  wallpaperengine` no existe y no se encontró una biblioteca del motor en las
  rutas del probe F0).
- **Impact**: los wallpapers `scene` no tienen render nativo ni soporte para
  extraer `scene.pkg`; se presentan mediante su `preview.jpg` (o el fallback
  instalado si falta) y permanecen debajo de Plasma a través del bridge SHM.
- **Comportamiento actual**: `status.get` expone `renderer="scene-static"`,
  `sceneNativeSupported=false` y el badge `scene sin soporte nativo`; no se
  intenta cargar una ABI de libwallpaperengine desconocida.
- **Fix futuro**: integrar una versión comprobada de libwallpaperengine con un
  contexto offscreen aislado y entonces añadir el manejo de `scene.pkg`.
- **Dependencia pendiente (no instalada automáticamente)**:
  `yay -S linux-wallpaperengine-git`; después reconstruir con
  `cmake -S . -B build -DENABLE_SCENE=ON && cmake --build build`.

## F8 — 2026-08-09 — RESUELTO: scenes animados

- **Estado**: ✅ RESUELTO. Los wallpapers `type:"scene"` se renderizan
  animados mediante el motor `almamu/linux-wallpaperengine` vendorizado en
  `third_party/linux-wallpaperengine` (ver `third_party/ANISPAPER.md` y
  `docs/scene-renderer.md`).
- **Backend**: proceso hijo aislado `anis-paper-scene-engine` (ventana GLFW
  X11 oculta, nunca mapeada; el motor renderiza a su FBO interno y leemos
  píxeles RGBA). La ruta normal usa `SceneTransport` SHM de triple buffer
  hacia el daemon y luego el bridge SHM; JPEG/base64 queda sólo como fallback
  de transporte. `plasmashell` sigue siendo un display pasivo.
- **Validación**: renderer/SM/pantalla con hashes de píxeles cambiantes;
  3 capturas Spectacle con diff de crops (56.8%/31.8% píxeles cambiantes)
  en `artifacts/scene-animation-proof/`.
- **Notas conocidas**: el coste exacto extremo a extremo depende de la escena
  y del output; hay que medirlo por output antes de cambiar de nuevo la ruta
  SHM. Escena con soporte requerido: `wallpaper_engine/assets` de Steam
  (autodetectado) o `ANISPAPER_WE_ASSETS`.

## F9 — 2026-08-11 — contenido Workshop inválido

- **Estado**: la pasada completa del daemon sobre los 312 items `scene`
  físicos terminó con **306 nativos, 6 fallbacks y 0 crashes**. Los fallbacks
  son seguros y muestran la imagen estática disponible; no activan modo
  seguro.
- **Proyectos sin `scene.json`**: `steam:2461209923`, `steam:2721071666`,
  `steam:2859799851`, `steam:3105530285` y `steam:3658118263`.
- **Proyecto con manifiesto vacío**: `steam:3439763465` (error JSON de entrada
  vacía).
- **Acción necesaria**: verificar o volver a descargar esos seis Workshop
  items si se quiere animación nativa. AnisPaper los mantiene fail-closed en
  fallback estático en vez de reiniciar el renderer.

## Greeter Plasma Login — activación pendiente de autorización

- Esta instalación usa **Plasma Login**, no SDDM. El daemon detecta ese gestor
  y usa la acción oficial KAuth `org.kde.kcontrol.kcmplasmalogin.save` al
  instalar una captura para el greeter.
- `sddm.snapshot` desde la UI exige `requireActive:true` y el output elegido:
  no usa otro monitor ni el fallback. La respuesta confirma
  `manager=plasmalogin`, `scope=display-manager-greeter` y la captura física
  1920×1080 de ese output.
- `sddm.installTheme` usa KAuth de forma asíncrona para que una solicitud de
  autenticación no bloquee el socket ni los renderers. Aplicar una captura al
  login escribe configuración del sistema y requiere autenticación
  administrativa; en esta sesión de desarrollo el agente no mostró el diálogo,
  por lo que la instalación real quedó sin cambios y debe ejecutarse desde la
  UI en una sesión con agente de autenticación activo.
- La ruta cambia el greeter de inicio/cierre, no el lock screen de la sesión
  activa. Si la autorización se cancela, el daemon permanece activo y devuelve
  un error explícito; no se deja un tema parcial.

## P0 — cursor cruzado / selección interactiva de KWin (2026-08-13)

- **Causa confirmada**: un parche de rendimiento consultaba
  `org.kde.KWin.queryWindowInfo` cada 500 ms. En KWin 6.7 esa llamada abre el
  selector interactivo de ventana; devolvía `org.kde.KWin.Error.UserCancel` y
  dejaba el cursor en forma de cruz, bloqueando clicks.
- **Corrección**: se eliminó el timer, la llamada D-Bus, el estado de throttle y
  toda pausa basada en esa API. El daemon no inicia herramientas de selección ni
  grabbers; la auditoría encontró cero `xprop`, `xwininfo`, `xdotool`, `slop`,
  `xkill`, `XGrabPointer` o `XGrabKeyboard` en el código ejecutable.
- **Validación**: stop dejó cero hijos; start/restart restauró exactamente un
  `anis-paper-scene-engine` en DP-2 y un `anis-paperd --renderer-child --type
  video` en HDMI-A-1. Los cambios de wallpaper reemplazaron cada hijo sin
  duplicados y el servicio quedó estable.

## Rendimiento de juegos — estado 2026-08-13

- Gaming Mode (`auto`/`on`/`off`) pausa ambos renderers y conserva el frame del
  bridge. La detección automática observó el SMITE 2 real (AppID 2437170) por
  sus procesos Proton, sin usar KWin ni selectores. Tras reiniciar con el juego
  ya abierto, una carrera de `ready` del scene child fue corregida: no se arma
  el watchdog mientras la pausa es intencional y `lastFrame()` devuelve el
  fallback del bridge. Resultado: ambos outputs `hasFrame=true`,
  `safeMode=false`, `crashes=0`.
- La muestra real disponible no expone un contador FPS (MangoHud no está
  instalado), por lo que el FPS de SMITE no se declara numéricamente. La carga
  de AnisPaper sí cayó a ~0–3% por proceso y `plasmashell` a ~1% mientras el
  juego consumía ~644–685% en la convención de `top` por core.
- `preview.frame` acepta límites opcionales y la UI pide 960×540; sin límites
  mantiene la respuesta 1920×1080 para compatibilidad. El proveedor Plasma
  mantiene el mmap por output y sólo lo recrea al detectar una secuencia nueva
  tras reinicio del bridge. El copy a `QImage` sigue siendo deliberado para
  evitar frames rasgados.

## P1 — crecimiento de memoria en vídeo libmpv/OpenGL — abierto 2026-08-13

- **Medición**: el soak posterior de 4 h pasó de 280283 kB a 414558 kB PSS en
  el único `anis-paperd --renderer-child --type video` activo
  (33609,7 kB/h). El daemon, la escena y los bridges permanecieron estables.
- **Aislamiento**: un hijo sin loop de archivo creció 3947 kB en 7,5 min
  (≈31 MiB/h); saltar `glReadPixels` no eliminó el crecimiento y saltar
  `mpv_render_context_render` sí lo dejó prácticamente plano en la prueba
  aislada. La evidencia apunta a una retención dentro de la ruta de render de
  libmpv/OpenGL, no a JPEG/base64, al bridge SHM ni al loop de reproducción.
- **Mapa de memoria**: en una ejecución aislada de 105 s el PSS subió
  272913→273802 kB y el heap 42960→43788 kB, mientras que los mapas de
  `libmpv`, FFmpeg y libplacebo permanecieron constantes. Desactivar el tcache
  de glibc empeoró el crecimiento y jemalloc elevó el plateau a ~376 MiB; no
  se adoptó ningún allocator alternativo.
- **API de actualización**: el estado final registra un callback de libmpv y
  sólo renderiza cuando `mpv_render_context_update()` devuelve
  `MPV_RENDER_UPDATE_FRAME`. En el reproducer mínimo mantuvo el plateau cuando
  el archivo no se recargaba; en el soak integrado de 15 min redujo la pendiente
  de +33,6 a +8,54 MiB/h y bajó renders redundantes. No es una cura: con
  `loop-file=inf` el reproducer mínimo, sin AnisPaper, subió +62,5 MiB/h PSS
  (+30,7 MiB/h privado) en 540 s útiles. La retención restante queda atribuida
  a libmpv/Mesa/AMD y sigue requiriendo seguimiento upstream.
- **Mitigación instalada**: el hijo ahora intercambia las filas RGBA con un
  scratch de una sola fila reutilizado (`VideoRenderer::flipFrameInPlace()`),
  en lugar de pedir a Qt un `QImage::flip()` por frame. Esto reduce churn
  temporal y conserva el formato/orientación, pero la prueba 1080p de 4 min
  quedó en ~35 MiB/h: no elimina la retención de libmpv y por eso el issue
  sigue abierto.
- **Perfil de allocations**: tcmalloc observó ~3,5 GB acumulados en un minuto
  a 640×360, con ~235 MB vivos; el mayor conjunto vivo fue `av_malloc` de
  libavutil (~208 MB). El cambio de filas evita una copia explícita de imagen,
  pero no puede liberar esa retención del decoder/render de libmpv.
- **Reducción aplicada**: el readback del FBO usa `RGB888` con stride compacto
  cuando el output lo permite; sólo cae a RGBA8888 para strides no compactos.
  El perfil aislado dejó de mostrar `QImageData::create` como allocation
  dominante y el RPC real siguió devolviendo JPEG válido 1920×1080 en HDMI-A-1
  y DP-2. La pendiente PSS del hijo sigue siendo del orden de decenas de MiB/h,
  así que no se confunde esta reducción de churn con una cura del leak.
- **CPU**: después del deploy, la muestra de 8 s bajó el hijo de vídeo a
  29,7% de CPU (antes 35,6% en la misma convención de `top`); plasmashell
  quedó en 50,5%. La mejora es de coste de conversión, no de la retención
  `av_malloc`.
- **Decisión**: no se introduce un reinicio periódico, una reducción de
  resolución/FPS ni un cambio del contrato SHM: cualquiera de ellos podría
  causar flicker o degradar escenas/vídeos. El problema queda explícito para
  una futura actualización de libmpv/driver o un renderer GPU distinto.
- **Estado seguro**: Gaming Mode pausa sin destruir procesos y conserva el
  último frame; el inventario final sigue en 3 objetos SHM/41472128 bytes.

## P0.5 — flicker al recrear un bridge — estado 2026-08-13

- La ruta afectada era el consumidor Plasma, no el productor: al observar un
  `frameNo` menor después de `wallpaper.apply`/reinicio, el provider sustituía
  el último `QImage` válido por `fallback()` durante un tick. Eso podía verse
  como un flash aunque el nuevo bridge ya estuviera vivo.
- El provider ahora conserva siempre la imagen válida anterior durante el
  reset y sólo la reemplaza cuando observa una secuencia nueva completa. El
  smoke test F3 comprueba explícitamente que el tick de reset conserva el color
  anterior y que el siguiente frame nuevo se publica.
- Se descartó `sourceSize` dinámico (binding circular con `implicitWidth`) y
  `asynchronous:true` durante la investigación; el QML queda con
  `asynchronous:false`. No se modificó `FrameHeader`, el nombre SHM ni el
  protocolo de publicación busy/frameNo.
- Validación posterior: aplicar ambos wallpapers dejó PIDs estables, frames
  DP-2 ~58 FPS y HDMI-A-1 ~30 FPS, `hasFrame=true`, `crashes=0`,
  `safeMode=false`; `/dev/shm` contiene sólo los dos bridges y el transporte
  scene activo. No se reinició KWin ni se usaron APIs de selección.
- La primera instalación se comprobó en un `QQuickView` aislado; después se
  hizo una recarga controlada de `plasma-plasmashell.service` para cargar el
  módulo en la sesión real, sin reiniciar KWin.

### P0.5 visual validation — 2026-08-13

- La captura `2026-08-13 03-03-34.mp4` mostró el fallo anterior: 156 frames a
  60 FPS, alternando entre wallpaper y el rectángulo `#0A0D14` (transiciones
  repetidas; no era una pausa del daemon). El archivo de captura fue eliminado
  del repositorio después de analizarlo, a pedido del usuario.
- El `Image` del wallpaper ahora usa `retainWhileLoading: true`, por lo que
  conserva la última textura válida durante la carga de la siguiente URL de
  frame. El provider y el QML smoke siguen pasando, y se recargó una sola vez
  `plasma-plasmashell.service` para cargar el cambio. El servicio quedó activo;
  ambos renderers mantienen `hasFrame=true`, sin crashes ni safe mode.
- Campaña sintética completa: `tools/f1/artifacts/wallpaper-validation-20260813-031854/`.
  Las 312 escenas fueron procesadas sin tocar DP-2/HDMI-A-1: 304 PASS, 5 CRASH
  por `scene.json` ausente en el paquete, y 3 INVALID por contenido faltante o
  JSON inválido. Cada caso terminó con `entryGone=true`, sin PIDs ni SHM
  residuales; el barrido final dejó sólo el transporte activo de DP-2.
- En la medición posterior de headers, los marcadores `frameNo=0` fueron
  únicamente escrituras busy esperadas: DP-2 publicó 364 muestras sin ninguna
  regresión de secuencia y HDMI-A-1 383, también sin regresiones. El estado
  final conserva un solo renderer por output, `hasFrame=true`, watchdog 0 y
  sólo `/dev/shm/anispaper-scene-366657` más los dos bridges físicos.
- Videos: el catálogo contiene 219. La muestra representativa (4K60, 4K30,
  1440p25, 1080p60/30, 720p30/60 y vertical) fue 8/8 PASS en output sintético;
  cada preview fue JPEG válido, la secuencia avanzó y el cleanup quedó limpio.
  Detalle: `tools/f1/artifacts/wallpaper-validation-20260813-031854/videos-sampled.json`.
- El primer soak lanzado desde la shell quedó truncado por el entorno tras
  cuatro muestras y no se cuenta como resultado. El soak válido de 4 h está
  cerrado en `tools/f1/artifacts/overnight-memory-20260813-4h.csv` y el
  posterior en `tools/f1/artifacts/overnight-memory-20260813-postfix-4h.csv`;
  ambos muestrearon cada 30 s sin cambiar settings ni wallpapers.
- La campaña con capturas quedó en
  `tools/f1/artifacts/wallpaper-validation-20260813-034349/`: 312/312
  procesadas, 310 JPEG de preview guardados (los dos casos sin captura fueron
  INVALID sin frame), 304 PASS, 5 CRASH y 3 INVALID; todos los outputs
  sintéticos desaparecieron y no quedaron PIDs/SHM residuales.

## P0.6 — lifecycle UI/daemon — corregido 2026-08-15

- **Bug A, causa**: `DaemonClient` convertía socket ausente, rechazo, cierre,
  timeout, respuesta inválida y cancelación en errores indistinguibles; además,
  una llamada de lectura podía quedar esperando una conexión rota durante el
  reconnect. Ahora el socket se resuelve una sola vez como
  `$XDG_RUNTIME_DIR/anispaper.sock`, se registra una vez en `anis-paper-ui`, las
  clases de transporte se conservan y sólo lecturas idempotentes reintentan una
  vez. Las respuestas entrantes también exigen `jsonrpc: "2.0"`, un `id`
  válido y separación estricta entre notificaciones y respuestas; lo demás se
  clasifica como error de protocolo.
- **Bug B, causa**: el teardown de React enviaba `wallpaper.stop` para el
  output de preview. Eso mutaba el daemon desde el ciclo de vida de la UI.
  La UI Qt no envía `wallpaper.stop` al desconectarse; sólo la acción explícita
  Detener lo hace.
- **Gaming Mode**: la detección `/proc` excluye explícitamente AnisPaper y
  `anis-paper-ui` antes de evaluar Steam/Proton. Al cambiar de
  estado registra PID, PPID, ejecutable, SteamAppId y motivo.
- **Evidencia real**: con UI abierta y cerrada, DP-2 y HDMI-A-1 conservaron los
  mismos PIDs, `frameNo` siguió avanzando, `gamingPaused=false`,
  `hasFrame=true`, `watchdog.count=0` y `safeMode=false`; la UI reabrió contra
  el mismo socket sin reiniciar los renderers. No se reinició Plasma ni KWin.
- La sala de control nativa es `anis-paper-ui`. Electron quedó retirado.

## P0.7 — audio/FPS y Gaming Mode — corregido 2026-08-15

- **Audio**: libmpv ya no fuerza `audio=no`; usa `audio=auto` en el mismo
  renderer-child y conserva `RendererSpec.volume`. Las escenas dejan de pasar
  `--silent` y propagan `--volume` (0–128). Web aplica mute/volumen y pausa o
  reanuda los elementos `audio`/`video` mediante la página QtWebEngine.
- **Bug de argumentos**: al quitar `--silent`, insertar
  `--no-fullscreen-pause` en la posición fija `+2` rompía el par `--fps 30` y
  convertía `30` en el ID del wallpaper. La inserción ahora ocurre justo antes
  del argumento posicional del proyecto; una prueba directa con una scene real
  ya no produce `content 30`/`content 60` y sólo queda bloqueada por el DBus del
  sandbox.
- **FPS**: el default del daemon, renderer, engine y UI es 60. El pacing de
  vídeo sigue limitado por el FPS real del contenedor, por lo que una fuente
  30 FPS sigue produciendo ~30 y no se inventan frames.
- **Fullscreen**: el engine de escenas recibe
  `ANISPAPER_SCENE_NO_FULLSCREEN_PAUSE=1`; una ventana IDE/fullscreen genérica
  ya no pausa la escena. La pausa queda delegada a Gaming Mode, que exige
  evidencia de runtime Steam/Proton (`steamapps/common`, `compatdata`, Proton,
  Wine, gamescope o pressure-vessel) y no acepta sólo `SteamAppId` heredado.
- **Prueba controlada**: un proceso efímero con argv
  `/tmp/steamapps/common/fake-game` y `SteamAppId=999999` activó
  `gaming.active=true` y `gamingPaused=true` en ambos outputs; al salir,
  `gaming.active=false`, `gamingPaused=false`, `hasFrame=true` y no se
  recrearon procesos.
- **Servicio/socket**: la ausencia observada fue un cierre limpio con
  `status=0`/SIGTERM en el journal, por lo que `Restart=on-failure` no debía
  relanzarlo. Tras un reinicio explícito del servicio, el socket 0600 quedó
  presente y estable durante las comprobaciones; no se cambió la política de
  systemd sin evidencia de un crash.
- **Estado real tras deploy**: catálogo 545, DP-2 scene ~58.9 FPS, HDMI-A-1
  vídeo ~29.9 FPS, `crashes=0`, `safeMode=false`, `watch_failures=0`, ambos
  `hasFrame=true`. PipeWire mostró streams activos de
  `anis-paper-scene-engine` y `mpv`.
- **CPU comparable (top, 12 muestras de 1 s)**: daemon 75.6%, vídeo 33.8%,
  scene 5.8%, plasmashell 17.0%, KWin 0.1% en el estado actual. La línea base
  de la sesión problemática era aproximadamente daemon 98%, vídeo 67%, scene
  26% y plasmashell 230%; la comparación depende de la escena/output activos,
  pero no se observa el bloqueo de 230% en esta validación.
- **Tests**: `audio_fps_contract.py`, `game_pause_contract.py` y CTest
  completo pasaban 13/13 antes de añadir el contrato de señal; el cierre P0.8
  final queda en 14/14. No se encontró ningún archivo de vídeo de captura
  dentro del repositorio para conservar/eliminar; la captura adjunta del
  usuario no está disponible como ruta local verificable.

## P0.8 — cierre de estabilización — 2026-08-15

- **SIGTERM**: las terminaciones observadas en el journal son cierres limpios
  ordenados por `systemd[866]`; el reinicio controlado registró literalmente:
  `ANISPAPER_DAEMON_SIGNAL signal=15 ... pid=2745364 sender_pid=866
  sender_uid=1000`. El daemon ahora instala `SA_SIGINFO` y escribe timestamp,
  PID propio, PID/UID emisor en stderr antes de despertar el pipe de shutdown.
  No se cambió `Restart=on-failure`: un stop manual sigue siendo un stop
  manual y el próximo cierre inesperado podrá atribuirse con la misma línea.

- **Gaming Mode real**: no había SMITE 2 ni juego Proton activo durante la
  validación; Steam estaba abierto sin juego. Por tanto, la transición real
  SMITE/Alt-Tab/cierre queda explícitamente no probada. La prueba controlada
  previa de evidencia Steam simulada sigue pasando; no se presenta como juego
  real.

- **CPU por escenario** (`top -b -n 8 -d 1`, 8 muestras, misma sesión):

  | escenario | daemon | video child | scene child | plasmashell |
  |---|---:|---:|---:|---:|
  | scene + video | 90.6% | 39.7% | 15.4% | 55.6% |
  | sólo scene | 7.8% | — | 12.1% | 32.6% |
  | sólo video | 70.5% | 35.0% | — | 18.5% |
  | ambos pausados | 0.0% | 0.1% | 3.1% | 0.4% |

  El contraste atribuye el coste principal del daemon al camino video
  `glReadPixels → JPEG/base64 → IPC → decode/bridge`; no se hizo un cambio
  especulativo porque eliminarlo requiere una sustitución de transporte.

- **Estado después de restaurar**: `gamingMode=auto`, ambos PIDs se
  conservaron durante pause/resume (`DP-2=2766755`, `HDMI-A-1=2762587`),
  `hasFrame=true`, `crashes=0`, `safeMode=false`, `watchdog.count=0`, socket
  `/run/user/1000/anispaper.sock` presente. FPS: scene ~58.6, video 30. La
  fuente de video confirma `r_frame_rate=30/1`, por lo que no se fuerza 60.
