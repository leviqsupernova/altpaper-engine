#include "renderer_manager.h"

#include "../common/picture_size.h"
#include "../common/scene_project.h"
#include "../common/wayland_monitor.h"
#include "isolated_renderer.h"
#include "scene_renderer.h"
#include "static_image_renderer.h"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDebug>
#include <QPainter>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <utility>
#include <unistd.h>

namespace {
constexpr int kCrashThreshold = 3;

QString environmentValue(const QByteArray &environment, const QByteArray &key) {
  const QByteArray prefix = key + '=';
  for (const QByteArray &entry : environment.split('\0')) {
    if (entry.startsWith(prefix)) return QString::fromLocal8Bit(entry.sliced(prefix.size()));
  }
  return {};
}

QString parentPid(const QString &pid) {
  QFile status(QStringLiteral("/proc/") + pid + QStringLiteral("/status"));
  if (!status.open(QIODevice::ReadOnly)) return QStringLiteral("unknown");
  const QList<QByteArray> lines = status.readAll().split('\n');
  for (const QByteArray &line : lines) {
    if (line.startsWith("PPid:")) return QString::fromLatin1(line.mid(5).trimmed());
  }
  return QStringLiteral("unknown");
}

bool isAltpaperUiProcess(const QString &command, const QString &executable) {
  const QString normalized = (command + QLatin1Char('\n') + executable).toLower();
  const QString executableName = QFileInfo(executable).fileName().toLower();
  // These are control-plane processes.  They must never be treated as a Steam
  // game merely because they inherit SteamAppId from a terminal or launcher.
  return normalized.contains(QStringLiteral("altpaper")) ||
         normalized.contains(QStringLiteral("altpaper")) ||
         executableName == QStringLiteral("altpaper-ui") ||
         executableName == QStringLiteral("altpaperd");
}

bool isNonGameHelper(const QString &command, const QString &executable) {
  const QString executableName = QFileInfo(executable).fileName().toLower();
  const QString normalized = (command + QLatin1Char('\n') + executable).toLower();
  if (executableName.startsWith(QLatin1String("python")) ||
      executableName == QLatin1String("node") ||
      executableName == QLatin1String("nodejs") ||
      executableName == QLatin1String("zsh") ||
      executableName == QLatin1String("bash") ||
      executableName == QLatin1String("sh") ||
      executableName == QLatin1String("cursor") ||
      executableName == QLatin1String("electron")) {
    return true;
  }
  return normalized.contains(QLatin1String("pressure-vessel")) ||
         normalized.contains(QLatin1String("srt-bwrap")) ||
         normalized.contains(QLatin1String("pv-adverb")) ||
         normalized.contains(QLatin1String("steamwebhelper")) ||
         normalized.contains(QLatin1String("steam-runtime")) ||
         normalized.contains(QLatin1String("wallpaper_engine"));
}

bool validSteamAppId(const QString &id) {
  if (id.isEmpty() || id == QLatin1String("0") || id == QLatin1String("none")) {
    return false;
  }
  bool ok = false;
  const int value = id.toInt(&ok);
  return ok && value > 0;
}

QJsonValue propertyValue(const QJsonObject &properties, const QString &name) {
  QJsonValue value = properties.value(name);
  if (value.isObject()) {
    value = value.toObject().value(QStringLiteral("value"));
  }
  return value;
}

}  // namespace

RendererManager &RendererManager::instance(QObject *parent) {
  static RendererManager *manager = nullptr;
  if (!manager) {
    manager = new RendererManager(parent);
  }
  return *manager;
}

RendererManager::RendererManager(QObject *parent) : QObject(parent) {
  gamingTimer_ = new QTimer(this);
  gamingTimer_->setInterval(1000);
  connect(gamingTimer_, &QTimer::timeout, this,
          &RendererManager::refreshGamingState);
  gamingTimer_->start();
}

RendererManager::~RendererManager() {
  const auto outputs = byOutput_.keys();
  for (const QString &output : outputs) {
    removeEntry(output, QStringLiteral("daemon shutdown"), false);
  }
  qDeleteAll(relays_);
}

// Deliberately not called on wallpaper.stop: like the SHM image, the view keeps
// the last picture.
void RendererManager::endZeroCopy(const QString &output) {
  DmabufRelay *relay = relays_.value(output, nullptr);
  if (relay && !relay->hasProducer()) relay->end();
}

