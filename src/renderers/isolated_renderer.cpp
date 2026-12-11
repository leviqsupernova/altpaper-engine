#include "isolated_renderer.h"

#include "../bridge/frame_protocol.h"
#include "../common/wayland_monitor.h"
#include "wallpaper_properties.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QIODevice>
#include <QTimer>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr qsizetype kMaxWorkerLine = 4 * 1024 * 1024;

void refreshSceneSessionEnvironment(QProcessEnvironment &environment) {
  const QString display = environment.value(QStringLiteral("DISPLAY")).trimmed();
  const QFileInfo auth(environment.value(QStringLiteral("XAUTHORITY")));
  const bool usableAuth = auth.isFile() && auth.isReadable() && !auth.isSymLink() &&
                          auth.ownerId() == geteuid();
  if (!display.isEmpty() && usableAuth) return;
  // The daemon may have started before Plasma imported DISPLAY into systemd.
  // Read the typed property, never evaluate shell assignments. Preserve a
  // direct launch's display, and reject a different graphical login.
  QDBusMessage request = QDBusMessage::createMethodCall(
      QStringLiteral("org.freedesktop.systemd1"),
      QStringLiteral("/org/freedesktop/systemd1"),
      QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
  request << QStringLiteral("org.freedesktop.systemd1.Manager")
          << QStringLiteral("Environment");
  const auto reply = QDBusConnection::sessionBus().call(request, QDBus::Block, 500);
  if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 1) return;
  const QStringList assignments = qdbus_cast<QStringList>(
      qvariant_cast<QDBusVariant>(reply.arguments().constFirst()).variant());
  QProcessEnvironment manager;
  for (const QString &assignment : assignments) {
    const qsizetype separator = assignment.indexOf(QLatin1Char('='));
    if (separator > 0) manager.insert(assignment.left(separator), assignment.mid(separator + 1));
  }
  const QString runtime = environment.value(QStringLiteral("XDG_RUNTIME_DIR"));
  if (runtime.isEmpty() || manager.value(QStringLiteral("XDG_RUNTIME_DIR")) != runtime) return;
  const QString sessionType = environment.value(QStringLiteral("ALTPAPER_SESSION_TYPE"),
                                                environment.value(QStringLiteral("XDG_SESSION_TYPE")));
  for (const QString &key : {QStringLiteral("XDG_SESSION_ID"), QStringLiteral("WAYLAND_DISPLAY")}) {
    if (!environment.value(key).isEmpty() && environment.value(key) != manager.value(key)) return;
  }
  if (!sessionType.isEmpty() && sessionType != manager.value(QStringLiteral("XDG_SESSION_TYPE"))) return;
  if (manager.value(QStringLiteral("DISPLAY")).trimmed().isEmpty()) return;
  if (!display.isEmpty() && display != manager.value(QStringLiteral("DISPLAY"))) return;
  if (display.isEmpty()) environment.insert(QStringLiteral("DISPLAY"), manager.value(QStringLiteral("DISPLAY")));
  if (!usableAuth) environment.insert(QStringLiteral("XAUTHORITY"), manager.value(QStringLiteral("XAUTHORITY")));
}

// ALTPAPER_PROFILE=1 enables parent-side frame pipeline profiling: parse,
// base64 decode and JPEG decode costs (JPEG workers) or the shm copy cost
// (scene binary transport) plus the observed inter-frame period.
// Reports to stderr every 120 frames.
struct ParentProfiler {
  bool enabled = qEnvironmentVariableIsSet("ALTPAPER_PROFILE");
  QElapsedTimer clock;
  qint64 lastTickMs = -1;
  QVector<double> periodMs, parseMs, b64Ms, decodeMs, shmCopyMs;

  ParentProfiler() { clock.start(); }

  void reportStage(const char *name, const QVector<double> &v) {
    if (v.isEmpty()) return;
    QVector<double> sorted = v;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double d : sorted) sum += d;
    const double avg = sum / sorted.size();
    const double p95 = sorted[(sorted.size() - 1) * 95 / 100];
    qWarning("[parent-profile] %-10s avg=%6.2f ms  p95=%6.2f ms  max=%6.2f ms  n=%d",
             name, avg, p95, sorted.back(), static_cast<int>(sorted.size()));
  }
  void framePeriod() {
    if (!enabled) return;
    const qint64 now = clock.elapsed();
    if (lastTickMs >= 0) periodMs.append(double(now - lastTickMs));
    lastTickMs = now;
  }
  void sample(QVector<double> &bucket, QElapsedTimer &timer) {
    if (enabled) bucket.append(double(timer.nsecsElapsed()) / 1.0e6);
  }
  void maybeReport() {
    if (!enabled || (decodeMs.size() + shmCopyMs.size()) < 120) return;
    reportStage("period", periodMs);
    reportStage("json-parse", parseMs);
    reportStage("b64-decode", b64Ms);
    reportStage("jpeg-decode", decodeMs);
    reportStage("shm-copy", shmCopyMs);
    periodMs.clear(); parseMs.clear(); b64Ms.clear(); decodeMs.clear();
    shmCopyMs.clear();
  }
};

