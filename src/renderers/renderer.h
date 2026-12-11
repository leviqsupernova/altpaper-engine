#pragma once

#include <functional>

#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QtGlobal>

// The renderer contract is deliberately small.  It is shared by the isolated
// video/web workers and by the in-daemon static fallback.  All calls are made
// from the Qt main thread; implementations must not start their own watchdog
// thread.
struct RendererSpec {
  QString id;
  QString type;
  QString file;
  QString preview;
  QString output;
  // Absolute path of the wallpaper project directory (used by the scene engine
  // child, which mounts the whole directory, including scene.pkg).
  QString root;
  QJsonObject properties;
  int fps = 60;
  double volume = 1.0;
  double speed = 1.0;
  bool loop = true;
  int width = 640;
  int height = 360;
  // User-selected scaling policy (cover/fit/stretch).  Renderers that produce
  // a single static frame (scene/static fallbacks) honour it themselves so the
  // bridge never rescales a second time.
  QString scaleMode = QStringLiteral("cover");
  // Scene pictures are produced whole and placed by the views: the size they
  // have to cover, or empty for their own size ("centre").  width x height is
  // the frame (a screen, or all of them) for renderers without a size of their
  // own.
  QSize cover;
  // The renderer produces that picture; the others produce the frame itself.
  bool wholePicture = false;
};

class Renderer : public QObject {
  Q_OBJECT

 public:
  explicit Renderer(RendererSpec spec, QObject *parent = nullptr)
      : QObject(parent), spec_(std::move(spec)) {}
  ~Renderer() override = default;

  virtual bool start(QString *error) = 0;
  virtual void stop() = 0;
  virtual void pause() = 0;
  virtual void resume() = 0;
  virtual QImage lastFrame() const = 0;
  // Cheap "is there a picture" test; lastFrame() may cost a GPU readback.
  virtual bool hasFrame() const { return !lastFrame().isNull(); }
  // Child side: offer pictures as shared GPU buffers.  `announce` is called
  // once the buffers can be connected to; never when only shared memory works.
  virtual void startZeroCopy(std::function<void()> announce) { Q_UNUSED(announce); }
  // Child side: run `then` once spec() holds the size of the published picture.
  virtual void whenSized(std::function<void()> then) { then(); }
  // A web page that does not follow the window is published at its own size;
  // empty for everything else.
  virtual QSize fixedPageSize() const { return {}; }
  // Frames reach Plasma as shared GPU buffers instead of CPU copies.
  virtual bool zeroCopy() const { return false; }
  virtual QString rendererName() const = 0;
  virtual bool isRunning() const = 0;
  virtual bool isFallback() const { return false; }
  // A graphical login still importing its environment is a prerequisite wait,
  // not a renderer crash. The owner can retry without spending crash quota.
  virtual bool waitingForSession() const { return false; }
  virtual qint64 processId() const { return 0; }
  virtual double frameRate() const { return 0.0; }
  // Live master mix from settings.fpsCap / settings.defaultVolume.  Isolated
  // children receive a configure command; in-process renderers apply immediately.
  virtual void applyPlayback(int fps, double volume) {
    spec_.fps = qBound(1, fps, 60);
    spec_.volume = qBound(0.0, volume, 1.0);
  }

  // Hands changed wallpaper properties (`changed` names them within
  // next.properties) to the running renderer.  False: it has to be restarted.
  virtual bool setProperties(const RendererSpec &next, const QStringList &changed) {
    Q_UNUSED(next);
    Q_UNUSED(changed);
    return false;
  }

  // The cursor over the picture: 0..1 from its left and top edges.
  virtual void setPointer(const QPointF &where) { Q_UNUSED(where); }

  const RendererSpec &spec() const { return spec_; }

 signals:
  void ready();
  void frameReady(const QImage &frame);
  void fatal(const QString &reason);
  // setProperties() was accepted but the page cannot take the change after all.
  void restartNeeded();

 protected:
  RendererSpec spec_;
};
