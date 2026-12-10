// Zero-copy channel without a GPU: memfds stand in for dmabufs.  Covers the
// buffer hand-over, busy/release accounting, the CPU fallback decision, the
// daemon relay and the view's source rectangle.
#include "../src/bridge/dmabuf_relay.h"
#include "../src/plasma/frame_geometry.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTemporaryDir>

#include <sys/mman.h>

#include <cstdio>

namespace dmabuf = anispaper::dmabuf;

#define CHECK(condition)                                                \
  do {                                                                  \
    if (!(condition)) {                                                 \
      std::fprintf(stderr, "dmabuf_channel_test:%d: %s\n", __LINE__,    \
                   #condition);                                         \
      return 1;                                                         \
    }                                                                   \
  } while (0)

namespace {
void spin() {
  for (int i = 0; i < 5; ++i) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

std::vector<dmabuf::Buffer> fakeBuffers() {
  std::vector<dmabuf::Buffer> buffers(3);
  for (auto &buffer : buffers) {
    buffer.info.width = 64;
    buffer.info.height = 64;
    buffer.info.planes = 1;
    buffer.fd[0] = ::memfd_create("anis-test", MFD_CLOEXEC);
  }
  return buffers;
}

// Next message of `type`, discarding others.
bool next(int socket, uint32_t type, dmabuf::Message &out) {
  dmabuf::Buffer buffer;
  while (dmabuf::receive(socket, buffer) == 1) {
    dmabuf::closeFds(buffer);
    if (buffer.info.type == type) {
      out = buffer.info;
      return true;
    }
  }
  return false;
}

}  // namespace

int main(int argc, char **argv) {
  QTemporaryDir runtime;
  qputenv("XDG_RUNTIME_DIR", runtime.path().toLocal8Bit());
  QCoreApplication app(argc, argv);

  // The "child": a producer server.  The relay connects to it, two views
  // connect to the relay.
  const std::string childPath = dmabuf::socketPath("producer-1");
  dmabuf::Server child;
  CHECK(child.listen(childPath));
  child.setBuffers(fakeBuffers());
  CHECK(child.cpuNeeded());  // nobody connected: shared memory must flow

  DmabufRelay relay(QStringLiteral("TEST-1"));
  int relayed = 0;
  relay.onFrame = [&relayed] { ++relayed; };
  CHECK(!relay.setProducer(QStringLiteral("/tmp/anis-no-such.sock")));
  CHECK(relay.setProducer(QString::fromStdString(childPath)));
  child.service();
  spin();
  child.service();
  CHECK(child.cpuNeeded());  // relay has no view yet

  const std::string viewPath = dmabuf::socketPath("TEST-1");
  const int first = dmabuf::connectTo(viewPath);
  const int second = dmabuf::connectTo(viewPath);
  CHECK(first >= 0 && second >= 0);
  spin();
  CHECK(relay.cpuNeeded());  // not until each view says it samples buffers
  CHECK(dmabuf::signal(first, dmabuf::kNeedCpu, 0));
  CHECK(dmabuf::signal(second, dmabuf::kNeedCpu, 0));
  spin();
  child.service();
  CHECK(!child.cpuNeeded());  // both views import buffers
  CHECK(!relay.cpuNeeded());

  // A snapshot (preview.frame) keeps CPU frames on for a while, so a caller
  // that polls does not block the daemon on a readback every time.
  relay.holdCpu(300);
  spin();
  child.service();
  CHECK(relay.cpuNeeded() && child.cpuNeeded());
  QElapsedTimer held;
  held.start();
  while (held.elapsed() < 400) spin();
  child.service();
  CHECK(!relay.cpuNeeded() && !child.cpuNeeded());

  // One buffer description with an fd per slot reaches each view.
  dmabuf::Buffer received;
  int buffers = 0;
  uint32_t generation = 0;
  while (dmabuf::receive(first, received) == 1) {
    if (received.info.type == dmabuf::kBuffer && received.fd[0] >= 0) ++buffers;
    generation = received.info.generation;
    dmabuf::closeFds(received);
  }
  CHECK(buffers == 3);

  // A buffer message out of order is dropped instead of completing a bad ring.
  std::vector<dmabuf::Buffer> ring;
  dmabuf::Buffer stray;
  stray.info.index = 1;
  stray.info.count = 2;
  CHECK(!dmabuf::collect(ring, stray) && ring.empty());

  child.publish(0, 1);
  spin();
  child.service();
  dmabuf::Message frame;
  CHECK(next(first, dmabuf::kFrame, frame) && frame.index == 0);
  CHECK(next(second, dmabuf::kFrame, frame) && frame.index == 0);
  CHECK(relayed == 1);

  child.publish(1, 2);
  spin();
  child.service();
  CHECK(child.busy(0));  // both views still show buffer 0
  CHECK(child.acquire() == 2);
  dmabuf::signal(first, dmabuf::kRelease, 0, generation);
  spin();
  child.service();
  CHECK(child.busy(0));  // one view still holds it
  dmabuf::signal(second, dmabuf::kRelease, 0, generation);
  spin();
  child.service();
  CHECK(!child.busy(0));
  CHECK(child.busy(1));  // the newest picture is never handed back

  // A view that cannot import turns CPU frames back on and holds nothing.
  dmabuf::signal(second, dmabuf::kFailed, 0, generation);
  spin();
  child.service();
  CHECK(child.cpuNeeded());

  // A snapshot request reaches the child exactly once.
  CHECK(!child.takeSnapshotRequest());
  CHECK(relay.requestSnapshot());
  child.service();
  CHECK(child.takeSnapshotRequest());
  CHECK(!child.takeSnapshotRequest());

  // Replacing the renderer keeps the views connected; end() tells them.
  relay.dropProducer();
  CHECK(!relay.hasProducer());
  relay.end();
  CHECK(next(first, dmabuf::kEnd, frame));
  ::close(first);
  ::close(second);
  spin();
  CHECK(relay.cpuNeeded());

  using anispaper::placeFrame;
  const QSizeF full(2560, 1440);
  // Cover crops the frame to the item's shape.
  auto placed = placeFrame(full, {}, QSizeF(1000, 1000), QStringLiteral("cover"));
  CHECK(placed.source == QRectF(560, 0, 1440, 1440));
  CHECK(placed.target == QRectF(0, 0, 1000, 1000));
  // A span: this screen shows the right half of a shared producer.
  placed = placeFrame(full, QRectF(1280, 0, 1280, 1440), QSizeF(1280, 1440),
                      QStringLiteral("cover"));
  CHECK(placed.source == QRectF(1280, 0, 1280, 1440));
  placed = placeFrame(full, {}, QSizeF(1000, 1000), QStringLiteral("fit"));
  CHECK(placed.target == QRectF(0, 218.75, 1000, 562.5));
  CHECK(placeFrame(full, QRectF(9000, 0, 10, 10), QSizeF(10, 10), QStringLiteral("cover"))
            .source.isEmpty());
  return 0;
}