ParentProfiler g_parentProfiler;

QString processFailure(const QProcess &process) {
  if (!process.errorString().isEmpty()) {
    return process.errorString();
  }
  return QStringLiteral("renderer process exited unexpectedly");
}
}  // namespace

IsolatedRenderer::IsolatedRenderer(RendererSpec spec, QObject *parent)
    : Renderer(std::move(spec), parent) {
  process_.setProcessChannelMode(QProcess::SeparateChannels);
  connect(&process_, &QProcess::readyReadStandardOutput, this,
          &IsolatedRenderer::readFrames);
  // Forward child stderr (diagnostics, profile reports) to the daemon
  // journal.  Without a reader the pipe buffer (64 KiB) eventually fills
  // and the child blocks on write(), stalling the whole renderer.
  connect(&process_, &QProcess::readyReadStandardError, this, [this]() {
    const QByteArray err = process_.readAllStandardError();
    if (!err.isEmpty()) {
      ::fwrite(err.constData(), 1, static_cast<size_t>(err.size()), stderr);
      ::fflush(stderr);
    }
  });
  connect(&process_, &QProcess::errorOccurred, this,
          [this](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart && !stopRequested_) {
              childFailure_ = processFailure(process_);
            }
          });
  connect(&process_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
          this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
            readFrames();
            running_ = false;
            if (!stopRequested_) {
              const QByteArray diagnostics = process_.readAllStandardError();
              QString diagnosticTail;
              if (!diagnostics.isEmpty()) {
                diagnosticTail = QString::fromLocal8Bit(diagnostics.right(2048)).trimmed();
              }
              const QString reason = !childFailure_.isEmpty()
                                         ? childFailure_
                                         : QStringLiteral("renderer child exit=%1 status=%2")
                                               .arg(exitCode)
                                               .arg(exitStatus == QProcess::CrashExit
                                                        ? QStringLiteral("crash")
                                                        : QStringLiteral("normal"));
              cleanupProcessGroup();
              reportFatal(diagnosticTail.isEmpty() ? reason
                                                   : reason + QStringLiteral("; ") + diagnosticTail);
            }
          });
}

IsolatedRenderer::~IsolatedRenderer() { stop(); }