bool RendererManager::apply(const QJsonObject &item, const QString &output,
                            const RendererOptions &options, QString *error,
                            int *errorCode) {
  const QString normalizedOutput = output.trimmed();
  const QString type = item.value(QStringLiteral("type")).toString().trimmed().toLower();
  const QString id = item.value(QStringLiteral("id")).toString();
  const QString file = item.value(QStringLiteral("file")).toString();
  if (normalizedOutput.isEmpty() || normalizedOutput.size() > 128 ||
      normalizedOutput.contains('\n') || normalizedOutput.contains('\r') ||
      id.isEmpty()) {
    if (error) *error = QStringLiteral("invalid params");
    if (errorCode) *errorCode = -32602;
    return false;
  }
  if (type != QStringLiteral("video") && type != QStringLiteral("web") &&
      type != QStringLiteral("scene")) {
    // Named per type so the UI can explain the expected, non-fatal state
    // instead of surfacing a generic repeated renderer-unavailable error.
    if (error) {
      *error = type == QStringLiteral("static") || type == QStringLiteral("unknown")
                   ? QStringLiteral("renderer unavailable: static wallpapers are "
                                    "catalog previews, not animated stages")
                   : QStringLiteral("renderer unavailable: unsupported wallpaper "
                                    "type '%1'")
                         .arg(type);
    }
    if (errorCode) *errorCode = -32001;
    return false;
  }
  if (type != QStringLiteral("scene") &&
      (file.isEmpty() || !QFileInfo(file).isFile())) {
    if (error) *error = QStringLiteral("renderer unavailable");
    if (errorCode) *errorCode = -32001;
    return false;
  }

  // Build and validate the requested scene before replacing an active output.
  // A malformed Workshop project must be rejected without touching its current
  // renderer, bridge, child process, or watchdog state.
  const RendererSpec requestedSpec = makeSpec(item, normalizedOutput, options);
  if (requestedSpec.type == QStringLiteral("scene")) {
  // ALTPAPER_SCENE_PROJECT_PREFLIGHT_V2
  // scene.json suele vivir dentro de scene.pkg; validar el proyecto, no sólo
  // la ruta lógica declarada por project.json.
  const QString projectDir =
      !requestedSpec.root.isEmpty()
          ? requestedSpec.root
          : QFileInfo(requestedSpec.file).absolutePath();

  const QString invalidReason =
      altpaper::sceneProjectProblem(projectDir, requestedSpec.file);

  if (!invalidReason.isEmpty()) {
    if (error)
      *error = QStringLiteral("INVALID_WALLPAPER: %1").arg(invalidReason);
    if (errorCode)
      *errorCode = -32001;
    return false;
  }
}

if (Entry *existing = byOutput_.value(normalizedOutput, nullptr)) {
    if (existing->safeMode && existing->spec.id == id) {
      if (error) *error = QStringLiteral("safe mode active");
      if (errorCode) *errorCode = -32002;
      return false;
    }
    removeEntry(normalizedOutput, QStringLiteral("replaced"), true);
  }

  // Renderers and the SHM backing store always share the physical wl_output
  // mode.  KWin's logical geometry at 135% is deliberately not used here:
  // wl_output::scale is only an integer buffer scale and multiplying a mode by
  // it would turn a 1920x1080 connector into an incorrect 3840x2160 frame.
  const QSize physicalFrameSize(requestedSpec.width, requestedSpec.height);
  QString bridgeError;
  QList<altpaper::ScreenView> viewing;
  for (const altpaper::ScreenView &view : std::as_const(views_)) {
    if (view.source == normalizedOutput) viewing.append(view);
  }
  QImage startFrame = StaticImageRenderer::startFrame(viewing, physicalFrameSize.width(),
                                                      physicalFrameSize.height());
  const bool startsOnStill = !startFrame.isNull();
  if (!startsOnStill) {
    startFrame = StaticImageRenderer::defaultFrame(physicalFrameSize.width(),
                                                   physicalFrameSize.height());
  }
  if (!bridges_.ensure(normalizedOutput, startFrame, physicalFrameSize, options.scaleMode,
                       &bridgeError)) {
    if (error) *error = QStringLiteral("renderer unavailable");
    if (errorCode) *errorCode = -32001;
    return false;
  }

  auto *entry = new Entry;
  entry->output = normalizedOutput;
  entry->spec = requestedSpec;
  entry->sceneNativeUnsupported =
      entry->spec.type == QStringLiteral("scene") && !SceneRenderer::nativeSupported();
  entry->serial = nextSerial_++;
  entry->restartTimer = new QTimer(this);
  entry->restartTimer->setSingleShot(true);
  entry->startupTimer = new QTimer(this);
  entry->startupTimer->setSingleShot(true);
  entry->stableTimer = new QTimer(this);
  entry->stableTimer->setSingleShot(true);
  byOutput_.insert(normalizedOutput, entry);
  outputsByWallpaperId_[entry->spec.id].insert(normalizedOutput);
  connect(entry->restartTimer, &QTimer::timeout, this, [this, entry] {
    if (!isCurrent(entry)) {
      return;
    }
    if (entry->safeMode) {
      activateSafeMode(entry);
    } else {
      createRenderer(entry, false);
    }
  });
  connect(entry->stableTimer, &QTimer::timeout, this,
          [this, entry] { resetCrashCount(entry); });
  connect(entry->startupTimer, &QTimer::timeout, this, [this, entry] {
    if (isCurrent(entry) && entry->renderer && !entry->rendererReady &&
        !entry->safeMode) {
      handleFailure(entry, QStringLiteral("renderer start timeout"));
    }
  });
  createRenderer(entry, false);
  // The still stays until the wallpaper's own first picture, as on a restart.
  if (auto *isolated = qobject_cast<IsolatedRenderer *>(entry->renderer);
      isolated && startsOnStill) {
    isolated->dropPlaceholders();
  }
  emit wallpaperActive(eventFor(entry));
  return true;
}

bool RendererManager::setProperties(const QJsonObject &item, const QString &output,
                                    const RendererOptions &options,
                                    const QStringList &changed) {
  Entry *entry = byOutput_.value(output, nullptr);
  if (!entry || entry->safeMode) return false;
  const double volume = entry->spec.volume;
  entry->spec = makeSpec(item, output, options);
  // Between two attempts of a crashing renderer the next one picks them up.
  if (!entry->renderer) return true;
  // A paused page runs no scripts: restart it to show the change.
  if (entry->pauseReason.isEmpty() && entry->renderer->setProperties(entry->spec, changed)) {
    // Only a new volume: applying one restarts media the page has paused.
    if (entry->spec.volume != volume) {
      entry->renderer->applyPlayback(entry->spec.fps, muted_ ? 0.0 : entry->spec.volume);
    }
  } else {
    restartInPlace(entry);
  }
  return true;
}

void RendererManager::restartInPlace(Entry *entry) {
  // Zero-copy views hold the last buffer themselves; this leaves the same
  // picture in shared memory for the other readers.
  if (entry->renderer) entry->renderer->lastFrame();
  createRenderer(entry, false);
  if (auto *isolated = qobject_cast<IsolatedRenderer *>(entry->renderer)) {
    isolated->dropPlaceholders();
  }
}

QJsonObject RendererManager::stop(const QString &output, const QString &reason) {
  const QString normalizedOutput = output.trimmed();
  const bool existed = byOutput_.contains(normalizedOutput);
  if (existed) {
    removeEntry(normalizedOutput, reason, true);
  }
  return {{QStringLiteral("output"), normalizedOutput},
          {QStringLiteral("stopped"), existed}};
}

QString RendererManager::sourceFor(const QString &output) const {
  const auto view = views_.constFind(output);
  if (view != views_.cend()) return view->source;
  return byOutput_.contains(output) || !byOutput_.contains(altpaper::kSharedOutput)
             ? output
             : altpaper::kSharedOutput;
}

