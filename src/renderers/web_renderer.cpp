#include "web_renderer.h"

#include "network_cutoff.h"
#include "static_image_renderer.h"
#include "wallpaper_properties.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImageReader>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPixmap>
#include <QTextStream>
#include <QtGlobal>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <QUrl>
#include <QWebChannel>
#include <QWebEngineDownloadRequest>
#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
#include <QWebEngineNewWindowRequest>
#endif
#include <QWebEnginePage>
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QWebEnginePermission>
#endif
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineSettings>
#include <QWebEngineUrlRequestInfo>
#include <QWebEngineUrlRequestInterceptor>
#include <QWebEngineView>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QQuickWidget>
#include <QQuickWindow>

namespace {

// Per-PID profile/console path so concurrent web children (isolated tests
// plus the live daemon child) never interleave into one log.
inline QString profileLogPath() {
  return QStringLiteral("/tmp/anispaper-web-profile-%1.log")
      .arg(QCoreApplication::applicationPid());
}

inline QString webConsoleLogPath() {
  return QStringLiteral("/tmp/anispaper-web-console-%1.log")
      .arg(QCoreApplication::applicationPid());
}

QString canonicalDirPrefix(const QString &filePath) {
  QString root = QFileInfo(filePath).absolutePath();
  const QString canonical = QFileInfo(root).canonicalFilePath();
  if (!canonical.isEmpty()) root = canonical;
  if (!root.endsWith(QLatin1Char('/'))) root += QLatin1Char('/');
  return root;
}

bool allowedLocalFile(const QUrl &url, const QString &rootPrefix,
                      const QStringList &granted) {
  if (!url.isLocalFile()) return false;
  QString path = QFileInfo(url.toLocalFile()).canonicalFilePath();
  if (path.isEmpty()) path = QFileInfo(url.toLocalFile()).absoluteFilePath();
  if (path.isEmpty() || rootPrefix.isEmpty()) return false;
  if (path.startsWith(rootPrefix)) return true;
  // A granted file, or anything inside a granted folder.
  return std::any_of(granted.begin(), granted.end(), [&path](const QString &grant) {
    return path == grant || path.startsWith(grant + QLatin1Char('/'));
  });
}

}  // namespace

class SandboxInterceptor final : public QWebEngineUrlRequestInterceptor {
 public:
  SandboxInterceptor(QString rootPrefix, QStringList granted, QObject *parent)
      : QWebEngineUrlRequestInterceptor(parent), rootPrefix_(std::move(rootPrefix)),
        granted_(std::move(granted)) {}

  void interceptRequest(QWebEngineUrlRequestInfo &info) override {
    const QUrl url = info.requestUrl();
    const QString scheme = url.scheme().toLower();
    if (scheme == QLatin1String("data") || scheme == QLatin1String("blob") ||
        scheme == QLatin1String("qrc") || scheme == QLatin1String("about")) {
      return;
    }
    if (scheme == QLatin1String("file") && allowedLocalFile(url, rootPrefix_, granted_)) {
      return;
    }
    if (networkRefused()) {  // so a page gets an ordinary error
      info.block(true);
      return;
    }
    // Spine/CDN wallpapers fetch JS/atlas over https.  Keep the main document
    // on the local project; allow GET/HEAD subresources only.
    if (scheme == QLatin1String("http") || scheme == QLatin1String("https")) {
      lastRequest_.start();
      const auto type = info.resourceType();
      if (type == QWebEngineUrlRequestInfo::ResourceTypeMainFrame ||
          type == QWebEngineUrlRequestInfo::ResourceTypeSubFrame) {
        info.block(true);
        return;
      }
      const QByteArray method = info.requestMethod().toUpper();
      if (method == "GET" || method == "HEAD") return;
    }
    info.block(true);
  }

  // Called on the UI thread, which is also where requests are intercepted.
  void setGranted(const QStringList &granted) { granted_ = granted; }

  // Milliseconds since the page last asked the network for something.
  qint64 quietFor() const {
    return lastRequest_.isValid() ? lastRequest_.elapsed()
                                  : std::numeric_limits<qint64>::max();
  }

 private:
  QString rootPrefix_;
  QStringList granted_;
  QElapsedTimer lastRequest_;
};

namespace {

// QWebEnginePage that mirrors page console output to a file when
// ANISPAPER_WEB_CONSOLE=1.  Spina/boot failures otherwise die silently (the
// child process swallows stderr), leaving only a black canvas behind.
class LoggingPage final : public QWebEnginePage {
 public:
  using QWebEnginePage::QWebEnginePage;