bool IsolatedRenderer::start(QString *error) {
  waitingForSession_ = false;
  if (running_) {
    return true;
  }
  // Re-query CURRENT wl_output mode right before spawn.  makeSpec can miss
  // DP-2's mode during a dual-output restore and leave the 640x480 fallback;
  // the child FBO and scale_vaapi follow these numbers.
  if (!spec_.output.isEmpty()) {
    const QSize physical = physicalSessionOutputSize(spec_.output);
    if (physical.width() >= 64 && physical.width() <= 3840 &&
        physical.height() >= 64 && physical.height() <= 2160) {
      if (physical.width() != spec_.width || physical.height() != spec_.height) {
        qInfo().noquote() << "altpaper isolated-renderer: physical"
                          << physical.width() << "x" << physical.height()
                          << "overrides spec" << spec_.width << "x" << spec_.height
                          << "on" << spec_.output;
      }
      spec_.width = physical.width();
      spec_.height = physical.height();
    }
  }
  const bool isScene = spec_.type == QStringLiteral("scene");
  if (spec_.type != QStringLiteral("video") && spec_.type != QStringLiteral("web") && !isScene) {
    if (error) {
      *error = QStringLiteral("renderer unavailable");
    }
    return false;
  }
  QString sceneProjectDir;
  if (isScene) {
    // The scene engine mounts the whole project directory (scene.json plus
    // scene.pkg/materials/shaders); the daemon spec carries the catalog file
    // and the project root.
    sceneProjectDir = !spec_.root.isEmpty() && QFileInfo(spec_.root).isDir()
                          ? spec_.root
                          : QFileInfo(spec_.file).absolutePath();
    const QString engineOverride =
        qEnvironmentVariable("ALTPAPER_SCENE_ENGINE_BIN");
    sceneEnginePath_ = !engineOverride.isEmpty()
                           ? engineOverride
                           : QCoreApplication::applicationDirPath() +
                                 QStringLiteral("/altpaper-scene-engine");
    if (sceneProjectDir.isEmpty() || !QFileInfo(sceneEnginePath_).isFile()) {
      if (error) {
        *error = QStringLiteral("renderer unavailable");
      }
      return false;
    }
  } else if (spec_.file.isEmpty() || !QFileInfo(spec_.file).isFile()) {
    if (error) {
      *error = QStringLiteral("renderer source is unavailable");
    }
    return false;
  }

  stopRequested_ = false;
  fatalReported_ = false;
  childFailure_.clear();
  input_.clear();
  const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
  const QString renderScaleMarker = runtimeDir.isEmpty()
      ? QString()
      : runtimeDir + QStringLiteral("/altpaper-scene-render-scale");
  double sceneRenderScale = 1.0;
  if (isScene && !renderScaleMarker.isEmpty()) {
    QFile marker(renderScaleMarker);
    if (marker.open(QIODevice::ReadOnly)) {
      bool ok = false;
      const double requested =
          QString::fromUtf8(marker.readAll()).trimmed().toDouble(&ok);
      if (ok && requested >= 0.5 && requested < 1.0) {
        sceneRenderScale = requested;
      }
    }
  }
  const int childWidth = qMax(64, qRound(spec_.width * sceneRenderScale));
  const int childHeight = qMax(64, qRound(spec_.height * sceneRenderScale));
  QString program = QCoreApplication::applicationFilePath();
  QStringList args{QStringLiteral("--renderer-child"), QStringLiteral("--type"),
                   spec_.type, QStringLiteral("--file"), spec_.file,
                   QStringLiteral("--width"), QString::number(childWidth),
                   QStringLiteral("--height"), QString::number(childHeight),
                   QStringLiteral("--fps"), QString::number(spec_.fps),
                   QStringLiteral("--volume"), QString::number(spec_.volume, 'f', 3),
                   QStringLiteral("--speed"), QString::number(spec_.speed, 'f', 3),
                   QStringLiteral("--loop"), spec_.loop ? QStringLiteral("1")
                                                     : QStringLiteral("0")};
  if (isScene) {
    // The scene child is a separate engine binary (no Qt): it reads the
    // Wallpaper Engine project directory and streams offscreen-rendered
    // frames through the same JSON-lines protocol.
    program = sceneEnginePath_;
    args = QStringList{QStringLiteral("--file"), sceneProjectDir,
                       QStringLiteral("--width"), QString::number(childWidth),
                       QStringLiteral("--height"), QString::number(childHeight),
                       QStringLiteral("--fps"), QString::number(spec_.fps),
                       QStringLiteral("--volume"),
                       QString::number(qBound(0, qRound(spec_.volume * 128.0), 128)),
                       QStringLiteral("--speed"), QString::number(spec_.speed, 'f', 3),
                       // Draw the whole picture; the views place it.
                       QStringLiteral("--picture"),
                       QStringLiteral("%1x%2").arg(spec_.cover.width()).arg(spec_.cover.height()),
                       QStringLiteral("--picture-scale"),
                       QString::number(sceneRenderScale, 'f', 2)};
    for (const QString &assignment :
         WallpaperProperties::setPropertyAssignments(spec_.properties)) {
      args << QStringLiteral("--set-property") << assignment;
    }
  }
  if (!spec_.preview.isEmpty() && !isScene) {
    args << QStringLiteral("--preview") << spec_.preview;
  }
  if (!spec_.output.isEmpty() && !isScene) {
    args << QStringLiteral("--output") << spec_.output;
  }
  if (!isScene && !spec_.properties.isEmpty()) {
    const QString runtime =
        QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    QString safe = spec_.output;
    safe.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")),
                 QStringLiteral("_"));
    if (safe.isEmpty()) safe = QStringLiteral("default");
    const QString path =
        runtime + QStringLiteral("/altpaper-props-") + safe + QStringLiteral(".json");
    QDir().mkpath(runtime);
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly) &&
        file.write(QJsonDocument(spec_.properties).toJson(QJsonDocument::Compact)) >= 0 &&
        file.commit()) {
      args << QStringLiteral("--properties-file") << path;
    }
  }

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  // QWebEngineView itself is marked WA_DontShowOnScreen.  Do not force Qt's
  // offscreen platform plugin here: on some Mesa stacks it cannot create the
  // OpenGL context that libmpv needs.  A user service often lacks
  // WAYLAND_DISPLAY, so reproduce F1's safe runtime-dir discovery first.
  const QString forcedRuntime =
      env.value(QStringLiteral("ALTPAPER_RENDERER_RUNTIME_DIR"));
  if (!forcedRuntime.isEmpty()) {
    // A temporary daemon fixture can own its JSON-RPC socket in /tmp while its
    // isolated GUI worker still needs the real user runtime directory to
    // resolve a relative WAYLAND_DISPLAY name.
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), forcedRuntime);
  }
  const QString selectedSession = env.value(QStringLiteral("ALTPAPER_SESSION_TYPE"),
                                            env.value(QStringLiteral("XDG_SESSION_TYPE")));
  if (selectedSession != QStringLiteral("x11") &&
      !env.contains(QStringLiteral("WAYLAND_DISPLAY"))) {
    const QString runtime = env.value(QStringLiteral("XDG_RUNTIME_DIR"));
    const QStringList sockets = QDir(runtime).entryList(
        {QStringLiteral("wayland-*")}, QDir::System | QDir::NoDotAndDotDot,
        QDir::Name);
    for (const QString &socket : sockets) {
      if (!socket.endsWith(QStringLiteral(".lock"))) {
        env.insert(QStringLiteral("WAYLAND_DISPLAY"), socket);
        break;
      }
    }
  }
  if (env.contains(QStringLiteral("WAYLAND_DISPLAY")) &&
      !env.contains(QStringLiteral("QT_QPA_PLATFORM"))) {
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("wayland"));
  }
  // The native scene engine owns a hidden GLFW/X11 window under XWayland.
  // Keep its fullscreen detector on the X11 path even when the parent daemon
  // itself is a Wayland service; otherwise pause-on-fullscreen cannot observe
  // the game window reliably.
  if (isScene) {
    refreshSceneSessionEnvironment(env);
    env.insert(QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("x11"));
    // Fullscreen geometry is not evidence of a game.  The daemon's
    // evidence-based Gaming Mode owns pause/resume for all renderer types.
    env.insert(QStringLiteral("ALTPAPER_SCENE_NO_FULLSCREEN_PAUSE"), QStringLiteral("1"));
    const QString actualRuntime = env.value(QStringLiteral("XDG_RUNTIME_DIR"));
    if (!actualRuntime.isEmpty() &&
        QFileInfo::exists(actualRuntime + QStringLiteral("/altpaper-scene-profile"))) {
      env.insert(QStringLiteral("ALTPAPER_SCENE_PROFILE"), QStringLiteral("1"));
    } else {
      env.remove(QStringLiteral("ALTPAPER_SCENE_PROFILE"));
    }
    if (sceneRenderScale < 1.0) {
      qInfo().noquote() << "ALTPAPER_SCENE_RENDER_SCALE"
                        << "output=" + spec_.output
                        << "scale=" + QString::number(sceneRenderScale, 'f', 2)
                        << "render=" + QString::number(childWidth) + "x" +
                               QString::number(childHeight)
                        << "display_mode=" + QString::number(spec_.width) + "x" +
                               QString::number(spec_.height);
    }
  }
  // Use a dedicated Pulse/PipeWire client name so stream-restore does not
  // reuse an old "mpv muted at 0%" session from a previous wallpaper.
  env.insert(QStringLiteral("PULSE_PROP_application.name"),
             QStringLiteral("Altpaper Engine"));
  env.insert(QStringLiteral("PULSE_PROP_media.role"), QStringLiteral("music"));
  // The scene engine child renders through a hidden GLFW X11 window (XWayland
  // in a Wayland session). A guessed :0 can target a different server or fail
  // authorization, so require the display exported by this desktop session.
  if (isScene && env.value(QStringLiteral("DISPLAY")).trimmed().isEmpty()) {
    waitingForSession_ = true;
    if (error) *error = QStringLiteral("waiting for the graphical session DISPLAY");
    return false;
  }
  // A user service can start before the graphical session exports XAUTHORITY
  // to the user manager.  XWayland still creates its per-session cookie in
  // the runtime directory, so discover that exact file for the isolated
  // scene child instead of launching GLFW unauthenticated.  Restrict this to
  // the user-owned runtime directory and the conventional xauth_* name; do
  // not inspect home directories or invoke xauth helpers.
  if (isScene) {
    const QString runtime = env.value(QStringLiteral("XDG_RUNTIME_DIR"));
    const QFileInfo configuredAuth(env.value(QStringLiteral("XAUTHORITY")));
    const bool configuredAuthUsable =
        configuredAuth.isFile() && !configuredAuth.isSymLink() &&
        configuredAuth.isReadable() && configuredAuth.ownerId() == geteuid();
    if (!configuredAuthUsable) {
      const QFileInfo runtimeInfo(runtime);
      if (runtimeInfo.isDir() && !runtimeInfo.isSymLink() &&
          runtimeInfo.ownerId() == geteuid()) {
        const QFileInfoList candidates = QDir(runtime).entryInfoList(
            {QStringLiteral("xauth_*")}, QDir::Files | QDir::Readable |
                                          QDir::NoSymLinks,
            QDir::Time);
        if (candidates.size() == 1 && candidates.constFirst().isFile() &&
            candidates.constFirst().ownerId() == geteuid()) {
          env.insert(QStringLiteral("XAUTHORITY"), candidates.constFirst().absoluteFilePath());
        }
      }
    }
  }
  process_.setProcessEnvironment(env);
  process_.setProgram(program);
  process_.setArguments(args);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  process_.setChildProcessModifier([] { ::setpgid(0, 0); });
