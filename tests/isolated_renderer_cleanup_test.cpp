#include "../src/bridge/frame_protocol.h"
#include "../src/renderers/isolated_renderer.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>

#include <cstdio>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr quint32 kWidth = 64;
constexpr quint32 kHeight = 64;
constexpr quint32 kStride = kWidth * 4;
constexpr quint32 kBuffers = 3;

bool require(bool value, const char *message) {
  if (!value) std::fprintf(stderr, "isolated_renderer_cleanup_test: %s\n", message);
  return value;
}

class Transport final {
 public:
  Transport() {
    name_ = QByteArray("/anispaper-isolated-cleanup-") + QByteArray::number(::getpid());
    ::shm_unlink(name_.constData());
    fd_ = ::shm_open(name_.constData(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd_ < 0) return;
    const size_t size = sizeof(SceneTransportHeader) + size_t(kStride) * kHeight * kBuffers;
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) return;
    mapping_ = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (mapping_ == MAP_FAILED) {
      mapping_ = nullptr;
      return;
    }
    size_ = size;
    auto *header = static_cast<SceneTransportHeader *>(mapping_);
    std::memset(header, 0, sizeof(*header));
    std::memcpy(header->magic, kSceneTransportMagic, 4);
    header->version = kSceneTransportVersion;
    header->width = kWidth;
    header->height = kHeight;
    header->stride = kStride;
    header->format = kSceneTransportFormatRgba8888;
    header->buffers = kBuffers;
  }

  ~Transport() {
    if (mapping_) ::munmap(mapping_, size_);
    if (fd_ >= 0) ::close(fd_);
    if (!name_.isEmpty()) ::shm_unlink(name_.constData());
  }

  bool valid() const { return fd_ >= 0 && mapping_ != nullptr; }
  QString name() const { return QString::fromLocal8Bit(name_); }

 private:
  QByteArray name_;
  int fd_ = -1;
  void *mapping_ = nullptr;
  size_t size_ = 0;
};
// The scene engine can deadlock in audio shutdown. A child that ignores both
// the stop command and SIGTERM must still be gone when stop() returns, so a
// wallpaper change cannot hang on it.
bool stopKillsStuckEngine() {
  QTemporaryDir dir;
  const QString engine = dir.filePath(QStringLiteral("stuck-engine"));
  QFile script(engine);
  if (!script.open(QIODevice::WriteOnly)) return false;
  script.write("#!/bin/sh\ntrap '' TERM\nexec sleep 60\n");
  script.close();
  script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
  qputenv("ANISPAPER_SCENE_ENGINE_BIN", engine.toUtf8());
  qputenv("DISPLAY", ":99");
  qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
  qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");

  RendererSpec spec;
  spec.type = QStringLiteral("scene");
  spec.root = dir.path();
  IsolatedRenderer renderer(spec);
  QString error;
  if (!require(renderer.start(&error), "stuck engine did not start")) return false;
  const pid_t pid = static_cast<pid_t>(renderer.processId());
  // Let the shell install its trap before the stop request arrives.
  ::usleep(200000);
  QElapsedTimer clock;
  clock.start();
  renderer.stop();
  return require(clock.elapsed() < 5000, "stop() hung on a stuck engine") &&
         require(pid > 0 && ::kill(pid, 0) != 0, "stuck engine survived stop()");
}
}  // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  Transport transport;
  bool ok = require(transport.valid(), "could not construct source transport");
  RendererSpec spec;
  spec.type = QStringLiteral("scene");
  IsolatedRenderer renderer(spec);
  ok = require(renderer.openSceneTransportForTesting(transport.name()),
               "renderer did not map synthetic transport") && ok;
  ok = require(renderer.hasSceneTransportForTesting(), "transport was not retained before stop") && ok;

  // No child is ever started, so QProcess is already NotRunning: this is the
  // same branch taken after an unexpected child exit before the manager deletes
  // the renderer.  stop() must still close the mapping/fd and be idempotent.
  renderer.stop();
  ok = require(!renderer.hasSceneTransportForTesting(),
               "NotRunning stop leaked the scene transport mapping/fd") && ok;
  renderer.stop();
  ok = require(!renderer.hasSceneTransportForTesting(),
               "second NotRunning stop was not idempotent") && ok;
  ok = stopKillsStuckEngine() && ok;
  if (ok) std::puts("isolated_renderer_cleanup_test: PASS");
  return ok ? 0 : 1;
}