void RendererManager::pointerAt(const QString &output, const QPointF &where) {
  const auto view = views_.constFind(output);
  Entry *entry = byOutput_.value(view != views_.cend() ? view->source : output, nullptr);
  if (!entry || !entry->renderer || !entry->pauseReason.isEmpty()) return;
  std::optional<QPointF> at = where;  // no layout for the screen yet: the picture fills it
  if (view != views_.cend()) {
    at = altpaper::pointOnPicture(view->frame, QSizeF(bridges_.frameSize(view->source)),
                                   view->placement,
                                   QPointF(where.x() * view->screen.width(),
                                           where.y() * view->screen.height()));
  }
  if (at) entry->renderer->setPointer(*at);
}

QImage RendererManager::lastFrame(const QString &output) const {
  const QString source = sourceFor(output);
  const Entry *entry = byOutput_.value(source, nullptr);
  if (!entry) return {};
  QImage picture;
  if (entry->renderer) picture = entry->renderer->lastFrame();
  // A child can die between watchdog attempts.  handleFailure() has already
  // published a static image to the existing bridge.  The same bridge
  // fallback is also used while Gaming Mode pauses a child before its first
  // frame, so previews remain usable instead of returning -32001.
  if (picture.isNull()) picture = bridges_.snapshot(source);

  const auto view = views_.constFind(output);
  if (picture.isNull() || view == views_.cend()) return picture;
  if (view->placement.flip) picture = picture.flipped(Qt::Horizontal);
  const QRectF target =
      altpaper::placeRect(view->frame, QSizeF(picture.size()), view->placement);
  if (target == QRectF(QPointF(0, 0), QSizeF(view->screen)) && picture.size() == view->screen) {
    return picture;
  }
  QImage screen(view->screen, QImage::Format_RGBA8888);
  screen.fill(Qt::black);
  QPainter painter(&screen);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  painter.drawImage(target, picture);
  return screen;
}

void RendererManager::setViews(const QHash<QString, altpaper::ScreenView> &views) {
  // Placement alone cannot change what is covered, and checking for a game
  // reads all of /proc: too slow for every step of a dragged slider.
  bool moved = views.size() != views_.size();
  for (auto it = views.cbegin(); !moved && it != views.cend(); ++it) {
    moved = !views_.contains(it.key()) || views_.value(it.key()).source != it->source;
  }
  views_ = views;
  if (moved) refreshGamingState();
}

// A whole picture has to cover every screen.  A web page takes the frame's
// shape, so it gets one real screen's frame (the largest) rather than a mix of
// widths and heights.  Video ignores the frame: it publishes its own size.
QSize RendererManager::frameFor(const QString &output, bool wholePicture, bool *centre) const {
  QSize largest;
  *centre = false;
  for (auto it = views_.cbegin(); it != views_.cend(); ++it) {
    if (it->source != output) continue;
    const QSize frame = it->frame.size().toSize();
    if (wholePicture) {
      largest = largest.expandedTo(frame);
    } else if (qint64(frame.width()) * frame.height() >
               qint64(largest.width()) * largest.height()) {
      largest = frame;
    }
    *centre = *centre || it->placement.fit == QLatin1String("centre");
  }
  return largest;
}

void RendererManager::sizeSpec(RendererSpec &spec, const QSize &frame, bool centre) {
  // A span can be wider than one buffer may be (and the video/web child stops
  // at 3840x2160): shrink, keeping the shape.
  QSize size = frame;
  if (spec.wholePicture) {
    const altpaper::PictureSize fitted =
        altpaper::pictureSize(frame.width(), frame.height(), 0, 0);
    size = QSize(fitted.width, fitted.height);
  } else if (frame.width() > 3840 || frame.height() > 2160) {
    size = frame.scaled(3840, 2160, Qt::KeepAspectRatio);
  }
  spec.width = qMax(64, size.width());
  spec.height = qMax(64, size.height());
  spec.cover = centre ? QSize() : frame;
}

bool RendererManager::needsRestart(const QString &output) const {
  const Entry *entry = byOutput_.value(output, nullptr);
  if (!entry || entry->safeMode ||
      (!entry->spec.wholePicture && output != altpaper::kSharedOutput)) {
    return false;
  }
  bool centre = false;
  const QSize frame = frameFor(output, entry->spec.wholePicture, &centre);
  if (frame.isEmpty()) return false;  // no screens known: nothing to follow
  RendererSpec wanted = entry->spec;
  sizeSpec(wanted, frame, centre);
  return wanted.width != entry->spec.width || wanted.height != entry->spec.height ||
         (wanted.wholePicture && wanted.cover != entry->spec.cover);
}

QStringList RendererManager::outputs() const {
  QStringList names = byOutput_.keys();
  std::sort(names.begin(), names.end());
  return names;
}

QString RendererManager::wallpaperId(const QString &output) const {
  const Entry *entry = byOutput_.value(sourceFor(output), nullptr);
  return entry ? entry->spec.id : QString();
}

bool RendererManager::safeMode(const QString &output) const {
  const Entry *entry = byOutput_.value(sourceFor(output), nullptr);
  return entry && entry->safeMode;
}

bool RendererManager::showsWallpaper(const QString &output) const {
  const Entry *entry = byOutput_.value(sourceFor(output), nullptr);
  return entry && entry->renderer && entry->rendererReady && !entry->safeMode &&
         !entry->renderer->isFallback();
}

QJsonObject RendererManager::status() const {
  QJsonArray outputs;
  int totalCrashes = 0;
  bool anySafeMode = false;
  QStringList names = byOutput_.keys();
  std::sort(names.begin(), names.end());
  for (const QString &name : names) {
    const Entry *entry = byOutput_.value(name);
    outputs.append(statusFor(entry));
    totalCrashes += entry->crashes;
    anySafeMode = anySafeMode || entry->safeMode;
  }
  return {{QStringLiteral("outputs"), outputs},
          {QStringLiteral("gamingMode"), gamingMode_},
          {QStringLiteral("gamingActive"), gamingActive_},
          {QStringLiteral("watchdog"),
           QJsonObject{{QStringLiteral("count"), totalCrashes},
                       {QStringLiteral("safeMode"), anySafeMode},
                       {QStringLiteral("backoffSeconds"), QJsonArray{1, 3, 9}},
                       {QStringLiteral("stableResetSeconds"), 60}}}};
}

