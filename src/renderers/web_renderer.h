#pragma once

#include "audio_spectrum.h"
#include "dmabuf_publisher.h"
#include "renderer.h"

#include <QElapsedTimer>
#include <QTimer>
#include <QVariant>

#include <memory>

class QOpenGLShaderProgram;
class QOpenGLVertexArrayObject;
class QQuickWindow;
class QWebEngineProfile;
class QWebEngineView;
class SandboxInterceptor;

// Isolated QtWebEngine wallpaper.  Remote/network URLs are blocked; frames come
// from a canvas readback (WebGL/2D) with QWidget::grab as a local-HTML fallback.
class WebRenderer final : public Renderer {
  Q_OBJECT

 public:
  explicit WebRenderer(RendererSpec spec, QObject *parent = nullptr);
  ~WebRenderer() override;

  bool start(QString *error) override;
  void stop() override;
  void pause() override;
  void resume() override;
  QImage lastFrame() const override;
  QString rendererName() const override;
  bool isRunning() const override;
  bool isFallback() const override;
  double frameRate() const override;
  void applyPlayback(int fps, double volume) override;
  void startZeroCopy(std::function<void()> announce) override;
  void whenSized(std::function<void()> then) override;
  bool setProperties(const RendererSpec &next, const QStringList &changed) override;
  void setPointer(const QPointF &where) override;

 public slots:
  void ingestCapturedFrame(const QString &dataUrl);
  // The page has registered a Wallpaper Engine audio listener.
  void listenForAudio();

 private:
  void captureFrame();
  // Decides whether the page follows the window or has a size of its own, then
  // settles the published size (`page` within the view; empty: all of it).
  void measurePage();
  void readPageBox(std::function<void(const QRect &)> then);
  void settleSize(const QRect &page);
  void watchComposites();
  void onComposite();
  void paintUnder(unsigned int framebuffer, const QColor &color);
  bool tryGrab();
  bool frameUsable(const QImage &image) const;
  void advancePushGrid(qint64 now);
  void onJsCapture(const QVariant &result);
  void acceptFrame(const QImage &image);
  void activateFallback(const QString &reason);
  QImage placeholderFrame(const QString &reason) const;
  void injectScripts();
  void injectScript(const QString &name, const QString &source);
  void applyMediaVolume(bool play = true);
  void applyMediaSpeed();
  // Captures only while a page listens and the wallpaper is not paused.
  void updateAudio();
  void sendAudio();
  // Just after a change on a GPU path that can hand out old buffers: nothing is
  // published until the page has repainted a few times.
  bool settlingChange() const;

  std::unique_ptr<QWebEngineProfile> profile_;
  SandboxInterceptor *interceptor_ = nullptr;  // owned by profile_
  std::unique_ptr<QWebEngineView> view_;
  DmabufPublisher publisher_;
  std::unique_ptr<QOpenGLShaderProgram> underlay_;
  std::unique_ptr<QOpenGLVertexArrayObject> underlayVao_;
  std::function<void()> announce_;
  std::function<void()> sized_;
  bool sizeKnown_ = false;
  bool measuring_ = false;
  QRect page_;  // the published part of the view; empty: all of it
  QQuickWindow *window_ = nullptr;  // the view's, once composites are watched
  QElapsedTimer shared_;
  bool cpuWasNeeded_ = true;
  bool snapshotPending_ = false;
  bool retryPending_ = false;
  QTimer frameTimer_;
  QTimer audioTimer_;
  std::unique_ptr<AudioSpectrum> audio_;
  QElapsedTimer audioSent_;  // valid while the page has not answered
  bool audioWanted_ = false;
  bool offline_ = false;  // for good, from the first sound the page hears
  QImage frame_;
  bool running_ = false;
  bool paused_ = false;
  bool clicked_ = false;  // the one click setPointer() gives a page
  // A pause asked for before the first picture waits for it.
  bool pausePending_ = false;
  bool loaded_ = false;
  bool loading_ = false;  // a document is on its way; loaded_ is the one shown
  bool fallback_ = true;
  bool grabWorks_ = false;
  bool jsInFlight_ = false;
  QElapsedTimer jsClock_;
  QElapsedTimer loadClock_;
  QElapsedTimer startClock_;
  QElapsedTimer changeClock_;
  QString propertiesScript_;
  qint64 lastPushMs_ = 0;
  int frameCount_ = 0;
  qint64 fpsEpochMs_ = 0;
  double fps_ = 0.0;
};
