#include "../src/renderers/static_image_renderer.h"

#include <QCryptographicHash>
#include <QDir>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>

#include <cstdio>

namespace {
QImage makeGradient(int width, int height) {
  QImage image(width, height, QImage::Format_ARGB32);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      image.setPixelColor(x, y,
                          QColor((x * 255) / width, (y * 255) / height,
                                 ((x + y) * 255) / (width + height)));
    }
  }
  return image;
}

QString hashPixels(const QImage &image) {
  const QImage normalized =
      image.convertToFormat(QImage::Format_RGBA8888);
  return QString::fromLatin1(
      QCryptographicHash::hash(QByteArrayView(
                                   reinterpret_cast<const char *>(
                                       normalized.constBits()),
                                   normalized.sizeInBytes()),
                               QCryptographicHash::Sha256)
          .toHex());
}

int check(bool ok, const char *name) {
  std::fprintf(ok ? stdout : stderr, "%s: %s\n", ok ? "PASS" : "FAIL", name);
  return ok ? 0 : 1;
}
}  // namespace

int main() {
  QTemporaryDir dir;
  if (!dir.isValid()) {
    std::fprintf(stderr, "FAIL: cannot create temp dir\n");
    return 1;
  }
  const QString sourcePath = dir.filePath(QStringLiteral("image.png"));
  if (!makeGradient(400, 200).save(sourcePath)) {
    std::fprintf(stderr, "FAIL: cannot write source image\n");
    return 1;
  }

  int failures = 0;

  RendererSpec spec;
  spec.type = QStringLiteral("static");
  spec.file = sourcePath;
  spec.preview = sourcePath;
  spec.width = 320;
  spec.height = 240;

  QString error;
  StaticImageRenderer renderer(spec);
  failures += check(renderer.start(&error), "start");
  failures += check(!renderer.lastFrame().isNull(), "non-null frame");
  failures += check(renderer.lastFrame().size() == QSize(320, 240),
                    "frame matches target size");
  failures += check(renderer.isRunning(), "running after start");

  // cover crop must differ from a fit letterbox and from a plain stretch, and
  // the image content hash must change with the mode.
  QImage cover = renderer.lastFrame().convertToFormat(QImage::Format_RGBA8888);

  spec.scaleMode = QStringLiteral("fit");
  StaticImageRenderer fitRenderer(spec);
  failures += check(fitRenderer.start(&error), "fit start");
  const QImage fit = fitRenderer.lastFrame().convertToFormat(QImage::Format_RGBA8888);
  failures += check(fit.size() == QSize(320, 240), "fit size");
  failures += check(hashPixels(fit) != hashPixels(cover), "fit != cover pixels");

  spec.scaleMode = QStringLiteral("stretch");
  StaticImageRenderer stretchRenderer(spec);
  failures += check(stretchRenderer.start(&error), "stretch start");
  const QImage stretch =
      stretchRenderer.lastFrame().convertToFormat(QImage::Format_RGBA8888);
  failures += check(stretch.size() == QSize(320, 240), "stretch size");
  failures += check(hashPixels(stretch) != hashPixels(cover),
                    "stretch != cover pixels");

  failures += check(!StaticImageRenderer::defaultFrame(64, 64).isNull(),
                    "default frame available");

  // A new bridge starts with the saved still, put back where each screen looks
  // at the picture; without a still there is no start frame.
  qputenv("XDG_DATA_HOME", dir.filePath(QStringLiteral("data")).toUtf8());
  failures += check(StaticImageRenderer::startFrame({}, 320, 180).isNull(),
                    "no still: no start frame");
  QImage still(64, 36, QImage::Format_RGB32);  // red left half, blue right half
  still.fill(Qt::red);
  for (int y = 0; y < still.height(); ++y) {
    for (int x = still.width() / 2; x < still.width(); ++x) still.setPixelColor(x, y, Qt::blue);
  }
  failures += check(QDir().mkpath(dir.filePath(QStringLiteral("data/altpaper"))) &&
                        still.save(dir.filePath(QStringLiteral("data/altpaper/wallpaper-still.png"))),
                    "still fixture written");
  // What a screen shows of the bridge picture, as RendererManager::lastFrame()
  // and the frame plugin compose it.
  const auto shown = [](const QImage &bridge, const altpaper::ScreenView &view) {
    QImage screen(view.screen, QImage::Format_RGBA8888);
    screen.fill(Qt::black);
    const QImage picture = view.placement.flip ? bridge.flipped(Qt::Horizontal) : bridge;
    QPainter(&screen).drawImage(
        altpaper::placeRect(view.frame, QSizeF(picture.size()), view.placement), picture);
    return screen;
  };
  const auto isStill = [](const QImage &screen) {
    return screen.pixelColor(screen.width() / 4, screen.height() / 2) == QColor(Qt::red) &&
           screen.pixelColor(screen.width() * 3 / 4, screen.height() / 2) == QColor(Qt::blue) &&
           screen.pixelColor(2, 2) == QColor(Qt::red) &&
           screen.pixelColor(screen.width() - 3, screen.height() - 3) == QColor(Qt::blue);
  };
  // No layout: the picture fills the screen, whatever the bridge's shape.
  const altpaper::ScreenView plain{QString(), QSize(320, 180), QRectF(0, 0, 320, 180), {}};
  failures += check(isStill(shown(StaticImageRenderer::startFrame({}, 320, 180), plain)),
                    "start frame is the saved still");
  failures += check(isStill(shown(StaticImageRenderer::startFrame({}, 400, 400), plain)),
                    "a square bridge still shows the whole still");
  // Mirrored, zoomed and off centre: placed again, the still lands unchanged.
  altpaper::ScreenView placed = plain;
  placed.placement.flip = true;
  placed.placement.zoom = 2.0;
  placed.placement.ox = 0.5;
  failures += check(isStill(shown(StaticImageRenderer::startFrame({placed}, 320, 180), placed)),
                    "a placed view shows the still unchanged");
  // A span: every screen that looks at the bridge shows the still.
  const altpaper::ScreenView left{QStringLiteral("*"), QSize(320, 180), QRectF(0, 0, 640, 180), {}};
  const altpaper::ScreenView right{QStringLiteral("*"), QSize(320, 180),
                                   QRectF(-320, 0, 640, 180), {}};
  const QImage spanStart = StaticImageRenderer::startFrame({left, right}, 640, 180);
  failures += check(isStill(shown(spanStart, left)) && isStill(shown(spanStart, right)),
                    "both screens of a span show the still");

  // The crash and safe-mode picture of a span over three 2560x1440 screens:
  // the bridge holds 7680x1440, so the picture must keep that shape.
  spec.scaleMode = QStringLiteral("cover");
  spec.width = 7680;
  spec.height = 1440;
  StaticImageRenderer spanRenderer(spec);
  failures += check(spanRenderer.start(&error), "span start");
  const QSize span = spanRenderer.lastFrame().size();
  std::fprintf(stdout, "span fallback %dx%d\n", span.width(), span.height());
  failures += check(qAbs(span.width() * 1440.0 / (span.height() * 7680.0) - 1.0) < 0.01,
                    "span fallback keeps the 16:3 shape");

  if (failures != 0) {
    return 1;
  }
  std::fprintf(stdout, "ALL TESTS PASSED\n");
  return 0;
}
