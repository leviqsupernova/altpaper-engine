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

Each screen's placement also holds Wallpaper Engine's other alignment and colour
options: `zoom` (1..4, grows the picture from its place, so a picture that fits
exactly can still be moved), `flip` (mirror), and `brightness`, `contrast`,
`saturation` (-1..1, 0 unchanged). The view applies the colour with
`MultiEffect`, only while one of them is set.

## The cursor

The `anispaper-fullscreen` KWin script also sends the cursor, as a share of the
screen it is on, to `org.anispaper.Gaming.pointerAt` (at most ~60 a second).
`RendererManager::pointerAt` turns it into a point on the placed picture
(`pointOnPicture()`, nothing over a border) and the renderer gets it: scenes as
their mouse (parallax, cursor effects), web pages as mouse moves. Desktop clicks
stay with the icons above the wallpaper, so a web page gets one click where the
cursor first arrives, which is the state one desktop click leaves in Wallpaper
Engine. Videos and still images ignore it.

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

- **Video** publishes at the video's own size (at most 3840x2160, shape kept),
  so every fit and position works, as for scenes.
- **Web** pages normally size themselves to the window, so they are rendered at
  the size of the area they feed (one screen, the largest screen in `clone`, the
  bounding box in `span`, shrunk to 3840x2160 in the same shape). Where the
  picture equals the area, fit and position change nothing, and the Screens sheet
  disables them (`webPicture()` in `src/ui/web/logic.js`).
- A **web page of a fixed size** is published at that size, like a video, so
  every fit and position works, on shared buffers and shared memory alike.
  `status.get` reports it as `pageSize`.

### Which pages have a fixed size

A page does when all of this holds, after it has loaded:

- its content is a single canvas, video, image, frame or painted block (wrappers
  without a background are looked through), and `body`/`html` have no background
  image;
- that box is not the window's size and covers at least a tenth of it;
- the box keeps its size when the window is resized (so `100%`, `vw` and resize
  handlers count as following the window).

Everything else is treated as following the window, as in Wallpaper Engine,
where a web page always gets the screen. When in doubt the page stays as it is:
cropping a normal page is worse than not offering Fit for a fixed one. The
background colour around a fixed page is not kept; empty space is black. A page
larger than the screen is laid out whole, up to 3840x2160.

The decision is made once, before the first frame (at most 5 s after start).
It needs the xcb child (XWayland); on Wayland-only sessions every page follows
the window.

## Limits

- `span` is laid out in logical desktop pixels and each screen shows its part
  at its own scale. wl_output reports fractional scales rounded up, so `span`
  across screens with fractional scaling can be off.
- The crash fallback picture (preview image) honours `span`, not offsets.
- A video over 3840x2160, or a web page for a span or screen over it, is
  rendered smaller, so "centre" shows it smaller.
- A renderer restarted while paused shows the placeholder until it resumes.

## Testing

`tests/layout_test.cpp`, `tests/layout_rpc_test.py` and
`tests/layout_attack_test.py` (bad input, floods, odd state files) run in ctest.
`tests/layout_e2e.py` checks the pixels and `tests/layout_stress.py` mode
switches, crashes, unplugged screens and restarts (both run by hand, GPU). In a disposable daemon,
`ANISPAPER_TEST_OUTPUTS="A:2560x1440+0+0,B:1920x1080+2560+0"` replaces the
screens and skips Plasma activation; `ANISPAPER_TEST_OUTPUTS=@/path` reads
that list from a file on every probe, so a test can unplug and plug screens.
A daemon with its own `XDG_RUNTIME_DIR` (any disposable one) names its
pictures in `/dev/shm` `anispaper-<hash>-<output>` (`bridgeShmName()`), so
daemons in parallel checkouts, and the session's own, never share one.
