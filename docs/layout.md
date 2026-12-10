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
- **Video** still scales into the frame itself, so black bars or crop are baked
  in and `fit`, `centre`, `ox`, `oy` do not work. To obey placement it must
  publish the video at its own size: take `RendererSpec::cover` (pass it as
  `--picture WxH` like the scene child), size its output as
  `anispaper::pictureSize(dwidth, dheight, cover)` once mpv knows the video size,
  and open the transport at that size instead of `spec.width x spec.height`.
  set `RendererSpec::wholePicture` for video in `RendererManager::makeSpec`.

## Limits

- Screen positions are converted with each screen's integer buffer scale, so
  `span` across screens with fractional scaling can be off.
- The crash fallback picture (preview image) honours `span`, not offsets.
- A video or web picture over 3840x2160 (span, 5K screen) is rendered smaller,
  so "centre" shows it smaller than its frame.
- A renderer restarted while paused shows the placeholder until it resumes.

## Testing

`tests/layout_test.cpp` and `tests/layout_rpc_test.py` run in ctest.
`tests/layout_e2e.py` checks the pixels (run by hand). In a disposable daemon,
`ANISPAPER_TEST_OUTPUTS="A:2560x1440+0+0,B:1920x1080+2560+0"` replaces the
screens and skips Plasma activation.
