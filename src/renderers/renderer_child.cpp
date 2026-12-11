#include "renderer_child.h"

#include "renderer.h"
#include "shm_frame_transport.h"
#include "video_renderer.h"
#include "web_renderer.h"
#include "../common/wayland_monitor.h"

#include <QApplication>
#include <QBuffer>
#include <QCommandLineParser>
#include <QFile>
#include <QJsonArray>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLibrary>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>
#include <QDateTime>

#include <atomic>
#include <memory>
#include <cmath>
#include <cerrno>


#include <csignal>

#include <fcntl.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace {
bool benchRenderFramesEnabled() {
  static const bool enabled =
      qEnvironmentVariable("ANISPAPER_BENCH_RENDER_FRAMES") == QStringLiteral("1");
  return enabled;
}

std::atomic<quint64> g_benchRenderFrames{0};
std::atomic<qint64> g_benchRenderEpochMs{0};

void benchRecordCompletedFrame() {
  if (!benchRenderFramesEnabled()) {
    return;
  }
  qint64 expected = 0;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (g_benchRenderEpochMs.compare_exchange_strong(expected, now)) {
    // first frame establishes the epoch
  }
  g_benchRenderFrames.fetch_add(1, std::memory_order_relaxed);
}

void benchReportRenderFrames(const char *phase) {
  if (!benchRenderFramesEnabled()) {
    return;
  }
  const quint64 frames = g_benchRenderFrames.load(std::memory_order_relaxed);
  const qint64 epoch = g_benchRenderEpochMs.load(std::memory_order_relaxed);
  const qint64 elapsedMs =
      epoch > 0 ? QDateTime::currentMSecsSinceEpoch() - epoch : 0;
  const double elapsedS = elapsedMs > 0 ? static_cast<double>(elapsedMs) / 1000.0 : 0.0;
  const double fps = elapsedMs > 0 ? static_cast<double>(frames) * 1000.0 /
                                           static_cast<double>(elapsedMs) :
                                     0.0;
  fprintf(stderr,
          "bench_render_frames phase=%s frames=%llu elapsed_s=%.3f fps=%.2f\n",
          phase, static_cast<unsigned long long>(frames), elapsedS, fps);
  fflush(stderr);
}

class ChildProtocol final : public QObject {
 public:
  explicit ChildProtocol(Renderer *renderer, bool useShmTransport,
                         QObject *parent = nullptr)
      : QObject(parent), renderer_(renderer), useTransport_(useShmTransport),
        stdinNotifier_(STDIN_FILENO, QSocketNotifier::Read, this) {
    connect(&stdinNotifier_, &QSocketNotifier::activated, this,
            &ChildProtocol::readCommands);
    connect(renderer_, &Renderer::restartNeeded, this,
            [this] { publish({{QStringLiteral("event"), QStringLiteral("restart-needed")}}); });
    connect(renderer_, &Renderer::frameReady, this,
            [this](const QImage &image) { publishFrame(image); });
    connect(renderer_, &Renderer::fatal, this, [this](const QString &reason) {
      publish({{QStringLiteral("event"), QStringLiteral("fatal")},
               {QStringLiteral("message"), reason}});
      QTimer::singleShot(0, qApp, [] { QCoreApplication::exit(2); });
    });
    if (benchRenderFramesEnabled()) {
      auto *reportTimer = new QTimer(this);
      reportTimer->setInterval(30000);
      connect(reportTimer, &QTimer::timeout, this,
              [] { benchReportRenderFrames("periodic"); });
      reportTimer->start();
    }
  }

  void publishReady() {
    publish({{QStringLiteral("event"), QStringLiteral("ready")},
             {QStringLiteral("renderer"), renderer_->rendererName()}});
  }

