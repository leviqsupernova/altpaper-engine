#pragma once

#include "../bridge/dmabuf_channel.h"
#include "view_frames.h"

#include <QQuickItem>
#include <QSocketNotifier>
#include <QTimer>

#include <memory>
#include <vector>

// Shows the newest dmabuf of a zero-copy producer as a texture.  Stays
// inactive (and paints nothing) when no producer is reachable or the buffers
// cannot be imported, so the SHM Image underneath remains the picture.
class DmabufFrameItem : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(QString output READ output WRITE setOutput NOTIFY outputChanged)
  Q_PROPERTY(bool active READ active NOTIFY activeChanged)
  Q_PROPERTY(int frameWidth READ frameWidth NOTIFY frameSizeChanged)
  Q_PROPERTY(int frameHeight READ frameHeight NOTIFY frameSizeChanged)

 public:
  explicit DmabufFrameItem(QQuickItem *parent = nullptr);
  ~DmabufFrameItem() override;

  QString output() const { return output_; }
  void setOutput(const QString &output);
  bool active() const { return active_; }
  int frameWidth() const { return width_; }
  int frameHeight() const { return height_; }

 signals:
  void outputChanged();
  void activeChanged();
  void frameSizeChanged();

 protected:
  QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override;
  void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;

 private:
  using Ring = std::vector<anispaper::dmabuf::Buffer>;
  using Frame = ViewFrames::Frame;

  void connectToProducer();
  void disconnectFromProducer();
  void readSocket();
  void reply(uint32_t type, const Frame &frame);
  void setActive(bool active);
  void fail();
  void drop();

  QString output_;
  int socket_ = -1;
  std::unique_ptr<QSocketNotifier> notifier_;
  QTimer retry_;
  QTimer idle_;  // runs while a frame waits to be drawn

  // Written on the GUI thread; updatePaintNode reads them while the GUI
  // thread is blocked, so no lock is needed.
  std::shared_ptr<Ring> next_;  // complete buffer set awaiting its first frame
  // The set being shown; kept so a rebuilt scene graph can import it again.
  std::shared_ptr<Ring> ring_;
  Ring partial_;
  ViewFrames frames_;
  int width_ = 0;
  int height_ = 0;
  bool active_ = false;
  bool failed_ = false;
};
