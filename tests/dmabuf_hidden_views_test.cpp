// Views of one output that stop drawing (window unmapped, screen off) must not
// freeze the picture for the views that still draw.  A stopped view that kept
// the buffer it last drew plus the newest one used to pin, with a second such
// view, all three buffers, so the producer found nothing to draw into.
#include "../src/bridge/dmabuf_relay.h"
#include "../src/plasma/view_frames.h"

#include <QCoreApplication>
#include <QTemporaryDir>

#include <sys/mman.h>
#include <unistd.h>

#include <string>
#include <vector>

#include <cstdio>

namespace dmabuf = anispaper::dmabuf;

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      std::fprintf(stderr, "dmabuf_hidden_views_test:%d: %s\n", __LINE__,    \
                   #condition);                                              \
      return 1;                                                              \
    }                                                                        \
  } while (0)

namespace {
void spin() {
  for (int i = 0; i < 5; ++i) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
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

// DmabufFrameItem without the GPU: same frame bookkeeping.
struct View {
  int socket = -1;
  bool drawing = true;
  ViewFrames frames;
  int drawn = 0;
  int waited = 0;  // refreshes the pending frame has waited: the idle timer

  void release(const ViewFrames::Frame &frame) const {
    dmabuf::signal(socket, dmabuf::kRelease, frame.index, frame.generation);
  }
  void read() {
    dmabuf::Buffer message;
    while (dmabuf::receive(socket, message) == 1) {
      dmabuf::closeFds(message);
      if (message.info.type != dmabuf::kFrame) continue;
      if (frames.receive({true, message.info.generation, message.info.index},
                         [this](const ViewFrames::Frame &f) { release(f); })) {
        waited = 0;
      }
    }
  }
  // updatePaintNode: only runs while the window is shown.  Otherwise the idle
  // timer fires, here after as many 60 Hz refreshes as fit in it.
  void draw() {
    if (!frames.pending.valid) return;
    if (!drawing) {
      if (++waited == ViewFrames::kIdleMs * 60 / 1000) {
        frames.idle([this](const ViewFrames::Frame &f) { release(f); });
      }
      return;
    }
    frames.draw([this](const ViewFrames::Frame &f) { release(f); });
    ++drawn;
  }
};
// `count` views of one output; all but the last stop drawing, one refresh
// apart, so each stopped one last drew a different buffer.
int run(int count) {
  const QString name = QStringLiteral("TEST-%1").arg(count);
  const std::string childPath = dmabuf::socketPath("producer-" + std::to_string(count));
  dmabuf::Server child;
  CHECK(child.listen(childPath));
  child.setBuffers(fakeBuffers());
  DmabufRelay relay(name);
  CHECK(relay.setProducer(QString::fromStdString(childPath)));

  std::vector<View> views(count);
  for (View &view : views) {
    view.socket = dmabuf::connectTo(dmabuf::socketPath(name.toStdString()));
    CHECK(view.socket >= 0);
    dmabuf::signal(view.socket, dmabuf::kNeedCpu, 0);
  }

  // One display refresh: the child draws if it can, every view reads and the
  // shown ones draw.
  uint64_t frameNo = 0;
  const auto tick = [&] {
    spin();
    child.service();
    const int slot = child.acquire();
    if (slot >= 0) child.publish(static_cast<uint32_t>(slot), ++frameNo);
    spin();
    for (View &view : views) view.read();
    for (View &view : views) view.draw();
    spin();
  };

  for (int i = 0; i < 10; ++i) tick();
  CHECK(views.back().drawn >= 8);

  for (int i = 0; i + 1 < count; ++i) {
    views[i].drawing = false;
    tick();
  }
  for (int i = 0; i < 10; ++i) tick();

  const int before = views.back().drawn;
  for (int i = 0; i < 30; ++i) tick();
  std::fprintf(stderr, "visible view drew %d of 30 frames with %d stopped views\n",
               views.back().drawn - before, count - 1);
  CHECK(views.back().drawn - before >= 25);

  // Every view comes back: all of them draw again.
  for (View &view : views) view.drawing = true;
  for (int i = 0; i < 5; ++i) tick();
  std::vector<int> again;
  for (const View &view : views) again.push_back(view.drawn);
  for (int i = 0; i < 10; ++i) tick();
  for (int i = 0; i < count; ++i) CHECK(views[i].drawn - again[i] >= 8);
  for (View &view : views) ::close(view.socket);
  return 0;
}
}  // namespace

int main(int argc, char **argv) {
  QTemporaryDir runtime;
  qputenv("XDG_RUNTIME_DIR", runtime.path().toLocal8Bit());
  QCoreApplication app(argc, argv);
  for (int count = 3; count <= 4; ++count) {
    if (const int failed = run(count)) return failed;
  }
  return 0;
}