 protected:
  // Nobody can answer a dialog on a wallpaper, and a modal one stops the page.
  void javaScriptAlert(const QUrl &, const QString &) override {}
  bool javaScriptConfirm(const QUrl &, const QString &) override { return false; }
  bool javaScriptPrompt(const QUrl &, const QString &, const QString &, QString *) override {
    return false;
  }
  void javaScriptConsoleMessage(JavaScriptConsoleMessageLevel level,
                                const QString &message, int lineNumber,
                                const QString &sourceID) override {
    if (qEnvironmentVariableIsSet("ANISPAPER_WEB_CONSOLE")) {
      QFile log(webConsoleLogPath());
      if (log.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        QTextStream out(&log);
        out << "[web-console] level=" << static_cast<int>(level)
            << " line=" << lineNumber << " src=" << sourceID << " msg="
            << message.left(512) << "\n";
      }
    }
    QWebEnginePage::javaScriptConsoleMessage(level, message, lineNumber,
                                             sourceID);
  }
};

// After this long a dim frame is what the page really draws, not a boot screen.
constexpr qint64 kBootGraceMs = 3000;
// A pause waits this long at most for a page that never finishes loading.
constexpr qint64 kLoadWaitMs = 10000;
// Sound ends a page's network, so it waits this long after load and after the
// page's latest request, but not past the limit for a page that polls.
constexpr qint64 kFetchGraceMs = 3000;
constexpr qint64 kFetchLimitMs = 20000;

// grab() of the hidden view is complete under xcb; the Wayland platform can
// paint a corner only, and then frames come from the canvas readback.
bool grabIsComplete() {
  return QGuiApplication::platformName() == QStringLiteral("xcb");
}

bool isLit(QRgb pixel) { return qRed(pixel) + qGreen(pixel) + qBlue(pixel) > 12; }

// True when a dense grid finds no lit pixel at all.
bool imageIsBlank(const QImage &image) {
  if (image.isNull()) return true;
  const int stepX = qMax(1, image.width() / 320);
  const int stepY = qMax(1, image.height() / 180);
  for (int y = 0; y < image.height(); y += stepY) {
    for (int x = 0; x < image.width(); x += stepX) {
      if (isLit(image.pixel(x, y))) return false;
    }
  }
  return true;
}

bool imageHasContent(const QImage &image) {
  if (image.isNull() || image.width() < 2 || image.height() < 2) return false;
  const int stepX = qMax(1, image.width() / 12);
  const int stepY = qMax(1, image.height() / 8);
  int lit = 0;
  int samples = 0;
  for (int y = 1; y < image.height(); y += stepY) {
    for (int x = 1; x < image.width(); x += stepX) {
      // Dark Spine/night scenes are mostly near-black with a lit character in
      // the middle.  The old >25% lit test rejected them as "empty" and pinned
      // the wallpaper on its static preview.  >10% barely-lit pixels counts.
      if (isLit(image.pixel(x, y))) ++lit;
      ++samples;
    }
  }
  return samples > 0 && lit * 10 > samples;
}

QImage coverExact(const QImage &source, int width, int height) {
  if (source.isNull() || width < 2 || height < 2) return {};
  QImage result(width, height, QImage::Format_RGBA8888);
  result.fill(Qt::black);
  const QImage scaled = source.scaled(QSize(width, height),
                                      Qt::KeepAspectRatioByExpanding,
                                      Qt::SmoothTransformation);
  QPainter painter(&result);
  painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
  painter.drawImage((width - scaled.width()) / 2,
                    (height - scaled.height()) / 2, scaled);
  return result;
}

QImage decodeDataUrl(const QString &dataUrl) {
  const int comma = dataUrl.indexOf(QLatin1Char(','));
  if (comma < 0 || !dataUrl.startsWith(QLatin1String("data:image/"))) return {};
  const QByteArray raw =
      QByteArray::fromBase64(dataUrl.mid(comma + 1).toLatin1());
  if (raw.isEmpty()) return {};
  QImage image;
  if (!image.loadFromData(raw)) return {};
  return image.convertToFormat(QImage::Format_RGBA8888);
}

// Without GBM (radeonsi before GFX9) a repaint after a still period can show an
// old or unfinished buffer; animation does not, so a change repaints the whole
// window for a while.
bool staleRepaints() { return qgetenv("QTWEBENGINE_FORCE_USE_GBM") == "0"; }
// Empty where no repaint is needed.
QString repaintScript() {
  return staleRepaints()
             ? QStringLiteral("window.__anispaperRepaint&&window.__anispaperRepaint();")
             : QString();
}
constexpr int kSettleChangeMs = 200;

// A fixed-size page needs this long after load, and after a resize, to lay out.
constexpr int kLayoutSettleMs = 250;
// After the shrink that tests a box: pages often react to a resize late.
constexpr int kResizeProbeMs = 700;
// Published at the window's size if the page has not been measured by then.
constexpr int kSizeDeadlineMs = 5000;

// The box of a page that is one canvas, video, picture or painted block, as
// [x, y, width, height]; null for anything else, which follows the window.
const char kPageBoxScript[] = R"JS(
(function(){
  var body = document.body;
  if (!body || getComputedStyle(document.documentElement).backgroundImage !== 'none'
      || getComputedStyle(body).backgroundImage !== 'none') return null;
  function media(n){ return /^(canvas|video|img|svg|object|embed|iframe)$/i.test(n.nodeName); }
  function paints(n){
    var s = getComputedStyle(n);
    return s.backgroundImage !== 'none' || s.backgroundColor !== 'rgba(0, 0, 0, 0)';
  }
  function shown(n){
    var s = getComputedStyle(n), r = n.getBoundingClientRect();
    return s.visibility !== 'hidden' && +s.opacity > 0 && r.width > 1 && r.height > 1;
  }
  var e = body;
  while (!media(e) && (e === body || !paints(e))) {
    var kids = Array.prototype.filter.call(e.children, shown);
    var text = Array.prototype.some.call(e.childNodes, function(n){
      return n.nodeType === 3 && n.textContent.trim() !== '';
    });
    if (kids.length !== 1 || text) break;
    e = kids[0];
  }
  if (e === body) return null;
  var r = e.getBoundingClientRect();
  return [r.left, r.top, r.width, r.height];
})()
)JS";

bool sameSize(const QSize &a, const QSize &b) {
  return qAbs(a.width() - b.width()) <= 1 && qAbs(a.height() - b.height()) <= 1;
}

// The canvas readback fallback needs the WebGL buffer kept between frames.
// That changes what pages draw, so it is only forced where the fallback is used.
// shortcut: a Wayland-platform child still forces it, so auto-clearing pages
// draw wrong there; capturing inside the page's own frame would lift that.
const char kKeepBufferScript[] = R"JS(
(function(){
  function wrap(proto){
    if(!proto || proto.__anispaperWrapped) return;
    const orig = proto.getContext;
    if(typeof orig !== 'function') return;
    proto.getContext = function(type, attrs){
      const t = String(type || '').toLowerCase();
      if(t.indexOf('webgl') >= 0){
        attrs = Object.assign({}, attrs || {}, {preserveDrawingBuffer: true});
      }
      return orig.call(this, type, attrs);
    };
    proto.__anispaperWrapped = true;
  }
  wrap(window.HTMLCanvasElement && HTMLCanvasElement.prototype);
  try{ wrap(window.OffscreenCanvas && OffscreenCanvas.prototype); }catch(e){}
})();
)JS";