void RendererManager::setGamingMode(const QString &mode) {
  const QString normalized = mode.trimmed().toLower();
  gamingMode_ = (normalized == QStringLiteral("on") ||
                 normalized == QStringLiteral("off"))
                    ? normalized
                    : QStringLiteral("auto");
  refreshGamingState();
}

void RendererManager::setGamingBlacklist(const QStringList &patterns) {
  QStringList normalized;
  for (const QString &raw : patterns) {
    const QString pattern = raw.trimmed().toLower();
    if (pattern.size() < 2 || pattern.size() > 128) continue;
    if (!normalized.contains(pattern)) normalized << pattern;
    if (normalized.size() >= 64) break;
  }
  if (normalized == gamingBlacklist_) return;
  gamingBlacklist_ = normalized;
  refreshGamingState();
}

void RendererManager::setPlaybackOptions(int fps, double volume) {
  const int boundedFps = qBound(1, fps, 60);
  const double boundedVolume = qBound(0.0, volume, 1.0);
  for (Entry *entry : std::as_const(byOutput_)) {
    if (!entry || !entry->renderer) continue;
    entry->spec.fps = boundedFps;
    entry->spec.volume = boundedVolume;
    entry->renderer->applyPlayback(boundedFps, muted_ ? 0.0 : boundedVolume);
  }
}

bool RendererManager::steamGameRunning(const QStringList &blacklist,
                                        QString *reason) {
  if (reason) reason->clear();
  QDir proc(QStringLiteral("/proc"));
  const QString self = QString::number(static_cast<qint64>(::getpid()));
  const QStringList pids = proc.entryList({QStringLiteral("[0-9]*")},
                                            QDir::Dirs | QDir::NoDotAndDotDot,
                                            QDir::Name);
  for (const QString &pid : pids) {
    if (pid == self) continue;
    QFile cmdFile(QStringLiteral("/proc/") + pid + QStringLiteral("/cmdline"));
    QFile envFile(QStringLiteral("/proc/") + pid + QStringLiteral("/environ"));
    if (!cmdFile.open(QIODevice::ReadOnly)) continue;
    const QByteArray cmd = cmdFile.read(256 * 1024);
    const QString command = QString::fromLocal8Bit(cmd).replace(QChar::Null, QLatin1Char(' '));
    const QString executable = QFileInfo(QStringLiteral("/proc/") + pid + QStringLiteral("/exe"))
                                   .symLinkTarget();
    if (isAltpaperUiProcess(command, executable)) continue;
    if (isNonGameHelper(command, executable)) continue;
    if (cmd.contains("steamwebhelper") || cmd.contains("steam-runtime")) continue;
    QByteArray env;
    if (envFile.open(QIODevice::ReadOnly)) {
      env = envFile.read(256 * 1024);
    }
    const QString steamAppId = !environmentValue(env, "STEAM_COMPAT_APP_ID").isEmpty()
                                   ? environmentValue(env, "STEAM_COMPAT_APP_ID")
                                   : (!environmentValue(env, "SteamAppId").isEmpty()
                                          ? environmentValue(env, "SteamAppId")
                                          : environmentValue(env, "SteamGameId"));
    const QString lowerCommand = command.toLower();
    const bool knownGameRuntime =
        lowerCommand.contains(QStringLiteral("/steamapps/common/")) ||
        lowerCommand.contains(QStringLiteral("/compatdata/")) ||
        lowerCommand.contains(QStringLiteral("pressure-vessel")) ||
        lowerCommand.contains(QStringLiteral("/proton")) ||
        lowerCommand.contains(QStringLiteral("proton-")) ||
        lowerCommand.contains(QStringLiteral("/wine")) ||
        lowerCommand.contains(QStringLiteral("wine64")) ||
        lowerCommand.contains(QStringLiteral("gamescope"));
    const auto detected = [&](const QString &why) {
      if (reason) {
        *reason = QStringLiteral("pid=%1 ppid=%2 exe=%3 SteamAppId=%4 reason=%5")
                      .arg(pid, parentPid(pid), executable.isEmpty() ? QStringLiteral("unknown") : executable,
                           steamAppId.isEmpty() ? QStringLiteral("none") : steamAppId, why);
      }
      return true;
    };
    // A bare inherited SteamAppId is not sufficient: IDEs and terminals can
    // inherit launcher variables without being a game window.  Require a
    // recognizable Steam/Proton runtime or game path as corroboration.
    if (!steamAppId.isEmpty() && validSteamAppId(steamAppId) && knownGameRuntime) {
      return detected(QStringLiteral("SteamAppId + game runtime evidence"));
    }
    if (command.contains(QStringLiteral("/steamapps/common/")) &&
        !command.contains(QStringLiteral("steam.exe"), Qt::CaseInsensitive)) {
      return detected(QStringLiteral("Steam library executable"));
    }
    if ((command.contains(QStringLiteral("wine"), Qt::CaseInsensitive) ||
         command.contains(QStringLiteral("pressure-vessel"), Qt::CaseInsensitive)) &&
        command.contains(QStringLiteral("/compatdata/"))) {
      return detected(QStringLiteral("Proton compatdata process"));
    }
    // User Gaming Mode blacklist (settings): substring match against cmdline
    // and exe target.  Checked after the Altpaper Engine/helper skips above so a
    // pattern can never match our own processes.  This is how non-Steam
    // runtimes without Steam evidence (e.g. the Sober Android emulator,
    // whose Wine processes carry no SteamAppId/steamapps paths) get Gaming
    // Mode on demand.
    if (!blacklist.isEmpty()) {
      const QString hayCommand = command.toLower();
      const QString hayExe = executable.toLower();
      for (const QString &pattern : blacklist) {
        if (pattern.isEmpty()) continue;
        if (hayCommand.contains(pattern) || hayExe.contains(pattern)) {
          return detected(QStringLiteral("gaming blacklist pattern '%1'").arg(pattern));
        }
      }
    }
  }
  if (reason) *reason = QStringLiteral("no qualifying Steam/Proton process");
  return false;
}

