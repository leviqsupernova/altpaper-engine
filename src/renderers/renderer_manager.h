#pragma once

#include "../bridge/dmabuf_relay.h"
#include "../bridge/frame_bridge.h"
#include "../common/layout.h"
#include "renderer.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

class QTimer;

struct RendererOptions {
  int fps = 60;
  double defaultVolume = 1.0;
  QString scaleMode = QStringLiteral("cover");
};

// Process-lifetime singleton.  It lives under the daemon QObject, but keeping a
// single manager ensures all output replacement, crash accounting and restart
// decisions happen serially on the daemon's Qt main thread.
class RendererManager final : public QObject {
  Q_OBJECT

 public:
  static RendererManager &instance(QObject *parent = nullptr);
  ~RendererManager() override;

  bool apply(const QJsonObject &item, const QString &output,
             const RendererOptions &options, QString *error, int *errorCode);
  // Only the reason "stopped" forgets the saved assignment.
  QJsonObject stop(const QString &output,
                   const QString &reason = QStringLiteral("stopped"));
  // The wallpaper on `output` has new property values (`changed` names them).
  // A web page takes them as it runs; anything else is restarted, with the old
  // picture on screen until the new renderer has one.
  bool setProperties(const QJsonObject &item, const QString &output,
                     const RendererOptions &options, const QStringList &changed);
  // What the screen `output` shows: its picture, placed.
  QImage lastFrame(const QString &output) const;
  // Which renderer feeds each screen and where the picture goes on it.
  void setViews(const QHash<QString, anispaper::ScreenView> &views);
  // The running renderer was made for another size (centre toggled, screens
  // changed) and has to be applied again.
  bool needsRestart(const QString &output) const;
  // Outputs with a renderer, sorted.
  QStringList outputs() const;
  bool safeMode(const QString &output) const;
  // The screen shows the wallpaper itself: not loading, a placeholder or safe mode.
  bool showsWallpaper(const QString &output) const;
  QString wallpaperId(const QString &output) const;
  QJsonObject status() const;
  void setGamingMode(const QString &mode);
  // User Gaming Mode blacklist: case-insensitive substrings matched against
  // each non-skipped process' cmdline + exe target (e.g. "sober").  Patterns
  // are normalized (trimmed, lowercased, 2..128 chars, max 64) here so a
  // one-char typo can never match the whole process table.
  void setGamingBlacklist(const QStringList &patterns);
  // Pause rules (settings.paused, pauseOnFullscreen, pauseOnMaximized).  Screen
  // off always pauses; session lock does unless the lock screen shows the
  // wallpaper, and then windows under the lock do not pause it.
  void setPauseRules(bool userPaused, bool onFullscreen, bool onMaximized);
  void setSessionLocked(bool locked, bool lockScreenShowsWallpaper);
  void setMaximizedOutputs(const QStringList &outputs);
  // Silences renderers without losing their volume.
  void setMuted(bool muted);
  void setPlaybackOptions(int fps, double volume);
  // Fed by the KWin script over D-Bus (see packaging/kwin): the set of outputs
  // whose wallpaper is currently covered by a fullscreen (or maximized, when
  // configured) window covers.  Per-output on purpose: a game on one screen
  // must not freeze the wallpaper on the other.
  void setCoveredOutputs(const QStringList &outputs);
  // The cursor is over `output`, `where` from its top-left (0..1).
  void pointerAt(const QString &output, const QPointF &where);

 signals:
  void wallpaperActive(const QJsonObject &event);
  void wallpaperStopped(const QJsonObject &event);
  void wallpaperCrash(const QJsonObject &event);
  void wallpaperSafeMode(const QJsonObject &event);

 private:
  struct Entry {
    QString output;
    RendererSpec spec;
    Renderer *renderer = nullptr;
    QTimer *restartTimer = nullptr;
    QTimer *startupTimer = nullptr;
    QTimer *stableTimer = nullptr;
    int crashes = 0;
    int lastBackoffSeconds = 0;
    bool safeMode = false;
    bool sceneNativeUnsupported = false;
    bool rendererReady = false;
    bool handlingFailure = false;
    // Why this output's renderer is paused, empty while it runs, so that
    // refreshGamingState only issues real transitions.
    QString pauseReason;
    quint64 serial = 0;
    QString lastError;
  };

  explicit RendererManager(QObject *parent);
  RendererSpec makeSpec(const QJsonObject &item, const QString &output,
                        const RendererOptions &options) const;
  void createRenderer(Entry *entry, bool staticFallback);
  // A new renderer for the same bridge and views.
  void restartInPlace(Entry *entry);
  void destroyRenderer(Entry *entry);
  // The output is being fed through shared memory again: drop its buffers.
  void endZeroCopy(const QString &output);
  void handleFailure(Entry *entry, const QString &reason);
  void scheduleRestart(Entry *entry, int seconds, bool activateSafeMode);
  void activateSafeMode(Entry *entry);
  void resetCrashCount(Entry *entry);
  void removeEntry(const QString &output, const QString &reason,
                   bool publishEvent);
  QJsonObject eventFor(const Entry *entry) const;
  QJsonObject statusFor(const Entry *entry) const;
  bool isCurrent(const Entry *entry) const;
  static double numericProperty(const QJsonObject &properties, const QString &name,
                                double fallback, double low, double high);
  static bool booleanProperty(const QJsonObject &properties, const QString &name,
                              bool fallback);
  static int stableWindowMs();
  static int startupWindowMs(const RendererSpec &spec, bool sceneNativeUnsupported);
  static int scaledDelayMs(int seconds);
  static bool steamGameRunning(const QStringList &blacklist,
                               QString *reason = nullptr);
  bool gameRunning(QString *reason = nullptr) const;
  QString pauseReasonFor(const QString &output, bool game) const;
  // Applies every pause rule to every renderer.
  void refreshGamingState();
  // The renderer that feeds `output`: itself, or the shared one.
  QString sourceFor(const QString &output) const;
  // Why nothing of the renderer `output` can be seen (screen off, covering
  // windows); empty while any screen it feeds shows it.
  QString hiddenReason(const QString &output) const;
  QString screenHiddenReason(const QString &screen) const;
  // Largest frame among the screens one renderer feeds; empty when unknown.
  QSize frameFor(const QString &output, bool wholePicture, bool *centre) const;
  // Render size and picture cover for that frame.
  static void sizeSpec(RendererSpec &spec, const QSize &frame, bool centre);
  QHash<QString, Entry *> byOutput_;
  QHash<QString, QSet<QString>> outputsByWallpaperId_;
  FrameBridgeManager bridges_;
  // Kept across wallpaper replacement so views never blank in between.
  QHash<QString, DmabufRelay *> relays_;
  quint64 nextSerial_ = 1;
  QTimer *gamingTimer_ = nullptr;
  QString gamingMode_ = QStringLiteral("auto");
  QStringList gamingBlacklist_;
  bool gamingActive_ = false;
  // Outputs the KWin script reports as covered; empty when nothing covers a
  // wallpaper.
  QSet<QString> coveredOutputs_;
  QHash<QString, anispaper::ScreenView> views_;
  QSet<QString> maximizedOutputs_;
  bool userPaused_ = false;
  bool pauseOnFullscreen_ = true;
  bool pauseOnMaximized_ = false;
  bool locked_ = false;
  bool lockShowsWallpaper_ = false;
  bool muted_ = false;
};