  // Creates the binary frame transport and announces it.  Must run after
  // renderer->start() succeeded and before the first frame so the parent maps
  // the object in message order.  When creation fails the legacy JPEG path
  // stays active, which keeps direct child invocations (tests, debugging)
  // fully functional.
  void enableTransport(int width, int height) {
    if (!useTransport_ || !transport_.create(width, height)) {
      if (useTransport_) {
        ::fprintf(stderr, "anispaper child: shm transport unavailable, "
                          "falling back to JPEG over JSON\n");
        ::fflush(stderr);
      }
      return;
    }
    // Video renderers can land their PBO readback straight in the transport
    // slot (see VideoRenderer::setFrameTransport); web renderers keep the
    // publish(QImage) path.
    if (auto *video = qobject_cast<VideoRenderer *>(renderer_)) {
      video->setFrameTransport(&transport_);
    }
    publish({{QStringLiteral("event"), QStringLiteral("transport")},
             {QStringLiteral("path"), transport_.name()},
             {QStringLiteral("width"), transport_.width()},
             {QStringLiteral("height"), transport_.height()},
             {QStringLiteral("stride"), static_cast<int>(transport_.stride())},
             {QStringLiteral("buffers"), static_cast<int>(ShmFrameTransport::kBuffers)}});
    // Zero-copy needs the transport above for consumers that read pixels.  The
    // daemon derives the socket path from our pid.
    renderer_->startZeroCopy(
        [this] { publish({{QStringLiteral("event"), QStringLiteral("dmabuf")}}); });
  }

 private:
  void readCommands() {
    char buffer[4096];
    const ssize_t count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (count == 0) {
      // EOF: the daemon closed the command pipe (or died).  A descriptor at EOF
      // stays permanently readable, so leaving the notifier armed turns this
      // slot into a busy loop -- measured at ~75% of a core, on top of the
      // render cost and independent of resolution.  There are no further
      // commands to read on this fd, so stop watching it.  Rendering continues:
      // an orphaned child is still publishing frames a parent may reattach to,
      // and the daemon's own watchdog owns the decision to terminate it.
      stdinNotifier_.setEnabled(false);
      return;
    }
    if (count < 0) {
      // EAGAIN/EINTR are transient on a non-blocking fd; anything else means
      // this fd will not become usable again and must not be re-polled.
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        stdinNotifier_.setEnabled(false);
      }
      return;
    }
    commands_ += QByteArray(buffer, static_cast<int>(count));
    while (true) {
      const qsizetype newline = commands_.indexOf('\n');
      if (newline < 0) {
        break;
      }
      const QByteArray line = commands_.left(newline);
      commands_.remove(0, newline + 1);
      QJsonParseError error;
      const QJsonDocument document = QJsonDocument::fromJson(line, &error);
      if (error.error != QJsonParseError::NoError || !document.isObject()) {
        continue;
      }
      const QString command = document.object().value(QStringLiteral("command")).toString();
      if (command == QStringLiteral("pause")) {
        renderer_->pause();
      } else if (command == QStringLiteral("resume")) {
        renderer_->resume();
      } else if (command == QStringLiteral("configure")) {
        const auto object = document.object();
        const int fps = object.value(QStringLiteral("fps")).toInt(renderer_->spec().fps);
        const double volume = object.value(QStringLiteral("volume")).toDouble(renderer_->spec().volume);
        renderer_->applyPlayback(fps, volume);
      } else if (command == QStringLiteral("properties")) {
        RendererSpec next = renderer_->spec();
        next.properties = document.object().value(QStringLiteral("properties")).toObject();
        QStringList changed;
        for (const auto &name : document.object().value(QStringLiteral("changed")).toArray()) {
          changed << name.toString();
        }
        if (!renderer_->setProperties(next, changed)) {
          publish({{QStringLiteral("event"), QStringLiteral("restart-needed")}});
        }
      } else if (command == QStringLiteral("pointer")) {
        const auto object = document.object();
        renderer_->setPointer(QPointF(qBound(0.0, object.value(QStringLiteral("x")).toDouble(), 1.0),
                                      qBound(0.0, object.value(QStringLiteral("y")).toDouble(), 1.0)));
      } else if (command == QStringLiteral("stop")) {
        renderer_->stop();
        QCoreApplication::quit();
      }
    }
  }

  void publishFrame(const QImage &image) {
    if (image.isNull()) {
      return;
    }
    benchRecordCompletedFrame();
    if (qEnvironmentVariable("ANISPAPER_BENCH_SKIP_FRAME_PUBLISH") ==
        QStringLiteral("1")) {
      return;
    }
    // Direct-published frame: the renderer already landed this frame in the
    // transport slot inside consumeOldestReadback(), so the sequence moved
    // past what we last announced.  Only the tiny notification crosses the
    // pipe — no second slot copy.
    if (transport_.isActive() && transport_.frameNo() > announcedSeq_) {
      announcedSeq_ = transport_.frameNo();
      publish({{QStringLiteral("event"), QStringLiteral("frame")},
               {QStringLiteral("shm"), true},
               {QStringLiteral("seq"), static_cast<qint64>(announcedSeq_)},
               {QStringLiteral("width"), transport_.width()},
               {QStringLiteral("height"), transport_.height()},
               {QStringLiteral("fallback"), renderer_->isFallback()}});
      return;
    }
    // Preferred path: a single memcpy into the shared slot plus a tiny
    // notification.  At 4K this replaces a JPEG encode, a base64 inflate and a
    // parent-side decode per frame.
    if (transport_.isActive() && transport_.publish(image)) {
      // Keep announcedSeq_ in sync: without this, the NEXT frameReady takes
      // the direct-announce branch above for the frame announced here and the
      // parent/plasma observes every frame twice (measured as strict seq
      // pairs N,N on web wallpapers).
      announcedSeq_ = transport_.frameNo();
      publish({{QStringLiteral("event"), QStringLiteral("frame")},
               {QStringLiteral("shm"), true},
               {QStringLiteral("seq"), static_cast<qint64>(announcedSeq_)},
               {QStringLiteral("width"), image.width()},
               {QStringLiteral("height"), image.height()},
               {QStringLiteral("fallback"), renderer_->isFallback()}});
      return;
    }
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "JPEG", 82)) {
      return;
    }
    publish({{QStringLiteral("event"), QStringLiteral("frame")},
             {QStringLiteral("jpeg"), QString::fromLatin1(jpeg.toBase64())},
             {QStringLiteral("width"), image.width()},
             {QStringLiteral("height"), image.height()},
             {QStringLiteral("fallback"), renderer_->isFallback()}});
  }

  void publish(const QJsonObject &message) {
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    // stdout is exclusively the parent protocol.  Qt/WebEngine diagnostics use
    // stderr, so the parent can keep a strict line parser.
    fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
    fflush(stdout);
  }

  Renderer *renderer_ = nullptr;
  ShmFrameTransport transport_;
  bool useTransport_ = false;
  quint64 announcedSeq_ = 0;
  QSocketNotifier stdinNotifier_;
  QByteArray commands_;
};

