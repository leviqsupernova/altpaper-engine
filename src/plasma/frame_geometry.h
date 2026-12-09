#pragma once

#include <QRectF>
#include <QString>

namespace anispaper {

struct FramePlacement {
  QRectF target;  // item coordinates
  QRectF source;  // buffer pixels
};

// Places the `region` of a frame (empty = whole frame) into an item.  A region
// smaller than the frame is how several screens share one producer.
inline FramePlacement placeFrame(const QSizeF &frame, const QRectF &region,
                                 const QSizeF &item, const QString &fillMode) {
  const QRectF whole(QPointF(0, 0), frame);
  const QRectF source = region.isEmpty() ? whole : region.intersected(whole);
  const QRectF target(QPointF(0, 0), item);
  if (source.isEmpty() || item.isEmpty()) return {};
  if (fillMode == QStringLiteral("stretch")) return {target, source};
  if (fillMode == QStringLiteral("fit")) {
    const QSizeF size = source.size().scaled(item, Qt::KeepAspectRatio);
    return {QRectF(QPointF((item.width() - size.width()) / 2,
                           (item.height() - size.height()) / 2),
                   size),
            source};
  }
  const QSizeF crop = item.scaled(source.size(), Qt::KeepAspectRatio);
  return {target, QRectF(QPointF(source.x() + (source.width() - crop.width()) / 2,
                                 source.y() + (source.height() - crop.height()) / 2),
                         crop)};
}

}  // namespace anispaper