#endif
  process_.start();
  if (!process_.waitForStarted(1500)) {
    if (error) {
      *error = processFailure(process_);
    }
    return false;
  }
  childPid_ = static_cast<qint64>(process_.processId());
  running_ = true;
  fpsClock_.start();
  frameCount_ = 0;
  fps_ = 0.0;
  return true;
}

void IsolatedRenderer::stop() {
  if (relay_) {
    relay_->onFrame = nullptr;
    relay_->dropProducer();
  }
  if (process_.state() == QProcess::NotRunning) {
    // The finished/fatal path can reach RendererManager::destroyRenderer only
    // after QProcess has transitioned to NotRunning.  The child-owned scene
    // mapping is still ours in that case, so it must be released before this
    // renderer is deleted just as it is on an orderly stop.
    running_ = false;
    childPid_ = 0;
    closeSceneTransport();
    return;
  }
  stopRequested_ = true;
  const qint64 pid = childPid_;
  sendCommand(QStringLiteral("stop"));
  process_.waitForBytesWritten(200);
  if (!process_.waitForFinished(800)) {
    process_.terminate();
    if (!process_.waitForFinished(400)) {
      process_.kill();
      process_.waitForFinished(400);
    }
  }
  if (pid > 0) {
    // The child creates a process group before QtWebEngine starts Chromium
    // subprocesses.  Killing that group is a best-effort cleanup only.
    ::kill(static_cast<pid_t>(-pid), SIGTERM);
  }
  running_ = false;
  childPid_ = 0;
  closeSceneTransport();
}

