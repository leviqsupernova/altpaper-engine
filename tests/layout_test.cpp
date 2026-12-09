// Placement maths (the mockup's geom()), picture sizes and layout state.
#include "../src/common/picture_size.h"
#include "../src/daemon/layout_state.h"

#include <QCoreApplication>

#include <cstdio>

using namespace anispaper;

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

void placement() {
  const QRectF frame(100, 50, 1000, 1000);
  const QSizeF wide(2000, 1000);
  // fill covers, fit contains, stretch fills exactly, centre keeps its size.
  CHECK(placeRect(frame, wide, {"fill"}) == QRectF(-400, 50, 2000, 1000));
  CHECK(placeRect(frame, wide, {"fit"}) == QRectF(100, 300, 1000, 500));
  CHECK(placeRect(frame, wide, {"stretch", 1, -1}) == frame);
  CHECK(placeRect(frame, QSizeF(200, 100), {"centre"}) == QRectF(500, 500, 200, 100));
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
                     &error));
  views = layout.views(outputs);
  CHECK(views["A"].source == "*" && views["A"].frame == QRectF(0, 0, 4480, 1440));
  CHECK(views["B"].frame == QRectF(-2560, 0, 4480, 1440));
  CHECK(views["B"].placement.ox == 0.5 && views["B"].placement.fit == "fill");
  // The seam: both screens put the picture at the same desktop position.
  const QSizeF picture(1920, 1080);
  CHECK(placeRect(views["A"].frame, picture, views["A"].placement).x() ==
        placeRect(views["B"].frame, picture, views["B"].placement).x() + 2560);

  CHECK(layout.patch({{"mode", "clone"}}, &error));
  views = layout.views(outputs);
  CHECK(views["A"].source == "*" && views["B"].frame == QRectF(0, 0, 1920, 1080));

  // A bad request changes nothing.
  const LayoutState before = layout;
  CHECK(!layout.patch({{"mode", "tile"}}, &error));
  CHECK(!layout.patch({{"mode", "span"}, {"placement", QJsonObject{{"span", QJsonObject{{"ox", 2}}}}}},
                      &error));
  CHECK(!layout.patch({{"placement", QJsonObject{{"A", QJsonObject{{"fit", "cover"}}}}}}, &error));
  CHECK(layout.mode == before.mode && layout.placement == before.placement);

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
}  // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  placement();
  pictures();
  state();
  std::printf("layout: %d failures\n", failures);
  return failures ? 1 : 0;
}