const char kBootstrapScript[] = R"JS(
(function(){
  // The hidden child runs at Wayland DPR 2 while the wallpaper is displayed
  // at CSS pixels: wallpaper libs (Spine) size their canvas by
  // window.devicePixelRatio, burning 4x raster for pixels that are
  // downscaled away.  Pin it to 1 before any page script runs.
  try{ Object.defineProperty(window, 'devicePixelRatio', {value: 1}); }catch(e){}
  function fixBg(){
    try{
      if(!document.body) return;
      // Never override the author's own background (e.g. Spine wallpapers
      // ship `background: url(background.png)` in style.css).  Only supply
      // the conventional fallback when the page has no background at all;
      // image/bg.png does not even exist in most projects and forcing it
      // produced a black page with a 404 behind the canvas.
      const cur = getComputedStyle(document.body).backgroundImage || '';
      if(cur && cur !== 'none') return;
      const img = new Image();
      img.onload = function(){
        const now = getComputedStyle(document.body).backgroundImage || '';
        if(now && now !== 'none') return;
        document.body.style.backgroundImage = 'url('+img.src+')';
        document.body.style.backgroundSize = 'cover';
        document.body.style.backgroundPosition = 'center';
        document.body.style.backgroundRepeat = 'no-repeat';
      };
      img.src = 'image/bg.png';
    }catch(e){}
  }
  if(document.readyState === 'loading'){
    document.addEventListener('DOMContentLoaded', fixBg);
  } else {
    fixBg();
  }
  // Wallpaper Engine host API.  Pages call these at load and stop dead when
  // they are missing.
  // Like Wallpaper Engine, keep one listener: a new one replaces the last.
  // The system's sound is captured only once a page has one.
  let audioListener = null, host = null;
  function listen(){ if(host && audioListener) host.listenForAudio(); }
  window.__anispaperSetHost = function(h){ host = h; listen(); };
  window.wallpaperRegisterAudioListener = function(cb){
    if(typeof cb !== 'function') return;
    audioListener = cb;
    listen();
  };
  // False tells the host that this document does not listen.
  window.__anispaperAudio = function(bands){
    if(!audioListener) return false;
    if(!window.__anispaperPaused) audioListener(bands);
    return true;
  };
  // Repaints all of the window for two seconds (see staleRepaints()).
  let repaintUntil = 0, veil = null;
  window.__anispaperRepaint = function(){
    repaintUntil = performance.now() + 2000;
    if(veil) return;
    veil = document.createElement('div');
    veil.style.cssText = 'position:fixed;inset:0;pointer-events:none;z-index:2147483647';
    document.documentElement.appendChild(veil);
    let n = 0;
    (function step(){
      // A colour, not opacity: only a repaint redraws the tiles below.
      veil.style.background = (++n & 1) ? 'rgba(0,0,0,0.004)' : 'rgba(1,1,1,0.004)';
      if(performance.now() < repaintUntil) requestAnimationFrame(step);
      else { veil.remove(); veil = null; }
    })();
  };
  window.wallpaperRequestAnimationFrame = window.wallpaperRequestAnimationFrame
      || function(cb){ return window.requestAnimationFrame(cb); };
  window.wallpaperCancelAnimationFrame = window.wallpaperCancelAnimationFrame
      || function(id){ return window.cancelAnimationFrame(id); };
  window.__anispaperCapture = function(src){
    try{
      if(src === 'poll'){
        try{ window.__anispaperLastPoll = performance.now(); }catch(e){}
      }
      if(!window.__anispaperBg){
        const candidates = [];
        const bg = document.body ? getComputedStyle(document.body).backgroundImage : '';
        const m = bg && bg.match(/url\(["']?([^"')]+)["']?\)/);
        if(m) candidates.push(m[1]);
        candidates.unshift('image/bg.png');
        candidates.push('background.png','bg.png');
        window.__anispaperBg = new Image();
        window.__anispaperBg.src = candidates[0];
        window.__anispaperBg.onerror = function(){
          const next = candidates.find(function(u){ return u !== window.__anispaperBg.src; });
          if(next){ window.__anispaperBg.onerror=null; window.__anispaperBg.src=next; }
        };
      }
      const canvases = document.querySelectorAll('canvas');
      let best = null, area = 0;
      for(let i = 0; i < canvases.length; ++i){
        const c = canvases[i];
        const a = (c.width || 0) * (c.height || 0);
        if(a > area){ area = a; best = c; }
      }
      // Spine wallpapers also layer a <video> under/over the WebGL canvas
      // (e.g. Nikke: <video id="video2"> + #player-container).  Capturing
      // only the canvas dropped the video layer entirely.
      let bestVideo = null, videoArea = 0;
      try{
        const videos = document.querySelectorAll('video');
        for(let i = 0; i < videos.length; ++i){
          const v = videos[i];
          const vw = v.videoWidth || v.clientWidth || 0;
          const vh = v.videoHeight || v.clientHeight || 0;
          const a = vw * vh;
          if(v.readyState >= 2 && a > videoArea){ videoArea = a; bestVideo = v; }
        }
      }catch(e){}
      // Single canvas layer and no bg image or video (the common Spine
      // case): read the canvas back directly.  drawImage() of a WebGL
      // canvas into a 2D scratch loses the frame (drawing-buffer rules),
      // while the canvas's own toDataURL stays readable — measured
      // 209 KB detailed vs 6 KB black on the same frame.
      const bgEl = window.__anispaperBg;
      const boolHasBg = !!(bgEl && bgEl.complete && bgEl.naturalWidth);
      if(best && area >= 4 && !boolHasBg && !bestVideo){
        try{ return best.toDataURL('image/jpeg', 0.88); }catch(e){}
      }
      // Multi-layer pages (bg image and/or video under the canvas): composite
      // everything through the scratch canvas.  Proven for 2D sources.
      const tw = Math.max(2, window.innerWidth || 1920);
      const th = Math.max(2, window.innerHeight || 1080);
      if(!window.__anispaperScratch){
        window.__anispaperScratch = document.createElement('canvas');
      }
      const o = window.__anispaperScratch;
      if(o.width !== tw) o.width = tw;
      if(o.height !== th) o.height = th;
      // willReadFrequently keeps the scratch in CPU RAM for cheap readback
      // instead of a GPU-backed canvas (a full GPU->CPU stall per capture
      // under SwiftShader).
      const ctx = o.getContext('2d', {alpha: false, willReadFrequently: true});
      ctx.fillStyle = '#000';
      ctx.fillRect(0, 0, tw, th);
      const bgImg = window.__anispaperBg;
      if(bgImg && bgImg.complete && bgImg.naturalWidth){
        const bs = Math.max(tw / bgImg.naturalWidth, th / bgImg.naturalHeight);
        const bdw = bgImg.naturalWidth * bs, bdh = bgImg.naturalHeight * bs;
        ctx.drawImage(bgImg, (tw - bdw) / 2, (th - bdh) / 2, bdw, bdh);
      }
      if(bestVideo && videoArea >= 4){
        try{
          const vs = Math.max(tw / (bestVideo.videoWidth || tw),
                              th / (bestVideo.videoHeight || th));
          const vdw = (bestVideo.videoWidth || tw) * vs,
                vdh = (bestVideo.videoHeight || th) * vs;
          ctx.drawImage(bestVideo, (tw - vdw) / 2, (th - vdh) / 2, vdw, vdh);
        }catch(e){}
      }
      if(best && area >= 4){
        const s = Math.max(tw / best.width, th / best.height);
        const dw = best.width * s, dh = best.height * s;
        ctx.drawImage(best, (tw - dw) / 2, (th - dh) / 2, dw, dh);
      }
      return o.toDataURL('image/jpeg', 0.88);
    }catch(e){ return ''; }
  };
})();
)JS";

const char kChannelPumpScript[] = R"JS(
(function(){
  function pump(){
    if(window.__anispaperPaused){
      requestAnimationFrame(pump);
      return;
    }
    if(!window.QWebChannel || !window.qt || !qt.webChannelTransport){
      setTimeout(pump, 50);
      return;
    }
    new QWebChannel(qt.webChannelTransport, function(ch){
      window.__anispaperSetHost(ch.objects.anispaper);
      function loop(t){
        // rAF tick counter for ANISPAPER_WEB_PROFILE page-rate measurement.
        window.__anispaperRaf = (window.__anispaperRaf || 0) + 1;
        if(window.__anispaperPaused){
          requestAnimationFrame(loop);
          return;
        }
        // NOTE: no capture push here.  C++ grab-first covers every frame;
        // pushing a full composite+JPEG per rAF burned ~65 ms of renderer
        // main-thread per tick for payloads C++ discarded, starving the
        // page itself (measured page rAF collapsed to ~8 Hz).  The QWebChannel
        // bridge stays registered so ingestCapturedFrame remains available
        // as a rescue path if explicitly invoked.
        requestAnimationFrame(loop);
      }
      requestAnimationFrame(loop);
    });
  }
  if(document.readyState === 'loading'){
    document.addEventListener('DOMContentLoaded', pump);
  } else {
    pump();
  }
})();
)JS";

}  // namespace

// ANISPAPER_WEB_PROFILE=1 logs per-stage capture costs averaged every 60
// accepted frames (file log: the child swallows stderr).  Stages:
//   tick  = QTimer inter-arrival (16.7ms ideal @60fps request)
//   grab  = view_->grab() compositor snapshot
//   conv  = QPixmap->QImage + RGBA convert (CPU copies)
//   check = imageHasContent scan
//   cover = acceptFrame rescale (0 when already native size)
//   js    = runJavaScript roundtrip (fallback path only)
//   dec   = dataURL base64+JPEG decode (fallback path only)
//   emit  = frameReady emit incl. SHM publish memcpy
struct WebProfiler {
  const bool enabled = qEnvironmentVariableIsSet("ANISPAPER_WEB_PROFILE");
  double tickMs = 0.0;
  double grabMs = 0.0;
  double convMs = 0.0;
  double checkMs = 0.0;
  double coverMs = 0.0;
  double jsMs = 0.0;
  double decMs = 0.0;
  double emitMs = 0.0;
  qint64 lastTickMs = 0;
  int tickN = 0;
  int n = 0;
  int jpgN = 0;
  int grabN = 0;
  void report() {
    if (!enabled || n < 60) return;
    // NOTE: qWarning/stderr is swallowed in the QtWebEngine child process
    // (even Chromium --enable-logging never surfaces), so append to a file.
    // Per-PID path: daemon web children share the env and would otherwise
    // interleave lines into one log.
    QFile log(profileLogPath());
    if (log.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
      QTextStream out(&log);
      out << "[web-profile] tick=" << QString::number(
                   tickN ? tickMs / tickN : 0, 'f', 1)
          << " grab=" << QString::number(grabMs / n, 'f', 1)
          << " conv=" << QString::number(convMs / n, 'f', 1)
          << " check=" << QString::number(checkMs / n, 'f', 1)
          << " cover=" << QString::number(coverMs / n, 'f', 1)
          << " js=" << QString::number(jsMs / n, 'f', 1)
          << " dec=" << QString::number(decMs / n, 'f', 1)
          << " emit=" << QString::number(emitMs / n, 'f', 1) << " ms  n="
          << n << " jpg=" << jpgN << " grabN=" << grabN
          << "\n";
    }
    tickMs = grabMs = convMs = checkMs = coverMs = 0.0;
    jsMs = decMs = emitMs = 0.0;
    tickN = 0;
    n = jpgN = grabN = 0;
  }
};