namespace {

// Output names as the KWin script reports them; blanks are dropped.
QSet<QString> outputNames(const QStringList &outputs) {
  QSet<QString> names;
  for (const QString &output : outputs) {
    const QString trimmed = output.trimmed();
    if (!trimmed.isEmpty()) names.insert(trimmed);
  }
  return names;
}

}  // namespace

void RendererManager::setCoveredOutputs(const QStringList &outputs) {
  const QSet<QString> next = outputNames(outputs);
  if (next == coveredOutputs_) return;
  coveredOutputs_ = next;
  refreshGamingState();
}

namespace {

// KWin turns an output off by disabling its CRTC, which the connector's DPMS
// attribute reflects.
bool screenOff(const QString &output) {
  const QString root = qEnvironmentVariable("ALTPAPER_DRM_DIR",
                                            QStringLiteral("/sys/class/drm"));
  for (const QString &connector :
       QDir(root).entryList({QStringLiteral("card*-") + output}, QDir::Dirs)) {
    // A second GPU has a connector of the same name, unplugged and "Off".
    QFile plugged(root + QLatin1Char('/') + connector + QStringLiteral("/status"));
    if (plugged.open(QIODevice::ReadOnly) && plugged.readAll().trimmed() != "connected") continue;
    QFile dpms(root + QLatin1Char('/') + connector + QStringLiteral("/dpms"));
    if (dpms.open(QIODevice::ReadOnly) && dpms.readAll().trimmed() == "Off") return true;
  }
  return false;
}

}  // namespace

bool RendererManager::gameRunning(QString *reason) const {
  if (gamingMode_ == QStringLiteral("on")) {
    if (reason) *reason = QStringLiteral("settings gamingMode=on");
    return true;
  }
  if (gamingMode_ == QStringLiteral("auto")) {
    return steamGameRunning(gamingBlacklist_, reason);
  }
  if (reason) *reason = QStringLiteral("settings gamingMode=off");
  return false;
}

// Covering windows are per screen, as reported by the KWin script
// (packaging/kwin): KWin exposes no window-state protocol to clients.
QString RendererManager::screenHiddenReason(const QString &screen) const {
  if (screenOff(screen)) return QStringLiteral("screen-off");
  if (pauseOnFullscreen_ && coveredOutputs_.contains(screen)) {
    return QStringLiteral("fullscreen");
  }
  if (pauseOnMaximized_ && maximizedOutputs_.contains(screen)) {
    return QStringLiteral("maximized");
  }
  return {};
}

// The shared renderer is hidden only when every screen it feeds is.
QString RendererManager::hiddenReason(const QString &output) const {
  if (output != altpaper::kSharedOutput) return screenHiddenReason(output);
  QString reason;
  for (auto it = views_.cbegin(); it != views_.cend(); ++it) {
    if (it->source != output) continue;
    const QString screen = screenHiddenReason(it.key());
    if (screen.isEmpty()) return {};
    // A covering window says more than a dark screen; fullscreen most.
    if (reason.isEmpty() || reason == QStringLiteral("screen-off") ||
        screen == QStringLiteral("fullscreen")) {
      reason = screen;
    }
  }
  return reason;
}

QString RendererManager::pauseReasonFor(const QString &output, bool game) const {
  const QString hidden = hiddenReason(output);
  if (hidden == QStringLiteral("screen-off")) return hidden;
  if (locked_ && !lockShowsWallpaper_) return QStringLiteral("locked");
  if (userPaused_) return QStringLiteral("user");
  // A running game pauses every output: Steam process detection cannot say
  // which screen the game is on.
  if (game) return QStringLiteral("game");
  // The lock screen is on top of every window.
  return locked_ ? QString() : hidden;
}

void RendererManager::setPauseRules(bool userPaused, bool onFullscreen,
                                    bool onMaximized) {
  userPaused_ = userPaused;
  pauseOnFullscreen_ = onFullscreen;
  pauseOnMaximized_ = onMaximized;
  refreshGamingState();
}

void RendererManager::setSessionLocked(bool locked, bool lockScreenShowsWallpaper) {
  locked_ = locked;
  lockShowsWallpaper_ = lockScreenShowsWallpaper;
  refreshGamingState();
}

void RendererManager::setMaximizedOutputs(const QStringList &outputs) {
  const QSet<QString> next = outputNames(outputs);
  if (next == maximizedOutputs_) return;
  maximizedOutputs_ = next;
  refreshGamingState();
}

void RendererManager::setMuted(bool muted) {
  if (muted == muted_) return;
  muted_ = muted;
  for (Entry *entry : std::as_const(byOutput_)) {
    if (!entry || !entry->renderer) continue;
    entry->renderer->applyPlayback(entry->spec.fps, muted_ ? 0.0 : entry->spec.volume);
  }
}

void RendererManager::refreshGamingState() {
  QString detail;
  const bool game = gameRunning(&detail);
  if (game != gamingActive_) {
    gamingActive_ = game;
    qInfo().noquote() << "ALTPAPER_GAMING_MODE"
                      << (gamingActive_ ? "activated" : "deactivated")
                      << "mode=" << gamingMode_ << detail;
  }
  for (Entry *entry : std::as_const(byOutput_)) {
    if (!entry || !entry->renderer) continue;
    const QString reason = pauseReasonFor(entry->output, game);
    const bool wasPaused = !entry->pauseReason.isEmpty();
    if (reason != entry->pauseReason) {
      qInfo().noquote() << "ALTPAPER_PAUSE" << entry->output
                        << (reason.isEmpty() ? QStringLiteral("resumed") : reason);
    }
    entry->pauseReason = reason;
    if (wasPaused == !reason.isEmpty()) continue;
    if (!reason.isEmpty()) {
      entry->renderer->pause();
    } else if (entry->renderer->isRunning()) {
      entry->renderer->resume();
      if (!entry->rendererReady && !entry->safeMode) {
        entry->startupTimer->start(startupWindowMs(entry->spec,
                                                   entry->sceneNativeUnsupported));
      }
    }
  }
}

