# Zero-copy frames

Frames stay in GPU memory: the renderer child draws into three dmabufs,
Plasma samples the same memory as textures. Only a buffer index travels per
frame.

```
anis-paper-scene-engine   EGL context, blit into a 3-buffer ring, fence wait
   │  unix socket $XDG_RUNTIME_DIR/anispaper-frames-producer-<pid>.sock
anis-paperd (DmabufRelay) one per output, survives wallpaper replacement
   │  unix socket $XDG_RUNTIME_DIR/anispaper-frames-<output>.sock
DmabufFrame (Plasma)      EGL_EXT_image_dma_buf_import → QSGTexture
```

Protocol (`src/bridge/dmabuf_channel.h`, `SOCK_SEQPACKET`, fixed-size messages):
buffer fds are passed once with `SCM_RIGHTS`; then `Frame{index}` downstream and
`Release{index}` upstream. A buffer is not redrawn while any view holds it, and
the newest one is never handed back, so a late view can be given it. The engine
announces a buffer only after a GPU fence says it is complete, which also keeps
a scene heavier than the GPU from piling up unfinished work. A view in turn
waits on a fence for its previous draw before releasing a buffer, so neither
direction depends on the driver's implicit sync. A view that leaves a frame
undrawn for 100 ms (hidden, screen off, locked) releases its drawn buffer too,
so stopped views all hold the same single buffer and cannot starve the others
(`src/plasma/view_frames.h`).

Plasma on this setup uses Qt Quick's OpenGL RHI over EGL (Wayland).

## Video

The video child does the same (`src/renderers/dmabuf_publisher.cpp` drives the
scene engine's ring and server): libmpv renders straight into a shared buffer,
VAAPI decoding stays on, and nothing is read back unless a consumer needs it.
Its buffers and shared-memory frames have the video's own size (at most
3840x2160), so the viewer does all the framing. `ANISPAPER_NO_DMABUF=1` forces
shared memory.

## Web

The web child (xcb, EGL) copies each composite of the view's framebuffer into the
shared buffers.  Once they are up it never calls `grab()` (that returned a buffer
with red and blue swapped); CPU frames are read back from the newest buffer.  A
page that draws nothing but black is shown as black: the shared-memory path only
looked different because it rejects blank grabs and keeps the last lit one.

## Fallback to shared memory

The old path (`/anispaper-scene-<pid>` → `/anispaper-<output>`) runs whenever:

- no view is connected (old plugin still loaded, no Plasma view);
- a view cannot import the buffers (non-OpenGL scene graph, GLX session such as
  X11, another GPU): it reports `Failed` and stays on the `Image`;
- the engine cannot get an EGL context or export dmabufs;
- the engine runs with `ANISPAPER_SCENE_NO_DMABUF=1`.

With only zero-copy views connected there is no per-frame readback, and the
public bridge is **stale**. `preview.frame` and `sddm.snapshot` ask the child for
one synchronous readback (daemon waits at most 250 ms), then keep CPU frames on
for 2 s, so a client that polls previews blocks the daemon once rather than on
every call. Anything else that reads the bridge live must ask the daemon instead.

## Property changes

`wallpaper.setProperties` does not blank the desktop.

- A **web** page with `wallpaperPropertyListener.applyUserProperties` gets the
  changed properties while it runs, as in Wallpaper Engine.
- Everything else is **restarted in place**: a page without that listener, a
  paused page, a changed folder property, a video and a scene. The bridge and
  the relay stay, the old picture stays up, and the new child's placeholder
  frames are dropped until it has a real one (for at most 8 s).

Scenes are not changed live. The engine can push a property into its connected
values (`Property::update`), but it copies several of them while loading
(invisible effects are dropped in `CImage`, particle counts, shader combos,
fonts, textures), so some changes would silently do nothing.

### Repaints on radeonsi before GFX9

Without GBM (`QTWEBENGINE_FORCE_USE_GBM=0`, set by the child on such GPUs) a
single repaint of an otherwise still page can show an old or unfinished buffer,
alternating with the new one. Animation is not affected. The child therefore
repaints the whole window for 2 s after loading and after a property change,
and publishes nothing for the first 200 ms of a change.
`--disable-gpu-compositing` also cures it, but doubles the CPU use of WebGL
pages. Limit: a still page that repaints itself later (a clock without
animation) can still show the old picture.

## Plugin item

```qml
DmabufFrame {
    output: "DP-1"     // which producer to show ("*": the shared one)
    // fills its item with the whole picture; position and size the item
    // read-only: active, frameWidth, frameHeight
}
```

Any number of views may use the same `output`. `AnisPaperView` wraps this item,
the fallback `Image` and the placement; see [layout.md](layout.md).

After installing a new build, restart plasmashell (or log in again): the new
`main.qml` needs the new plugin library.

`status.get` reports `zeroCopy: true|false` for each renderer.

## Measuring

`tests/dmabuf_proof_producer.cpp` (test pattern) and
`tests/dmabuf_proof_viewer.cpp` (the plugin in a `QQuickView`) run without the
real Plasma session. `ANISPAPER_TEST_OUTPUT_SIZE=2560x1440` lets a disposable
daemon render a made-up output at that size. The viewer also reads
`ANISPAPER_VIEWER_FULLSCREEN`, `ANISPAPER_VIEWER_ALLOW_SHM` (exit 0 on the
fallback path) and `ANISPAPER_VIEWER_WATCH=1`, which grabs the window and
reports blank pictures.

Measured on an RX 570, one 2560x1440 scene at 60 fps, percent of one core,
same build with and without `ANISPAPER_SCENE_NO_DMABUF=1`, viewer in a private
`kwin_wayland --virtual`:

| Process | Shared memory | Zero-copy |
| --- | --- | --- |
| viewer (stands in for plasmashell) | 27.5 | 2.0 |
| anis-paperd | 11.7 | 1.6 |
| scene engine | 12.6 | 1.8 |

## Pause

`settings`: `paused`, `pauseOnFullscreen` (default true), `pauseOnMaximized`,
`muted`.  Screen off (connector `dpms`) and session lock always pause.
`status.get` reports `paused`, `pauseReason` and `framePath` per output.  A
paused video stops decoding, a scene stops drawing, a web page is frozen; the
last picture stays and `preview.frame` still answers.  The KWin script must be
updated together with the daemon to report maximised windows; its old
`IncludeMaximized` option is gone, use `pauseOnMaximized`.
