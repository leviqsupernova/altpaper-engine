// Placement maths (the mockup's geom()), picture sizes and layout state.
#include "../src/common/picture_size.h"
#include "../src/daemon/layout_state.h"

#include <QCoreApplication>

#include <cstdio>

using namespace altpaper;

namespace {
int failures = 0;
#define CHECK(condition)                                           \
  do {                                                             \
    if (!(condition)) {                                            \
      std::printf("FAIL %d: %s\n", __LINE__, #condition);          \
      ++failures;                                                  \
    }                                                              \
  } while (0)

QJsonObject screen(const char *name, int x, int w, int h) {
  return {{"name", name},
          {"geometry", QJsonObject{{"x", x}, {"y", 0}, {"width", w}, {"height", h}}}};
}

// x, y logical (as wl_output reports them), w, h physical.
QJsonObject screenAt(const char *name, int x, int y, int w, int h, int scale = 1) {
  return {{"name", name},
          {"geometry", QJsonObject{{"x", x}, {"y", y}, {"width", w}, {"height", h}}},
          {"bufferScale", scale}};
}

void placement() {
  const QRectF frame(100, 50, 1000, 1000);
  const QSizeF wide(2000, 1000);
  // fill covers, fit contains, stretch fills exactly, centre keeps its size.
  CHECK(placeRect(frame, wide, {"fill"}) == QRectF(-400, 50, 2000, 1000));
  CHECK(placeRect(frame, wide, {"fit"}) == QRectF(100, 300, 1000, 500));
  CHECK(placeRect(frame, wide, {"stretch", 1, -1}) == frame);
  CHECK(placeRect(frame, QSizeF(200, 100), {"centre"}) == QRectF(500, 500, 200, 100));
  // The cursor on the picture: fit leaves borders, flip mirrors x.
  CHECK(pointOnPicture(frame, wide, {"fit"}, QPointF(350, 425)) == QPointF(0.25, 0.25));
  CHECK(!pointOnPicture(frame, wide, {"fit"}, QPointF(350, 200)));
  Placement mirrored{"fit"};
  mirrored.flip = true;
  CHECK(pointOnPicture(frame, wide, mirrored, QPointF(350, 425)) == QPointF(0.75, 0.25));
  // The screen on the picture, placeRect() undone: zoom 2 shows the middle
  // quarter, the right anchor its right end, the mirror the other end, and a
  // fit picture is smaller than the screen around it.
  ScreenView view{"A", QSize(1000, 1000), QRectF(0, 0, 1000, 1000), {"fill", 0, 0, 2.0}};
  CHECK(screenOnPicture(view, wide) == QRectF(750, 250, 500, 500));
  view.placement.ox = 1;
  CHECK(screenOnPicture(view, wide) == QRectF(1500, 250, 500, 500));
  view.placement.flip = true;
  CHECK(screenOnPicture(view, wide) == QRectF(0, 250, 500, 500));
  const QPointF centre = screenOnPicture(view, wide).center();
  CHECK(pointOnPicture(view.frame, wide, view.placement, QPointF(500, 500)) ==
        QPointF(centre.x() / wide.width(), centre.y() / wide.height()));
  CHECK(screenOnPicture({"A", QSize(1200, 1100), frame, {"fit"}}, wide) ==
        QRectF(-200, -600, 2400, 2200));
  // The nine anchors of a 200x100 picture in a 1000x1000 frame.
  for (int ox = -1; ox <= 1; ++ox) {
    for (int oy = -1; oy <= 1; ++oy) {
      const QRectF got = placeRect(frame, QSizeF(200, 100), {"centre", double(ox), double(oy)});
      CHECK(got.topLeft() == QPointF(100 + 400 * (ox + 1), 50 + 450 * (oy + 1)));
    }
  }
  // Same formula when the picture is larger: -1 shows the left edge.
  CHECK(placeRect(frame, wide, {"fill", -1, 0}).x() == 100);
  CHECK(placeRect(frame, wide, {"fill", 1, 0}).right() == 1100);
  // Zoom grows the picture around its position, so a picture that fitted
  // exactly can now be moved: centred it overhangs evenly, -1 shows its left.
  const QSizeF square(500, 500);
  CHECK(placeRect(frame, square, {"fill", 0, 0, 2.0}) == QRectF(-400, -450, 2000, 2000));
  CHECK(placeRect(frame, square, {"fill", -1, -1, 2.0}).topLeft() == frame.topLeft());
  // Zoom and flip survive JSON; out-of-range zoom is clamped, junk keeps the fallback.
  const Placement read = Placement::fromJson({{"zoom", 9.0}, {"flip", true}}, {});
  CHECK(read.zoom == Placement::kMaxZoom && read.flip);
  CHECK(Placement::fromJson({{"zoom", "big"}}, {"fill", 0, 0, 1.5}).zoom == 1.5);
  // Colour options survive JSON and stay in -1..1.
  const Placement toned = Placement::fromJson({{"brightness", 0.3}, {"contrast", -2.0}}, {});
  CHECK(toned.brightness == 0.3 && toned.contrast == -1.0 && toned.saturation == 0.0);
  CHECK(Placement::fromJson(toned.toJson(), {}) == toned);
  CHECK(Placement::fromJson(Placement{"fit", 0.5, 0, 2.5, true}.toJson(), {}) ==
        (Placement{"fit", 0.5, 0, 2.5, true}));
}

void pictures() {
  const auto is = [](PictureSize s, int w, int h) { return s.width == w && s.height == h; };
  CHECK(is(pictureSize(3840, 2160, 2560, 1440), 2560, 1440));  // shrunk to need
  CHECK(is(pictureSize(1920, 1080, 5120, 1440), 1920, 1080));  // never enlarged
  CHECK(is(pictureSize(3840, 2160, 1440, 2560), 3840, 2160));  // covers a portrait screen
  CHECK(is(pictureSize(3840, 2160, 0, 0), 3840, 2160));        // centre
  const PictureSize huge = pictureSize(10240, 2880, 0, 0);     // span of four
  CHECK(huge.width == 7680 && huge.height == 2160);
  CHECK(pictureSize(8000, 8000, 0, 0).width * 1.0 * pictureSize(8000, 8000, 0, 0).height <=
        kMaxPicturePixels * 1.001);
}

void state() {
  const QJsonArray outputs{screen("A", 0, 2560, 1440), screen("B", 2560, 1920, 1080)};
  LayoutState layout;
  QString error;
  auto views = layout.views(outputs);
  CHECK(views["A"].source == "A" && views["B"].frame == QRectF(0, 0, 1920, 1080));

  CHECK(layout.patch({{"mode", "span"}, {"placement", QJsonObject{{"span", QJsonObject{{"ox", 0.5}}}}}},
                     &error, outputs));
  views = layout.views(outputs);
  CHECK(views["A"].source == "*" && views["A"].frame == QRectF(0, 0, 4480, 1440));
  CHECK(views["B"].frame == QRectF(-2560, 0, 4480, 1440));
  CHECK(views["B"].placement.ox == 0.5 && views["B"].placement.fit == "fill");
  // The seam: both screens put the picture at the same desktop position.
  const QSizeF picture(1920, 1080);
  CHECK(placeRect(views["A"].frame, picture, views["A"].placement).x() ==
        placeRect(views["B"].frame, picture, views["B"].placement).x() + 2560);

  CHECK(layout.patch({{"mode", "clone"}}, &error, outputs));
  views = layout.views(outputs);
  CHECK(views["A"].source == "*" && views["B"].frame == QRectF(0, 0, 1920, 1080));

  // A bad request changes nothing.
  const LayoutState before = layout;
  CHECK(!layout.patch({{"mode", "tile"}}, &error, outputs));
  CHECK(!layout.patch({{"mode", "span"}, {"placement", QJsonObject{{"span", QJsonObject{{"ox", 2}}}}}},
                      &error, outputs));
  CHECK(!layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"fit", "cover"}}}}}}, &error, outputs));
  CHECK(!layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"zoom", 0.5}}}}}}, &error, outputs));
  CHECK(!layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"saturation", 1.5}}}}}}, &error, outputs));
  CHECK(!layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"flip", 1}}}}}}, &error, outputs));
  CHECK(layout.mode == before.mode && layout.placement == before.placement);
  // Keys are clone, span or a screen: made-up ones would fill the 64 slots.
  CHECK(!layout.patch({{"placement", QJsonObject{{"GONE", QJsonObject{{"fit", "fit"}}}}}}, &error, outputs));
  CHECK(!layout.placement.contains("GONE"));
  // A colour option at the end of its range is accepted.
  CHECK(layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"saturation", -1.0}}}}}}, &error, outputs));
  // Zoom and flip are set like the rest, and the fit already chosen stays.
  CHECK(layout.patch({{"placement", QJsonObject{{"clone", QJsonObject{{"zoom", 2.0}, {"flip", true}}}}}},
                     &error, outputs));  // clone mode here: "clone" is the key
  CHECK(layout.placementFor("A").zoom == 2.0 && layout.placementFor("A").flip);
  CHECK(layout.placementFor("A").fit == before.placementFor("A").fit);

  // Round trip through the state file and the view file.
  LayoutState loaded;
  loaded.load({{"mode", layout.mode}, {"placement", layout.placementJson()}});
  CHECK(loaded.mode == "clone" && loaded.placement == layout.placement);
  const ScreenView view = ScreenView::fromJson(layout.views(outputs)["B"].toJson());
  CHECK(view.source == "*" && view.screen == QSize(1920, 1080));
  // Reply shape of layout.get.
  const QJsonObject reply = layout.toJson(outputs);
  CHECK(reply["outputs"].toArray().size() == 2 && reply["placement"].toObject().contains("clone"));
}
// Span over awkward desktops: gaps, negative positions, an L of three, mixed
// scales.  Each screen's frame is the bounding box seen from that screen.
void spanShapes() {
  LayoutState span;
  span.mode = "span";
  // A gap between two screens, the second above the first's top edge.
  auto views = span.views({screenAt("A", 0, 0, 1920, 1080), screenAt("B", 2400, -300, 1920, 1080)});
  CHECK(views["A"].frame == QRectF(0, -300, 4320, 1380));
  CHECK(views["B"].frame == QRectF(-2400, 0, 4320, 1380));
  // Negative positions: the left screen starts at -2560.
  views = span.views({screenAt("L", -2560, 0, 2560, 1440), screenAt("R", 0, 0, 2560, 1440)});
  CHECK(views["L"].frame == QRectF(0, 0, 5120, 1440) && views["R"].frame == QRectF(-2560, 0, 5120, 1440));
  // An L: two side by side, a portrait one under the left.
  views = span.views({screenAt("A", 0, 0, 2560, 1440), screenAt("B", 2560, 0, 2560, 1440),
                      screenAt("C", 0, 1440, 1080, 1920)});
  CHECK(views["C"].frame == QRectF(0, -1440, 5120, 3360));
  CHECK(views.size() == 3 && views["B"].frame == QRectF(-2560, 0, 5120, 3360));

  // Mixed integer scales: a 2560x1440 screen at scale 2 is 1280 logical
  // pixels wide, so the screen KWin puts at x=1280 is its right neighbour.
  // The two screens must show neighbouring parts of the picture, not the
  // same part twice.
  views = span.views({screenAt("HI", 0, 0, 2560, 1440, 2), screenAt("LO", 1280, 0, 1920, 1080, 1)});
  const QSizeF picture(1920, 1080);
  const QRectF hi = placeRect(views["HI"].frame, picture, views["HI"].placement);
  const QRectF lo = placeRect(views["LO"].frame, picture, views["LO"].placement);
  // The picture's desktop position, in logical pixels, seen from each screen.
  const QRectF hiDesktop(hi.x() / 2, hi.y() / 2, hi.width() / 2, hi.height() / 2);
  const QRectF loDesktop = lo.translated(1280, 0);
  CHECK(qAbs(hiDesktop.x() - loDesktop.x()) < 1 && qAbs(hiDesktop.width() - loDesktop.width()) < 1);
  CHECK(qAbs(hiDesktop.y() - loDesktop.y()) < 1 && qAbs(hiDesktop.height() - loDesktop.height()) < 1);
}
}  // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  placement();
  pictures();
  state();
  spanShapes();
  std::printf("layout: %d failures\n", failures);
  return failures ? 1 : 0;
}