WebProfiler g_webProfiler;

WebRenderer::WebRenderer(RendererSpec spec, QObject *parent)
    : Renderer(std::move(spec), parent) {
  frameTimer_.setTimerType(Qt::PreciseTimer);
  connect(&frameTimer_, &QTimer::timeout, this, &WebRenderer::captureFrame);
  connect(&audioTimer_, &QTimer::timeout, this, &WebRenderer::sendAudio);
}

WebRenderer::~WebRenderer() { stop(); }

bool WebRenderer::start(QString *error) {
  if (running_) {
    return true;
  }
  if (!QFileInfo(spec_.file).isFile()) {
    if (error) {
      *error = QStringLiteral("web source is unavailable");
    }
    return false;
  }

  profile_ = std::make_unique<QWebEngineProfile>();
  profile_->setPersistentCookiesPolicy(QWebEngineProfile::NoPersistentCookies);
  profile_->setHttpCacheType(QWebEngineProfile::NoCache);
  profile_->setSpellCheckEnabled(false);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
  profile_->setPushServiceEnabled(false);
#endif
  interceptor_ = new SandboxInterceptor(
      canonicalDirPrefix(spec_.file),
      WallpaperProperties::grantedPaths(spec_.properties), profile_.get());
  profile_->setUrlRequestInterceptor(interceptor_);
  QObject::connect(profile_.get(), &QWebEngineProfile::downloadRequested, this,
                   [](QWebEngineDownloadRequest *download) {
                     if (download) download->cancel();
                   });

  view_ = std::make_unique<QWebEngineView>();
  auto *page = new LoggingPage(profile_.get(), view_.get());
  view_->setPage(page);
  auto *channel = new QWebChannel(page);
  channel->registerObject(QStringLiteral("anispaper"), this);
  page->setWebChannel(channel);
  view_->resize(spec_.width, spec_.height);
  view_->setAttribute(Qt::WA_DontShowOnScreen, true);
  page->setBackgroundColor(Qt::black);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
  QObject::connect(
      page, &QWebEnginePage::lifecycleStateChanged, page,
      [this, page](QWebEnginePage::LifecycleState) {
        // Chromium must not freeze a running wallpaper; pause() freezes it.
        if (!paused_ && page->lifecycleState() != QWebEnginePage::LifecycleState::Active) {
          page->setLifecycleState(QWebEnginePage::LifecycleState::Active);
        }
      });
  page->setLifecycleState(QWebEnginePage::LifecycleState::Active);
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
  QObject::connect(page, &QWebEnginePage::permissionRequested, this,
                   [](QWebEnginePermission permission) { permission.deny(); });
#else
  QObject::connect(
      page, &QWebEnginePage::featurePermissionRequested, this,
      [page](const QUrl &securityOrigin, QWebEnginePage::Feature feature) {
        page->setFeaturePermission(securityOrigin, feature,
                                   QWebEnginePage::PermissionDeniedByUser);
      });
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
  QObject::connect(page, &QWebEnginePage::newWindowRequested, this,
                   [](QWebEngineNewWindowRequest &) {});
#endif

  auto *settings = view_->settings();
  settings->setAttribute(QWebEngineSettings::JavascriptEnabled, true);
  settings->setAttribute(QWebEngineSettings::PlaybackRequiresUserGesture, false);
  settings->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls,
                         true);
  settings->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls,
                         true);
  settings->setAttribute(QWebEngineSettings::AllowRunningInsecureContent, false);
  settings->setAttribute(QWebEngineSettings::JavascriptCanOpenWindows, false);
  settings->setAttribute(QWebEngineSettings::PluginsEnabled, false);
  settings->setAttribute(QWebEngineSettings::WebGLEnabled, true);
  settings->setAttribute(QWebEngineSettings::Accelerated2dCanvasEnabled, true);
  settings->setAttribute(QWebEngineSettings::ErrorPageEnabled, false);
  settings->setAttribute(QWebEngineSettings::AutoLoadIconsForPage, false);
  settings->setAttribute(QWebEngineSettings::ScrollAnimatorEnabled, false);
  settings->setAttribute(QWebEngineSettings::ShowScrollBars, false);

  injectScripts();

  connect(view_.get(), &QWebEngineView::loadStarted, this, [this] { loading_ = true; });
  connect(view_.get(), &QWebEngineView::loadFinished, this, [this](bool ok) {
    loading_ = false;
    loaded_ = ok;
    loadClock_.start();
    if (g_webProfiler.enabled) {
      QFile log(profileLogPath());
      if (log.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        QTextStream out(&log);
        out << "[web-load] finished ok=" << ok << " t="
            << QDateTime::currentMSecsSinceEpoch() << "\n";
      }
    }
    if (!ok) {
      activateFallback(QStringLiteral("web load failed"));
      settleSize({});
      return;
    }
    applyMediaVolume();
    applyMediaSpeed();
    if (view_ && view_->page() && !propertiesScript_.isEmpty()) {
      view_->page()->runJavaScript(propertiesScript_);
    }
    // A page that paints once after loading must not be caught on an old buffer.
    if (staleRepaints()) view_->page()->runJavaScript(repaintScript());
    if (!measuring_) {  // a page that reloads is measured once
      measuring_ = true;
      QTimer::singleShot(kLayoutSettleMs, this, &WebRenderer::measurePage);
    }
  });
  view_->load(QUrl::fromLocalFile(QFileInfo(spec_.file).absoluteFilePath()));
  view_->show();
  applyMediaVolume();

  running_ = true;
  paused_ = false;
  pausePending_ = false;
  startClock_.start();
  loaded_ = false;
  fallback_ = true;
  grabWorks_ = false;
  jsInFlight_ = false;
  lastPushMs_ = 0;
  frameCount_ = 0;
  fpsEpochMs_ = QDateTime::currentMSecsSinceEpoch();
  frame_ = {};
  sizeKnown_ = false;
  measuring_ = false;
  page_ = {};
  // The page is measured and cut out with grab(), which Wayland cannot do.
  if (!grabIsComplete()) {
    settleSize({});
  } else {
    QTimer::singleShot(kSizeDeadlineMs, this, [this] { settleSize({}); });
  }
  if (g_webProfiler.enabled) {
    // Page-rate probe: reads the pump loop's rAF tick counter every 5 s.
    // Tells whether the page itself renders at 60 Hz or is throttled.
    auto *rafProbe = new QTimer(this);
    rafProbe->setInterval(5000);
    auto lastRaf = std::make_shared<qint64>(0);
    auto lastT = std::make_shared<qint64>(0);
    connect(rafProbe, &QTimer::timeout, this, [this, lastRaf, lastT] {
      if (!running_ || !view_ || !view_->page()) return;
      QPointer<WebRenderer> self(this);
      view_->page()->runJavaScript(QStringLiteral("window.__anispaperRaf || 0"),
                                   [self, lastRaf, lastT](const QVariant &r) {
                                     if (!self) return;
                                     const qint64 now =
                                         QDateTime::currentMSecsSinceEpoch();
                                     const qint64 raf = r.toLongLong();
                                     QFile log(profileLogPath());
                                     if (*lastT != 0 &&
                                         log.open(QIODevice::WriteOnly |
                                                  QIODevice::Append |
                                                  QIODevice::Text)) {
                                       QTextStream out(&log);
                                       const double dt =
                                           (now - *lastT) / 1000.0;
                                       out << "[web-page] rafHz="
                                           << QString::number(
                                                  (raf - *lastRaf) / dt, 'f', 1)
                                           << "\n";
                                     }
                                     *lastRaf = raf;
                                     *lastT = now;
                                   });
    });
    rafProbe->start();
  }
  return true;
}