void IsolatedRenderer::pause() { sendCommand(QStringLiteral("pause")); }

void IsolatedRenderer::resume() { sendCommand(QStringLiteral("resume")); }

void IsolatedRenderer::applyPlayback(int fps, double volume) {
  Renderer::applyPlayback(fps, volume);
  sendJson({{QStringLiteral("command"), QStringLiteral("configure")},
            {QStringLiteral("fps"), spec_.fps},
            {QStringLiteral("volume"), spec_.volume}});
}

QImage IsolatedRenderer::lastFrame() const {
  // Native Scene frames are directly copied to the bridge.  Keep previews and
  // explicit snapshots independent by taking an owned bridge snapshot only on
  // demand, never as part of the per-frame path.
  if (sceneTransportMap_ && bridgeSnapshot_) {
    // With zero-copy consumers only, shared memory is stale until asked.
    if (zeroCopy()) {
      if (!relay_->cpuNeeded()) const_cast<IsolatedRenderer *>(this)->refreshCpuFrame();
      // A caller that polls must not block the daemon (and every view) on
      // each call: keep shared memory current while it keeps asking.
      relay_->holdCpu(2000);
    }
    return bridgeSnapshot_();
  }
  return frame_;
}

void IsolatedRenderer::setSceneTransportCallbacks(SceneTransportSink sink,
                                                   BridgeSnapshot snapshot) {
  sceneTransportSink_ = std::move(sink);
  bridgeSnapshot_ = std::move(snapshot);
}

void IsolatedRenderer::setDmabufRelay(DmabufRelay *relay) {
  relay_ = relay;
  if (!relay_) return;
  relay_->onFrame = [this] {
    // While CPU frames flow too, their "frame" events already count.
    if (!relay_->cpuNeeded()) countFrame();
  };
}

bool IsolatedRenderer::hasFrame() const {
  return (relay_ && relay_->hasFrame()) || Renderer::hasFrame();
}

QSize IsolatedRenderer::fixedPageSize() const {
  const auto *header = sceneTransportView_.header;
  if (spec_.type != QStringLiteral("web") || !header) return {};
  const QSize size(static_cast<int>(header->width), static_cast<int>(header->height));
  return size == QSize(spec_.width, spec_.height) ? QSize() : size;
}