RendererSpec RendererManager::makeSpec(const QJsonObject &item,
                                       const QString &output,
                                       const RendererOptions &options) const {
  RendererSpec spec;
  spec.id = item.value(QStringLiteral("id")).toString();
  spec.type = item.value(QStringLiteral("type")).toString().trimmed().toLower();
  spec.file = item.value(QStringLiteral("file")).toString();
  spec.preview = item.value(QStringLiteral("preview")).toString();
  spec.output = output;
  spec.root = item.value(QStringLiteral("root")).toString().trimmed();
  spec.properties = item.value(QStringLiteral("properties")).toObject();
  spec.fps = qBound(1, options.fps, 60);
  spec.volume = numericProperty(spec.properties, QStringLiteral("volume"),
                                options.defaultVolume, 0.0, 1.0);
  // Some Workshop manifests express volume in percent.  Values over one are
  // only accepted as the intentional 0..100 form.
  if (propertyValue(spec.properties, QStringLiteral("volume")).isDouble() &&
      propertyValue(spec.properties, QStringLiteral("volume")).toDouble() > 1.0) {
    spec.volume = qBound(0.0,
                         propertyValue(spec.properties, QStringLiteral("volume"))
                                 .toDouble() /
                             100.0,
                         1.0);
  }
  spec.speed = numericProperty(spec.properties, QStringLiteral("speed"), 1.0,
                               0.1, 4.0);
  spec.loop = booleanProperty(spec.properties, QStringLiteral("loop"), true);
  {
    const QString mode = options.scaleMode.trimmed().toLower();
    spec.scaleMode = mode == QStringLiteral("fit") || mode == QStringLiteral("stretch")
                         ? mode
                         : QStringLiteral("cover");
  }
  spec.wholePicture = spec.type == QStringLiteral("scene");
  bool centre = false;
  QSize frame = frameFor(output, spec.wholePicture, &centre);
  if (frame.isEmpty()) {
    // A screen the layout does not know yet.
    frame = physicalSessionOutputSize(output);
    if (frame.isEmpty()) {
      // Lets a disposable daemon render a made-up output at a real size.
      const QStringList size = qEnvironmentVariable("ALTPAPER_TEST_OUTPUT_SIZE")
                                   .split(QLatin1Char('x'));
      if (size.size() == 2) frame = QSize(size[0].toInt(), size[1].toInt());
    }
  }
  if (frame.width() >= 64 && frame.height() >= 64) {
    sizeSpec(spec, frame, centre);
    qInfo().noquote() << "altpaper renderer spec" << output
                      << spec.width << "x" << spec.height;
  } else {
    // Unknown/test outputs keep the 640x360 RendererSpec default.  A live
    // connector must never land here -- IsolatedRenderer re-queries and the
    // first real frame resizes the bridge if this lookup still missed.
    qWarning().noquote() << "altpaper renderer spec" << output
                         << "has no wl_output CURRENT mode; using"
                         << spec.width << "x" << spec.height;
  }
  return spec;
}

void RendererManager::createRenderer(Entry *entry, bool staticFallback) {
  if (!isCurrent(entry)) {
    return;
  }
  destroyRenderer(entry);
  Renderer *renderer = nullptr;
  RendererSpec spec = entry->spec;
  if (muted_) spec.volume = 0.0;
  if (staticFallback) {
    renderer = new StaticImageRenderer(spec, this);
  } else if (entry->sceneNativeUnsupported) {
    renderer = new SceneRenderer(spec, this);
  } else {
    renderer = new IsolatedRenderer(spec, this);
  }
  entry->renderer = renderer;
  entry->rendererReady = false;
  entry->pauseReason.clear();
  if (auto *isolated = qobject_cast<IsolatedRenderer *>(renderer)) {
    isolated->setSceneTransportCallbacks(
        [this, entry](const SceneTransportView &source, quint64 *lastSceneFrame) {
          if (!isCurrent(entry)) return SceneTransportPublishResult::Ineligible;
          // The scene child chooses the picture size; the bridge follows it.
          const QSize picture(static_cast<int>(source.width),
                              static_cast<int>(source.height));
          if (entry->spec.wholePicture && bridges_.frameSize(entry->output) != picture) {
            QString bridgeError;
            bridges_.ensure(entry->output, bridges_.snapshot(entry->output), picture,
                            entry->spec.scaleMode, &bridgeError);
          }
          const SceneTransportPublishResult result =
              bridges_.publishSceneTransport(entry->output, source, lastSceneFrame);
          if (result == SceneTransportPublishResult::Published) endZeroCopy(entry->output);
          return result;
        },
        [this, entry] {
          return isCurrent(entry) ? bridges_.snapshot(entry->output) : QImage();
        });
    DmabufRelay *&relay = relays_[entry->output];
    if (!relay) relay = new DmabufRelay(entry->output);
    isolated->setDmabufRelay(relay);
  }
  // Queued: the signal comes from the renderer this replaces.
  connect(renderer, &Renderer::restartNeeded, this, [this, entry, renderer] {
    if (isCurrent(entry) && entry->renderer == renderer) restartInPlace(entry);
  }, Qt::QueuedConnection);
  connect(renderer, &Renderer::fatal, this, [this, entry](const QString &reason) {
    handleFailure(entry, reason);
  });
  connect(renderer, &Renderer::ready, this, [this, entry] {
    if (!isCurrent(entry) || !entry->renderer) {
      return;
    }
    entry->rendererReady = true;
    entry->startupTimer->stop();
    if (!entry->safeMode) {
      entry->stableTimer->start(stableWindowMs());
    }
  });
  connect(renderer, &Renderer::frameReady, this,
          [this, entry](const QImage &frame) {
            if (!isCurrent(entry) || frame.isNull()) return;
            // IsolatedRenderer may have corrected a missed CURRENT mode after
            // the bridge was allocated at the 640x480 spec fallback.  Recreate
            // at the real physical frame so Plasma never upscales VGA.
            const QJsonObject bridge = bridges_.statusFor(entry->output);
            const int bridgeW = bridge.value(QStringLiteral("width")).toInt();
            const int bridgeH = bridge.value(QStringLiteral("height")).toInt();
            if ((frame.width() != bridgeW || frame.height() != bridgeH) &&
                frame.width() >= 64 && frame.width() <= altpaper::kMaxPictureSide &&
                frame.height() >= 64 && frame.height() <= altpaper::kMaxPictureSide) {
              QString bridgeError;
              qInfo().noquote() << "altpaper bridge resize" << entry->output
                                << bridgeW << "x" << bridgeH << "->"
                                << frame.width() << "x" << frame.height();
              bridges_.ensure(entry->output, frame, frame.size(),
                              entry->spec.scaleMode, &bridgeError);
            }
            // A bridge can only disappear when its owning entry is stopped;
            // rendering remains isolated even if a transient shm write fails.
            bridges_.publish(entry->output, frame);
            // Video, web, static fallback or an SHM-only scene took over.
            endZeroCopy(entry->output);
          });
  QString error;
  if (!renderer->start(&error)) {
    if (renderer->waitingForSession()) {
      if (entry->lastError != error) {
        qInfo().noquote() << "altpaper scene deferred" << entry->output << error;
      }
      entry->lastError = error;
      entry->restartTimer->start(5000);
      return;
    }
    QTimer::singleShot(0, this, [this, entry, error] {
      handleFailure(entry, error.isEmpty() ? QStringLiteral("renderer start failed")
                                            : error);
    });
    return;
  }
  if (entry->lastError == QStringLiteral("waiting for the graphical session DISPLAY")) {
    entry->lastError.clear();
  }
  // Pause a freshly created renderer only when ITS output is: a fullscreen
  // window on the other screen must not freeze this one.
  if (!staticFallback) {
    entry->pauseReason = pauseReasonFor(entry->output, gameRunning());
    if (!entry->pauseReason.isEmpty()) renderer->pause();
  }
  // A renderer may be intentionally paused before it emits ready (notably the
  // native scene child).  Do not turn that deliberate pause into a watchdog
  // crash; arm the startup deadline when it resumes instead.
  if (!staticFallback && !entry->rendererReady && entry->pauseReason.isEmpty()) {
    entry->startupTimer->start(startupWindowMs(entry->spec, entry->sceneNativeUnsupported));
  }
}

