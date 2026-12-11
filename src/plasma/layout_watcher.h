#pragma once

// Reads the daemon's layout file for one screen and places pictures on it.

#include "../common/layout.h"

#include <QDir>
#include <QFile>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QObject>

class LayoutWatcher : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString output READ output WRITE setOutput NOTIFY changed)
  // The renderer to show: this screen's, or the shared one.
  Q_PROPERTY(QString source READ source NOTIFY changed)
  // Read it in bindings that call pictureRect(), so they run again.
  Q_PROPERTY(int revision READ revision NOTIFY changed)
  // Mirror the picture left to right.
  Q_PROPERTY(bool flip READ flip NOTIFY changed)
  // Colour changes, -1..1 with 0 unchanged (MultiEffect's scale).
  Q_PROPERTY(qreal brightness READ brightness NOTIFY changed)
  Q_PROPERTY(qreal contrast READ contrast NOTIFY changed)
  Q_PROPERTY(qreal saturation READ saturation NOTIFY changed)

 public:
  explicit LayoutWatcher(QObject *parent = nullptr) : QObject(parent) {
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtime.isEmpty()) return;
    path_ = QDir(runtime).filePath(anispaper::kLayoutFileName);
    // The directory: the file is replaced by rename and may not exist yet.
    watcher_.addPath(runtime);
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { reload(); });
  }

  QString output() const { return output_; }
  void setOutput(const QString &output) {
    if (output_ == output) return;
    output_ = output;
    view_ = {};
    reload();
    notify();
  }
  QString source() const { return view_.source.isEmpty() ? output_ : view_.source; }
  int revision() const { return revision_; }
  bool flip() const { return view_.placement.flip; }
  qreal brightness() const { return view_.placement.brightness; }
  qreal contrast() const { return view_.placement.contrast; }
  qreal saturation() const { return view_.placement.saturation; }

  // Where the whole picture goes, in item coordinates; may exceed the item.
  Q_INVOKABLE QRectF pictureRect(qreal width, qreal height, int pictureWidth,
                                 int pictureHeight) const {
    const QRectF item(0, 0, width, height);
    QRectF frame = item;
    qreal kx = 1.0, ky = 1.0;  // item units per screen pixel
    if (!view_.screen.isEmpty()) {
      kx = width / view_.screen.width();
      ky = height / view_.screen.height();
      frame = QRectF(view_.frame.x() * kx, view_.frame.y() * ky,
                     view_.frame.width() * kx, view_.frame.height() * ky);
    }
    return anispaper::placeRect(frame, QSizeF(pictureWidth * kx, pictureHeight * ky),
                                view_.placement);
  }

 signals:
  void changed();

 private:
  void notify() {
    ++revision_;
    emit changed();
  }

  void reload() {
    QFile file(path_);
    if (output_.isEmpty() || !file.open(QIODevice::ReadOnly)) return;
    const auto next = anispaper::ScreenView::fromJson(
        QJsonDocument::fromJson(file.read(64 * 1024))
            .object().value("outputs").toObject()
            .value(output_).toObject());
    if (next == view_) return;
    view_ = next;
    notify();
  }

  QFileSystemWatcher watcher_;
  QString path_;
  QString output_;
  anispaper::ScreenView view_;  // empty until the daemon describes this screen
  int revision_ = 0;
};