bool IsolatedRenderer::setProperties(const RendererSpec &next, const QStringList &changed) {
  if (spec_.type != QStringLiteral("web") || !running_) return false;
  // shortcut: a page is told a folder's files once, so a new folder restarts;
  // send userDirectoryFiles* here if that restart ever bothers someone.
  for (const QString &name : changed) {
    if (next.properties.value(name).toObject().value(QStringLiteral("type")).toString() ==
        QStringLiteral("directory")) {
      return false;
    }
  }
  spec_.properties = next.properties;
  sendJson({{QStringLiteral("command"), QStringLiteral("properties")},
            {QStringLiteral("properties"), next.properties},
            {QStringLiteral("changed"), QJsonArray::fromStringList(changed)}});
  return true;
}

void IsolatedRenderer::dropPlaceholders() {
  dropPlaceholders_ = true;
  // A page that never gets a picture must show its fallback after all.
  QTimer::singleShot(8000, this, [this] { dropPlaceholders_ = false; });
}

void IsolatedRenderer::refreshCpuFrame() {
  const auto *header = sceneTransportView_.header;
  if (!header || !relay_->requestSnapshot()) return;
  const quint64 before = sceneTransportLastSeq_;
  // The child answers within one render tick; never stall the daemon longer
  // than this if it does not.
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < 250) {
    const quint64 seq = loadSceneFrameNo(header);
    if (seq != 0 && seq != before) break;
    QThread::msleep(2);
  }
  bool direct = false;
  if (ingestTransportFrame(&direct) && !direct) emit frameReady(frame_);
}

bool IsolatedRenderer::ingestTransportFrame(bool *direct) {
  // Native Scene/video/web frames go straight from the validated child slot
  // to the output-specific bridge when the slot already matches spec_.
  const SceneTransportPublishResult result = publishSceneTransportFrame();
  *direct = result == SceneTransportPublishResult::Published;
  // No private frame_ memcpy in the eligible direct path.
  if (*direct) return true;
  if (result == SceneTransportPublishResult::Raced || !copySceneTransportFrame()) {
    return false;
  }
  // Frames keep their own size; the viewer does the framing.
  return true;
}

void IsolatedRenderer::countFrame() {
  ++frameCount_;
  const qint64 elapsed = fpsClock_.elapsed();
  if (elapsed >= 1000) {
    fps_ = static_cast<double>(frameCount_) * 1000.0 /
           static_cast<double>(elapsed);
    frameCount_ = 0;
    fpsClock_.restart();
  }
}

QString IsolatedRenderer::rendererName() const { return spec_.type; }

bool IsolatedRenderer::isRunning() const {
  return running_ && process_.state() != QProcess::NotRunning;
}

bool IsolatedRenderer::isFallback() const { return fallback_; }

qint64 IsolatedRenderer::processId() const { return childPid_; }

double IsolatedRenderer::frameRate() const { return fps_; }

void IsolatedRenderer::sendCommand(const QString &command) {
  sendJson({{QStringLiteral("command"), command}});
}

void IsolatedRenderer::setPointer(const QPointF &where) {
  if (!running_ || spec_.type == QStringLiteral("video")) return;
  sendJson({{QStringLiteral("command"), QStringLiteral("pointer")},
            {QStringLiteral("x"), where.x()},
            {QStringLiteral("y"), where.y()}});
}

void IsolatedRenderer::sendJson(const QJsonObject &message) {
  if (process_.state() == QProcess::NotRunning) {
    return;
  }
  process_.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
}

void IsolatedRenderer::readFrames() {
  input_ += process_.readAllStandardOutput();
  if (input_.size() > kMaxWorkerLine && !input_.contains('\n')) {
    childFailure_ = QStringLiteral("renderer worker protocol line is oversized");
    process_.kill();
    return;
  }
  while (true) {
    const qsizetype newline = input_.indexOf('\n');
    if (newline < 0) {
      break;
    }
    const QByteArray line = input_.left(newline);
    input_.remove(0, newline + 1);
    if (line.size() > kMaxWorkerLine) {
      childFailure_ = QStringLiteral("renderer worker frame is oversized");
      process_.kill();
      return;
    }
    parseLine(line);
  }
}