void WebRenderer::whenSized(std::function<void()> then) {
  if (sizeKnown_) {
    then();
  } else {
    sized_ = std::move(then);
  }
}

void WebRenderer::readPageBox(std::function<void(const QRect &)> then) {
  if (sizeKnown_ || !view_ || !view_->page()) return;
  QPointer<WebRenderer> self(this);
  view_->page()->runJavaScript(
      QString::fromUtf8(kPageBoxScript), [self, then](const QVariant &result) {
        if (!self || self->sizeKnown_ || !self->view_) return;
        const QVariantList box = result.toList();
        then(box.size() == 4
                 ? QRectF(box[0].toDouble(), box[1].toDouble(), box[2].toDouble(),
                          box[3].toDouble())
                       .toRect()
                 : QRect());
      });
}

// A page that follows the window fills whatever area it is given, so every fit
// shows it the same.  One whose box keeps its size when the window changes is a
// picture of that size, which the views can place.
void WebRenderer::measurePage() {
  readPageBox([this](const QRect &first) {
    const QSize window(spec_.width, spec_.height);
    // Small boxes are widgets on a page, not the page.
    if (first.isEmpty() || sameSize(first.size(), window) ||
        qint64(first.width()) * first.height() * 10 <
            qint64(window.width()) * window.height()) {
      settleSize({});
      return;
    }
    view_->resize(window * 3 / 4);
    QTimer::singleShot(kResizeProbeMs, this, [this, first, window] {
      readPageBox([this, first, window](const QRect &second) {
        const bool fixed = sameSize(first.size(), second.size());
        // A page larger than the window needs a view that holds all of it.
        const QSize room =
            fixed ? window.expandedTo(QSize(qMax(first.width(), first.x() + first.width()),
                                            qMax(first.height(), first.y() + first.height())))
                        .boundedTo(QSize(3840, 2160))
                  : window;
        view_->resize(room);
        QTimer::singleShot(kLayoutSettleMs, this, [this, fixed, room] {
          readPageBox([this, fixed, room](const QRect &box) {
            const QRect page = box.intersected(QRect(QPoint(0, 0), room));
            settleSize(fixed && page.width() >= 64 && page.height() >= 64 ? page : QRect());
          });
        });
      });
    });
  });
}

void WebRenderer::settleSize(const QRect &page) {
  if (!running_ || sizeKnown_) return;
  sizeKnown_ = true;
  if (!page.isEmpty()) {
    page_ = page;
    spec_.width = page.width();
    spec_.height = page.height();
  } else if (view_) {
    view_->resize(spec_.width, spec_.height);  // the deadline may cut a test short
  }
  if (frame_.isNull()) frame_ = placeholderFrame(QStringLiteral("ANISPAPER WEB"));
  if (sized_) sized_();
  sized_ = {};
  QTimer::singleShot(0, this, [this] { emit frameReady(frame_); });
  if (!paused_) frameTimer_.start(qMax(1, 1000 / qBound(1, spec_.fps, 60)));
}

void WebRenderer::startZeroCopy(std::function<void()> announce) {
  announce_ = std::move(announce);
}

void WebRenderer::setPointer(const QPointF &where) {
  QWidget *target = view_ ? view_->focusProxy() : nullptr;
  if (!target || !running_ || paused_) return;
  const QPointF at(where.x() * target->width(), where.y() * target->height());
  const auto send = [target, at](QEvent::Type type, Qt::MouseButton button) {
    QMouseEvent event(type, at, at, at, button, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &event);
  };
  // Desktop clicks stay with the icons above the wallpaper.  A page gets one
  // click where the cursor first arrives: what one click on the desktop does
  // in Wallpaper Engine (Snow's Fluid Simulation splashes only after one).
  if (!clicked_) {
    clicked_ = true;
    send(QEvent::MouseMove, Qt::NoButton);
    send(QEvent::MouseButtonPress, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, Qt::LeftButton);
    return;
  }
  send(QEvent::MouseMove, Qt::NoButton);
}

// Chromium composites into the view's own framebuffer.  Watching that tells
// whether the page changed, and lets the picture be copied to a shared buffer
// on the GPU.  Not on Wayland, where the framebuffer holds only a corner.
void WebRenderer::watchComposites() {
  if (window_ || !announce_ || !view_ || !grabIsComplete()) return;
  auto *quick = qobject_cast<QQuickWidget *>(view_->focusProxy());
  if (!quick) return;
  window_ = quick->quickWindow();
  connect(window_, &QQuickWindow::afterRendering, this, &WebRenderer::onComposite,
          Qt::DirectConnection);
  window_->update();  // a still page has no other composite coming
}

// Chromium may leave the page background to the host, as transparent pixels:
// slide the colour under the picture (premultiplied "destination over").
void WebRenderer::paintUnder(unsigned int framebuffer, const QColor &color) {
  if (color.alpha() != 255 || color.rgb() == qRgb(0, 0, 0)) return;  // black already
  auto *gl = QOpenGLContext::currentContext()->extraFunctions();
  if (!underlay_) {
    underlay_ = std::make_unique<QOpenGLShaderProgram>();
    underlay_->addShaderFromSourceCode(
        QOpenGLShader::Vertex,
        "#version 130\nvoid main() { gl_Position = vec4("
        "vec2(gl_VertexID % 2, gl_VertexID / 2) * 4.0 - 1.0, 0.0, 1.0); }");
    underlay_->addShaderFromSourceCode(
        QOpenGLShader::Fragment,
        "#version 130\nuniform vec4 color; out vec4 o; void main() { o = color; }");
    underlay_->link();
    underlayVao_ = std::make_unique<QOpenGLVertexArrayObject>();
    underlayVao_->create();
  }
  gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
  gl->glViewport(0, 0, spec_.width, spec_.height);
  gl->glDisable(GL_DEPTH_TEST);
  gl->glDisable(GL_STENCIL_TEST);
  gl->glDisable(GL_CULL_FACE);
  gl->glEnable(GL_BLEND);
  gl->glBlendEquation(GL_FUNC_ADD);
  gl->glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE);
  underlay_->bind();
  underlay_->setUniformValue("color", color);
  underlayVao_->bind();
  gl->glDrawArrays(GL_TRIANGLES, 0, 3);
  underlayVao_->release();
  underlay_->release();
  gl->glDisable(GL_BLEND);
}