// QtWebEngine allocates the buffers it shares with Chromium through GBM with an
// explicit LINEAR modifier, and under GLX it aborts when that fails.  Drivers
// without DRM format modifiers (radeonsi before GFX9, e.g. RX 570) reject every
// such request.  libgbm is loaded at runtime so it stays an optional library.
// shortcut: probes the first render node only; pick the display GPU's node if a
// mixed multi-GPU machine ever needs it.
bool gbmRejectsModifiers() {
  QLibrary gbm(QStringLiteral("gbm"), 1);
  auto *createDevice = reinterpret_cast<void *(*)(int)>(gbm.resolve("gbm_create_device"));
  auto *destroyDevice = reinterpret_cast<void (*)(void *)>(gbm.resolve("gbm_device_destroy"));
  auto *createBuffer = reinterpret_cast<void *(*)(void *, uint32_t, uint32_t, uint32_t,
                                                  const uint64_t *, unsigned, uint32_t)>(
      gbm.resolve("gbm_bo_create_with_modifiers2"));
  auto *destroyBuffer = reinterpret_cast<void (*)(void *)>(gbm.resolve("gbm_bo_destroy"));
  if (!createDevice || !destroyDevice || !createBuffer || !destroyBuffer) return false;
  int fd = -1;
  for (int node = 128; node < 136 && fd < 0; ++node) {
    fd = ::open(qPrintable(QStringLiteral("/dev/dri/renderD%1").arg(node)),
                O_RDWR | O_CLOEXEC);
  }
  if (fd < 0) return false;
  bool rejected = false;
  if (void *device = createDevice(fd)) {
    const uint32_t argb8888 = 0x34325241;  // DRM_FORMAT_ARGB8888
    const uint64_t linear = 0;             // DRM_FORMAT_MOD_LINEAR
    const uint32_t rendering = 1U << 2;    // GBM_BO_USE_RENDERING
    if (void *buffer = createBuffer(device, 64, 64, argb8888, &linear, 1, rendering)) {
      destroyBuffer(buffer);
    } else {
      rejected = true;
    }
    destroyDevice(device);
  }
  ::close(fd);
  return rejected;
}