void IsolatedRenderer::parseLine(const QByteArray &line) {
  const bool profilePicture =
      line.size() > 1024 || sceneTransportMap_ != nullptr;
  QElapsedTimer stageTimer;
  if (profilePicture) stageTimer.start();
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    return;
  }
  if (profilePicture) g_parentProfiler.sample(g_parentProfiler.parseMs, stageTimer);
  const QJsonObject message = document.object();
  const QString event = message.value(QStringLiteral("event")).toString();
  if (event == QStringLiteral("ready")) {
    emit ready();
    return;
  }
  if (event == QStringLiteral("fatal")) {
    childFailure_ = message.value(QStringLiteral("message"))
                        .toString(QStringLiteral("renderer worker failed"));
    return;
  }
  if (event == QStringLiteral("transport")) {
    // Scene child published its binary shm transport; all subsequent "frame"
    // events are tiny notifications and the pixels come from the mapping.
    openSceneTransport(message.value(QStringLiteral("path")).toString());
    return;
  }
  if (event == QStringLiteral("dmabuf")) {
    if (relay_) {
      // Derived, not taken from the child: it parses untrusted projects, and
      // the relay unlinks this path when the child is gone.
      const QByteArray runtime = process_.processEnvironment()
                                     .value(QStringLiteral("XDG_RUNTIME_DIR"))
                                     .toLocal8Bit();
      relay_->setProducer(QString::fromStdString(altpaper::dmabuf::socketPath(
          "producer-" + std::to_string(childPid_), runtime.constData())));
    }
    return;
  }
  if (event == QStringLiteral("restart-needed")) {
    emit restartNeeded();
    return;
  }
  if (event != QStringLiteral("frame")) {
    return;
  }
  const bool placeholder = message.value(QStringLiteral("fallback")).toBool(false);
  if (dropPlaceholders_ && placeholder) {
    fallback_ = true;  // not shown, but the child has no picture of its own yet
    return;
  }
  dropPlaceholders_ = false;
  const QString jpegPayload = message.value(QStringLiteral("jpeg")).toString();
  bool directPublished = false;
  if (jpegPayload.isEmpty()) {
    if (profilePicture) stageTimer.restart();
    if (!ingestTransportFrame(&directPublished)) return;
    if (profilePicture) {
      g_parentProfiler.sample(g_parentProfiler.shmCopyMs, stageTimer);
      g_parentProfiler.framePeriod();
      g_parentProfiler.maybeReport();
    }
  } else {
    if (profilePicture) stageTimer.restart();
    const QByteArray bytes = QByteArray::fromBase64(jpegPayload.toLatin1());
    if (bytes.isEmpty() || bytes.size() > kMaxWorkerLine) {
      return;
    }
    if (profilePicture) {
      g_parentProfiler.sample(g_parentProfiler.b64Ms, stageTimer);
      stageTimer.restart();
    }
    QImage decoded;
    if (!decoded.loadFromData(bytes, "JPEG") || decoded.isNull()) {
      return;
    }
    frame_ = decoded.convertToFormat(QImage::Format_RGBA8888);
    if (profilePicture) {
      g_parentProfiler.sample(g_parentProfiler.decodeMs, stageTimer);
      g_parentProfiler.framePeriod();
      g_parentProfiler.maybeReport();
    }
  }
  fallback_ = placeholder;
  countFrame();
  if (!directPublished) emit frameReady(frame_);
}

bool IsolatedRenderer::openSceneTransport(const QString &name) {
  closeSceneTransport();
  // The binary transport started as the scene-engine channel; isolated
  // video/web children now publish through the same wire ABI so large frames
  // never cross the pipe as base64 JPEG.
  if ((spec_.type != QStringLiteral("scene") &&
       spec_.type != QStringLiteral("video") &&
       spec_.type != QStringLiteral("web")) ||
      !name.startsWith(QLatin1Char('/'))) {
    return false;
  }
  const QByteArray native = name.toLocal8Bit();
  const int fd = ::shm_open(native.constData(), O_RDONLY | O_CLOEXEC, 0400);
  if (fd < 0) {
    return false;
  }
  struct stat statBuffer {};
  if (::fstat(fd, &statBuffer) != 0 ||
      statBuffer.st_size < static_cast<off_t>(sizeof(SceneTransportHeader))) {
    ::close(fd);
    return false;
  }
  const size_t mapSize = static_cast<size_t>(statBuffer.st_size);
  void *mapping = ::mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    ::close(fd);
    return false;
  }
  const auto *header = static_cast<const SceneTransportHeader *>(mapping);
  const quint64 expectedSize =
      quint64(sizeof(SceneTransportHeader)) +
      quint64(header->stride) * header->height * header->buffers;
  const bool headerValid =
      ::memcmp(header->magic, kSceneTransportMagic, 4) == 0 &&
      header->version == kSceneTransportVersion &&
      header->format == kSceneTransportFormatRgba8888 && header->width != 0 &&
      header->height != 0 && header->buffers != 0 &&
      header->stride >= header->width * 4 && expectedSize <= quint64(mapSize);
  // frame_ must stay a writable, privately-owned image: every new frame
  // memcpy's into its bits while downstream consumers may still hold the
  // previous implicit-shared copy of it.
  QImage target(static_cast<int>(header->width), static_cast<int>(header->height),
                QImage::Format_RGBA8888);
  const bool layoutMatch =
      !target.isNull() &&
      static_cast<quint32>(target.bytesPerLine()) == header->stride &&
      static_cast<size_t>(target.sizeInBytes()) ==
          static_cast<size_t>(header->stride) * header->height;
  if (!headerValid || !layoutMatch) {
    ::munmap(mapping, mapSize);
    ::close(fd);
    return false;
  }
  frame_ = target;
  sceneTransportFd_ = fd;
  sceneTransportName_ = name;
  sceneTransportMap_ = mapping;
  sceneTransportMapSize_ = mapSize;
  sceneTransportLastSeq_ = 0;
  sceneTransportView_ = {header,
                         static_cast<const uchar *>(mapping) + sizeof(SceneTransportHeader),
                         static_cast<size_t>(header->stride) * header->height,
                         header->buffers,
                         header->width,
                         header->height,
                         header->stride,
                         header->format};
  return true;
}

