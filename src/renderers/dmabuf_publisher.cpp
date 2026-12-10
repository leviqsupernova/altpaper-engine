#include "dmabuf_publisher.h"

#include <QByteArray>
#include <QHash>
#include <QSocketNotifier>

#include <algorithm>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

// Plain GL here, no Qt GL headers: the exporter shared with the scene engine
// takes whatever declarations its includer brings.
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#define EGL_NO_X11
#define ANISPAPER_GL_PROTOTYPES
#include "../scene_engine/dmabuf_export.h"

struct DmabufPublisher::Impl {
  explicit Impl(DmabufPublisher *owner) : owner(owner) {}

  ~Impl() {
    qDeleteAll(clients);
    server.close();
    glDeleteFramebuffers(anispaper::DmabufRing::kCount, ring.fbo);
    glDeleteTextures(anispaper::DmabufRing::kCount, ring.texture);
  }

  void service() {
    server.service();
    syncNotifiers();
    if (server.takeSnapshotRequest()) {
      QMetaObject::invokeMethod(listen.get(), [this] {
        if (owner->onSnapshot) owner->onSnapshot();
      }, Qt::QueuedConnection);
    }
  }

  void syncNotifiers() {
    const std::vector<int> fds = server.clientFds();
    for (auto it = clients.begin(); it != clients.end();) {
      if (std::find(fds.begin(), fds.end(), it.key()) != fds.end()) {
        ++it;
        continue;
      }
      it.value()->setEnabled(false);
      it.value()->deleteLater();
      it = clients.erase(it);
    }
    for (const int fd : fds) {
      if (clients.contains(fd)) continue;
      auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read);
      QObject::connect(notifier, &QSocketNotifier::activated, notifier,
                       [this] { service(); });
      clients.insert(fd, notifier);
    }
  }

  DmabufPublisher *owner;
  anispaper::DmabufRing ring;
  anispaper::dmabuf::Server server;
  std::unique_ptr<QSocketNotifier> listen;
  QHash<int, QSocketNotifier *> clients;
  int width = 0;
  int height = 0;
  int drawing = -1;
  int latest = -1;
  uint64_t frameNo = 0;
};

DmabufPublisher::DmabufPublisher() = default;
DmabufPublisher::~DmabufPublisher() = default;

bool DmabufPublisher::start(int width, int height) {
  if (qEnvironmentVariableIntValue("ANISPAPER_NO_DMABUF") != 0) return false;
  auto impl = std::make_unique<Impl>(this);
  impl->width = width;
  impl->height = height;
  std::vector<anispaper::dmabuf::Buffer> buffers;
  const std::string path = anispaper::dmabuf::socketPath(
      "producer-" + std::to_string(::getpid()));
  if (!impl->ring.initialize(width, height, buffers) || !impl->server.listen(path)) {
    anispaper::dmabuf::closeFds(buffers);
    return false;
  }
  impl->server.setBuffers(std::move(buffers));
  impl->listen = std::make_unique<QSocketNotifier>(impl->server.listenFd(),
                                                   QSocketNotifier::Read);
  QObject::connect(impl->listen.get(), &QSocketNotifier::activated,
                   impl->listen.get(), [ptr = impl.get()] { ptr->service(); });
  impl_ = std::move(impl);
  return true;
}

void DmabufPublisher::stop() { impl_.reset(); }

bool DmabufPublisher::active() const { return impl_ != nullptr; }

unsigned int DmabufPublisher::beginFrame() {
  if (!impl_) return 0;
  impl_->service();
  impl_->drawing = impl_->server.acquire();
  return impl_->drawing < 0 ? 0 : impl_->ring.fbo[impl_->drawing];
}

void DmabufPublisher::endFrame() {
  if (!impl_ || impl_->drawing < 0) return;
  // Consumers treat the buffer as opaque; force alpha.
  const GLfloat opaque[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  glBindFramebuffer(GL_FRAMEBUFFER, impl_->ring.fbo[impl_->drawing]);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
  glClearBufferfv(GL_COLOR, 0, opaque);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  // Announce only a finished buffer; this is also the back-pressure.
  if (const GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) {
    glClientWaitSync(done, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000);
    glDeleteSync(done);
  }
  impl_->latest = impl_->drawing;
  impl_->drawing = -1;
  impl_->server.publish(static_cast<uint32_t>(impl_->latest), ++impl_->frameNo);
  impl_->syncNotifiers();
}

bool DmabufPublisher::cpuNeeded() const { return !impl_ || impl_->server.cpuNeeded(); }

unsigned int DmabufPublisher::latestFramebuffer() const {
  return impl_ && impl_->latest >= 0 ? impl_->ring.fbo[impl_->latest] : 0;
}

void DmabufPublisher::blitLatestFlipped(unsigned int fbo) {
  if (!impl_ || impl_->latest < 0) return;
  glBindFramebuffer(GL_READ_FRAMEBUFFER, impl_->ring.fbo[impl_->latest]);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(0, 0, impl_->width, impl_->height, 0, impl_->height, impl_->width, 0,
                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