// Runs inside the scene graph's frame, with its context current.
void WebRenderer::onComposite() {
  // Paused: nothing new is shared, but preview.frame is still answered.
  if (!announce_ || (paused_ && !snapshotPending_) || settlingChange()) return;
  const int interval = 1000 / qBound(1, spec_.fps, 60);
  const qint64 wait = shared_.isValid() ? interval - 3 - shared_.elapsed() : 0;
  const auto retry = [this](int after) {
    if (retryPending_) return;
    retryPending_ = true;
    QTimer::singleShot(after, window_, [this] {
      retryPending_ = false;
      window_->update();
    });
  };
  if (wait > 0) {
    retry(static_cast<int>(wait));
    return;
  }
  auto *context = QOpenGLContext::currentContext();
  if (!context) return;
  window_->beginExternalCommands();
  auto *gl = context->extraFunctions();
  GLint draw = 0, read = 0;
  gl->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
  gl->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
  bool announce = false;
  QImage snapshot;
  if (!publisher_.active()) {
    // preview.frame / sddm.snapshot: read back what consumers are shown.
    publisher_.onSnapshot = [this] {
      snapshotPending_ = true;
      window_->update();
    };
    announce = publisher_.start(spec_.width, spec_.height);
    if (!announce) announce_ = {};  // shared memory only
  }
  if (publisher_.active() && !paused_) {
    if (const unsigned int target = publisher_.beginFrame()) {
      const QSize source = window_->size() * window_->effectiveDevicePixelRatio();
      gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, draw);
      gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
      gl->glDisable(GL_SCISSOR_TEST);
      // page_ is in view coordinates, the framebuffer in device pixels.
      const qreal ratio = window_->effectiveDevicePixelRatio();
      const QRect page = page_.isEmpty()
                             ? QRect(QPoint(0, 0), source)
                             : QRectF(QPointF(page_.topLeft()) * ratio, QSizeF(page_.size()) * ratio)
                                   .toRect();
      // The view is bottom-up; a shared buffer holds the top row first.
      gl->glBlitFramebuffer(page.x(), source.height() - page.y() - page.height(),
                            page.x() + page.width(), source.height() - page.y(), 0,
                            spec_.height, spec_.width, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
      paintUnder(target, window_->color());
      publisher_.endFrame();
      shared_.start();
    } else {
      retry(interval);  // every buffer is held: do not lose the last change
    }
  }
  const unsigned int latest = publisher_.latestFramebuffer();
  if ((snapshotPending_ || (!paused_ && publisher_.cpuNeeded())) && latest != 0) {
    snapshotPending_ = false;
    snapshot = QImage(spec_.width, spec_.height, QImage::Format_RGBA8888);
    gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, latest);
    gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
    gl->glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    // GL row 0 is the top row of a shared buffer: already upright.
    gl->glReadPixels(0, 0, spec_.width, spec_.height, GL_RGBA, GL_UNSIGNED_BYTE,
                     snapshot.bits());
  }
  gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
  gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
  window_->endExternalCommands();
  if (announce) announce_();
  if (!snapshot.isNull()) {
    frame_ = snapshot;
    emit frameReady(frame_);
  }
}

void WebRenderer::stop() {
  frameTimer_.stop();
  running_ = false;
  paused_ = false;
  audioWanted_ = false;
  updateAudio();
  loaded_ = false;
  grabWorks_ = false;
  jsInFlight_ = false;
  lastPushMs_ = 0;
  publisher_.stop();
  underlayVao_.reset();
  underlay_.reset();
  window_ = nullptr;
  announce_ = {};
  sized_ = {};
  if (view_) {
    view_->close();
    view_.reset();
  }
  profile_.reset();
  interceptor_ = nullptr;
}

void WebRenderer::pause() {
  if (!running_ || paused_) {
    return;
  }
  // Wait for a first picture: the boot grace after load, or kLoadWaitMs for a
  // page that is still loading.
  if (fallback_ && (loadClock_.isValid() ? loadClock_.elapsed() <= kBootGraceMs
                                          : startClock_.elapsed() <= kLoadWaitMs)) {
    pausePending_ = true;
    return;
  }
  pausePending_ = false;
  paused_ = true;
  frameTimer_.stop();
  updateAudio();
  // Leave the held picture in shared memory too, for a reader that falls back.
  if (publisher_.active()) {
    snapshotPending_ = true;
    window_->update();
  }
  if (!view_ || !view_->page()) return;
  // Freezing stops the page's timers, rAF and compositing; it needs the page
  // hidden first.  The script runs before the freeze takes hold.
  QPointer<WebRenderer> self(this);
  view_->page()->runJavaScript(
      QStringLiteral("window.__anispaperPaused=true;"
                     "document.querySelectorAll('audio,video').forEach(e=>{"
                     "if(!e.paused){e.__anispaperHeld=true;e.pause()}})"),
      [self](const QVariant &) {
        if (!self || !self->paused_ || !self->view_) return;
        self->view_->page()->setVisible(false);
        self->view_->page()->setLifecycleState(QWebEnginePage::LifecycleState::Frozen);
      });
}

void WebRenderer::resume() {
  pausePending_ = false;
  if (!running_ || !paused_) {
    return;
  }
  paused_ = false;
  updateAudio();
  if (view_ && view_->page()) {
    view_->page()->setLifecycleState(QWebEnginePage::LifecycleState::Active);
    view_->page()->setVisible(true);
    view_->page()->runJavaScript(QStringLiteral(
        "window.__anispaperPaused=false;"
        "document.querySelectorAll('audio,video').forEach(e=>{"
        "if(e.__anispaperHeld){e.__anispaperHeld=false;e.play().catch(()=>{})}})"));
  }
  // Volume may have changed meanwhile; only what pause() stopped plays again.
  applyMediaVolume(false);
  frameTimer_.start(qMax(1, 1000 / qBound(1, spec_.fps, 60)));
  if (window_) window_->update();
}

QImage WebRenderer::lastFrame() const { return frame_; }

QString WebRenderer::rendererName() const { return QStringLiteral("web"); }

bool WebRenderer::isRunning() const { return running_; }

bool WebRenderer::isFallback() const { return fallback_; }

double WebRenderer::frameRate() const { return fps_; }

void WebRenderer::applyPlayback(int fps, double volume) {
  Renderer::applyPlayback(fps, volume);
  applyMediaVolume();
  if (running_ && !paused_ && sizeKnown_) {
    frameTimer_.start(qMax(1, 1000 / qBound(1, spec_.fps, 60)));
  }
}

void WebRenderer::captureFrame() {
  if (!sizeKnown_) return;
  if (pausePending_) pause();
  if (!running_ || paused_ || !view_ || !view_->page() || settlingChange()) {
    return;
  }
  if (g_webProfiler.enabled) {
    const qint64 t = QDateTime::currentMSecsSinceEpoch();
    if (g_webProfiler.lastTickMs != 0) {
      g_webProfiler.tickMs += static_cast<double>(t - g_webProfiler.lastTickMs);
      ++g_webProfiler.tickN;
    }
    g_webProfiler.lastTickMs = t;
  }
  if (!loaded_) {
    emit frameReady(frame_);
    return;
  }
  // Once buffers are shared, onComposite reads CPU frames from them: grab()
  // then returns a shared buffer with red and blue swapped.  A page that has
  // stopped changing needs one composite when a CPU reader appears.
  if (publisher_.active()) {
    const bool needed = publisher_.cpuNeeded();
    if (needed && !cpuWasNeeded_) window_->update();
    cpuWasNeeded_ = needed;
    return;
  }
  // Hidden QWebEngineView::grab() at 1080p only paints a corner on Wayland.
  // Compose CSS/bg.png + Spine in-page at native innerWidth/innerHeight so
  // HDMI matches the preview tab.  The ceiling is the requested fps, not a
  // hardcoded 32 ms (~31 fps): at fps=60 the slot grid is ~16.6 ms.
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  const int minInterval = qMax(1, 1000 / qBound(1, spec_.fps, 60));
  // 2 ms early tolerance: QTimer + ms-clock jitter would otherwise lock a
  // 33 ms grid 0.1 ms early and drop every other tick (see advancePushGrid).
  if (lastPushMs_ != 0 && now - lastPushMs_ < minInterval - 2) {
    return;
  }
  // QWidget::grab() first: a single synchronous compositor readback with full
  // page fidelity (DOM + video + every canvas + CSS), lossless into SHM.
  // The async canvas readback below only fires when the grab paints garbage
  // (the old Wayland corner-only symptom), so its Chromium-side cost stays
  // off the hot path.
  if (tryGrab()) {
    return;
  }
  if (grabIsComplete()) {
    emit frameReady(frame_);  // the readback could not see more than grab did
    return;
  }
  if (jsInFlight_) {
    return;
  }
  jsInFlight_ = true;
  jsClock_.restart();
  QPointer<WebRenderer> self(this);
  view_->page()->runJavaScript(
      QStringLiteral("window.__anispaperCapture ? window.__anispaperCapture('poll') : ''"),
      [self](const QVariant &result) {
        if (!self) return;
        self->jsInFlight_ = false;
        if (g_webProfiler.enabled) g_webProfiler.jsMs += self->jsClock_.elapsed();
        self->onJsCapture(result);
      });
}