void RendererManager::destroyRenderer(Entry *entry) {
  if (!entry || !entry->renderer) {
    return;
  }
  QObject::disconnect(entry->renderer, nullptr, this, nullptr);
  entry->startupTimer->stop();
  entry->renderer->stop();
  delete entry->renderer;
  entry->renderer = nullptr;
}

void RendererManager::handleFailure(Entry *entry, const QString &reason) {
  if (!isCurrent(entry) || !entry->renderer || entry->handlingFailure ||
      entry->safeMode) {
    return;
  }
  entry->handlingFailure = true;
  entry->startupTimer->stop();
  entry->stableTimer->stop();
  destroyRenderer(entry);
  // Keep a valid, owned frame in the public bridge while the isolated child
  // backs off.  This is especially important for corrupt Scene projects:
  // their parser failure is contained in the child, but the desktop and
  // preview RPC must not become blank during the 1/3/9-second watchdog path.
  StaticImageRenderer visibleFallback(entry->spec);
  QString fallbackError;
  if (visibleFallback.start(&fallbackError)) {
    bridges_.publish(entry->output, visibleFallback.lastFrame());
    endZeroCopy(entry->output);
  }
  ++entry->crashes;
  entry->lastError = reason;
  const bool enteringSafeMode = entry->crashes >= kCrashThreshold;
  const int backoff = enteringSafeMode ? 9 : (entry->crashes == 1 ? 1 : 3);
  entry->lastBackoffSeconds = backoff;
  emit wallpaperCrash(eventFor(entry));
  scheduleRestart(entry, backoff, enteringSafeMode);
  entry->handlingFailure = false;
}

void RendererManager::scheduleRestart(Entry *entry, int seconds,
                                      bool activateSafeMode) {
  if (!isCurrent(entry)) {
    return;
  }
  if (activateSafeMode) {
    // Safe mode is a replacement, not a delayed state flag.  A dead isolated
    // child must never remain observable as the active renderer after its
    // third crash.
    this->activateSafeMode(entry);
    return;
  }
  entry->restartTimer->start(scaledDelayMs(seconds));
}

void RendererManager::activateSafeMode(Entry *entry) {
  if (!isCurrent(entry)) {
    return;
  }
  entry->safeMode = true;
  entry->lastBackoffSeconds = 0;
  createRenderer(entry, true);
  emit wallpaperSafeMode(eventFor(entry));
  emit wallpaperActive(eventFor(entry));
}

void RendererManager::resetCrashCount(Entry *entry) {
  if (!isCurrent(entry) || entry->safeMode || !entry->renderer ||
      !entry->renderer->isRunning()) {
    return;
  }
  entry->crashes = 0;
  entry->lastBackoffSeconds = 0;
  // A stable child has recovered.  Leaving an old "Process crashed" error in
  // status after the count was reset made a healthy renderer look broken.
  entry->lastError.clear();
}

void RendererManager::removeEntry(const QString &output, const QString &reason,
                                  bool publishEvent) {
  Entry *entry = byOutput_.take(output);
  if (!entry) {
    return;
  }
  if (entry->restartTimer) {
    entry->restartTimer->stop();
    entry->restartTimer->deleteLater();
  }
  if (entry->stableTimer) {
    entry->stableTimer->stop();
    entry->stableTimer->deleteLater();
  }
  if (entry->startupTimer) {
    entry->startupTimer->stop();
    entry->startupTimer->deleteLater();
  }
  destroyRenderer(entry);
  bridges_.stop(output);
  auto it = outputsByWallpaperId_.find(entry->spec.id);
  if (it != outputsByWallpaperId_.end()) {
    it->remove(output);
    if (it->isEmpty()) {
      outputsByWallpaperId_.erase(it);
    }
  }
  if (publishEvent) {
    QJsonObject event{{QStringLiteral("output"), output},
                      {QStringLiteral("id"), entry->spec.id},
                      {QStringLiteral("reason"), reason},
                      {QStringLiteral("safeMode"), entry->safeMode}};
    emit wallpaperStopped(event);
  }
  delete entry;
}

