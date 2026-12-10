# One wallpaper on several screens, and placement

RPC names and values are in the UI contract: `layout.get`, `layout.set`, and
`wallpaper.apply` / `wallpaper.stop` with output `"*"`.

## Who does what

- The **scene renderer** draws the whole picture, never cropped: at its own size,
  or smaller when no screen needs that much (`--picture WxH`,
  `src/common/picture_size.h`; `0x0` for "centre").
- The **views** place it. The daemon writes
  `$XDG_RUNTIME_DIR/anispaper-layout.json`; `AnisPaperView.qml` reads it. So a
  new position or fit moves the picture at once and restarts nothing.
- `anispaper::placeRect()` (`src/common/layout.h`) is the only placement maths:
  desktop views, `preview.frame` and `sddm.snapshot` all use it. It is `geom()`
  from the UI mockup.

`separate` has one renderer per screen. `clone` and `span` have one, with output
`"*"`; each view shows it through its own frame (its screen, or the bounding box
of all screens shifted to its position).

A renderer is restarted only when its picture size must change: entering or
leaving "centre", switching between `clone` and `span`, or different screens.
Switching to or from `separate` replaces the renderers.

State is in `wallpapers.json` version 3 (`mode`, `placement`; versions 1 and 2
still load). The old `wallpaper.scaleMode` setting is the default fit (`cover` is
`fill`); setting it resets every screen's fit.

## Video and web renderers

They get `--width/--height` (the frame: one screen, the largest screen in `clone`, the
bounding box in `span`, shrunk to 3840x2160 in the same shape) and
`--output "*"` when shared.

- **Web** pages have no size of their own: rendering at the frame size is right
  for `fill`, `clone` and `span`. `fit` and `centre` cannot differ from `fill`,
  and offsets have nothing to move.
  Nothing to change in the web renderer.
- **Video** still scales into the frame itself, so black bars or crop are baked
  in and `fit`, `centre`, `ox`, `oy` do not work. It has to publish the video at
  its own size. These changes land together (the child rejects unknown options):
  1. `renderer_child.cpp`: add `--picture WxH` (`0x0` = centre) into
     `spec.cover`. For video, do not call `enableTransport(spec.width,
     spec.height)` at startup; call it once the picture size is known, before the
     first frame (the transport cannot change size).
  2. `video_renderer.cpp`: when mpv reports the video (`MPV_EVENT_VIDEO_RECONFIG`),
     take `dwidth`, `dheight` (check whether a 90/270 `video-params/rotate` needs
     them swapped), compute `anispaper::pictureSize(dwidth, dheight, cover.width,
     cover.height)`, shrink that into 3840x2160 keeping its shape, at least 64 a
     side. Use it everywhere `spec_.width x spec_.height` is used for pixels: the
     FBO (made in `start()`, so remake it), viewport, `mpv_opengl_fbo`, PBO and
     `glReadPixels` sizes, `frame_`, and the `scale_vaapi` filter added on
     `FILE_LOADED`.
  3. `isolated_renderer.cpp`: pass `--picture` from `spec_.cover` to video.
  4. `renderer_manager.cpp`: `makeSpec` sets `wholePicture` for video too (stops
     the daemon cropping the frame back to the spec size). In `sizeSpec` keep the
     3840x2160 shrink for video: the child refuses a larger `--width/--height`
     and `ShmFrameTransport::create` a larger buffer.

  The daemon's bridge already follows the size of the frames it receives.

## Limits

- `span` is laid out in logical desktop pixels and each screen shows its part
  at its own scale. wl_output reports fractional scales rounded up, so `span`
  across screens with fractional scaling can be off.
- The crash fallback picture (preview image) honours `span`, not offsets.
- A video or web picture over 3840x2160 (span, 5K screen) is rendered smaller,
  so "centre" shows it smaller than its frame.
- A renderer restarted while paused shows the placeholder until it resumes.

## Testing

`tests/layout_test.cpp`, `tests/layout_rpc_test.py` and
`tests/layout_attack_test.py` (bad input, floods, odd state files) run in ctest.
`tests/layout_e2e.py` checks the pixels and `tests/layout_stress.py` mode
switches, crashes, unplugged screens and restarts (both run by hand, GPU). In a disposable daemon,
`ANISPAPER_TEST_OUTPUTS="A:2560x1440+0+0,B:1920x1080+2560+0"` replaces the
screens and skips Plasma activation; `ANISPAPER_TEST_OUTPUTS=@/path` reads
that list from a file on every probe, so a test can unplug and plug screens.