// Advances the publication grid after a published frame.  Stays on the grid
// (no drift) when on time; snaps to now only after a real stall (>2 slots)
// so missed slots never burst.  Snapping on every publish re-phases the grid
// by the grab cost each cycle and re-locks the halving (measured 15.2 fps at
// a 30 fps cap: publish stamped tick+8ms, next 33ms tick landed inside the
// fresh window, every other tick dropped).
void WebRenderer::advancePushGrid(qint64 now) {
  const int minInterval = qMax(1, 1000 / qBound(1, spec_.fps, 60));
  if (lastPushMs_ == 0 || now - lastPushMs_ > 2 * minInterval) {
    lastPushMs_ = now;
  } else {
    lastPushMs_ += minInterval;
  }
}

bool WebRenderer::frameUsable(const QImage &image) const {
  return imageHasContent(image) ||
         (loadClock_.isValid() && loadClock_.elapsed() > kBootGraceMs &&
          !imageIsBlank(image));
}

// Synchronous compositor snapshot.  Returns true when a usable frame was
// published (throttle grid updated too).
bool WebRenderer::tryGrab() {
  if (!running_ || paused_ || !view_) {
    return false;
  }
  QElapsedTimer tGrab, tConv, tCheck;
  if (g_webProfiler.enabled) tGrab.start();
  // Before the size is settled there is nothing to share (see captureFrame).
  if (!sizeKnown_) return false;
  const QPixmap pixmap = page_.isEmpty() ? view_->grab() : view_->grab(page_);
  if (g_webProfiler.enabled) {
    g_webProfiler.grabMs += tGrab.elapsed();
    tConv.start();
  }
  if (pixmap.isNull()) {
    return false;
  }
  const QImage grabbed =
      pixmap.toImage().convertToFormat(QImage::Format_RGBA8888);
  if (g_webProfiler.enabled) {
    g_webProfiler.convMs += tConv.elapsed();
    tCheck.start();
  }
  // A partial grab must not pass as a dim page, or the readback never runs.
  const bool ok = grabIsComplete() ? frameUsable(grabbed) : imageHasContent(grabbed);
  if (g_webProfiler.enabled) g_webProfiler.checkMs += tCheck.elapsed();
  if (!ok) {
    return false;
  }
  grabWorks_ = true;
  ++g_webProfiler.grabN;
  watchComposites();
  advancePushGrid(QDateTime::currentMSecsSinceEpoch());
  acceptFrame(grabbed);
  return true;
}

void WebRenderer::ingestCapturedFrame(const QString &dataUrl) {
  // The QWebChannel rAF pump and the frameTimer race each other: without the
  // same throttle the same transport frame was published twice (observed as
  // back-to-back duplicate seqs at ~7 unique fps).  Share the slot grid.
  // Grab-first here too: the pushed dataURL is only decoded when the live
  // compositor snapshot fails.
  if (!running_ || paused_ || dataUrl.isEmpty() || publisher_.active()) {
    return;
  }
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  const int minInterval = qMax(1, 1000 / qBound(1, spec_.fps, 60));
  if (lastPushMs_ != 0 && now - lastPushMs_ < minInterval - 2) {
    return;
  }
  if (tryGrab()) {
    return;
  }
  if (jsInFlight_) {
    return;
  }
  onJsCapture(dataUrl);
}

void WebRenderer::onJsCapture(const QVariant &result) {
  if (!running_ || paused_ || publisher_.active()) {
    return;
  }
  // Grab-first: full-page lossless snapshot; canvas readback below is the
  // fallback for setups where the hidden-view grab paints garbage.
  if (tryGrab()) {
    return;
  }
  // Canvas readback fallback for setups where the hidden-view grab paints
  // garbage (the old Wayland corner-only symptom).
  QElapsedTimer decClock;
  if (g_webProfiler.enabled) decClock.start();
  QImage decoded;
  if (result.typeId() == QMetaType::QString) {
    decoded = decodeDataUrl(result.toString());
    if (!decoded.isNull()) ++g_webProfiler.jpgN;
  }
  if (g_webProfiler.enabled) g_webProfiler.decMs += decClock.elapsed();
  if (frameUsable(decoded)) {
    advancePushGrid(QDateTime::currentMSecsSinceEpoch());
    acceptFrame(decoded);
    return;
  }
  if (frame_.isNull()) {
    activateFallback(QStringLiteral("web frame unavailable"));
  }
  emit frameReady(frame_);
}

void WebRenderer::acceptFrame(const QImage &image) {
  QImage frame = image;
  QElapsedTimer coverClock;
  if (g_webProfiler.enabled) coverClock.start();
  if (frame.size() != QSize(spec_.width, spec_.height)) {
    const QImage covered = coverExact(frame, spec_.width, spec_.height);
    frame = covered.isNull() ? frame.convertToFormat(QImage::Format_RGBA8888)
                             : covered;
  } else if (frame.format() != QImage::Format_RGBA8888) {
    frame = frame.convertToFormat(QImage::Format_RGBA8888);
  }
  if (g_webProfiler.enabled) g_webProfiler.coverMs += coverClock.elapsed();
  frame_ = frame;
  fallback_ = false;
  ++frameCount_;
  ++g_webProfiler.n;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (now - fpsEpochMs_ >= 1000) {
    fps_ = static_cast<double>(frameCount_) * 1000.0 /
           static_cast<double>(now - fpsEpochMs_);
    fpsEpochMs_ = now;
    frameCount_ = 0;
    g_webProfiler.report();
  }
  QElapsedTimer emitClock;
  if (g_webProfiler.enabled) emitClock.start();
  emit frameReady(frame_);
  if (g_webProfiler.enabled) g_webProfiler.emitMs += emitClock.elapsed();
}

void WebRenderer::activateFallback(const QString &reason) {
  fallback_ = true;
  frame_ = placeholderFrame(reason);
}

QImage WebRenderer::placeholderFrame(const QString &reason) const {
  if (!spec_.preview.isEmpty() && QFileInfo(spec_.preview).isFile()) {
    QImageReader reader(spec_.preview);
    reader.setAutoTransform(true);
    const QImage preview = reader.read();
    if (!preview.isNull()) {
      const QImage covered = coverExact(preview, spec_.width, spec_.height);
      if (!covered.isNull()) return covered;
    }
  }
  return StaticImageRenderer::fallbackFrame(
      QStringLiteral("ANISPAPER WEB FALLBACK\n%1").arg(reason), spec_.width,
      spec_.height);
}