bool boundedInteger(const QString &value, int low, int high, int *out) {
  bool ok = false;
  const int parsed = value.toInt(&ok);
  if (!ok || parsed < low || parsed > high) {
    return false;
  }
  *out = parsed;
  return true;
}

bool boundedDouble(const QString &value, double low, double high, double *out) {
  bool ok = false;
  const double parsed = value.toDouble(&ok);
  if (!ok || !std::isfinite(parsed) || parsed < low || parsed > high) {
    return false;
  }
  *out = parsed;
  return true;
}
}  // namespace

bool isRendererChildInvocation(int argc, char **argv) {
  for (int index = 1; index < argc; ++index) {
    if (QString::fromLocal8Bit(argv[index]) == QStringLiteral("--renderer-child")) {
      return true;
    }
  }
  return false;
}

int runRendererChild(int argc, char **argv) {
  // Nothing reattaches to an orphan, and a web child ignores SIGPIPE, so it
  // would render for good after a daemon crash.
  // shortcut: a daemon that dies before this line still leaves an orphan;
  // compare getppid() with a pid passed on the command line if that matters.
  ::prctl(PR_SET_PDEATHSIG, SIGTERM);
  QString type;
  for (int index = 1; index + 1 < argc; ++index) {
    if (QString::fromLocal8Bit(argv[index]) == QStringLiteral("--type")) {
      type = QString::fromLocal8Bit(argv[index + 1]);
      break;
    }
  }
  if (type == QStringLiteral("web")) {
    qputenv("QT_ENABLE_HIGHDPI_SCALING", "0");
    qputenv("QT_AUTO_SCREEN_SCALE_FACTOR", "0");
    qputenv("QT_SCALE_FACTOR", "1");
    // Run the web child on XWayland (QT_QPA_PLATFORM=xcb) when an X display
    // is available.  Measured on AMD RX 6600 @1080p, web Nikke Spine:
    //   wayland QPA: compositor DSF 2 (3840x2160 grab + 19 ms downscale),
    //     page rAF ~18 Hz, output ~18 fps, grab ~30 ms
    //   xcb QPA:     native 1080p grab, page rAF 60 Hz, output ~32 fps,
    //     grab ~6 ms, real GL 4.6 context.
    // Scoped to web only: the video child needs the Wayland QPA for the
    // mpv VAAPI zero-copy path (MPV_RENDER_PARAM_WL_DISPLAY).  Gated on
    // DISPLAY so X-less sessions keep the Wayland path; ANISPAPER_WEB_QPA
    // overrides for tests ("wayland"/"xcb").
    const QByteArray qpaOverride =
        qgetenv("ANISPAPER_WEB_QPA").trimmed().toLower();
    if (qpaOverride == "xcb" ||
        (qpaOverride != "wayland" &&
         !qEnvironmentVariableIsEmpty("DISPLAY"))) {
      qputenv("QT_QPA_PLATFORM", "xcb");
      // Exporting buffers needs an EGL context, not GLX.
      if (!qEnvironmentVariableIsSet("QT_XCB_GL_INTEGRATION")) {
        qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");
      }
    }
    // Without GBM, Chromium falls back to its other buffer path and keeps the
    // hardware GL context.  A user-set value wins.
    if (!qEnvironmentVariableIsSet("QTWEBENGINE_FORCE_USE_GBM") &&
        gbmRejectsModifiers()) {
      qputenv("QTWEBENGINE_FORCE_USE_GBM", "0");
    }
    // No desktop bus for a page's process: Chromium publishes a media player
    // there (MPRIS) under a title the page picks, which phone sync or a
    // scrobbler would send on, with whatever the page has heard in it.
    qputenv("DBUS_SESSION_BUS_ADDRESS", "disabled:");
    QByteArray flags = qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
    const QByteArray extra =
        QByteArrayLiteral(" --disable-background-networking --disable-sync "
                          "--disable-extensions --disable-component-update "
                          "--disable-breakpad --disable-speech-api --no-first-run "
                          "--autoplay-policy=no-user-gesture-required "
                          "--disable-backgrounding-occluded-windows "
                          "--disable-renderer-backgrounding "
                           "--disable-background-timer-throttling "
                           "--disable-gpu-vsync "
                           // NOTE: no --disable-frame-rate-limit here.  It
                           // uncaps rAF/compositor for the hidden page
                           // (measured 3000+ fps of full-scene SwiftShader
                           // renders), starving captures and making boot
                           // chaotic.  Without it Chromium paces hidden
                           // pages at ~60 Hz, which is all we publish.
                           "--force-device-scale-factor=1 "
                           // Spine wallpapers boot via fetch() of .config.json
                           // / .skel / .atlas over file://.  Chromium blocks
                           // file:-to-file: fetch without this switch, so the
                           // player dies silently on its loading screen.  The
                           // SandboxInterceptor still pins every file: URL to
                           // the wallpaper dir, so this cannot read outside.
                           "--allow-file-access-from-files "
                           // Newer Chromium gates software-WebGL behind this
                           // flag.  Without it, hidden/offscreen views log
                           // "WebGL unsupported" and Spine canvases stay
                           // black; with it the GPU path is still preferred
                           // and SwiftShader is only the fallback.
                           "--enable-unsafe-swiftshader "
                           "--disable-features=WebRTC,WebUSB,WebBluetooth,"
                          "LiveCaption,Translation,CalculateNativeWinOcclusion,"
                          "IntensiveWakeUpThrottling");
    if (!flags.isEmpty()) flags += ' ';
    flags += extra;
    // Tests may set --disable-gpu; do not force it.  WebGL wallpapers need a
    // real (or SwiftShader) GL context, and frames are read back from canvas.
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS", flags);
  }
  QApplication app(argc, argv);
  QCommandLineParser parser;
  parser.setApplicationDescription(QStringLiteral("AnisPaper isolated renderer"));
  parser.addHelpOption();
  QCommandLineOption childOption(QStringLiteral("renderer-child"));
  QCommandLineOption typeOption(QStringLiteral("type"), QStringLiteral("renderer type"),
                                QStringLiteral("type"));
  QCommandLineOption fileOption(QStringLiteral("file"), QStringLiteral("source file"),
                                QStringLiteral("file"));
  QCommandLineOption previewOption(QStringLiteral("preview"), QStringLiteral("preview image"),
                                   QStringLiteral("file"));
  QCommandLineOption widthOption(QStringLiteral("width"), QStringLiteral("frame width"),
                                 QStringLiteral("pixels"));
  QCommandLineOption heightOption(QStringLiteral("height"), QStringLiteral("frame height"),
                                  QStringLiteral("pixels"));
  QCommandLineOption fpsOption(QStringLiteral("fps"), QStringLiteral("frame rate"),
                               QStringLiteral("fps"));
  QCommandLineOption volumeOption(QStringLiteral("volume"), QStringLiteral("volume"),
                                  QStringLiteral("value"));
  QCommandLineOption speedOption(QStringLiteral("speed"), QStringLiteral("speed"),
                                 QStringLiteral("value"));
  QCommandLineOption loopOption(QStringLiteral("loop"), QStringLiteral("loop"),
                                QStringLiteral("0|1"));
  QCommandLineOption outputOption(QStringLiteral("output"), QStringLiteral("wl_output name"),
                                  QStringLiteral("name"));
  QCommandLineOption propertiesOption(QStringLiteral("properties-file"),
                                      QStringLiteral("Wallpaper Engine properties JSON"),
                                      QStringLiteral("file"));
  parser.addOption(childOption);
  parser.addOption(typeOption);
  parser.addOption(fileOption);
  parser.addOption(previewOption);
  parser.addOption(widthOption);
  parser.addOption(heightOption);
  parser.addOption(fpsOption);
  parser.addOption(volumeOption);
  parser.addOption(speedOption);
  parser.addOption(loopOption);
  parser.addOption(outputOption);
  parser.addOption(propertiesOption);
  parser.process(app);

  RendererSpec spec;
  spec.type = parser.value(typeOption).trimmed().toLower();
  spec.file = parser.value(fileOption);
  spec.preview = parser.value(previewOption);
  if (!parser.isSet(childOption) || (spec.type != QStringLiteral("video") &&
                                    spec.type != QStringLiteral("web")) ||
      spec.file.isEmpty() ||
      !boundedInteger(parser.value(widthOption), 64, 3840, &spec.width) ||
      !boundedInteger(parser.value(heightOption), 64, 2160, &spec.height) ||
      !boundedInteger(parser.value(fpsOption), 1, 60, &spec.fps) ||
      !boundedDouble(parser.value(volumeOption), 0.0, 1.0, &spec.volume) ||
      !boundedDouble(parser.value(speedOption), 0.1, 4.0, &spec.speed)) {
    const QJsonObject message{{QStringLiteral("event"), QStringLiteral("fatal")},
                              {QStringLiteral("message"),
                               QStringLiteral("invalid renderer child arguments")}};
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
    fflush(stdout);
    return 2;
  }
  spec.loop = parser.value(loopOption) != QStringLiteral("0");
  spec.output = parser.value(outputOption).trimmed();
  if (parser.isSet(propertiesOption)) {
    QFile file(parser.value(propertiesOption));
    if (file.open(QIODevice::ReadOnly) && file.size() > 0 && file.size() <= 5 * 1024 * 1024) {
      QJsonParseError parseError;
      const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
      if (parseError.error == QJsonParseError::NoError && document.isObject()) {
        spec.properties = document.object();
      }
    }
  }
  if (!spec.output.isEmpty()) {
    const QSize physical = physicalSessionOutputSize(spec.output);
    if (physical.width() >= 64 && physical.width() <= 3840 &&
        physical.height() >= 64 && physical.height() <= 2160) {
      spec.width = physical.width();
      spec.height = physical.height();
    }
  }
  if (qEnvironmentVariable("ANISPAPER_TEST_CRASH_ON_START") == QStringLiteral("1")) {
    QTimer::singleShot(0, [] { ::kill(::getpid(), SIGKILL); });
  }

  std::unique_ptr<Renderer> renderer;
  if (spec.type == QStringLiteral("video")) {
    renderer = std::make_unique<VideoRenderer>(spec);
  } else {
    renderer = std::make_unique<WebRenderer>(spec);
  }
  // Binary SHM transport replaces JPEG-over-JSON for large frames.  It is
  // disabled through the environment for protocol-level tests and direct
  // debugging invocations that expect the legacy JPEG line format.
  const bool useShmTransport =
      qEnvironmentVariable("ANISPAPER_CHILD_SHM_TRANSPORT") != QStringLiteral("0");
  ChildProtocol protocol(renderer.get(), useShmTransport);
  QString error;
  if (!renderer->start(&error)) {
    const QJsonObject message{{QStringLiteral("event"), QStringLiteral("fatal")},
                              {QStringLiteral("message"), error}};
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
    fflush(stdout);
    return 2;
  }
  // A video renderer replaces the requested size with the video's own, a web
  // renderer with a fixed-size page's once it has measured it.
  renderer->whenSized([&] {
    protocol.enableTransport(renderer->spec().width, renderer->spec().height);
  });
  protocol.publishReady();
  const int result = app.exec();
  benchReportRenderFrames("final");
  renderer->stop();
  return result;
}
