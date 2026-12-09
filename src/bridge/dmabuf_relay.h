#pragma once

// Daemon side of the zero-copy channel for one output.  It is a consumer of
// the current renderer child and a producer for every Plasma view of that
// output.  It outlives renderer replacement: views keep the old picture until
// the new child publishes its first frame.

#include "dmabuf_channel.h"
#include "frame_bridge.h"

#include <QHash>
#include <QSocketNotifier>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <memory>
#include <utility>

class DmabufRelay final {
 public:
  // Called for every picture received from the child.
  std::function<void()> onFrame;

  explicit DmabufRelay(const QString &output) {
    const std::string path = anispaper::dmabuf::socketPath(
        sanitizeBridgeOutput(output).toStdString());
    cpuHold_.setSingleShot(true);
    QObject::connect(&cpuHold_, &QTimer::timeout, &cpuHold_, [this] { update(); });
    if (!server_.listen(path)) return;
    listenNotifier_ = std::make_unique<QSocketNotifier>(server_.listenFd(),
                                                        QSocketNotifier::Read);
    QObject::connect(listenNotifier_.get(), &QSocketNotifier::activated,
                     listenNotifier_.get(), [this] { update(); });
  }

  ~DmabufRelay() {
    dropProducer();
    qDeleteAll(clientNotifiers_);
  }

  DmabufRelay(const DmabufRelay &) = delete;
  DmabufRelay &operator=(const DmabufRelay &) = delete;

  bool setProducer(const QString &path) {
    dropProducer();
    producer_ = anispaper::dmabuf::connectTo(path.toStdString());
    if (producer_ < 0) return false;
    producerPath_ = path;
    producerNotifier_ = std::make_unique<QSocketNotifier>(producer_, QSocketNotifier::Read);
    QObject::connect(producerNotifier_.get(), &QSocketNotifier::activated,
                     producerNotifier_.get(), [this] { readProducer(); });
    sentCpuNeeded_ = -1;
    update();
    return true;
  }

  // Forgets the child.  Views keep showing its last picture.
  void dropProducer() {
    if (producerNotifier_) {
      producerNotifier_->setEnabled(false);
      producerNotifier_.release()->deleteLater();
    }
    if (producer_ >= 0) {
      ::close(producer_);
      // A killed child cannot unlink its own socket.
      ::unlink(producerPath_.toLocal8Bit().constData());
    }
    producer_ = -1;
    producerPath_.clear();
    anispaper::dmabuf::closeFds(partial_);
    owed_ = 0;
    latest_ = -1;
  }

  // The output is no longer fed by a zero-copy renderer.
  void end() {
    dropProducer();
    server_.end();
    syncClientNotifiers();  // end() closes views that stopped reading
  }

  bool hasProducer() const { return producer_ >= 0; }
  // The current child has delivered a picture, not just connected.
  bool hasFrame() const { return latest_ >= 0; }
  // False when every view imports the buffers: no CPU frames are produced.
  bool cpuNeeded() const { return server_.cpuNeeded() || cpuHold_.isActive(); }

  // Keeps CPU frames coming for `ms` even if no view needs them (snapshots).
  void holdCpu(int ms) {
    cpuHold_.start(ms);
    update();
  }

  bool requestSnapshot() { return reply(anispaper::dmabuf::kSnapshot, 0); }

 private:
  bool reply(uint32_t type, uint32_t index) {
    return producer_ >= 0 && anispaper::dmabuf::signal(
        producer_, static_cast<anispaper::dmabuf::Type>(type), index, producerGeneration_);
  }

  void readProducer() {
    anispaper::dmabuf::Buffer incoming;
    int state = 0;
    while (producer_ >= 0 &&
           (state = anispaper::dmabuf::receive(producer_, incoming)) == 1) {
      const anispaper::dmabuf::Message info = incoming.info;
      if (info.type == anispaper::dmabuf::kBuffer) {
        if (info.index == 0) {
          producerGeneration_ = info.generation;
          owed_ = 0;
          latest_ = -1;
        }
        if (anispaper::dmabuf::collect(partial_, incoming)) {
          server_.setBuffers(std::move(partial_));
          partial_.clear();
        }
        continue;
      }
      anispaper::dmabuf::closeFds(incoming);
      if (info.type == anispaper::dmabuf::kFrame &&
          info.generation == producerGeneration_ &&
          info.index < anispaper::dmabuf::kMaxBuffers) {
        latest_ = static_cast<int>(info.index);
        owed_ |= 1u << info.index;
        server_.publish(info.index, info.frameNo);
        if (onFrame) onFrame();
      }
    }
    if (state < 0) dropProducer();
    update();
  }

  // Accepts views, collects their releases and returns free buffers.
  void update() {
    server_.service();
    syncClientNotifiers();
    if (producer_ < 0) return;
    const int needed = cpuNeeded() ? 1 : 0;
    if (needed != sentCpuNeeded_ && reply(anispaper::dmabuf::kNeedCpu, needed)) {
      sentCpuNeeded_ = needed;
    }
    for (uint32_t i = 0; i < anispaper::dmabuf::kMaxBuffers; ++i) {
      // The newest picture stays held: a view may connect and be handed it.
      if (!(owed_ & (1u << i)) || static_cast<int>(i) == latest_ || server_.busy(i)) {
        continue;
      }
      if (reply(anispaper::dmabuf::kRelease, i)) owed_ &= ~(1u << i);
    }
  }

  void syncClientNotifiers() {
    const std::vector<int> fds = server_.clientFds();
    for (auto it = clientNotifiers_.begin(); it != clientNotifiers_.end();) {
      if (std::find(fds.begin(), fds.end(), it.key()) != fds.end()) {
        ++it;
        continue;
      }
      it.value()->setEnabled(false);
      it.value()->deleteLater();
      it = clientNotifiers_.erase(it);
    }
    for (const int fd : fds) {
      if (clientNotifiers_.contains(fd)) continue;
      auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read);
      QObject::connect(notifier, &QSocketNotifier::activated, notifier,
                       [this] { update(); });
      clientNotifiers_.insert(fd, notifier);
    }
  }

  anispaper::dmabuf::Server server_;
  std::unique_ptr<QSocketNotifier> listenNotifier_;
  std::unique_ptr<QSocketNotifier> producerNotifier_;
  QHash<int, QSocketNotifier *> clientNotifiers_;
  std::vector<anispaper::dmabuf::Buffer> partial_;
  QString producerPath_;
  int producer_ = -1;
  uint32_t producerGeneration_ = 0;
  uint32_t owed_ = 0;
  int latest_ = -1;
  int sentCpuNeeded_ = -1;
  QTimer cpuHold_;
};