void WebRenderer::injectScripts() {
  if (!view_ || !view_->page()) return;
  if (!grabIsComplete()) {
    injectScript(QStringLiteral("anispaper-keep-buffer"), QString::fromUtf8(kKeepBufferScript));
  }
  injectScript(QStringLiteral("anispaper-we-bootstrap"),
         QString::fromUtf8(kBootstrapScript));
  QFile channelFile(QStringLiteral(":/qtwebchannel/qwebchannel.js"));
  if (channelFile.open(QIODevice::ReadOnly)) {
    injectScript(QStringLiteral("anispaper-qwebchannel"),
           QString::fromUtf8(channelFile.readAll()));
  }
  injectScript(QStringLiteral("anispaper-we-pump"),
         QString::fromUtf8(kChannelPumpScript));
  // Built once: it lists the picked folders.
  propertiesScript_ = WallpaperProperties::applyUserPropertiesScript(spec_.properties);
  injectScript(QStringLiteral("anispaper-we-properties"), propertiesScript_);
}

// Runs `source` before the page's own scripts, replacing one of that name.
void WebRenderer::injectScript(const QString &name, const QString &source) {
  QWebEngineScriptCollection &scripts = view_->page()->scripts();
  for (const QWebEngineScript &old : scripts.find(name)) scripts.remove(old);
  if (source.isEmpty()) return;
  QWebEngineScript script;
  script.setName(name);
  script.setInjectionPoint(QWebEngineScript::DocumentCreation);
  script.setWorldId(QWebEngineScript::MainWorld);
  script.setRunsOnSubFrames(false);
  script.setSourceCode(source);
  scripts.insert(script);
}

// As in Wallpaper Engine: the running page gets the changed properties.
bool WebRenderer::setProperties(const RendererSpec &next, const QStringList &changed) {
  // A fixed page may change size with it: restarted, so it is measured again.
  // A page still loading has read the old values already, and one that never
  // finishes would take no change at all: restarted too.
  if (!running_ || paused_ || !loaded_ || !page_.isEmpty() || !view_ || !view_->page()) {
    return false;
  }
  spec_.properties = next.properties;
  if (changed.contains(QStringLiteral("speed"))) {
    spec_.speed = qBound(0.1, spec_.properties.value(QStringLiteral("speed")).toObject()
                                  .value(QStringLiteral("value")).toDouble(1.0), 4.0);
    applyMediaSpeed();
  }
  interceptor_->setGranted(WallpaperProperties::grantedPaths(spec_.properties));
  // For a reload.
  propertiesScript_ = WallpaperProperties::applyUserPropertiesScript(spec_.properties);
  injectScript(QStringLiteral("anispaper-we-properties"), propertiesScript_);
  // Not restarted while it runs, or a dragged slider would never show.
  if (staleRepaints() && !settlingChange()) changeClock_.start();
  QJsonObject delta;
  for (const QString &name : changed) delta.insert(name, spec_.properties.value(name));
  const QJsonObject payload = WallpaperProperties::applyUserPropertiesPayload(delta);
  if (payload.isEmpty()) return true;  // only the built-in speed changed: not the page's business
  const QByteArray json = QJsonDocument(payload).toJson(QJsonDocument::Compact);
  QPointer<WebRenderer> self(this);
  view_->page()->runJavaScript(
      QStringLiteral("(function(){const l=window.wallpaperPropertyListener;"
                     "if(!l||typeof l.applyUserProperties!=='function')return false;"
                     "const p=%1;Object.assign(window.__anispaperUserProperties||{},p);"
                     "try{l.applyUserProperties(p)}catch(e){}"
                     "%2return true;})()")
          .arg(QString::fromUtf8(json), repaintScript()),
      [self](const QVariant &taken) {
        if (self && !taken.toBool()) emit self->restartNeeded();
      });
  return true;
}

void WebRenderer::listenForAudio() {
  audioWanted_ = true;
  updateAudio();
}

void WebRenderer::updateAudio() {
  const bool on = running_ && !paused_ && audioWanted_;
  if (on == static_cast<bool>(audio_)) return;
  // fputs: QtWebEngine swallows qInfo, and the daemon forwards stderr.
  std::fputs(on ? "ANISPAPER_AUDIO capture started\n" : "ANISPAPER_AUDIO capture stopped\n",
             stderr);
  if (on) {
    audio_ = std::make_unique<AudioSpectrum>();
    audioSent_.invalidate();
    audioTimer_.start(1000 / 30);
  } else {
    audioTimer_.stop();
    audio_.reset();
  }
}

void WebRenderer::sendAudio() {
  const AudioSpectrum::Bands &bands = audio_->update();
  // A busy page gets the newest sound later, not a queue of old ones.
  if (!view_ || !view_->page() || (audioSent_.isValid() && audioSent_.elapsed() < 1000)) return;
  // What a page hears must not leave the machine: no sound until it has loaded
  // (wallpapers fetch their libraries then), and no network from the first one.
  if (!offline_) {
    if (loading_ || !loaded_) return;
    const qint64 sinceLoad = loadClock_.elapsed();
    if (sinceLoad < kFetchGraceMs ||
        (sinceLoad < kFetchLimitMs && interceptor_->quietFor() < kFetchGraceMs)) {
      return;
    }
    offline_ = cutOffNetwork();
    if (!offline_) {
      std::fputs("ANISPAPER_AUDIO the network cannot be cut off: the page gets no sound\n",
                 stderr);
      audioWanted_ = false;
      updateAudio();
      return;
    }
  }
  QStringList values;
  values.reserve(static_cast<int>(bands.size()));
  for (const float value : bands) values << QString::number(value, 'f', 3);
  audioSent_.start();
  QPointer<WebRenderer> self(this);
  view_->page()->runJavaScript(
      QStringLiteral("window.__anispaperAudio([%1])").arg(values.join(QLatin1Char(','))),
      [self](const QVariant &listening) {
        if (!self) return;
        self->audioSent_.invalidate();
        // The page navigated to a document with no listener.
        if (listening.typeId() == QMetaType::Bool && !listening.toBool()) {
          self->audioWanted_ = false;
          self->updateAudio();
        }
      });
}

bool WebRenderer::settlingChange() const {
  return changeClock_.isValid() && changeClock_.elapsed() < kSettleChangeMs;
}

// shortcut: reaches media elements and CSS/Web Animations that exist now, not
// script-driven canvases or media a page adds later; hook the page clock if
// that is ever wanted.
void WebRenderer::applyMediaSpeed() {
  if (!view_ || !view_->page()) return;
  view_->page()->runJavaScript(
      QStringLiteral("document.querySelectorAll('audio,video').forEach(e=>{"
                     "e.defaultPlaybackRate=e.playbackRate=%1});"
                     "(document.getAnimations?document.getAnimations():[])"
                     ".forEach(a=>{a.playbackRate=%1})")
          .arg(QString::number(spec_.speed, 'f', 3)));
}

void WebRenderer::applyMediaVolume(bool play) {
  if (!view_ || !view_->page()) return;
  view_->page()->setAudioMuted(spec_.volume <= 0.0);
  if (spec_.volume > 0.0 && !paused_) {
    view_->page()->runJavaScript(
        QStringLiteral("document.querySelectorAll('audio,video').forEach(e=>{"
                       "e.volume=%1;e.muted=false;%2})")
            .arg(QString::number(spec_.volume, 'f', 3),
                 play ? QStringLiteral("e.play().catch(()=>{})") : QString()));
  }
}
