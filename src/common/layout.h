#pragma once

// One wallpaper on several screens, and where the picture sits.  The daemon
// writes the result to $XDG_RUNTIME_DIR/altpaper-layout.json; every Plasma
// view and every daemon snapshot places pictures with placeRect().

#include <QJsonArray>
#include <QJsonObject>
#include <QRectF>
#include <QSize>
#include <QString>

#include <algorithm>
#include <optional>
#include <utility>

namespace altpaper {

// Key of the one renderer that feeds all screens in clone and span.
inline const QString kSharedOutput = QStringLiteral("*");
inline const QString kLayoutFileName = QStringLiteral("altpaper-layout.json");

inline bool validFit(const QString &fit) {
  return fit == QLatin1String("fill") || fit == QLatin1String("fit") ||
         fit == QLatin1String("stretch") || fit == QLatin1String("centre");
}

inline bool validLayoutMode(const QString &mode) {
  return mode == QLatin1String("separate") || mode == QLatin1String("clone") ||
         mode == QLatin1String("span");
}

struct Placement {
  QString fit = QStringLiteral("fill");
  double ox = 0.0;  // -1 left edge, 0 centred, 1 right edge
  double oy = 0.0;
  double zoom = 1.0;  // Wallpaper Engine's alignmentz: the picture grows from its place
  bool flip = false;  // mirrored left to right (alignmentfliph)
  // Wallpaper Engine's colour options (wec_brs, wec_con, wec_sat): -1..1, 0 unchanged.
  double brightness = 0.0;
  double contrast = 0.0;
  double saturation = 0.0;

  static constexpr double kMinZoom = 1.0;
  static constexpr double kMaxZoom = 4.0;

  bool operator==(const Placement &) const = default;

  QJsonObject toJson() const {
    return {{"fit", fit},           {"ox", ox},
            {"oy", oy},             {"zoom", zoom},
            {"flip", flip},         {"brightness", brightness},
            {"contrast", contrast}, {"saturation", saturation}};
  }

  // Keeps `fallback` for anything missing or invalid.
  static Placement fromJson(const QJsonObject &json, Placement fallback) {
    const QString fit = json.value("fit").toString();
    if (validFit(fit)) fallback.fit = fit;
    fallback.ox = std::clamp(json.value("ox").toDouble(fallback.ox), -1.0, 1.0);
    fallback.oy = std::clamp(json.value("oy").toDouble(fallback.oy), -1.0, 1.0);
    fallback.zoom = std::clamp(json.value("zoom").toDouble(fallback.zoom), kMinZoom, kMaxZoom);
    fallback.flip = json.value("flip").toBool(fallback.flip);
    for (auto [key, value] : {std::pair{"brightness", &fallback.brightness},
                              std::pair{"contrast", &fallback.contrast},
                              std::pair{"saturation", &fallback.saturation}})
      *value = std::clamp(json.value(key).toDouble(*value), -1.0, 1.0);
    return fallback;
  }
};

// The picture's rectangle for a frame; it may reach outside the frame (crop)
// or leave part of it empty.  `picture` is in the same units as `frame`: its
// own size matters only for "centre", otherwise just its shape.
inline QRectF placeRect(const QRectF &frame, const QSizeF &picture, const Placement &p) {
  if (frame.isEmpty() || picture.isEmpty()) return frame;
  QSizeF size = frame.size();
  if (p.fit == QLatin1String("centre")) {
    size = picture;
  } else if (p.fit != QLatin1String("stretch")) {
    size = picture.scaled(frame.size(), p.fit == QLatin1String("fit")
                                            ? Qt::KeepAspectRatio
                                            : Qt::KeepAspectRatioByExpanding);
  }
  size *= p.zoom;
  return QRectF(QPointF(frame.x() + (frame.width() - size.width()) * (0.5 + p.ox / 2),
                        frame.y() + (frame.height() - size.height()) * (0.5 + p.oy / 2)),
                size);
}

// Where `point` (a screen pixel) lands on the placed picture, 0..1 from its
// top-left as the renderer draws it; nullopt on the border around it.
inline std::optional<QPointF> pointOnPicture(const QRectF &frame, const QSizeF &picture,
                                             const Placement &p, const QPointF &point) {
  const QRectF rect = placeRect(frame, picture, p);
  if (rect.isEmpty()) return std::nullopt;
  QPointF at((point.x() - rect.x()) / rect.width(), (point.y() - rect.y()) / rect.height());
  if (p.flip) at.setX(1.0 - at.x());
  if (at.x() < 0.0 || at.x() > 1.0 || at.y() < 0.0 || at.y() > 1.0) return std::nullopt;
  return at;
}

// What one screen shows.  Physical pixels.
struct ScreenView {
  QString source;  // renderer output that feeds this screen
  QSize screen;
  QRectF frame;    // area the picture is placed in, relative to the screen
  Placement placement;

  bool operator==(const ScreenView &) const = default;

  QJsonObject toJson() const {
    QJsonObject json = placement.toJson();
    json.insert("source", source);
    json.insert("screen", QJsonArray{screen.width(), screen.height()});
    json.insert("frame", QJsonArray{frame.x(), frame.y(), frame.width(), frame.height()});
    return json;
  }

  static ScreenView fromJson(const QJsonObject &json) {
    const QJsonArray s = json.value("screen").toArray();
    const QJsonArray f = json.value("frame").toArray();
    return {json.value("source").toString(),
            QSize(s.at(0).toInt(), s.at(1).toInt()),
            QRectF(f.at(0).toDouble(), f.at(1).toDouble(), f.at(2).toDouble(),
                   f.at(3).toDouble()),
            Placement::fromJson(json, {})};
  }
};

// The screen on a picture of that size, in picture pixels: placeRect() undone,
// mirror included.  It reaches outside the picture where the screen shows a
// border around it.
inline QRectF screenOnPicture(const ScreenView &view, const QSizeF &picture) {
  const QRectF placed = placeRect(view.frame, picture, view.placement);
  if (placed.isEmpty()) return {};
  const double kx = picture.width() / placed.width();
  const double ky = picture.height() / placed.height();
  QRectF on(-placed.x() * kx, -placed.y() * ky, view.screen.width() * kx,
            view.screen.height() * ky);
  if (view.placement.flip) on.moveLeft(picture.width() - on.right());
  return on;
}

}  // namespace altpaper