void IsolatedRenderer::closeSceneTransport() {
  if (sceneTransportMap_) {
    ::munmap(sceneTransportMap_, sceneTransportMapSize_);
    sceneTransportMap_ = nullptr;
  }
  sceneTransportMapSize_ = 0;
  if (sceneTransportFd_ >= 0) {
    ::close(sceneTransportFd_);
    sceneTransportFd_ = -1;
  }
  // The child normally unlinks its transport on orderly exit.  If it was
  // killed, the open fd/mapping cleanup above is not enough: the named shm
  // object would remain in /dev/shm and accumulate roughly 24 MiB per 1080p
  // crash.  Only unlink the names from our own scene namespace; a malformed
  // child message must never make the daemon remove an unrelated shm object.
  if (sceneTransportName_.startsWith(QStringLiteral("/altpaper-scene-"))) {
    const QString suffix = sceneTransportName_.mid(
        QStringLiteral("/altpaper-scene-").size());
    bool numeric = !suffix.isEmpty();
    for (const QChar ch : suffix) {
      numeric = numeric && ch >= QLatin1Char('0') && ch <= QLatin1Char('9');
    }
    if (numeric) {
      ::shm_unlink(sceneTransportName_.toLocal8Bit().constData());
    }
  }
  sceneTransportName_.clear();
  sceneTransportLastSeq_ = 0;
  sceneTransportView_ = {};
}

SceneTransportPublishResult IsolatedRenderer::publishSceneTransportFrame() {
  if (!sceneTransportSink_ || !sceneTransportMap_ || !sceneTransportView_.header) {
    return SceneTransportPublishResult::Ineligible;
  }
  // parseLine() is invoked by this QProcess object's main-thread signal.  The
  // callback is direct and completes before closeSceneTransport() can unmap.
  if (QThread::currentThread() != thread()) return SceneTransportPublishResult::Ineligible;
  return sceneTransportSink_(sceneTransportView_, &sceneTransportLastSeq_);
}

bool IsolatedRenderer::copySceneTransportFrame() {
  const auto *header = sceneTransportView_.header;
  if (!header || frame_.isNull()) {
    return false;
  }
  if (std::memcmp(header->magic, kSceneTransportMagic, 4) != 0 ||
      header->version != kSceneTransportVersion || header->format != sceneTransportView_.format ||
      header->width != sceneTransportView_.width || header->height != sceneTransportView_.height ||
      header->stride != sceneTransportView_.stride || header->buffers != sceneTransportView_.buffers) {
    return false;
  }
  const char *slotBase = reinterpret_cast<const char *>(sceneTransportView_.slotData);
  const size_t frameBytes = sceneTransportView_.slotBytes;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const quint64 seq = loadSceneFrameNo(header);
    if (seq == 0 || (attempt == 0 && seq == sceneTransportLastSeq_)) {
      return false;  // nothing published yet / already consumed
    }
    const quint32 writeIndex = static_cast<quint32>(seq % sceneTransportView_.buffers);
    if (loadSceneWriteIndex(header) != writeIndex) {
      return false;
    }
    ::memcpy(frame_.bits(), slotBase + static_cast<size_t>(writeIndex) * frameBytes,
             frameBytes);
    if (loadSceneFrameNo(header) == seq) {
      sceneTransportLastSeq_ = seq;
      return true;
    }
    // The writer raced the copy; retry once with the newer index.  If it
    // races again the next notification (next frame) delivers the newer one.
  }
  return false;
}

void IsolatedRenderer::reportFatal(const QString &reason) {
  if (fatalReported_) {
    return;
  }
  fatalReported_ = true;
  emit fatal(reason);
}

void IsolatedRenderer::cleanupProcessGroup() {
  if (childPid_ > 0) {
    ::kill(static_cast<pid_t>(-childPid_), SIGTERM);
  }
  childPid_ = 0;
}