QJsonObject RendererManager::eventFor(const Entry *entry) const {
  const QString state = entry->safeMode
                            ? QStringLiteral("safe-mode")
                            : (!entry->renderer
                                   ? QStringLiteral("restarting")
                                   : (entry->renderer->waitingForSession()
                                          ? QStringLiteral("waiting-session")
                                          : entry->renderer->isRunning()
                                          ? QStringLiteral("running")
                                          : QStringLiteral("starting")));
  QJsonObject event{{QStringLiteral("id"), entry->spec.id},
                    {QStringLiteral("output"), entry->output},
                    {QStringLiteral("renderer"),
                     entry->renderer ? entry->renderer->rendererName() : entry->spec.type},
                    {QStringLiteral("crashes"), entry->crashes},
                    {QStringLiteral("safeMode"), entry->safeMode},
                    {QStringLiteral("state"), state}};
  if (!entry->lastError.isEmpty()) {
    event.insert(QStringLiteral("error"), entry->lastError);
  }
  if (entry->spec.type == QStringLiteral("scene")) {
    event.insert(QStringLiteral("sceneNativeSupported"),
                 !entry->sceneNativeUnsupported);
    if (entry->sceneNativeUnsupported) {
      event.insert(QStringLiteral("badge"), SceneRenderer::unsupportedBadge());
    }
  }
  return event;
}

QJsonObject RendererManager::statusFor(const Entry *entry) const {
  QJsonObject result = eventFor(entry);
  result.insert(QStringLiteral("wallpaperId"), entry->spec.id);
  result.insert(QStringLiteral("fps"), entry->renderer ? entry->renderer->frameRate() : 0.0);
  result.insert(QStringLiteral("pid"), entry->renderer ? entry->renderer->processId() : 0);
  const bool rendererFrame = entry->renderer && entry->renderer->hasFrame();
  const bool bridgeFrame =
      !rendererFrame && !bridges_.snapshot(entry->output).isNull();
  result.insert(QStringLiteral("hasFrame"), rendererFrame || bridgeFrame);
  result.insert(QStringLiteral("zeroCopy"),
                entry->renderer && entry->renderer->zeroCopy());
  result.insert(QStringLiteral("fallback"),
                (entry->renderer && entry->renderer->isFallback()) ||
                    (!entry->renderer && bridgeFrame));
  result.insert(QStringLiteral("lastBackoffSeconds"), entry->lastBackoffSeconds);
  result.insert(QStringLiteral("gamingPaused"), !entry->pauseReason.isEmpty());
  result.insert(QStringLiteral("paused"), !entry->pauseReason.isEmpty());
  result.insert(QStringLiteral("pauseReason"),
                entry->pauseReason.isEmpty() ? QJsonValue() : QJsonValue(entry->pauseReason));
  result.insert(QStringLiteral("framePath"),
                entry->renderer && entry->renderer->zeroCopy() ? QStringLiteral("dmabuf")
                                                               : QStringLiteral("shm"));
  result.insert(QStringLiteral("bridge"), bridges_.statusFor(entry->output));
  const QSize page = entry->renderer ? entry->renderer->fixedPageSize() : QSize();
  if (!page.isEmpty()) {
    result.insert(QStringLiteral("pageSize"), QJsonArray{page.width(), page.height()});
  }
  return result;
}

bool RendererManager::isCurrent(const Entry *entry) const {
  return entry && byOutput_.value(entry->output, nullptr) == entry;
}

double RendererManager::numericProperty(const QJsonObject &properties,
                                        const QString &name, double fallback,
                                        double low, double high) {
  const QJsonValue value = propertyValue(properties, name);
  bool ok = false;
  double parsed = fallback;
  if (value.isDouble()) {
    parsed = value.toDouble();
    ok = std::isfinite(parsed);
  } else if (value.isString()) {
    parsed = value.toString().toDouble(&ok);
  }
  return ok ? qBound(low, parsed, high) : fallback;
}

bool RendererManager::booleanProperty(const QJsonObject &properties,
                                      const QString &name, bool fallback) {
  const QJsonValue value = propertyValue(properties, name);
  if (value.isBool()) {
    return value.toBool();
  }
  if (value.isDouble()) {
    return value.toDouble() != 0.0;
  }
  if (value.isString()) {
    const QString normalized = value.toString().trimmed().toLower();
    if (normalized == QStringLiteral("true") || normalized == QStringLiteral("1") ||
        normalized == QStringLiteral("yes") || normalized == QStringLiteral("on")) {
      return true;
    }
    if (normalized == QStringLiteral("false") || normalized == QStringLiteral("0") ||
        normalized == QStringLiteral("no") || normalized == QStringLiteral("off")) {
      return false;
    }
  }
  return fallback;
}

int RendererManager::stableWindowMs() {
  bool ok = false;
  const int testValue = qEnvironmentVariable("ALTPAPER_TEST_STABLE_MS").toInt(&ok);
  return ok && testValue >= 10 && testValue <= 60000 ? testValue : 60000;
}

int RendererManager::startupWindowMs(const RendererSpec &spec, bool sceneNativeUnsupported) {
  bool ok = false;
  const int testValue = qEnvironmentVariable("ALTPAPER_TEST_STARTUP_MS").toInt(&ok);
  if (ok && testValue >= 100 && testValue <= 10000) {
    return testValue;
  }

  // Native Wallpaper Engine scenes parse and initialize their project before
  // publishing the first frame. Real projects can legitimately exceed the
  // video/web renderer window, but the watchdog must still remain bounded.
  const bool nativeScene = spec.type == QStringLiteral("scene") && !sceneNativeUnsupported;
  return nativeScene ? 15000 : 6000;
}

int RendererManager::scaledDelayMs(int seconds) {
  bool ok = false;
  const double scale = qEnvironmentVariable("ALTPAPER_TEST_WATCHDOG_SCALE").toDouble(&ok);
  const double effective = ok && std::isfinite(scale) && scale > 0.0 && scale <= 1.0
                               ? scale
                               : 1.0;
  return qMax(1, qRound(static_cast<double>(seconds * 1000) * effective));
}
